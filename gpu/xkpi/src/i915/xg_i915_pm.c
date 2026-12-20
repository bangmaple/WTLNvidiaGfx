// SPDX-License-Identifier: MIT
/*
 * XeGfx system sleep (S0ix / s2idle) for macOS: run i915's own dev_pm_ops around a macOS power transition.
 * Written for the HP ProBook 4 G1i (Arrow Lake-H, 8086:7D51), modelled on the interface Fromnowon's private
 * xg_i915_pm.c exposes in their public patches (xg_i915_pm_suspend/resume + a trace record).
 *
 *   suspend: acpi target S0 (=> i915 takes its suspend-to-idle path) -> prepare -> suspend -> suspend_late
 *            (suspend_late disables the PCI device and puts it in D3hot)
 *   resume:  resume_early (D0, enable, bus master) -> resume -> complete
 *
 * Called from the XeGfxResident power driver (xg_pm.cpp) on the IOPM work loop, in thread context, with every
 * userland and accelerator entry into the GPU already drained and gated.
 */
#include <linux/pci.h>
#include <linux/pm.h>
#include <linux/ktime.h>

#include "i915_drv.h"
#include "i915_driver.h"
#include "gt/intel_gt.h"
#include "gt/intel_rc6.h"	/* 55: RC6 residency across the sleep */
#include "intel_dmc.h"
#include "i915_reg.h"

#include "xg_i915.h"
#include "xg_display_hook.h"
#include "intel_display_types.h"	/* 54: TC ports */
#include "intel_display.h"
#include "intel_display_power.h"
#include "intel_display_power_well.h"	/* core19c: debug.xegfx_dc power well names */
#include "intel_tc.h"
#include "intel_cx0_phy_regs.h"

extern struct drm_i915_private *xg_i915_dev(void);

static struct drm_i915_private *
xg_pm_find(struct pci_dev **pdevp)
{
	struct drm_i915_private *i915 = xg_i915_dev();

	*pdevp = i915 ? to_pci_dev(i915->drm.dev) : NULL;
	return (i915);
}
extern void xg_dma_acpi_set_target_state(unsigned int state);
extern void xg_flip_pm_save(void);
extern void xg_flip_pm_restore(void);

struct xg_i915_pm_trace {
	int		sus_rc, res_rc;		/* first failing step's errno-style code, 0 ok */
	int		sus_step, res_step;	/* 1 prepare 2 suspend 3 suspend_late | 1 resume_early 2 resume 3 complete */
	unsigned int	sus_us, res_us;
	unsigned int	post_wedged;		/* bit per GT wedged after resume */
	unsigned int	count;
	/* HP S0ix: read back right after suspend_late (PMCSR from config space; display regs only if still D0) */
	u16		late_pmcsr;
	u32		late_dc, late_pw2;
	int		late_dmc;
};

static struct xg_i915_pm_trace xg_pm_tr;

/*
 * 54 (tc-cold-20261217): Type-C port state at sleep.  The IOE TMU PLL stays on in S0ix although TCSS D3cold is acked;
 * a port left with XELPDP_PORT_BUF_CTL1.TCSS_POWER_REQUEST set (DP-alt/legacy, or a TC-cold block i915 never
 * released) would keep the IOE awake.  Read-only by default (boot-arg xegfxtclog=0 turns even the log off):
 * just before suspend_late and right after resume_early, PORT_BUF_CTL1 of every TC port, its i915 mode, whether i915
 * holds a link reference, and the TC_COLD_OFF power-domain use count.  Opt-in xegfxtcrel=1: before suspend_late,
 * clear TCSS_POWER_REQUEST on TC ports i915 does not hold (no link reference, not legacy/DP-alt), as tc_phy_disconnect
 * would, and set it back right after resume_early.
 */
