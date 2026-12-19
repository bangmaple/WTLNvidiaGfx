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

#include "xg_i915.h"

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
};

static struct xg_i915_pm_trace xg_pm_tr;
static int xg_pm_suspended;

static unsigned int
xg_us_since(u64 t0)
{
	return ((unsigned int)((ktime_get_ns() - t0) / 1000ull));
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
	xg_pm_tr.sus_rc = 0;
	xg_pm_tr.sus_step = 0;
	xg_dma_acpi_set_target_state(0);	/* ACPI_STATE_S0: s2idle, no D3cold opregion notify */
	xg_flip_pm_save();

	xg_pm_tr.sus_step = 1;
	if (pm->prepare && (rc = pm->prepare(kdev)) != 0)
		goto fail;
	xg_pm_tr.sus_step = 2;
	if (pm->suspend && (rc = pm->suspend(kdev)) != 0)
		goto undo_prepare;
	xg_pm_tr.sus_step = 3;
	if (pm->suspend_late && (rc = pm->suspend_late(kdev)) != 0)
		goto undo_suspend;

	xg_pm_suspended = 1;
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
	xg_pm_tr.res_step = 2;
	if (pm->resume && (rc = pm->resume(kdev)) != 0)
		goto out;
	xg_pm_tr.res_step = 3;
	if (pm->complete)
		(pm->complete)(kdev);
	xg_flip_pm_restore();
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
	return (xg_pm_suspended);
}

/* debug.xegfx_pm */
int
xg_i915_pm_text(char *out, int max)
{
	return (snprintf(out, max,
	    "count %u suspended %d | suspend rc %d step %d %u us | resume rc %d step %d %u us wedged 0x%x",
	    xg_pm_tr.count, xg_pm_suspended, xg_pm_tr.sus_rc, xg_pm_tr.sus_step, xg_pm_tr.sus_us,
	    xg_pm_tr.res_rc, xg_pm_tr.res_step, xg_pm_tr.res_us, xg_pm_tr.post_wedged));
}