#define XG_TC_MAX	4
struct xg_tc_snap {
	u32	buf[XG_TC_MAX];		/* PORT_BUF_CTL1, ~0 = not read */
	char	mode[XG_TC_MAX];	/* L legacy, D DP-alt, T TBT-alt, - disconnected, ? none */
	u8	held[XG_TC_MAX];
	int	cold_off;		/* POWER_DOMAIN_TC_COLD_OFF use count */
	int	valid;
};
static struct xg_tc_snap xg_tc_sus, xg_tc_res;
static unsigned int xg_tc_released, xg_tc_rel_count;	/* bit per TC port cleared at this suspend; total */
static int xg_tc_log = -1, xg_tc_rel = -1;
extern int getenv_int(const char *name, int *data);

/*
 * 55: xegfxs2idlerc6=1 makes intel_gt_suspend_late (overlay intel_gt_pm.c) take Linux's s2idle return: RC6, GT power
 * gating and RPS stay as they are for the Deep Idle sleep instead of being disabled.  Always (read-only): per GT, RC6
 * enabled/supported and the RC6 residency just before suspend_late and right after resume_early, in the kernel log as
 * "XEGFX: pm: rc6 ...".  The hardware counter is 32 bit; the sleep delta is only exact for sleeps below its wrap time.
 */
int xg_gt_s2idle;
static int xg_rc6_arg = -1;
static u64 xg_rc6_sus_ns[I915_MAX_GT], xg_rc6_t0;

static void
xg_rc6_log(struct drm_i915_private *i915, int resume, u64 sleep_ns)
{
	struct intel_gt *gt;
	unsigned int i;

	for_each_gt(gt, i915, i) {
		u64 ns = gt->rc6.supported ? intel_rc6_residency_ns(&gt->rc6, INTEL_RC6_RES_RC6) : 0;

		if (!resume) {
			xg_rc6_sus_ns[i] = ns;
			pr_info("XEGFX: pm: rc6 suspend gt%u supported %d enabled %d residency %llu ms keep %d\n", i,
			    gt->rc6.supported, gt->rc6.enabled, ns / 1000000ull, xg_rc6_arg);
		} else {
			pr_info("XEGFX: pm: rc6 resume gt%u enabled %d +%llu ms in %llu ms of sleep\n", i, gt->rc6.enabled,
			    (ns - xg_rc6_sus_ns[i]) / 1000000ull, sleep_ns / 1000000ull);
		}
	}
}

static void
xg_tc_args(void)
{
	int v;

	if (xg_rc6_arg < 0) {
		v = 0;
		getenv_int("xegfxs2idlerc6", &v);
		xg_rc6_arg = v != 0;
	}
	if (xg_tc_log < 0) {
		v = 1;
		getenv_int("xegfxtclog", &v);
		xg_tc_log = v != 0;
		v = 0;
		getenv_int("xegfxtcrel", &v);
		xg_tc_rel = v != 0;
	}
}

static void
xg_tc_snapshot(struct drm_i915_private *i915, struct xg_tc_snap *sn, int release)
{
	struct intel_encoder *encoder;
	int i;

	memset(sn, 0, sizeof(*sn));
	for (i = 0; i < XG_TC_MAX; i++) {
		sn->buf[i] = ~0u;
		sn->mode[i] = '?';
	}
	if (DISPLAY_VER(i915) < 14 || !HAS_DISPLAY(i915))
		return;
	for_each_intel_encoder(&i915->drm, encoder) {
		struct intel_digital_port *dig_port;
		enum tc_port tc;
		u32 v;

		if (!intel_encoder_is_tc(encoder))
			continue;
		tc = intel_encoder_to_tc(encoder);
		if (tc < TC_PORT_1 || tc - TC_PORT_1 >= XG_TC_MAX)
			continue;
		i = tc - TC_PORT_1;
		dig_port = enc_to_dig_port(encoder);
		v = intel_uncore_read_fw(&i915->uncore, XELPDP_PORT_BUF_CTL1(i915, encoder->port));
		sn->buf[i] = v;
		sn->held[i] = intel_tc_port_ref_held(dig_port) ? 1 : 0;
		sn->mode[i] = intel_tc_port_in_legacy_mode(dig_port) ? 'L' : intel_tc_port_in_dp_alt_mode(dig_port) ? 'D' :
		    intel_tc_port_in_tbt_alt_mode(dig_port) ? 'T' : '-';
		if (release && v != ~0u && (v & XELPDP_TCSS_POWER_REQUEST) && !sn->held[i] &&
		    sn->mode[i] != 'L' && sn->mode[i] != 'D') {
			intel_uncore_write_fw(&i915->uncore, XELPDP_PORT_BUF_CTL1(i915, encoder->port),
			    v & ~XELPDP_TCSS_POWER_REQUEST);
			xg_tc_released |= 1u << i;
			xg_tc_rel_count++;
		}
	}
	sn->cold_off = i915->display.power.domains.domain_use_count[POWER_DOMAIN_TC_COLD_OFF];
	sn->valid = 1;
}

/* after resume_early: give the ports we cleared their TCSS power request back, as i915 left them */
static void
xg_tc_restore(struct drm_i915_private *i915)
{
	struct intel_encoder *encoder;

	if (xg_tc_released == 0)
		return;
	for_each_intel_encoder(&i915->drm, encoder) {
		enum tc_port tc;
		u32 v;

		if (!intel_encoder_is_tc(encoder))
			continue;
		tc = intel_encoder_to_tc(encoder);
		if (tc < TC_PORT_1 || tc - TC_PORT_1 >= XG_TC_MAX || !(xg_tc_released & (1u << (tc - TC_PORT_1))))
			continue;
		v = intel_uncore_read_fw(&i915->uncore, XELPDP_PORT_BUF_CTL1(i915, encoder->port));
		if (v != ~0u)
			intel_uncore_write_fw(&i915->uncore, XELPDP_PORT_BUF_CTL1(i915, encoder->port),
			    v | XELPDP_TCSS_POWER_REQUEST);
	}
	xg_tc_released = 0;
}

static int
xg_tc_text(char *out, int max, const char *tag, const struct xg_tc_snap *sn)
{
	int n = 0, i;

	if (!sn->valid)
		return (snprintf(out, max, " %s -", tag));
	n += snprintf(out + n, max - n, " %s cold_off %d", tag, sn->cold_off);
	for (i = 0; i < XG_TC_MAX && n >= 0 && n < max; i++)
		n += snprintf(out + n, max - n, " TC%d %c%s 0x%08x (req %u st %u own %u)", i + 1, sn->mode[i],
		    sn->held[i] ? "+ref" : "", sn->buf[i], sn->buf[i] == ~0u ? 9 : !!(sn->buf[i] & XELPDP_TCSS_POWER_REQUEST),
		    sn->buf[i] == ~0u ? 9 : !!(sn->buf[i] & XELPDP_TCSS_POWER_STATE),
		    sn->buf[i] == ~0u ? 9 : !!(sn->buf[i] & XELPDP_TC_PHY_OWNERSHIP));
	return (n < max ? n : max - 1);
}

static void
xg_tc_print(const char *tag, const struct xg_tc_snap *sn)
{
	char line[400];

	xg_tc_text(line, sizeof(line), tag, sn);
	pr_info("XEGFX: pm: tc%s | released 0x%x total %u%s\n", line, xg_tc_released, xg_tc_rel_count,
	    xg_tc_rel ? " (xegfxtcrel=1)" : "");
}
/* patch 45: set by xg_pm.cpp from xegfxpcipm bit 1 (xegfxpcipm=3): release the A1 audio wakeref for system sleep */
int xg_pm_audio_release;
static int xg_pm_audio_released;
static int xg_pm_suspended;
/*
 * HP sleep-audit S2: set for the whole suspend sequence.  xg_pm_suspended only becomes 1 after suspend_late put the
 * device in D3hot, so the adapter entries (X3 present from XeGfxDisplay's 1 s keepalive timer, cursor, backlight,
 * vblank wait) used to run against a display whose pipes and power wells i915 was taking down, and for a moment
 * against a D3hot BAR.  They now get NOT_READY from the first suspend step on.
 */
static volatile int xg_pm_transition;

static unsigned int
xg_us_since(u64 t0)
{
	return ((unsigned int)((ktime_get_ns() - t0) / 1000ull));
}

/*
 * HP S0ix: did suspend_late's pci_set_power_state(D3hot) reach PMCSR, and did the display reach DC9?  Read-only.
 * PMCSR & 3 == 3: D3hot (BAR reads would be all-ones, so the display registers are skipped).  Still D0: DC_STATE_EN
 * (bit 3 = DC9) and PWR_WELL_CTL2 (driver request bits; 0 = every well released) are readable and recorded.
 */
static void
xg_pm_late_probe(struct drm_i915_private *i915, struct pci_dev *pdev)
{
	u16 pmcsr = 0xffff;
	u8 pm = 0, id = 0;
	int guard;

	/* walk the legacy capability list by hand (pci_find_capability needs a newbus method the shim lacks) */
	pci_read_config_byte(pdev, 0x34, &pm);
	for (guard = 0; pm >= 0x40 && guard < 48; guard++) {
		pci_read_config_byte(pdev, pm, &id);
		if (id == 0x01) {	/* power management: PMCSR at + 4 */
			pci_read_config_word(pdev, pm + 4, &pmcsr);
			break;
		}
		pci_read_config_byte(pdev, pm + 1, &pm);
	}
	xg_pm_tr.late_pmcsr = pmcsr;
	xg_pm_tr.late_dmc = intel_dmc_has_payload(&i915->display);
	xg_pm_tr.late_dc = xg_pm_tr.late_pw2 = ~0u;
	if ((pmcsr & 3) == 0) {
		xg_pm_tr.late_dc = intel_uncore_read_fw(&i915->uncore, DC_STATE_EN);
		xg_pm_tr.late_pw2 = intel_uncore_read_fw(&i915->uncore, _MMIO(0x45404));
	}
}

/*
 * core19c: debug.xegfx_dc.  The i915_dmc_info debugfs file plus what Linux reads for DC states: DC_STATE_EN (the state
 * the DMC is allowed to enter right now), the driver's allowed/target mask, and every power well with its use count and
 * hardware state.  Read-only.  Nothing is touched unless the device is in D0 (PMCSR & 3 == 0, read from config space,
 * which is safe in D3); the caller holds xg_pm_enter(0), so a system suspend cannot start under the reads.
 */
int xg_dmc_text(struct intel_display *display, char *out, int max);	/* intel_dmc.c overlay */

static const char *
xg_dc_name(u32 en)
{
	switch (en & 0x3) {
	case 0:	return ("none");
	case 1:	return ("DC5");
	case 2:	return ("DC6");
	default: return ("?");
	}
}

/* PMCSR power state of the GPU from config space (safe in D3): 0 = D0, -1 = unknown/no device. */
static int
xg_i915_pci_dstate(struct pci_dev *pdev)
{
	u16 pmcsr = 0xffff;
	u8 pm = 0, id = 0;
	int guard;

	pci_read_config_byte(pdev, 0x34, &pm);
	for (guard = 0; pm >= 0x40 && guard < 48; guard++) {
		pci_read_config_byte(pdev, pm, &id);
		if (id == 0x01) {
			pci_read_config_word(pdev, pm + 4, &pmcsr);
			return (pmcsr & 3);
		}
		pci_read_config_byte(pdev, pm + 1, &pm);
	}
	return (-1);
}

/* core19c: 1 when the GPU is in D0 (display registers readable); the PSR flush hook uses it. */
int xg_i915_is_d0(void);
int
xg_i915_is_d0(void)
{
	struct pci_dev *pdev = NULL;

	if (xg_pm_find(&pdev) == NULL || pdev == NULL)
		return (0);
	return (xg_i915_pci_dstate(pdev) == 0);
}

int
xg_i915_dc_text(char *out, int max)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_pm_find(&pdev);
	struct intel_display *display;
	struct i915_power_domains *pd;
	u32 en;
	int i, n = 0, ds;

#define XGP(...) do { if (n < max - 1) { n += snprintf(out + n, max - n, __VA_ARGS__); if (n > max - 1) n = max - 1; } } while (0)
	if (i915 == NULL || pdev == NULL || max < 2)
		return (-ENODEV);
	out[0] = 0;
	display = &i915->display;
	pd = &display->power.domains;
	ds = xg_i915_pci_dstate(pdev);
	if (ds != 0) {
		XGP("dc: not read, device is in D%d; try again when the display is awake\n", ds);
		return (n);
	}
	en = intel_uncore_read_fw(&i915->uncore, DC_STATE_EN);
	XGP("dc: DC_STATE_EN 0x%08x (upto %s%s%s) allowed 0x%x (upto %s%s%s) target 0x%x dc_state 0x%x\n", en,
	    xg_dc_name(en), (en & DC_STATE_EN_DC3CO) ? " +DC3CO" : "", (en & DC_STATE_EN_DC9) ? " +DC9" : "",
	    pd->allowed_dc_mask, xg_dc_name(pd->allowed_dc_mask), (pd->allowed_dc_mask & DC_STATE_EN_DC3CO) ? " +DC3CO" : "",
	    (pd->allowed_dc_mask & DC_STATE_EN_DC9) ? " +DC9" : "", pd->target_dc_state, pd->dc_state);
	if (n < max - 1) {
		int r = xg_dmc_text(display, out + n, max - n);

		if (r > 0)
			n += r;
	}
	mutex_lock(&pd->lock);
	for (i = 0; i < pd->power_well_count; i++) {
		struct i915_power_well *pw = &pd->power_wells[i];

		XGP("pw: %-24s refs %d hw %s\n", intel_power_well_name(pw), intel_power_well_refcount(pw),
		    intel_power_well_is_enabled(display, pw) ? "on" : "off");
	}
	mutex_unlock(&pd->lock);
#undef XGP
	return (n);
}

int
xg_i915_pm_suspend(void)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_pm_find(&pdev);
	const struct dev_pm_ops *pm = &i915_pm_ops;
	struct device *kdev;
	u64 t0 = ktime_get_ns();
	int rc = 0;

	if (i915 == NULL || pdev == NULL)
		return (-ENODEV);
	if (xg_pm_suspended)
		return (0);
	kdev = &pdev->dev;
	__atomic_store_n(&xg_pm_transition, 1, __ATOMIC_SEQ_CST);
	xg_pm_tr.sus_rc = 0;
	xg_pm_tr.sus_step = 0;
	xg_dma_acpi_set_target_state(0);	/* ACPI_STATE_S0: s2idle, no D3cold opregion notify */
	xg_flip_pm_save();
	xg_pm_audio_released = 0;
	if (xg_pm_audio_release) {
		xg_display_audio_suspend();
		xg_pm_audio_released = 1;
	}

	xg_pm_tr.sus_step = 1;
	if (pm->prepare && (rc = pm->prepare(kdev)) != 0)
		goto fail;
	xg_pm_tr.sus_step = 2;
	if (pm->suspend && (rc = pm->suspend(kdev)) != 0)
		goto undo_prepare;
	xg_tc_args();
	xg_tc_released = 0;
	if (xg_tc_log || xg_tc_rel) {	/* 54: just before suspend_late, the device is still in D0 */
		xg_tc_snapshot(i915, &xg_tc_sus, xg_tc_rel);
		if (xg_tc_log)
			xg_tc_print("suspend", &xg_tc_sus);
	}
	xg_rc6_log(i915, 0, 0);	/* 55: device still D0 */
	xg_pm_tr.sus_step = 3;
	xg_gt_s2idle = xg_rc6_arg;
	rc = pm->suspend_late ? pm->suspend_late(kdev) : 0;
	xg_gt_s2idle = 0;
	if (rc != 0) {
		xg_tc_restore(i915);
		goto undo_suspend;
	}
	xg_rc6_t0 = ktime_get_ns();

	xg_pm_late_probe(i915, pdev);
	xg_pm_suspended = 1;
	__atomic_store_n(&xg_pm_transition, 0, __ATOMIC_SEQ_CST);
	xg_pm_tr.sus_us = xg_us_since(t0);
	xg_pm_tr.count++;
	pr_info("XEGFX: pm: suspended in %u us (D3hot, s2idle)\n", xg_pm_tr.sus_us);
	return (0);

undo_suspend:
	if (pm->resume)
		pm->resume(kdev);
undo_prepare:
	if (pm->complete)
		(pm->complete)(kdev);
fail:
	xg_flip_pm_restore();
	if (xg_pm_audio_released)
		xg_display_audio_resume();	/* still awake: take the audio wakeref back */
	__atomic_store_n(&xg_pm_transition, 0, __ATOMIC_SEQ_CST);
	xg_pm_tr.sus_rc = rc;
	xg_pm_tr.sus_us = xg_us_since(t0);
	pr_err("XEGFX: pm: suspend failed at step %d: %d\n", xg_pm_tr.sus_step, rc);
	return (rc);
}

int
xg_i915_pm_resume(void)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_pm_find(&pdev);
	const struct dev_pm_ops *pm = &i915_pm_ops;
	struct intel_gt *gt;
	struct device *kdev;
	unsigned int i;
	u64 t0 = ktime_get_ns();
	int rc = 0;

	if (i915 == NULL || pdev == NULL)
		return (-ENODEV);
	if (!xg_pm_suspended)
		return (0);
	kdev = &pdev->dev;
	xg_pm_tr.res_rc = 0;
	xg_pm_tr.post_wedged = 0;

	xg_pm_tr.res_step = 1;
	if (pm->resume_early && (rc = pm->resume_early(kdev)) != 0)
		goto out;
	xg_rc6_log(i915, 1, ktime_get_ns() - xg_rc6_t0);	/* 55: before resume's rc6 sanitize */
	xg_tc_restore(i915);	/* 54: before i915's resume touches the ports */
	if (xg_tc_log) {
		xg_tc_snapshot(i915, &xg_tc_res, 0);
		xg_tc_print("resume", &xg_tc_res);
	}
	xg_pm_tr.res_step = 2;
	if (pm->resume && (rc = pm->resume(kdev)) != 0)
		goto out;
	xg_pm_tr.res_step = 3;
	if (pm->complete)
		(pm->complete)(kdev);
	xg_flip_pm_restore();
	xg_display_audio_resume();	/* A1/A2 (HP): display audio codec registers + X1 hw ELD; no-op unless armed */
out:
	xg_pm_suspended = 0;
	xg_pm_tr.res_rc = rc;
	xg_pm_tr.res_us = xg_us_since(t0);
	for_each_gt(gt, i915, i)
		if (intel_gt_is_wedged(gt))
			xg_pm_tr.post_wedged |= 1u << i;
	if (rc)
		pr_err("XEGFX: pm: resume failed at step %d: %d\n", xg_pm_tr.res_step, rc);
	else
		pr_info("XEGFX: pm: resumed in %u us, wedged mask 0x%x\n", xg_pm_tr.res_us, xg_pm_tr.post_wedged);
	return (rc);
}

int
xg_i915_pm_is_suspended(void)
{
	return (xg_pm_suspended || __atomic_load_n(&xg_pm_transition, __ATOMIC_SEQ_CST));
}

/* debug.xegfx_pm */
int
xg_i915_pm_text(char *out, int max)
{
	return (snprintf(out, max,
	    "count %u suspended %d | suspend rc %d step %d %u us | resume rc %d step %d %u us wedged 0x%x"
	    " | late pmcsr 0x%04x dc 0x%08x pw2 0x%08x dmc %d aud %d",
	    xg_pm_tr.count, xg_pm_suspended, xg_pm_tr.sus_rc, xg_pm_tr.sus_step, xg_pm_tr.sus_us,
	    xg_pm_tr.res_rc, xg_pm_tr.res_step, xg_pm_tr.res_us, xg_pm_tr.post_wedged,
	    xg_pm_tr.late_pmcsr, xg_pm_tr.late_dc, xg_pm_tr.late_pw2, xg_pm_tr.late_dmc, xg_pm_audio_released));
}
