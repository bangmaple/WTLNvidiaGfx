// SPDX-License-Identifier: MIT
/*
 * M1a: read the VBT that intel_bios_init() parsed, with the display engine left
 * alone.
 *
 * intel_bios_init() only parses when HAS_DISPLAY() is true, so the overlayed
 * intel_display_driver.c fakes that for exactly that call (see the comment
 * there) and puts the display back to sleep immediately afterwards.  This file
 * only formats what the parser produced; it touches no display register.
 */

#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <drm/drm_print.h>

#include "i915_drv.h"
#include "intel_display_device.h"
#include "intel_display_types.h"

#include "xg_display_hook.h"
#include "xg_i915.h"
#include "xg_vm_xnu.h"

extern int getenv_int(const char *name, int *data);
/* thread-context guard for the scanout allocator (xg_sched_xnu.h / Kernel.framework) */
extern int preemption_enabled(void);
extern int ml_get_interrupts_enabled(void);

#define XG_DISPLAY_DUMP_MAX	16384	/* K2a.3 overflowed 8 KB with the K1 readout + checks */

static int	gXgDispLevel = -1;
static char	gXgDispDump[XG_DISPLAY_DUMP_MAX];
static int	gXgDispDumpLen;

int
xg_display_disp_level(void)
{
	int level = 0;

	if (gXgDispLevel >= 0)
		return (gXgDispLevel);
	getenv_int("compat.linuxkpi.i915_xegfx_disp_level", &level);
	if (level < 0 || level > 3)
		level = 0;
	gXgDispLevel = level;
	return (level);
}

static void
xg_disp_line(struct intel_display *display, const char *line)
{
	int n;

	drm_info(display->drm, "XEGFX_DISP: %s\n", line);
	n = strlen(line);
	if (gXgDispDumpLen + n + 2 > (int)sizeof(gXgDispDump))
		return;
	memcpy(gXgDispDump + gXgDispDumpLen, line, n);
	gXgDispDumpLen += n;
	gXgDispDump[gXgDispDumpLen++] = '\n';
	gXgDispDump[gXgDispDumpLen] = '\0';
}

void
xg_display_note(struct intel_display *display, const char *line)
{
	xg_disp_line(display, line);
}

void
xg_display_dump_vbt(struct intel_display *display)
{
	struct list_head *pos;
	char line[192];
	int blocks = 0;
	int devices = 0;

	gXgDispDumpLen = 0;
	gXgDispDump[0] = '\0';
	xg_display_aux_set_display(display);	/* the nub's AUX read needs it after intel_bios_init() */

	snprintf(line, sizeof(line), "level=%d", xg_display_disp_level());
	xg_disp_line(display, line);
	snprintf(line, sizeof(line), "HAS_DISPLAY=%d pipe_mask=0x%x",
	    HAS_DISPLAY(display) ? 1 : 0,
	    (unsigned)DISPLAY_RUNTIME_INFO(display)->pipe_mask);
	xg_disp_line(display, line);
	snprintf(line, sizeof(line), "opregion=%s",
	    display->opregion ? "present" : "absent");
	xg_disp_line(display, line);
	snprintf(line, sizeof(line), "vbt.header_version=%u",
	    (unsigned)display->vbt.version);
	xg_disp_line(display, line);
	list_for_each(pos, &display->vbt.bdb_blocks)
		blocks++;
	list_for_each(pos, &display->vbt.display_devices)
		devices++;
	snprintf(line, sizeof(line), "bdb_blocks=%d child_devices=%d",
	    blocks, devices);
	xg_disp_line(display, line);
}


/*
 * M2c: the raw VBT image and the raw child_device_config records, copied here at
 * parse time so the display nub can hand them to the adapter kext as OSData.
 * The copies live in the kernel heap and are published once; number/size are
 * small (VBT <= 8 KiB, <= 8 children of 64 B).
 */
static unsigned char	gXgVbtData[XG_DISPLAY_MAX_VBT];
static unsigned int	gXgVbtLen;
static unsigned char	gXgChildData[XG_DISPLAY_MAX_CHILDREN * XG_DISPLAY_MAX_CHILD_SIZE];
static unsigned int	gXgChildSize;
static unsigned int	gXgChildStride;
static int		gXgChildCount;

void
xg_display_set_vbt(const void *data, unsigned int len)
{
	if (data == NULL || len == 0)
		return;
	if (len > sizeof(gXgVbtData))
		len = sizeof(gXgVbtData);
	memcpy(gXgVbtData, data, len);
	gXgVbtLen = len;
}

unsigned int
xg_display_vbt_get(const void **data)
{
	if (data != NULL)
		*data = (const void *)gXgVbtData;
	return (gXgVbtLen);
}

void
xg_display_add_child(const void *data, unsigned int len)
{
	if (data == NULL || len == 0 ||
	    gXgChildCount >= XG_DISPLAY_MAX_CHILDREN)
		return;
	if (len > (unsigned int)XG_DISPLAY_MAX_CHILD_SIZE)
		len = XG_DISPLAY_MAX_CHILD_SIZE;
	/*
	 * M3b: pack the records back to back with the size actually recorded by
	 * intel_bios.c (40 B on this VBT), so that child_count * child_size is
	 * exactly the published vbt-children image.  The previous code stored
	 * every record at a 64 B stride but reported a 40 B stride, leaving
	 * 24 B of padding between records in the nub property.
	 */
	if (gXgChildCount == 0)
		gXgChildStride = len;
	else if (len != gXgChildStride)
		return;
	if ((unsigned int)(gXgChildCount + 1) * gXgChildStride >
	    (unsigned int)sizeof(gXgChildData))
		return;
	memcpy(gXgChildData + (unsigned int)gXgChildCount * gXgChildStride,
	    data, len);
	gXgChildSize = gXgChildStride;
	gXgChildCount++;
}

int
xg_display_children_get(const void **data, unsigned int *child_size)
{
	if (data != NULL)
		*data = (const void *)gXgChildData;
	if (child_size != NULL)
		*child_size = gXgChildSize;
	return (gXgChildCount);
}

int
xg_display_dump_text(char *out, int max)
{
	int n;

	if (gXgDispDumpLen <= 0 || max <= 0)
		return (0);
	n = gXgDispDumpLen < max - 1 ? gXgDispDumpLen : max - 1;
	memcpy(out, gXgDispDump, n);
	out[n] = '\0';
	return (n);
}

/*
 * ============================================================================
 * M3b: read-only KMS KAPI v1
 * ============================================================================
 *
 * The display nub publishes the address of gXgKmsKapi as an 8-byte OSData
 * ("xegfx-kms-kapi").  The table is static const data owned by this kext; it
 * stays valid until the kext is unloaded, so the nub and every adapter that
 * holds the pointer may use it for their whole lifetime.  No entry point
 * sleeps, allocates, takes a lock, or touches a display register.
 *
 * ABI rules (also in docs/11-M3B-KAPI.md):
 *  - all members are naturally aligned; the header is four u32 words and the
 *    function-pointer block starts at offset 16 (8-byte aligned on x86_64);
 *  - every pointer passed in must be a valid kernel pointer; the KAPI never
 *    copies to/from user space and never returns a kernel pointer;
 *  - "out" structs start with a u32 "size" that the caller sets to
 *    sizeof(struct); the callee rejects a mismatch instead of guessing;
 *  - entry points are callable from kernel thread context only.  They must
 *    not be called from interrupt context (v1 has no such caller);
 *  - the table is versioned as a whole: any change to a struct layout, an
 *    error code, or a non-NULL slot requires a version bump.  A NULL slot
 *    means "not implemented in this version" -> return XG_KMS_ERR_UNSUPPORTED
 *    without calling it.
 */

#define XG_KMS_KAPI_SIZE		136U
#define XG_KMS_KAPI_FLAG_READ_ONLY	(1U << 0)
/*
 * K3 additive modeset extension (same table, version 1): getTiming(fbIndex = XG_KMS_FIXED_MODE_BASE + n) returns the
 * panel's fixed mode n as the same 13 words, and setMode(ctx, 0, n) commits it through i915 (docs/03-PLAN §30.17).
 * Both answer NOT_READY until a K2 (kms>=3) boot has committed once; a reader that only knows v1 never sets the bit.
 */
#define XG_KMS_KAPI_FLAG_MODESET	(1U << 2)
#define XG_KMS_FIXED_MODE_BASE		0x100U
#define XG_KMS_MAX_FIXED_MODES		4
/*
 * K4 boot mode (native-display docs/32-FRAME-RATE.md §32.20): the boot commit runs the mode the adapter last set
 * (NVRAM xegfx-disp-bootmode: refresh and desktop) instead of the panel's 60 Hz.  getTiming(fbIndex =
 * XG_KMS_BOOT_STATE_INDEX) returns what the boot committed: word 0 XG_KMS_BOOT_STATE_TAG, 1 the fixed mode index, 2/3
 * the desktop on the plane, 4 its pitch, 5 joined, 6 1 when it is the saved mode.  NOT_FOUND on an older core.
 */
#define XG_KMS_BOOT_STATE_INDEX		0x200U
#define XG_KMS_BOOT_STATE_TAG		0x4b340001U
/*
 * A1 additive scaled-desktop extension (same table, version 1): reserved[3] is setPlane(ctx, width, height, pitch),
 * which puts a width x height desktop (linear XRGB8888, pitch bytes per row) on the primary plane scaled onto the
 * current raster -- i915 assigns the plane scaler and recomputes the watermarks.  NOT_READY before a K2 commit.
 */
#define XG_KMS_KAPI_FLAG_PLANE		(1U << 3)
#define XG_KMS_PLANE_MAX_W		3840U	/* the 1920x1200 HiDPI backing */
#define XG_KMS_PLANE_MAX_H		2400U
static unsigned int xg_kms_fixed_mode_timing(unsigned int n, unsigned int *out13);
static unsigned int xg_kms_boot_state(unsigned int *out13);
static unsigned int xg_kms_set_mode(void *ctx, unsigned int fb_index, unsigned int mode_id);
static unsigned int xg_kms_set_plane(void *ctx, unsigned int width, unsigned int height, unsigned int pitch);
static unsigned int xg_kms_cursor_image(void *ctx, const unsigned int *argb, unsigned int width, unsigned int height,
    unsigned int pitch);
static unsigned int xg_kms_cursor_move(void *ctx, int x, int y, unsigned int visible);
void xg_kms_cursor_reapply(void);
/*
 * B1 additive backlight extension (same table, version 1): reserved[4] is backlight(ctx, set, &percent) -- set >= 0
 * sets the panel brightness to that percent through i915's own backlight (intel_backlight_set_acpi(), the path the
 * ACPI/OpRegion brightness requests take), set < 0 only reads; percent returns the level now.
 */
#define XG_KMS_KAPI_FLAG_BACKLIGHT	(1U << 4)
static unsigned int xg_kms_backlight(void *ctx, int set_percent, unsigned int *percent_out);
/*
 * E3 additive vblank extension (same table, version 1; native-display docs/32-FRAME-RATE.md): reserved[5] is
 * waitVblank(ctx, last, timeoutUs, &count, &ageNs).  It blocks until pipe A's vblank count is no longer `last` (or the
 * timeout), then returns the count and how long ago, by i915's own scanline-corrected vblank timestamp, that vblank
 * happened.  An age rather than a time: ktime in this kext counts from its own load, the adapter's clocks do not.
 * BUSY when the pipe is off (a modeset in flight) or no vblank came in time.
 */
#define XG_KMS_KAPI_FLAG_VBLANK		(1U << 5)
static unsigned int xg_kms_wait_vblank(void *ctx, unsigned long long last, unsigned int timeout_us,
    unsigned long long *count_out, unsigned long long *age_ns_out);
struct intel_panel;
static unsigned int xg_kms_backlight_pct(const struct intel_panel *panel);
static int gXgBlDark;	/* 55: PWM forced to 0 by XG_KMS_BACKLIGHT_OFF; cleared by the next set and at resume */

#define XG_KMS_TIMING_TAG		0x4b350001U
#define XG_KMS_TIMING_WORDS		13
#define XG_KMS_TIMING_BYTES		(XG_KMS_TIMING_WORDS * 4U)

#define XG_KMS_CONNECTOR_WORDS		46
#define XG_KMS_CONNECTOR_BYTES		(XG_KMS_CONNECTOR_WORDS * 4U)
#define XG_KMS_CHILD_BYTES		40

#define XG_KMS_OK			0U
#define XG_KMS_ERR_BAD_ARGUMENT		0xE00002C2U	/* kIOReturnBadArgument */
#define XG_KMS_ERR_UNSUPPORTED		0xE00002C7U	/* kIOReturnUnsupported */
extern int xg_i915_pm_is_suspended(void);
#define XG_KMS_ERR_BUSY			0xE00002D5U	/* kIOReturnBusy */
#define XG_KMS_ERR_NOT_READY		0xE00002D8U	/* kIOReturnNotReady */
#define XG_KMS_ERR_NOT_FOUND		0xE00002F0U	/* kIOReturnNotFound */
#define XG_KMS_ERR_NO_MEMORY		0xE00002BDU	/* kIOReturnNoMemory */

enum {
	XG_KMS_CONN_EDP = 0,
	XG_KMS_CONN_DP = 1,
	XG_KMS_CONN_HDMI = 2,
	XG_KMS_CONN_DSI = 3,
	XG_KMS_CONN_UNKNOWN = 4,
};

#define XG_KMS_CONN_FLAG_INTERNAL	(1U << 0)
#define XG_KMS_CONN_FLAG_DP		(1U << 1)
#define XG_KMS_CONN_FLAG_HDMI		(1U << 2)
#define XG_KMS_CONN_FLAG_AUX		(1U << 3)
#define XG_KMS_CONN_FLAG_LSPCON		(1U << 4)
#define XG_KMS_CONN_FLAG_EFP_ROUTED	(1U << 5)

/*
 * 13 u32 words, exactly the NVK5_TIMING_WORDS image produced by the NVRM AGDC
 * producer (kexts/NVRMAGDC/xe/panel-timing.h) and published by NVRM as
 * "XeGfxMeasuredPanelTiming".  All words are little-endian u32, packed.
 */
struct xg_kms_timing {
	unsigned int	tag;			/* XG_KMS_TIMING_TAG */
	unsigned int	pclk_khz;		/* pixel clock, kHz */
	unsigned int	hvisible;
	unsigned int	hsync_start;
	unsigned int	hsync_end;
	unsigned int	htotal;
	unsigned int	vvisible;
	unsigned int	vsync_start;
	unsigned int	vsync_end;
	unsigned int	vtotal;
	unsigned int	refresh_hz;		/* word 10: Hz (producer name says MHz) */
	unsigned int	hsync_positive;		/* 1 = positive polarity */
	unsigned int	vsync_positive;
};

_Static_assert(sizeof(struct xg_kms_timing) == XG_KMS_TIMING_BYTES,
    "xg_kms_timing must stay 13 u32 words");

/*
 * 46 u32 words.  This is the static part of one VBT child_device_config as
 * parsed by i915, plus a few decoded fields; it contains no EDID and no mode
 * list.  panel_width_mm/panel_height_mm are 0 until M3c reads the EDID.
 */
struct xg_kms_connector_info {
	unsigned int	size;			/*  0: sizeof(struct xg_kms_connector_info) */
	unsigned int	index;			/*  1: connector index (nub/child index) */
	unsigned int	child_index;		/*  2: VBT child_device_config index */
	unsigned int	handle;			/*  3: raw child handle (u16) */
	unsigned int	device_type;		/*  4: raw device_type (u16) */
	unsigned int	extended_type;		/*  5: raw extended_type (u16) */
	unsigned int	type;			/*  6: XG_KMS_CONN_* */
	unsigned int	port;			/*  7: raw dvo_port */
	unsigned int	aux_channel;		/*  8: raw aux_channel byte */
	unsigned int	ddc_pin;		/*  9: raw ddc_pin */
	unsigned int	i2c_pin;		/* 10: raw i2c_pin */
	unsigned int	target_addr;		/* 11: raw target_addr */
	unsigned int	dp_support;		/* 12: 0/1 */
	unsigned int	hdmi_support;		/* 13: 0/1 */
	unsigned int	tmds_support;		/* 14: 0/1 */
	unsigned int	dp_max_lane_count;	/* 15: raw VBT encoding, +1 = lanes */
	unsigned int	dp_max_link_rate;	/* 16: raw VBT index 0..7 */
	unsigned int	efp_routed;		/* 17: 0/1 */
	unsigned int	lane_reversal;		/* 18: 0/1 */
	unsigned int	lspcon;			/* 19: 0/1 */
	unsigned int	iboost;			/* 20: 0/1 */
	unsigned int	hpd_invert;		/* 21: 0/1 */
	unsigned int	use_vbt_vswing;		/* 22: 0/1 */
	unsigned int	dp_gpio_index;		/* 23: raw */
	unsigned int	dp_gpio_pin_num;	/* 24: raw u16 */
	unsigned int	dp_usb_type_c;		/* 25: 0/1 */
	unsigned int	tbt;			/* 26: 0/1 */
	unsigned int	dp_port_trace_length;	/* 27: raw nibble */
	unsigned int	efp_index;		/* 28: raw */
	unsigned int	pipe_cap;		/* 29: raw 2-bit */
	unsigned int	hpd_status;		/* 30: raw 2-bit */
	unsigned int	integrated_encoder;	/* 31: 0/1 */
	unsigned int	dvo_wiring;		/* 32: raw */
	unsigned int	dvo_function;		/* 33: raw */
	unsigned int	panel_width_mm;		/* 34: 0 = unknown */
	unsigned int	panel_height_mm;	/* 35: 0 = unknown */
	unsigned int	flags;			/* 36: XG_KMS_CONN_FLAG_* */
	unsigned int	reserved[9];		/* 37..45: must be 0 */
};

_Static_assert(sizeof(struct xg_kms_connector_info) == XG_KMS_CONNECTOR_BYTES,
    "xg_kms_connector_info must stay 46 u32 words");

typedef void (*xg_kms_vblank_proc)(void *arg, unsigned long long count,
	    unsigned int delta_us);

/*
 * Function table v1.  The first four u32 words are the header; the pointer
 * block is 8-byte aligned on x86_64.  Slots that are NULL are not part of v1.
 */
struct xg_kms_kapi {
	unsigned int	magic;			/* XG_KMS_KAPI_MAGIC */
	unsigned int	version;		/* XG_KMS_KAPI_VERSION */
	unsigned int	size;			/* sizeof(struct xg_kms_kapi) */
	unsigned int	flags;			/* XG_KMS_KAPI_FLAG_READ_ONLY */
	unsigned int	(*get_timing)(void *ctx, unsigned int fb_index,
			    unsigned int *out13);
	unsigned int	(*get_connector_info)(void *ctx, unsigned int index,
			    struct xg_kms_connector_info *out);
	unsigned int	(*get_edid)(void *ctx, unsigned int index, void *buf,
			    unsigned int buf_size, unsigned int *out_size);
	unsigned int	(*set_mode)(void *ctx, unsigned int fb_index,
			    unsigned int mode_id);
	unsigned int	(*flip)(void *ctx, unsigned int fb_index,
			    unsigned long long surface_id,
			    unsigned long long cookie);
	unsigned int	(*vblank)(void *ctx, unsigned int fb_index,
			    xg_kms_vblank_proc proc, void *arg);
	/*
	 * v1 requires this area to be zero.  M3d reuses words 0..2 as the
	 * additive scanout extension (XG_KMS_KAPI_FLAG_SCANOUT): alloc, free
	 * and get respectively, at offsets 64, 72 and 80.  Words 3..7 stay 0,
	 * the table stays 136 bytes and version 1 readers ignore it.
	 */
	unsigned long long reserved[8];
	void		*ctx;			/* NULL in v1 */
};

_Static_assert(sizeof(struct xg_kms_kapi) == XG_KMS_KAPI_SIZE,
    "xg_kms_kapi must stay 136 bytes");
_Static_assert(__builtin_offsetof(struct xg_kms_kapi, reserved) == 64,
    "scanout extension must start at reserved[0] (offset 64)");
_Static_assert(__builtin_offsetof(struct xg_kms_kapi, ctx) == 128,
    "table must stay 136 bytes");

static unsigned int	gXgMeasuredTiming[XG_KMS_TIMING_WORDS];
static int		gXgMeasuredTimingValid;

static int
xg_kms_timing_ok(const unsigned int *t)
{
	if (t[0] != XG_KMS_TIMING_TAG)
		return (0);
	if (t[1] == 0 || t[2] == 0 || t[6] == 0)
		return (0);
	if (t[3] < t[2] || t[4] < t[3] || t[5] < t[4])
		return (0);
	if (t[7] < t[6] || t[8] < t[7] || t[9] < t[8])
		return (0);
	return (1);
}

/*
 * Called once from xg_display_nub_publish() with the bytes of the
 * "XeGfxMeasuredPanelTiming" OSData (52 B).  The writer runs before the nub is
 * registered, so readers cannot observe a half-copied array through IOKit; no
 * lock is needed for this one-shot publish-then-read pattern.
 */
void
xg_display_set_measured_timing(const void *data, unsigned int len)
{
	unsigned int t[XG_KMS_TIMING_WORDS];

	if (data == NULL || len != (unsigned int)sizeof(t))
		return;
	memcpy(t, data, sizeof(t));
	if (!xg_kms_timing_ok(t)) {
		gXgMeasuredTimingValid = 0;
		return;
	}
	memcpy(gXgMeasuredTiming, t, sizeof(t));
	gXgMeasuredTimingValid = 1;
}

static unsigned int
xg_kms_get_timing(void *ctx, unsigned int fb_index, unsigned int *out13)
{
	(void)ctx;
	if (out13 == NULL)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	if (fb_index >= XG_KMS_FIXED_MODE_BASE && fb_index < XG_KMS_FIXED_MODE_BASE + XG_KMS_MAX_FIXED_MODES)
		return (xg_kms_fixed_mode_timing(fb_index - XG_KMS_FIXED_MODE_BASE, out13));
	if (fb_index == XG_KMS_BOOT_STATE_INDEX)
		return (xg_kms_boot_state(out13));
	if (fb_index != 0)
		return (XG_KMS_ERR_NOT_FOUND);
	if (!gXgMeasuredTimingValid)
		return (XG_KMS_ERR_NOT_READY);
	memcpy(out13, gXgMeasuredTiming, sizeof(gXgMeasuredTiming));
	return (XG_KMS_OK);
}

static unsigned int
xg_kms_vbt_u8(const unsigned char *c, unsigned int off)
{
	return ((unsigned int)c[off]);
}

static unsigned int
xg_kms_vbt_u16(const unsigned char *c, unsigned int off)
{
	return ((unsigned int)c[off] | ((unsigned int)c[off + 1] << 8));
}

static unsigned int
xg_kms_vbt_bit(const unsigned char *c, unsigned int off, unsigned int bit)
{
	return (((unsigned int)c[off] >> bit) & 1U);
}

/*
 * Heuristic mapping of the 16-bit VBT device_type to the small connector enum.
 * The raw device_type is published as well, so M3c can refine this without an
 * ABI change.  Order matters: eDP/eDP-like internal panels first, then DSI,
 * HDMI/TMDS, plain DP.
 */
static unsigned int
xg_kms_conn_type(unsigned int device_type)
{
	if (device_type == 0x78c6U ||		/* DEVICE_TYPE_eDP */
	    ((device_type & (1U << 12)) &&	/* internal connector */
	     (device_type & (1U << 2))))	/* + DisplayPort */
		return (XG_KMS_CONN_EDP);
	if (device_type & (1U << 10))		/* MIPI output */
		return (XG_KMS_CONN_DSI);
	if (device_type == 0x60d2U ||		/* DEVICE_TYPE_HDMI */
	    (device_type & (1U << 4)))		/* TMDS/DVI signaling */
		return (XG_KMS_CONN_HDMI);
	if (device_type & (1U << 2))		/* DisplayPort output */
		return (XG_KMS_CONN_DP);
	return (XG_KMS_CONN_UNKNOWN);
}

/*
 * Static connector 0 (and, for M3c, 1..4) information from the raw
 * child_device_config bytes captured by intel_bios.c.  Field offsets are the
 * packed VBT layout from intel_vbt_defs.h (40 B total, see docs/11-M3B-KAPI.md).
 */
static unsigned int
xg_kms_get_connector_info(void *ctx, unsigned int index,
    struct xg_kms_connector_info *out)
{
	const unsigned char *c;
	struct xg_kms_connector_info info = { .size = sizeof(info) };
	unsigned int dt;
	unsigned int flags = 0;

	(void)ctx;
	if (out == NULL || out->size != sizeof(*out))
		return (XG_KMS_ERR_BAD_ARGUMENT);
	if (gXgChildCount <= 0 || gXgChildSize < XG_KMS_CHILD_BYTES)
		return (XG_KMS_ERR_NOT_READY);
	if (index >= (unsigned int)gXgChildCount)
		return (XG_KMS_ERR_NOT_FOUND);

	c = gXgChildData + index * gXgChildStride;

	info.index = index;
	info.child_index = index;
	info.handle = xg_kms_vbt_u16(c, 0);
	dt = xg_kms_vbt_u16(c, 2);
	info.device_type = dt;
	info.extended_type = xg_kms_vbt_u16(c, 30);
	info.type = xg_kms_conn_type(dt);
	info.port = xg_kms_vbt_u8(c, 16);
	info.i2c_pin = xg_kms_vbt_u8(c, 17);
	info.target_addr = xg_kms_vbt_u8(c, 18);
	info.ddc_pin = xg_kms_vbt_u8(c, 19);
	info.efp_routed = xg_kms_vbt_bit(c, 23, 0);
	info.lane_reversal = xg_kms_vbt_bit(c, 23, 1);
	info.lspcon = xg_kms_vbt_bit(c, 23, 2);
	info.iboost = xg_kms_vbt_bit(c, 23, 3);
	info.hpd_invert = xg_kms_vbt_bit(c, 23, 4);
	info.use_vbt_vswing = xg_kms_vbt_bit(c, 23, 5);
	info.dp_max_lane_count = ((unsigned int)c[23] >> 6) & 0x3U;
	info.hdmi_support = xg_kms_vbt_bit(c, 24, 0);
	info.dp_support = xg_kms_vbt_bit(c, 24, 1);
	info.tmds_support = xg_kms_vbt_bit(c, 24, 2);
	info.aux_channel = xg_kms_vbt_u8(c, 25);
	info.pipe_cap = (unsigned int)c[27] & 0x3U;
	info.hpd_status = ((unsigned int)c[27] >> 3) & 0x3U;
	info.integrated_encoder = xg_kms_vbt_bit(c, 27, 5);
	info.dvo_wiring = xg_kms_vbt_u8(c, 28);
	info.dvo_function = xg_kms_vbt_u8(c, 32);
	info.dp_usb_type_c = xg_kms_vbt_bit(c, 33, 0);
	info.tbt = xg_kms_vbt_bit(c, 33, 1);
	info.dp_port_trace_length = ((unsigned int)c[33] >> 4) & 0xfU;
	info.dp_gpio_index = xg_kms_vbt_u8(c, 34);
	info.dp_gpio_pin_num = xg_kms_vbt_u16(c, 35);
	info.dp_max_link_rate = (unsigned int)c[38] & 0x7U;
	info.efp_index = xg_kms_vbt_u8(c, 39);
	info.panel_width_mm = 0;	/* M3c: from EDID */
	info.panel_height_mm = 0;	/* M3c: from EDID */

	if (info.type == XG_KMS_CONN_EDP || (dt & (1U << 12)))
		flags |= XG_KMS_CONN_FLAG_INTERNAL;
	if (info.type == XG_KMS_CONN_EDP || info.type == XG_KMS_CONN_DP ||
	    info.dp_support || (dt & (1U << 2)))
		flags |= XG_KMS_CONN_FLAG_DP;
	if (info.type == XG_KMS_CONN_HDMI || info.hdmi_support ||
	    info.tmds_support)
		flags |= XG_KMS_CONN_FLAG_HDMI;
	if (info.aux_channel != 0)
		flags |= XG_KMS_CONN_FLAG_AUX;
	if (info.lspcon)
		flags |= XG_KMS_CONN_FLAG_LSPCON;
	if (info.efp_routed)
		flags |= XG_KMS_CONN_FLAG_EFP_ROUTED;
	info.flags = flags;

	memcpy(out, &info, sizeof(info));
	return (XG_KMS_OK);
}

/*
 * ============================================================================
 * M3d: scanout buffers (additive v1.1 extension in reserved[0..2])
 * ============================================================================
 *
 * These are the only KAPI entry points that allocate or take a lock, so they
 * are thread-context only: allocScanout/freeScanout refuse to run with
 * preemption disabled or interrupts off (holding a spin lock is not a
 * sleepable context), and all three are serialized by gXgScanoutLock.  The
 * buffer itself is physically contiguous IOKit memory below 4 GiB: the
 * adapter's xgGetScanoutInfo hands phys to the accel as a u32, and the
 * display's PLANE_SURF wants a 32-bit GGTT offset.  The GGTT range is filled
 * with I915_CACHE_NONE PTEs by xg_scanout_ggtt_map(), so a future i915 plane
 * can point at it without a GEM object.
 *
 * No display register is written here.  Callers must stop scanning out of a
 * buffer before freeScanout: freeing the backing memory while a plane still
 * points at the GGTT range would let the display read freed pages.
 */

_Static_assert(sizeof(struct xg_kms_scanout_info) == XG_KMS_SCANOUT_BYTES,
    "xg_kms_scanout_info must stay 48 bytes");
_Static_assert(__builtin_offsetof(struct xg_kms_scanout_info, kva) == 8,
    "kva must stay at offset 8");
_Static_assert(__builtin_offsetof(struct xg_kms_scanout_info, pitch) == 24,
    "pitch must stay at offset 24");
_Static_assert(__builtin_offsetof(struct xg_kms_scanout_info, surface_id) == 40,
    "surfaceId must stay at offset 40");
_Static_assert(__builtin_offsetof(struct xg_kms_scanout_info, reserved) == 44,
    "reserved must stay at offset 44");

_Static_assert(XG_KMS_SCANOUT_MAX == XG_SCANOUT_GGTT_MAX,
    "KAPI scanout limit and GGTT slot pool must agree");

#define XG_KMS_SCANOUT_HANDLE(gen, slot)	(((gen) << 8) | ((slot) + 1U))
#define XG_KMS_SCANOUT_HANDLE_SLOT(h)		(((h) & 0xffU) - 1U)

struct xg_kms_scanout {
	unsigned int			used;
	unsigned int			handle;
	unsigned int			last_handle;	/* for idempotent free */
	unsigned long long		ggtt;
	unsigned long long		size;
	xg_vm_xmem_t			mem;
	struct xg_kms_scanout_info	info;
};

static struct xg_kms_scanout	gXgScanout[XG_KMS_SCANOUT_MAX];
static unsigned int		gXgScanoutGeneration;
static DEFINE_MUTEX(gXgScanoutLock);

static int
xg_kms_scanout_thread_ok(void)
{
	return (preemption_enabled() && ml_get_interrupts_enabled());
}

static unsigned int
xg_kms_alloc_scanout(void *ctx, unsigned int width, unsigned int height,
    unsigned int bytes_per_pixel, unsigned int flags,
    struct xg_kms_scanout_info *out)
{
	unsigned long long row, pitch, size, pa = 0;
	void *kva = NULL;
	xg_vm_xmem_t mem;
	unsigned int slot, gen, handle;
	int err;

	(void)ctx;
	if (out == NULL || width == 0 || height == 0)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	if ((flags & ~XG_KMS_SCANOUT_FLAG_ZERO) != 0)
		return (XG_KMS_ERR_UNSUPPORTED);
	if (bytes_per_pixel != 4)	/* 32 bpp is the only format M3d consumes */
		return (XG_KMS_ERR_UNSUPPORTED);
	if (width > XG_KMS_SCANOUT_MAX_WIDTH || height > XG_KMS_SCANOUT_MAX_HEIGHT)
		return (XG_KMS_ERR_BAD_ARGUMENT);

	row = (unsigned long long)width * bytes_per_pixel;
	pitch = (row + 255ULL) & ~255ULL;	/* Xe display minimum stride alignment */
	if (pitch > 0xffffffffULL)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	size = pitch * height;
	size = (size + 4095ULL) & ~4095ULL;
	if (size > XG_KMS_SCANOUT_MAX_BYTES)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	if (!xg_kms_scanout_thread_ok())
		return (XG_KMS_ERR_NOT_READY);

	mutex_lock(&gXgScanoutLock);
	for (slot = 0; slot < XG_KMS_SCANOUT_MAX; slot++)
		if (!gXgScanout[slot].used)
			break;
	if (slot == XG_KMS_SCANOUT_MAX) {
		mutex_unlock(&gXgScanoutLock);
		return (XG_KMS_ERR_BUSY);
	}

	mem = xg_vm_x_alloc(size, 0x00000000fffff000ULL, XG_VM_CACHE_WC, &kva, &pa);
	if (mem == NULL || kva == NULL || pa == 0) {
		if (mem != NULL)
			xg_vm_x_release(mem);
		mutex_unlock(&gXgScanoutLock);
		pr_err("XEGFX_KAPI_SCANOUT: alloc %ux%u bpp %u: no contiguous memory (%llu bytes)\n",
		    width, height, bytes_per_pixel * 8, size);
		return (XG_KMS_ERR_NO_MEMORY);
	}
	if (pa + size > 0x100000000ULL) {
		xg_vm_x_release(mem);
		mutex_unlock(&gXgScanoutLock);
		pr_err("XEGFX_KAPI_SCANOUT: alloc %ux%u: physical 0x%llx is not below 4 GiB\n",
		    width, height, pa);
		return (XG_KMS_ERR_NO_MEMORY);
	}

	/* never expose stale kernel memory to the display */
	memset(kva, 0, (size_t)size);
	xg_vm_x_flush(kva, size);
	__sync_synchronize();

	err = xg_scanout_ggtt_map(size, pa, &gXgScanout[slot].ggtt);
	if (err != 0) {
		xg_vm_x_release(mem);
		mutex_unlock(&gXgScanoutLock);
		pr_err("XEGFX_KAPI_SCANOUT: alloc %ux%u: GGTT map failed (%d)\n", width, height, err);
		return (err == -ENODEV ? XG_KMS_ERR_NOT_READY :
		    (err == -ENOSPC ? XG_KMS_ERR_NO_MEMORY : XG_KMS_ERR_UNSUPPORTED));
	}

	gXgScanoutGeneration = (gXgScanoutGeneration + 1U) & 0xffffffU;
	if (gXgScanoutGeneration == 0)
		gXgScanoutGeneration = 1;
	gen = gXgScanoutGeneration;
	handle = XG_KMS_SCANOUT_HANDLE(gen, slot);

	gXgScanout[slot].size = size;
	gXgScanout[slot].mem = mem;
	gXgScanout[slot].handle = handle;
	gXgScanout[slot].last_handle = 0;
	gXgScanout[slot].info.phys = pa;
	gXgScanout[slot].info.kva = kva;
	gXgScanout[slot].info.length = size;
	gXgScanout[slot].info.pitch = (unsigned int)pitch;
	gXgScanout[slot].info.width = width;
	gXgScanout[slot].info.height = height;
	gXgScanout[slot].info.bpp = bytes_per_pixel * 8;
	gXgScanout[slot].info.surface_id = handle;
	gXgScanout[slot].info.reserved = (unsigned int)gXgScanout[slot].ggtt;
	gXgScanout[slot].used = 1;
	*out = gXgScanout[slot].info;

	pr_info("XEGFX_KAPI_SCANOUT: alloc handle=0x%x slot=%u %ux%u pitch=%u size=%llu phys=0x%llx ggtt=0x%llx\n",
	    handle, slot, width, height, (unsigned int)pitch, size, pa, gXgScanout[slot].ggtt);
	mutex_unlock(&gXgScanoutLock);
	return (XG_KMS_OK);
}

static unsigned int
xg_kms_get_scanout_info(void *ctx, unsigned int handle, struct xg_kms_scanout_info *out)
{
	unsigned int slot;

	(void)ctx;
	if (out == NULL || handle == 0 || (handle & 0xffU) == 0)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	slot = XG_KMS_SCANOUT_HANDLE_SLOT(handle);
	if (slot >= XG_KMS_SCANOUT_MAX)
		return (XG_KMS_ERR_NOT_FOUND);
	if (!xg_kms_scanout_thread_ok())
		return (XG_KMS_ERR_NOT_READY);

	mutex_lock(&gXgScanoutLock);
	if (!gXgScanout[slot].used || gXgScanout[slot].handle != handle) {
		mutex_unlock(&gXgScanoutLock);
		return (XG_KMS_ERR_NOT_FOUND);
	}
	*out = gXgScanout[slot].info;
	mutex_unlock(&gXgScanoutLock);
	return (XG_KMS_OK);
}

static unsigned int
xg_kms_free_scanout(void *ctx, unsigned int handle)
{
	unsigned int slot;
	int err;

	(void)ctx;
	if (handle == 0)	/* NULL handle: nothing to do */
		return (XG_KMS_OK);
	if ((handle & 0xffU) == 0)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	slot = XG_KMS_SCANOUT_HANDLE_SLOT(handle);
	if (slot >= XG_KMS_SCANOUT_MAX)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	if (!xg_kms_scanout_thread_ok())
		return (XG_KMS_ERR_NOT_READY);

	mutex_lock(&gXgScanoutLock);
	if (!gXgScanout[slot].used) {
		unsigned int rc = (gXgScanout[slot].last_handle == handle) ?
		    XG_KMS_OK : XG_KMS_ERR_NOT_FOUND;

		mutex_unlock(&gXgScanoutLock);
		return (rc);	/* repeated free of this handle is safe */
	}
	if (gXgScanout[slot].handle != handle) {
		mutex_unlock(&gXgScanoutLock);
		return (XG_KMS_ERR_NOT_FOUND);	/* stale handle for a live buffer */
	}

	err = xg_scanout_ggtt_unmap(gXgScanout[slot].ggtt, gXgScanout[slot].size);
	if (err != 0) {
		mutex_unlock(&gXgScanoutLock);
		pr_err("XEGFX_KAPI_SCANOUT: free handle=0x%x: GGTT unmap failed (%d), buffer kept\n",
		    handle, err);
		return (XG_KMS_ERR_NOT_READY);
	}
	xg_vm_x_release(gXgScanout[slot].mem);
	gXgScanout[slot].last_handle = handle;
	gXgScanout[slot].mem = NULL;
	gXgScanout[slot].ggtt = 0;
	gXgScanout[slot].size = 0;
	gXgScanout[slot].handle = 0;
	gXgScanout[slot].used = 0;
	memset(&gXgScanout[slot].info, 0, sizeof(gXgScanout[slot].info));
	mutex_unlock(&gXgScanoutLock);

	pr_info("XEGFX_KAPI_SCANOUT: free handle=0x%x slot=%u\n", handle, slot);
	return (XG_KMS_OK);
}

static const struct xg_kms_kapi gXgKmsKapi = {
	.magic = XG_KMS_KAPI_MAGIC,
	.version = XG_KMS_KAPI_VERSION,
	.size = sizeof(struct xg_kms_kapi),
	.flags = XG_KMS_KAPI_FLAG_READ_ONLY | XG_KMS_KAPI_FLAG_SCANOUT | XG_KMS_KAPI_FLAG_MODESET |
	    XG_KMS_KAPI_FLAG_PLANE | XG_KMS_KAPI_FLAG_BACKLIGHT | XG_KMS_KAPI_FLAG_VBLANK,
	.get_timing = xg_kms_get_timing,
	.get_connector_info = xg_kms_get_connector_info,
	.get_edid = NULL,		/* M3c */
	.set_mode = xg_kms_set_mode,	/* K3 */
	.flip = NULL,			/* M3c */
	.vblank = NULL,			/* M3c */
	.reserved = {
		(unsigned long long)xg_kms_alloc_scanout,
		(unsigned long long)xg_kms_free_scanout,
		(unsigned long long)xg_kms_get_scanout_info,
		(unsigned long long)xg_kms_set_plane,		/* A1 */
		(unsigned long long)xg_kms_backlight,		/* B1 */
		(unsigned long long)xg_kms_wait_vblank,		/* E3 */
		(unsigned long long)xg_kms_cursor_image,	/* C1: no flag bit -- an older adapter must keep accepting this table */
		(unsigned long long)xg_kms_cursor_move,		/* C1 */
	},
	.ctx = NULL,
};

const void *
xg_display_kms_kapi(void)
{
	return ((const void *)&gXgKmsKapi);
}

unsigned int
xg_display_kms_kapi_size(void)
{
	return ((unsigned int)sizeof(gXgKmsKapi));
}

unsigned int
xg_display_kms_kapi_version(void)
{
	return (XG_KMS_KAPI_VERSION);
}

/*
 * M3d diagnostic: exercise the scanout extension through the published table
 * (write debug.xegfx_kms_scanout).  It allocates only when explicitly called;
 * the default boot path never reaches this function.  The 64x64 buffer keeps
 * the test cheap while still covering allocation, GGTT mapping, get and both
 * the first and the repeated free.
 */
typedef unsigned int (*xg_kms_alloc_scanout_fn)(void *, unsigned int, unsigned int,
    unsigned int, unsigned int, struct xg_kms_scanout_info *);
typedef unsigned int (*xg_kms_free_scanout_fn)(void *, unsigned int);
typedef unsigned int (*xg_kms_get_scanout_info_fn)(void *, unsigned int,
    struct xg_kms_scanout_info *);

int
xg_display_kms_scanout_selftest(char *out, int max)
{
	struct xg_kms_scanout_info a, b, c;
	xg_kms_alloc_scanout_fn alloc;
	xg_kms_free_scanout_fn free_fn;
	xg_kms_get_scanout_info_fn get;
	unsigned int rc_alloc, rc_get, rc_free, rc_free2, rc_realloc, rc_cleanup;
	int alloc_ok, get_ok, free_ok, free2_ok, realloc_ok;

	if (out == NULL || max <= 0)
		return (0);
	if ((gXgKmsKapi.flags & XG_KMS_KAPI_FLAG_SCANOUT) == 0 ||
	    gXgKmsKapi.reserved[0] == 0 || gXgKmsKapi.reserved[1] == 0 ||
	    gXgKmsKapi.reserved[2] == 0) {
		snprintf(out, (size_t)max, "XEGFX_KAPI_SCANOUT selftest: extension not present\n");
		return ((int)strlen(out));
	}
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	memset(&c, 0, sizeof(c));
	alloc = (xg_kms_alloc_scanout_fn)(unsigned long long)gXgKmsKapi.reserved[0];
	free_fn = (xg_kms_free_scanout_fn)(unsigned long long)gXgKmsKapi.reserved[1];
	get = (xg_kms_get_scanout_info_fn)(unsigned long long)gXgKmsKapi.reserved[2];

	rc_alloc = alloc(NULL, 64, 64, 4, 0, &a);
	alloc_ok = rc_alloc == XG_KMS_OK && a.phys != 0 && a.kva != NULL &&
	    a.length >= 16384 && a.pitch == 256 && a.width == 64 && a.height == 64 &&
	    a.bpp == 32 && a.surface_id != 0 && a.reserved != 0;
	if (alloc_ok) {
		rc_get = get(NULL, a.surface_id, &b);
		get_ok = rc_get == XG_KMS_OK && b.phys == a.phys && b.kva == a.kva &&
		    b.length == a.length && b.pitch == a.pitch && b.width == a.width &&
		    b.height == a.height && b.bpp == a.bpp &&
		    b.surface_id == a.surface_id && b.reserved == a.reserved;
		rc_free = free_fn(NULL, a.surface_id);
		rc_free2 = free_fn(NULL, a.surface_id);
		free_ok = rc_free == XG_KMS_OK;
		free2_ok = rc_free2 == XG_KMS_OK;
		rc_realloc = alloc(NULL, 64, 64, 4, 0, &c);
		realloc_ok = rc_realloc == XG_KMS_OK && c.surface_id != a.surface_id;
		if (realloc_ok) {
			rc_cleanup = free_fn(NULL, c.surface_id);
			realloc_ok = rc_cleanup == XG_KMS_OK;
		}
	} else {
		rc_get = rc_free = rc_free2 = rc_realloc = XG_KMS_ERR_NOT_READY;
		rc_cleanup = XG_KMS_ERR_NOT_READY;
		get_ok = free_ok = free2_ok = realloc_ok = 0;
	}

	snprintf(out, (size_t)max,
	    "XEGFX_KAPI_SCANOUT selftest: flags=0x%x alloc=%u get=%u free=%u free2=%u realloc=%u "
	    "handle=0x%x phys=0x%llx pitch=%u len=%llu ggtt=0x%x result=%s\n",
	    gXgKmsKapi.flags, rc_alloc, rc_get, rc_free, rc_free2, rc_realloc,
	    a.surface_id, a.phys, a.pitch, a.length, a.reserved,
	    (alloc_ok && get_ok && free_ok && free2_ok && realloc_ok) ? "PASS" : "FAIL");
	return ((int)strlen(out));
}

/*
 * Panel identity over the internal panel's AUX channel, the way NVKMS hands NVRMFB its EDID: read-only DPCD and
 * EDID (I2C-over-AUX), captured once before the display nub is published and handed to the adapter as OSData.
 *
 * The i915 display engine is left alone (no encoders, no power-domain bookkeeping), so this talks to the AUX
 * registers directly with the sequence intel_dp_aux_xfer() uses on display version 14 (MTL/ARL): request the AUX
 * power (XELPDP_DP_AUX_CH_CTL_POWER_REQUEST, fixed 600 us), keep that bit set in every send, poll DONE instead of
 * taking the AUX interrupt, clear the sticky status bits after each message.  Only read transactions are sent to
 * the sink; nothing touches the link, the pipe or the panel power sequencer.  It refuses to run while PSR owns the
 * AUX channel, and any failure leaves the capture empty (the adapter then reports no EDID, as before).
 */
#include <linux/delay.h>
#include "intel_de.h"
#include "intel_dp_aux_regs.h"

#define XG_AUX_PSR_CTL		0x60800		/* EDP_PSR_CTL(TRANSCODER_A), EDP_PSR_ENABLE = bit 31 */
#define XG_AUX_PSR2_CTL		0x60900		/* EDP_PSR2_CTL(TRANSCODER_A), EDP_PSR2_ENABLE = bit 31 */
#define XG_AUX_REPLY_ACK	0x0
#define XG_AUX_REPLY_DEFER	0x2
#define XG_AUX_NATIVE_READ	0x9
#define XG_AUX_I2C_WRITE	0x0
#define XG_AUX_I2C_READ		0x1
#define XG_AUX_I2C_MOT		0x4
#define XG_DDC_ADDR		0x50
#define XG_DDC_SEGMENT_ADDR	0x30

static struct intel_display	*gXgAuxDisplay;
static unsigned int		gXgAuxCtl;		/* AUX_CH_CTL offset; data registers follow at +4 */
static unsigned char		gXgEdid[XG_DISPLAY_MAX_EDID];
static unsigned int		gXgEdidLen;
static unsigned char		gXgDpcd[XG_DISPLAY_DPCD_BYTES];
static int			gXgDpcdOk;
static char			gXgAuxWhy[128] = "not run";

void
xg_display_aux_set_display(struct intel_display *display)
{
	gXgAuxDisplay = display;
}

static u32
xg_aux_rd(unsigned int off)
{
	return (intel_de_read(gXgAuxDisplay, _MMIO(off)));
}

static void
xg_aux_wr(unsigned int off, u32 v)
{
	intel_de_write(gXgAuxDisplay, _MMIO(off), v);
}

/* one AUX message: send <= 20 bytes, receive <= 20; returns the received byte count or -errno */
static int
xg_aux_xfer(const u8 *tx, int txn, u8 *rx, int rxmax)
{
	u32 status = 0, send;
	int i, j, try, wait, n;

	for (try = 0; try < 3; try++) {
		status = xg_aux_rd(gXgAuxCtl);
		if ((status & DP_AUX_CH_CTL_SEND_BUSY) == 0)
			break;
		msleep(1);
	}
	if (status & DP_AUX_CH_CTL_SEND_BUSY)
		return (-EBUSY);
	send = DP_AUX_CH_CTL_SEND_BUSY | DP_AUX_CH_CTL_DONE | DP_AUX_CH_CTL_TIME_OUT_ERROR |
	    DP_AUX_CH_CTL_TIME_OUT_MAX | DP_AUX_CH_CTL_RECEIVE_ERROR | DP_AUX_CH_CTL_MESSAGE_SIZE(txn) |
	    DP_AUX_CH_CTL_FW_SYNC_PULSE_SKL(18) | DP_AUX_CH_CTL_SYNC_PULSE_SKL(32) |
	    XELPDP_DP_AUX_CH_CTL_POWER_REQUEST;
	for (try = 0; try < 5; try++) {
		for (i = 0; i < txn; i += 4) {
			u32 v = 0;
			for (j = 0; j < 4 && i + j < txn; j++)
				v |= (u32)tx[i + j] << ((3 - j) * 8);
			xg_aux_wr(gXgAuxCtl + 4 + i, v);
		}
		xg_aux_wr(gXgAuxCtl, send);
		for (wait = 0; wait < 1000; wait++) {		/* 10 ms, as intel_dp_aux_wait_done() */
			status = xg_aux_rd(gXgAuxCtl);
			if ((status & DP_AUX_CH_CTL_SEND_BUSY) == 0)
				break;
			udelay(10);
		}
		xg_aux_wr(gXgAuxCtl, status | DP_AUX_CH_CTL_DONE | DP_AUX_CH_CTL_TIME_OUT_ERROR |
		    DP_AUX_CH_CTL_RECEIVE_ERROR);
		if (status & DP_AUX_CH_CTL_SEND_BUSY)
			return (-ETIMEDOUT);
		if (status & DP_AUX_CH_CTL_TIME_OUT_ERROR)
			continue;
		if (status & DP_AUX_CH_CTL_RECEIVE_ERROR) {
			usleep_range(400, 500);
			continue;
		}
		if (status & DP_AUX_CH_CTL_DONE)
			break;
	}
	if ((status & DP_AUX_CH_CTL_DONE) == 0 || (status & (DP_AUX_CH_CTL_TIME_OUT_ERROR | DP_AUX_CH_CTL_RECEIVE_ERROR)))
		return (-EIO);
	n = REG_FIELD_GET(DP_AUX_CH_CTL_MESSAGE_SIZE_MASK, status);
	if (n == 0 || n > 20)
		return (-EIO);
	if (n > rxmax)
		n = rxmax;
	for (i = 0; i < n; i += 4) {
		u32 v = xg_aux_rd(gXgAuxCtl + 4 + i);
		for (j = 0; j < 4 && i + j < n; j++)
			rx[i + j] = (u8)(v >> ((3 - j) * 8));
	}
	return (n);
}

/* native DPCD read of up to 16 bytes, with the DEFER retries drm_dp_dpcd_access() does */
static int
xg_aux_dpcd_read(unsigned int addr, u8 *buf, int len)
{
	u8 tx[4] = { (u8)((XG_AUX_NATIVE_READ << 4) | ((addr >> 16) & 0xf)), (u8)(addr >> 8), (u8)addr, (u8)(len - 1) };
	u8 rx[20];
	int try, n;

	for (try = 0; try < 32; try++) {
		n = xg_aux_xfer(tx, sizeof(tx), rx, 1 + len);
		if (n < 0)
			return (n);
		if (((rx[0] >> 4) & 0x3) == XG_AUX_REPLY_DEFER) {
			usleep_range(400, 500);
			continue;
		}
		if (((rx[0] >> 4) & 0x3) != XG_AUX_REPLY_ACK || n - 1 < len)
			return (-EIO);
		memcpy(buf, rx + 1, len);
		return (len);
	}
	return (-EAGAIN);
}

/* one I2C-over-AUX message; data/len only for writes, len bytes back for reads; returns bytes moved or -errno */
static int
xg_aux_i2c(u8 req, u8 i2c_addr, const u8 *wdata, u8 *rdata, int len)
{
	u8 tx[5], rx[20];
	int try, n, txn;

	tx[0] = (u8)(req << 4);
	tx[1] = 0;
	tx[2] = i2c_addr;
	if (len == 0) {
		txn = 3;				/* address-only: start/stop the I2C transaction */
	} else {
		tx[3] = (u8)(len - 1);
		txn = 4;
		if (wdata != NULL) {
			tx[4] = wdata[0];		/* writes here are a single offset/segment byte */
			txn = 5;
		}
	}
	for (try = 0; try < 32; try++) {
		n = xg_aux_xfer(tx, txn, rx, 1 + 16);
		if (n < 0)
			return (n);
		if (((rx[0] >> 4) & 0x3) == XG_AUX_REPLY_DEFER || ((rx[0] >> 6) & 0x3) == XG_AUX_REPLY_DEFER) {
			usleep_range(400, 500);
			continue;
		}
		if (((rx[0] >> 4) & 0x3) != XG_AUX_REPLY_ACK || ((rx[0] >> 6) & 0x3) != XG_AUX_REPLY_ACK)
			return (-EIO);
		if (rdata != NULL && len > 0) {
			if (n - 1 <= 0)
				continue;		/* a short reply carries no data yet: ask again */
			memcpy(rdata, rx + 1, n - 1);
			return (n - 1);
		}
		return (len);
	}
	return (-EAGAIN);
}

/* one 128-byte EDID block through E-DDC (segment pointer at 0x30 for blocks 2 and up) */
static int
xg_aux_edid_block(unsigned int block, u8 *out)
{
	u8 seg = (u8)(block / 2), off = (u8)((block % 2) * 128);
	int got = 0, n, rc = 0;

	if (seg != 0 && xg_aux_i2c(XG_AUX_I2C_WRITE | XG_AUX_I2C_MOT, XG_DDC_SEGMENT_ADDR, &seg, NULL, 1) < 0)
		rc = -EIO;
	if (rc == 0 && xg_aux_i2c(XG_AUX_I2C_WRITE | XG_AUX_I2C_MOT, XG_DDC_ADDR, &off, NULL, 1) < 0)
		rc = -EIO;
	while (rc == 0 && got < 128) {
		n = xg_aux_i2c(XG_AUX_I2C_READ | XG_AUX_I2C_MOT, XG_DDC_ADDR, NULL, out + got, 128 - got < 16 ? 128 - got : 16);
		if (n <= 0)
			rc = n < 0 ? n : -EIO;
		else
			got += n;
	}
	(void)xg_aux_i2c(XG_AUX_I2C_READ, XG_DDC_ADDR, NULL, NULL, 0);	/* stop, also after a failure */
	return (rc);
}

static int
xg_edid_block_ok(const u8 *b, int base)
{
	static const u8 hdr[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	unsigned int i, sum = 0;

	if (base && memcmp(b, hdr, sizeof(hdr)) != 0)
		return (0);
	for (i = 0; i < 128; i++)
		sum += b[i];
	return ((sum & 0xff) == 0);
}

int
xg_display_aux_probe(void)
{
	static const unsigned int regions[XG_DISPLAY_DPCD_BYTES / 16] = { 0x000, 0x060, 0x070, 0x2200, 0x700 };
	const unsigned char *c = NULL;
	char line[192];
	unsigned int i, aux = 0, ext;
	u32 ctl, psr, psr2;
	int rc;

	gXgEdidLen = 0;
	gXgDpcdOk = 0;
	if (gXgAuxDisplay == NULL) {
		snprintf(gXgAuxWhy, sizeof(gXgAuxWhy), "no display (VBT not parsed)");
		return (-ENODEV);
	}
	/* the internal panel's child device decides the channel; nothing is assumed about the port */
	for (i = 0; i < (unsigned int)gXgChildCount; i++) {
		const unsigned char *k = gXgChildData + i * gXgChildStride;
		if (gXgChildSize >= 26 && (xg_kms_vbt_u16(k, 2) & (1U << 12))) {
			c = k;
			break;
		}
	}
	if (c != NULL)
		aux = xg_kms_vbt_u8(c, 25);
	if (aux == 0x40)		/* DP_AUX_A */
		gXgAuxCtl = 0x64010;
	else if (aux == 0x10)		/* DP_AUX_B */
		gXgAuxCtl = 0x64110;
	else {
		snprintf(gXgAuxWhy, sizeof(gXgAuxWhy), "internal panel aux 0x%x not a combo-PHY channel (child %s)",
		    aux, c ? "found" : "missing");
		goto out;
	}
	psr = xg_aux_rd(XG_AUX_PSR_CTL);
	psr2 = xg_aux_rd(XG_AUX_PSR2_CTL);
	if ((psr | psr2) & (1U << 31)) {
		snprintf(gXgAuxWhy, sizeof(gXgAuxWhy), "PSR owns the AUX channel (psr 0x%08x psr2 0x%08x): not read", psr, psr2);
		goto out;
	}
	ctl = xg_aux_rd(gXgAuxCtl);
	if (!(ctl & XELPDP_DP_AUX_CH_CTL_POWER_REQUEST)) {
		xg_aux_wr(gXgAuxCtl, ctl | XELPDP_DP_AUX_CH_CTL_POWER_REQUEST);
		usleep_range(600, 1200);	/* xelpdp_aux_power_well_enable(): the status bit is not reliable */
	}
	for (i = 0; i < XG_DISPLAY_DPCD_BYTES / 16; i++) {
		rc = xg_aux_dpcd_read(regions[i], gXgDpcd + i * 16, 16);
		if (rc < 0 && i == 0) {
			snprintf(gXgAuxWhy, sizeof(gXgAuxWhy), "DPCD 0x000 read failed (%d, ctl 0x%08x)", rc, xg_aux_rd(gXgAuxCtl));
			goto out;
		}
		if (rc < 0)
			memset(gXgDpcd + i * 16, 0, 16);	/* optional region: absent reads as zero */
	}
	gXgDpcdOk = 1;
	rc = xg_aux_edid_block(0, gXgEdid);
	if (rc < 0 || !xg_edid_block_ok(gXgEdid, 1)) {
		snprintf(gXgAuxWhy, sizeof(gXgAuxWhy), "EDID block 0 %s (%d)", rc < 0 ? "read failed" : "invalid", rc);
		goto out;
	}
	gXgEdidLen = 128;
	ext = gXgEdid[126];
	for (i = 1; i <= ext && (i + 1) * 128 <= sizeof(gXgEdid); i++) {
		if (xg_aux_edid_block(i, gXgEdid + i * 128) < 0 || !xg_edid_block_ok(gXgEdid + i * 128, 0))
			break;			/* keep the valid prefix */
		gXgEdidLen = (i + 1) * 128;
	}
	snprintf(gXgAuxWhy, sizeof(gXgAuxWhy), "ok: aux 0x%x ctl 0x%x, EDID %u of %u byte(s)", aux, gXgAuxCtl,
	    gXgEdidLen, (ext + 1) * 128);
out:
	snprintf(line, sizeof(line), "aux: %s", gXgAuxWhy);
	xg_disp_line(gXgAuxDisplay, line);
	if (gXgDpcdOk) {
		snprintf(line, sizeof(line), "dpcd: rev 0x%02x max_rate 0x%02x lanes 0x%02x edp 0x%02x dsc 0x%02x ext 0x%02x/0x%02x/0x%02x edp_cap 0x%02x/0x%02x/0x%02x",
		    gXgDpcd[0], gXgDpcd[1], gXgDpcd[2], gXgDpcd[0x0d], gXgDpcd[16], gXgDpcd[48], gXgDpcd[49], gXgDpcd[50],
		    gXgDpcd[64], gXgDpcd[65], gXgDpcd[66]);
		xg_disp_line(gXgAuxDisplay, line);
	}
	return (gXgEdidLen ? 0 : -EIO);
}

unsigned int
xg_display_edid_get(const void **data)
{
	*data = gXgEdid;
	return (gXgEdidLen);
}

unsigned int
xg_display_dpcd_get(const void **data)
{
	*data = gXgDpcd;
	return (gXgDpcdOk ? XG_DISPLAY_DPCD_BYTES : 0);
}

/*
 * K1 (staged eDP takeover, docs/03-PLAN §30): i915 builds the internal panel's encoder/connector and reads the
 * firmware-lit pipe back, but commits nothing -- the way NVKMS first adopts the boot head before NVRMFB commits a
 * mode of its own.  compat.linuxkpi.i915_xegfx_kms (set by the core from NVRAM xegfx-disp-kms) picks the stage:
 * 0 = display left alone (today), 1 = build outputs + read out, no sanitize, no initial commit, no fbdev,
 * 2 = K2a: K1 plus xg_display_kms_check().
 */
#include "intel_dp.h"
#include "intel_atomic.h"
#include "intel_cdclk.h"
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/display/drm_dp_helper.h>

static int gXgKmsLevel = -1;

int
xg_display_kms_level(void)
{
	int level = 0;

	if (gXgKmsLevel >= 0)
		return (gXgKmsLevel);
	getenv_int("compat.linuxkpi.i915_xegfx_kms", &level);
	if (level < 0 || level > 3)
		level = 0;
	gXgKmsLevel = level;
	return (level);
}

/* what i915 now knows about the panel and the pipe the firmware left running; read-only, into debug.xegfx_disp */
void
xg_display_kms_dump(struct intel_display *display)
{
	struct drm_connector_list_iter it;
	struct drm_connector *dc;
	struct intel_crtc *crtc;
	char line[192];

	snprintf(line, sizeof(line), "kms: level=%d pipes=%d cdclk=%u max_cdclk=%u max_dotclk=%u",
	    xg_display_kms_level(), INTEL_NUM_PIPES(display), display->cdclk.hw.cdclk,
	    display->cdclk.max_cdclk_freq, display->cdclk.max_dotclk_freq);
	xg_disp_line(display, line);
	drm_connector_list_iter_begin(display->drm, &it);
	drm_for_each_connector_iter(dc, &it) {
		struct intel_connector *c = to_intel_connector(dc);
		struct intel_encoder *e = intel_attached_encoder(c);
		const struct drm_display_mode *m;
		int n = 0;

		snprintf(line, sizeof(line), "kms: connector %s type %d encoder %s", dc->name, dc->connector_type,
		    e ? e->base.name : "none");
		xg_disp_line(display, line);
		if (e && intel_encoder_is_dp(e)) {
			struct intel_dp *dp = enc_to_intel_dp(e);
			snprintf(line, sizeof(line), "kms:   dp rev 0x%02x max_rate %d kHz lanes %d sink_rates %d dsc %d (rev 0x%02x) edp %d",
			    dp->dpcd[DP_DPCD_REV], intel_dp_max_link_rate(dp), intel_dp_max_lane_count(dp), dp->num_sink_rates,
			    drm_dp_sink_supports_dsc(c->dp.dsc_dpcd) ? 1 : 0, c->dp.dsc_dpcd[DP_DSC_REV - DP_DSC_SUPPORT],
			    intel_dp_is_edp(dp) ? 1 : 0);
			xg_disp_line(display, line);
		}
		list_for_each_entry(m, &c->panel.fixed_modes, head) {
			snprintf(line, sizeof(line), "kms:   fixed[%d] %dx%d clock %d kHz htot %d vtot %d %d Hz type 0x%x",
			    n++, m->hdisplay, m->vdisplay, m->clock, m->htotal, m->vtotal, drm_mode_vrefresh(m), m->type);
			xg_disp_line(display, line);
		}
	}
	drm_connector_list_iter_end(&it);
	for_each_intel_crtc(display->drm, crtc) {
		const struct intel_crtc_state *s = to_intel_crtc_state(crtc->base.state);
		const struct drm_display_mode *a = &s->hw.adjusted_mode;

		snprintf(line, sizeof(line), "kms: crtc %s active %d %dx%d clock %d kHz bpp %d port_clock %d lanes %d dsc %d outputs 0x%x trans %d",
		    crtc->base.name, s->hw.active ? 1 : 0, a->crtc_hdisplay, a->crtc_vdisplay, a->crtc_clock, s->pipe_bpp,
		    s->port_clock, s->lane_count, s->dsc.compression_enable ? 1 : 0, s->output_types, s->cpu_transcoder);
		xg_disp_line(display, line);
	}
}

/*
 * K2a: what would i915 program?  One atomic check per case -- drm_atomic_check_only(), never a commit, so the commit
 * tail and every register write stay out of reach: first the read-out state the way intel_initial_commit() builds it
 * (affected planes, the encoders' initial_fastset_check), then each panel fixed mode on the same pipe.  The verdict
 * (fastset or full modeset) and the link, DSC and CDCLK i915 chose go to debug.xegfx_disp; with drm.debug KMS|ATOMIC
 * on for the duration, i915's own "fastset requirement not met" lines and the crtc state dump go to the kernel log.
 *
 * K2a.2 adds what K2 will commit with: a placeholder framebuffer of the adapter's scanout geometry (2560x1600
 * XRGB8888 linear, shmem, never pinned or mapped -- a check does not prepare planes) on the primary plane, so the plane,
 * DDB and watermarks are checked too; one more 240 Hz case with force_dsc_en, to see the DSC configuration i915 would
 * pick where NVKMS uses DSC (docs/31 §31.4: 2 slices of 1280, 16.06 bpp); and a dump of every input of the bpp and
 * link-rate choice (K2a picked 18 bpp at HBR3 for 60 Hz, which neither the VBT fixup nor slow-and-wide explains).
 */
#include "intel_fb.h"
#include "intel_panel.h"
#include "intel_backlight.h"
#include "intel_display_driver.h"
#include "intel_display_irq.h"	/* 50: gen8_irq_power_well_post_enable */
#include "intel_crtc.h"		/* X1: intel_crtc_for_pipe() was implicitly declared (int return, pointer truncated by cltq) */
#include "gem/i915_gem_object.h"
#include <drm/drm_fourcc.h>
#include <drm/drm_vblank.h>
#include <drm/drm_probe_helper.h>
#include <linux/wait.h>

/*
 * K3 state.  Written once at the end of the K2 boot commit (probe thread), read by the KAPI afterwards; setMode
 * serializes itself with gXgKmsModeLock, i915's modeset locks do the rest.
 */
static int			 gXgKmsCommitted;
/*
 * Set last, after the fixed-mode table and the pointers below are complete.  gXgKmsCommitted turns 1 the moment the
 * boot commit returns, before xg_kms_capture_fixed_modes() runs; an adapter polling getTiming() in that gap read mode 0
 * and then missed mode 2 (2026-10-30 11:34, no 240 Hz, no scaled desktops, and a black desktop).
 */
static int			 gXgKmsModesReady;
/*
 * J1 joiner (docs/03-PLAN §30.24): the pipe is joined with pipe B when one pipe cannot carry the plane -- a 300 Hz
 * raster (over max_dotclk) or a desktop shrunk onto the raster so much that the plane's pixel rate over two pixels
 * per clock exceeds max_cdclk (3840x2400 -> 2560x1600 at 240 Hz needs ~1.25 GHz of a 652.8 MHz CDCLK).  Joined, each
 * pipe scans half.  gXgKmsJoinerDelta is pipe B's PLANE_SURF minus pipe A's as i915 programmed them for the
 * placeholder: the accel writes PLANE_SURF_1_B = frame + delta next to PLANE_SURF_1_A (xgJoinerInfo).
 */
static int			 gXgKmsJoined;
static unsigned int		 gXgKmsJoinerDelta;
static unsigned int		 gXgKmsJoinerGen;
static int			 gXgKmsLastCommitRet;
static struct intel_display	*gXgKmsDisplay;
static struct intel_crtc	*gXgKmsCrtc;
static struct intel_connector	*gXgKmsEdp;
static struct drm_framebuffer	*gXgKmsFb;	/* the placeholder; the committed plane state holds the reference */
static struct drm_i915_gem_object *gXgKmsObj;	/* backs every placeholder size; this reference is never dropped */
static const struct drm_display_mode *gXgKmsModes[XG_KMS_MAX_FIXED_MODES];
static unsigned int		 gXgKmsModeCount;
static int			 gXgKmsModeCurrent = -1;
static DEFINE_MUTEX(gXgKmsModeLock);
/* K4: the mode to boot into, from NVRAM (xg_kext.cpp, before stage 4); 0 = the panel's preferred mode */
static unsigned int		 gXgBootReqMHz, gXgBootReqW, gXgBootReqH;
static int			 gXgBootSaved;	/* the boot commit ran the saved mode */
/*
 * X1 (HP ProBook external display): a hardware mirror of the eDP desktop on pipe B.  The external connector (HDMI on
 * DDI B; Type-C DP at ext level 2) gets its own EDID mode on pipe B, and pipe B's primary plane scans the same
 * placeholder framebuffer as pipe A, scaled and letterboxed by the plane scaler.  The accel already writes
 * PLANE_SURF_1_B = frame + delta next to PLANE_SURF_1_A whenever xgJoinerInfo says "active" (J1), so the mirror is
 * reported through the same call: active with delta = pipe B's surface minus pipe A's (0: one GGTT vma).  Every
 * plane-only commit (A1 desktop size, Tile4/CCS layout) carries pipe B along.  macOS still sees one display.
 */
static int			 gXgExtOn;
static unsigned int		 gXgExtDelta;
static int			 gXgExtLevel = -1;
/*
 * X3 (extdisp-extend-20261215): an EXTENDED desktop instead of the X1 mirror, NVRAM xegfx-disp-extend=1 on top of
 * xegfx-disp-ext=1 (-> compat.linuxkpi.i915_xegfx_extend).  Pipe B gets the external display's own EDID mode and its own
 * placeholder framebuffer (gXgX3Obj, unscaled, pitch 256-aligned like the KAPI scanouts), so it is never part of pipe
 * A's commits and the accel's J1/X1 PLANE_SURF_B mirror stays off (gXgExtOn = 0).  The second IOFramebuffer
 * (XeGfxDisplay's XeGfxExtFramebuffer on the XeGfxExtDisplayNub published below) allocates a KAPI scanout and asks
 * x3_present to point PLANE_SURF_1_B at it.  i915 rewrites PLANE_SURF_1_B with the placeholder whenever a commit
 * touches pipe B's plane (its own modeset, a DDB change from a pipe A commit, resume), so every commit path
 * (xg_kms_update_joiner) puts the presented surface back, and the adapter re-presents periodically.
 */
#define XG_X3_MAX_MODES		32U
#define XG_X3_MAX_W		3840U
#define XG_X3_MAX_H		2400U
#define XG_X3_EDID_MAX		512U
static int			 gXgExtendLevel = -1;
static int			 gXgX3On;
static unsigned int		 gXgSurfARestored;	/* X3p: PLANE_SURF_1_A frames put back after a pipe B commit */
/*
 * X3k (extdisp-extend step 2): runtime unplug/replug of the extended display, NVRAM xegfx-disp-hotplug=1
 * (-> compat.linuxkpi.i915_xegfx_hotplug).  K1 never enabled HPD interrupts, so a 1 s poll reads the connector's live
 * state (intel_digital_port_connected: the PCH/PICA live-status bits, no DDC).  Two equal samples in a row flip it.
 * Unplug: pipe B off (X2 off path), gXgX3Link 0.  Replug: EDID and modes re-read, pipe B committed again (X2 prepare +
 * health), gXgX3Link 1.  gXgX3Gen counts the flips; the adapter reads both through getInfo and tells IOFramebuffer.
 */
static int			 gXgHotplugLevel = -1;
static unsigned int		 gXgX3HpTicks;
/*
 * X4 (extdisp-extend step 4, NVRAM xegfx-disp-ext=3 + xegfx-disp-extend=1): two extended displays, instance 0 on pipe B
 * and instance 1 on pipe C, each with its own connector, placeholder, mode list, EDID, presented surface, hotplug state
 * and ELD, its own XeGfxExtDisplayNub (fb-index 1 / 2) and its own KAPI table (ctx = the instance).  Every X3 name
 * below is a field of the CURRENT instance gXgX3C.  gXgX3C is only moved off instance 0 with gXgKmsModeLock held
 * (xg_x3_lock, the hotplug loop, the boot setup on the probe thread) and is instance 0 again before the lock is
 * dropped, so every path that does not select an instance (ext=1/2, X1, pipe A commits) works on instance 0 as before.
 */
#define XG_X3_MAX_INST		2U
#define XG_X3_MAX_CAND		8U
struct xg_x3_inst {
	struct intel_crtc		*crtc;
	struct intel_connector		*conn;
	struct drm_i915_gem_object	*obj;	/* our reference; committed fbs hold their own */
	unsigned long long		 objbytes;
	struct drm_framebuffer		*fb;	/* the fb on this pipe's plane now (our reference) */
	struct drm_display_mode		*modes[XG_X3_MAX_MODES];
	unsigned int			 modecount;
	int				 modecur, modepref;
	unsigned char			 edid[XG_X3_EDID_MAX];
	unsigned int			 edidlen;
	unsigned int			 surf;	/* GGTT offset presented on PLANE_SURF_1 of this pipe, 0 = placeholder */
	unsigned int			 presents, reapplied;
	int				 link;	/* this pipe drives a connected external display */
	unsigned int			 gen;
	int				 hpmiss, hpretryat, hpslept;
	struct intel_connector		*hpcand;	/* X4: the connector the last live sample saw */
	int				 eldbytes;	/* bytes in this transcoder's hardware ELD, 0 = none */
	unsigned int			 flipsurf;	/* X5: GGTT of the accel's zero-copy frame on this plane, 0 = none */
	unsigned int			 flips;
};
static struct xg_x3_inst	 gXgX3Inst[XG_X3_MAX_INST] = {
	{ .modecur = -1, .modepref = -1, .link = 1 },
	{ .modecur = -1, .modepref = -1, .link = 0 },
};
static struct xg_x3_inst	*gXgX3C = &gXgX3Inst[0];
static unsigned int		 gXgX3NInst = 1;	/* X4: 2 at ext=3 with pipe C free */
static int			 gXgX3Multi;
static int			 gXgX3Cold;	/* X6: X3 came up with no external display at boot */
static struct intel_connector	*gXgX3Cand[XG_X3_MAX_CAND];	/* X4: every external connector the setup kept */
static unsigned int		 gXgX3NCand;
#define gXgExtCrtc		(gXgX3C->crtc)
#define gXgExtConn		(gXgX3C->conn)
#define gXgX3Obj		(gXgX3C->obj)
#define gXgX3ObjBytes		(gXgX3C->objbytes)
#define gXgX3Fb			(gXgX3C->fb)
#define gXgX3Modes		(gXgX3C->modes)
#define gXgX3ModeCount		(gXgX3C->modecount)
#define gXgX3ModeCur		(gXgX3C->modecur)
#define gXgX3ModePref		(gXgX3C->modepref)
#define gXgX3Edid		(gXgX3C->edid)
#define gXgX3EdidLen		(gXgX3C->edidlen)
#define gXgX3Surf		(gXgX3C->surf)
#define gXgX3Presents		(gXgX3C->presents)
#define gXgX3Reapplied		(gXgX3C->reapplied)
#define gXgX3Link		(gXgX3C->link)
#define gXgX3Gen		(gXgX3C->gen)
#define gXgX3HpMiss		(gXgX3C->hpmiss)
#define gXgX3HpRetryAt		(gXgX3C->hpretryat)
#define gXgX3HpSlept		(gXgX3C->hpslept)
#define gXgX3HpCand		(gXgX3C->hpcand)
#define gXgAudioEldBytes	(gXgX3C->eldbytes)
#define XG_PLANE_SURF_1(pipe)	(0x7019cU + 0x1000U * (unsigned int)(pipe))

static void
xg_x3_lock(struct xg_x3_inst *x)
{
	mutex_lock(&gXgKmsModeLock);
	gXgX3C = x;
}

static int
xg_x3_trylock(struct xg_x3_inst *x)
{
	if (!mutex_trylock(&gXgKmsModeLock))
		return (0);
	gXgX3C = x;
	return (1);
}

static void
xg_x3_unlock(void)
{
	gXgX3C = &gXgX3Inst[0];
	mutex_unlock(&gXgKmsModeLock);
}

static struct xg_x3_inst *
xg_x3_ctx(void *ctx)
{
	struct xg_x3_inst *x = ctx;

	return (x >= &gXgX3Inst[0] && x < &gXgX3Inst[XG_X3_MAX_INST] ? x : &gXgX3Inst[0]);
}

static struct xg_x3_inst *
xg_x3_by_crtc(const struct intel_crtc *crtc)
{
	unsigned int i;

	for (i = 0; i < XG_X3_MAX_INST; i++)
		if (gXgX3Inst[i].crtc == crtc)
			return (&gXgX3Inst[i]);
	return (&gXgX3Inst[0]);
}

int xg_display_hotplug_level(void);
int
xg_display_hotplug_level(void)
{
	int level = 0;

	if (gXgHotplugLevel >= 0)
		return (gXgHotplugLevel);
	getenv_int("compat.linuxkpi.i915_xegfx_hotplug", &level);
	if (level < 0 || level > 1)
		level = 0;
	gXgHotplugLevel = level;
	return (level);
}

int xg_display_extend_level(void);
int
xg_display_extend_level(void)
{
	int level = 0;

	if (gXgExtendLevel >= 0)
		return (gXgExtendLevel);
	getenv_int("compat.linuxkpi.i915_xegfx_extend", &level);
	if (level < 0 || level > 1)
		level = 0;
	gXgExtendLevel = level;
	return (level);
}

int
xg_display_ext_level(void)
{
	int level = 0;

	if (gXgExtLevel >= 0)
		return (gXgExtLevel);
	getenv_int("compat.linuxkpi.i915_xegfx_ext", &level);
	if (level < 0 || level > 3)	/* X4: 3 = two extended displays (HDMI + Type-C DP) */
		level = 0;
	gXgExtLevel = level;
	return (level);
}

/* X1: pipe B's plane rectangle: the whole desktop, aspect kept, centred on the external raster */
static void
xg_kms_ext_rect(const struct drm_framebuffer *fb, const struct drm_display_mode *m, int *x, int *y, int *w, int *h)
{
	const unsigned long long fw = fb->width, fh = fb->height, mw = m->hdisplay, mh = m->vdisplay;

	if (fw * mh > fh * mw) {
		*w = (int)mw;
		*h = (int)((fh * mw / fw) & ~1ULL);
	} else {
		*h = (int)mh;
		*w = (int)((fw * mh / fh) & ~1ULL);
	}
	*x = ((int)mw - *w) / 2;
	*y = ((int)mh - *h) / 2;
}

/* X1: put pipe B's primary plane into a state: on the placeholder fb (mirror), or off (fb NULL) */
static int
xg_kms_ext_add_plane(struct drm_atomic_state *state, struct intel_crtc *crtc, struct drm_framebuffer *fb,
    const struct drm_display_mode *m)
{
	struct drm_plane_state *ps = drm_atomic_get_plane_state(state, crtc->base.primary);
	int x, y, w, h, ret;

	if (IS_ERR(ps))
		return ((int)PTR_ERR(ps));
	if (fb == NULL) {
		ret = drm_atomic_set_crtc_for_plane(ps, NULL);
		drm_atomic_set_fb_for_plane(ps, NULL);
		return (ret);
	}
	ret = drm_atomic_set_crtc_for_plane(ps, &crtc->base);
	if (ret)
		return (ret);
	drm_atomic_set_fb_for_plane(ps, fb);
	xg_kms_ext_rect(fb, m, &x, &y, &w, &h);
	ps->src_x = ps->src_y = 0;
	ps->src_w = (u32)fb->width << 16;
	ps->src_h = (u32)fb->height << 16;
	ps->crtc_x = x;
	ps->crtc_y = y;
	ps->crtc_w = (u32)w;
	ps->crtc_h = (u32)h;
	return (0);
}

void xg_display_set_boot_mode(unsigned int refresh_mhz, unsigned int width, unsigned int height);
void
xg_display_set_boot_mode(unsigned int refresh_mhz, unsigned int width, unsigned int height)
{
	gXgBootReqMHz = refresh_mhz;
	gXgBootReqW = width;
	gXgBootReqH = height;
}

/* K4: the fixed mode with the preferred raster at the saved refresh, and a desktop the plane can take; else NULL */
static const struct drm_display_mode *
xg_kms_boot_pick(struct intel_connector *edp, const struct drm_display_mode *pref, unsigned int *w, unsigned int *h)
{
	const struct drm_display_mode *m;

	*w = *h = 0;
	if (gXgBootReqMHz == 0 || pref == NULL)
		return (NULL);
	if (gXgBootReqW < 640 || gXgBootReqH < 400 || gXgBootReqW > XG_KMS_PLANE_MAX_W || gXgBootReqH > XG_KMS_PLANE_MAX_H ||
	    (gXgBootReqW & 15U) != 0 || gXgBootReqW > 2U * (unsigned int)pref->hdisplay ||
	    gXgBootReqH > 2U * (unsigned int)pref->vdisplay)
		return (NULL);
	list_for_each_entry(m, &edp->panel.fixed_modes, head) {
		const unsigned int mhz = (unsigned int)drm_mode_vrefresh(m) * 1000U;

		if (m->hdisplay != pref->hdisplay || m->vdisplay != pref->vdisplay)
			continue;
		if (mhz + 1000U > gXgBootReqMHz && mhz < gXgBootReqMHz + 1000U) {
			*w = gXgBootReqW;
			*h = gXgBootReqH;
			return (m);
		}
	}
	return (NULL);
}

static unsigned int
xg_kms_boot_state(unsigned int *out13)
{
	if (xg_display_kms_level() < 3)
		return (XG_KMS_ERR_UNSUPPORTED);
	if (!READ_ONCE(gXgKmsModesReady))
		return (XG_KMS_ERR_NOT_READY);
	rmb();
	if (gXgKmsModeCurrent < 0 || gXgKmsFb == NULL)
		return (XG_KMS_ERR_NOT_FOUND);
	memset(out13, 0, XG_KMS_TIMING_BYTES);
	out13[0] = XG_KMS_BOOT_STATE_TAG;
	out13[1] = (unsigned int)gXgKmsModeCurrent;
	out13[2] = gXgKmsFb->width;
	out13[3] = gXgKmsFb->height;
	out13[4] = gXgKmsFb->pitches[0];
	out13[5] = (unsigned int)gXgKmsJoined;
	out13[6] = (unsigned int)gXgBootSaved;
	return (XG_KMS_OK);
}

static void xg_kms_check_one(struct intel_display *display, struct intel_crtc *crtc, struct intel_connector *conn,
    struct drm_framebuffer *fb, const struct drm_display_mode *mode, bool force_dsc, int max_bpc, bool commit,
    const char *tag);

static void
xg_kms_capture_fixed_modes(struct intel_display *display, struct intel_crtc *crtc, struct intel_connector *edp,
    struct drm_framebuffer *fb, const struct drm_display_mode *pref)
{
	const struct drm_display_mode *m;
	char line[160];

	gXgKmsDisplay = display;
	gXgKmsCrtc = crtc;
	gXgKmsEdp = edp;
	gXgKmsFb = fb;
	gXgKmsModeCount = 0;
	list_for_each_entry(m, &edp->panel.fixed_modes, head) {
		if (gXgKmsModeCount >= XG_KMS_MAX_FIXED_MODES)
			break;
		if (m == pref)
			gXgKmsModeCurrent = (int)gXgKmsModeCount;
		snprintf(line, sizeof(line), "kms: K3 fixed mode %u: %dx%d@%d clock %d kHz%s", gXgKmsModeCount,
		    m->hdisplay, m->vdisplay, drm_mode_vrefresh(m), m->clock, m == pref ? " (committed at boot)" : "");
		xg_disp_line(display, line);
		gXgKmsModes[gXgKmsModeCount++] = m;
	}
	snprintf(line, sizeof(line), "kms: B1 backlight present %d enabled %d level %u (min %u max %u) = %u%%",
	    edp->panel.backlight.present ? 1 : 0, edp->panel.backlight.enabled ? 1 : 0, edp->panel.backlight.level,
	    edp->panel.backlight.min, edp->panel.backlight.max, xg_kms_backlight_pct(&edp->panel));
	xg_disp_line(display, line);
}

/* fixed mode n as the 13 NVK5 words getTiming() returns for the current raster */
static unsigned int
xg_kms_fixed_mode_timing(unsigned int n, unsigned int *out13)
{
	const struct drm_display_mode *m;

	/* NOT_READY means "the boot commit is still coming": the adapter waits for it; below K2 it never comes */
	if (xg_display_kms_level() < 3)
		return (XG_KMS_ERR_UNSUPPORTED);
	if (!READ_ONCE(gXgKmsModesReady))
		return (XG_KMS_ERR_NOT_READY);
	rmb();
	if (n >= gXgKmsModeCount)
		return (XG_KMS_ERR_NOT_FOUND);
	m = gXgKmsModes[n];
	memset(out13, 0, XG_KMS_TIMING_BYTES);
	out13[0] = XG_KMS_TIMING_TAG;
	out13[1] = (unsigned int)m->clock * 1000U;
	out13[2] = m->hdisplay;
	out13[3] = m->hsync_start;
	out13[4] = m->hsync_end;
	out13[5] = m->htotal;
	out13[6] = m->vdisplay;
	out13[7] = m->vsync_start;
	out13[8] = m->vsync_end;
	out13[9] = m->vtotal;
	out13[10] = (unsigned int)(((unsigned long long)m->clock * 1000000ULL) / ((unsigned long long)m->htotal * m->vtotal));
	out13[11] = (m->flags & DRM_MODE_FLAG_PHSYNC) ? 1 : 0;
	out13[12] = (m->flags & DRM_MODE_FLAG_PVSYNC) ? 1 : 0;
	return (xg_kms_timing_ok(out13) ? XG_KMS_OK : XG_KMS_ERR_NOT_FOUND);
}

/* J1: can one pipe carry fixed mode m with a w x h desktop on its plane?  The same arithmetic i915 checks */
static int
xg_kms_needs_joiner(const struct drm_display_mode *m, unsigned int w, unsigned int h)
{
	unsigned long long rate = (unsigned long long)m->clock;

	if (m->clock > gXgKmsDisplay->cdclk.max_dotclk_freq)
		return (1);
	if (w > (unsigned int)m->hdisplay)
		rate = rate * w / m->hdisplay;		/* intel_adjusted_rate(): only downscaling raises it */
	if (h > (unsigned int)m->vdisplay)
		rate = rate * h / m->vdisplay;
	return (rate / 2 > (unsigned long long)gXgKmsDisplay->cdclk.max_cdclk_freq);
}

/* J1: after a commit, whether pipe A is joined and where i915 pointed pipe B's plane relative to pipe A's */
static void
xg_kms_update_joiner(void)
{
	const struct intel_crtc_state *cs = to_intel_crtc_state(gXgKmsCrtc->base.state);
	unsigned int a = intel_de_read(gXgKmsDisplay, _MMIO(0x7019c)) & ~0xfffU;
	unsigned int b = intel_de_read(gXgKmsDisplay, _MMIO(0x7119c)) & ~0xfffU;
	char line[160];

	gXgKmsJoined = cs->joiner_pipes != 0;
	gXgKmsJoinerDelta = gXgKmsJoined ? b - a : 0;
	if (gXgExtOn) {
		/* X1: from the committed plane states, not the registers (PLANE_SURF_1_A may hold an accel frame) */
		const struct intel_plane_state *pa = to_intel_plane_state(gXgKmsCrtc->base.primary->state);
		const struct intel_plane_state *pb = to_intel_plane_state(gXgExtCrtc->base.primary->state);

		if (gXgKmsJoined || pa->ggtt_vma == NULL || pb->ggtt_vma == NULL || !pb->uapi.visible) {
			gXgExtOn = 0;
			xg_disp_line(gXgKmsDisplay, gXgKmsJoined ? "kms: X1 mirror off: pipe B joined to pipe A" :
			    "kms: X1 mirror off: pipe B plane not pinned/visible");
		} else
			gXgExtDelta = intel_plane_ggtt_offset(pb) - intel_plane_ggtt_offset(pa);
	}
	/* X3: a commit that touched pipe B's plane put the placeholder back on PLANE_SURF_1_B: present the adapter's again */
	{
		unsigned int i;

		for (i = 0; gXgX3On && i < gXgX3NInst; i++) {	/* X4: every extended pipe */
			struct xg_x3_inst *x = &gXgX3Inst[i];
			unsigned int cur;

			const unsigned int want = READ_ONCE(x->flipsurf) ? READ_ONCE(x->flipsurf) : x->surf;	/* X5 */

			if (want == 0 || x->crtc == NULL || !to_intel_crtc_state(x->crtc->base.state)->hw.active)
				continue;
			cur = intel_de_read(gXgKmsDisplay, _MMIO(XG_PLANE_SURF_1(x->crtc->pipe))) & ~0xfffU;
			if (cur != want) {
				intel_de_write(gXgKmsDisplay, _MMIO(XG_PLANE_SURF_1(x->crtc->pipe)), want);
				x->reapplied++;
			}
		}
	}
	gXgKmsJoinerGen++;
	snprintf(line, sizeof(line), "kms: J1 joiner %s (pipes 0x%x) PLANE_SURF A 0x%x B 0x%x delta 0x%x gen %u",
	    gXgKmsJoined ? "ON" : "off", cs->joiner_pipes, a, b, gXgKmsJoinerDelta, gXgKmsJoinerGen);
	xg_disp_line(gXgKmsDisplay, line);
	if (gXgExtOn) {
		snprintf(line, sizeof(line), "kms: X1 mirror ON pipe %c PLANE_SURF B 0x%x delta 0x%x gen %u",
		    pipe_name(gXgExtCrtc->pipe), b, gXgExtDelta, gXgKmsJoinerGen);
		xg_disp_line(gXgKmsDisplay, line);
	}
	xg_kms_cursor_reapply();	/* C1: every commit puts i915's own cursor state back on the registers */
}

/* J1: what the accel needs to keep a joined pipe B on the frame it flips to (xg_kext.cpp "xgJoinerInfo") */
int
xg_display_kms_joiner_info(unsigned int *active, unsigned int *delta, unsigned int *gen)
{
	/* X1: the mirror rides the joiner path: the accel writes PLANE_SURF_1_B = frame + delta (pipe B is the mirror) */
	const int ext = !gXgKmsJoined && READ_ONCE(gXgExtOn);

	if (active != NULL)
		*active = (unsigned int)(gXgKmsJoined || ext);
	if (delta != NULL)
		*delta = ext ? gXgExtDelta : gXgKmsJoinerDelta;
	if (gen != NULL)
		*gen = gXgKmsJoinerGen;
	return (gXgKmsCommitted ? 0 : -EAGAIN);
}

/*
 * §37.28 hardware colour.  Since the AGDC answers the display pipe's colour stages (0030), CoreDisplay no longer runs its
 * full-screen GPUPass: it hands the linearization, the colour matrix and the encoding to the display pipe in each
 * transaction, as Apple's ICL driver expects (IGAccelDisplayPipe::PerformGammaTransaction / PerformCscTransaction).
 * Until now nothing applied them, so Night Shift and colour profiles had no effect.  Here they become i915's crtc
 * DEGAMMA_LUT, CTM and GAMMA_LUT, committed with the crtc only (i915 copies them to a joined pipe B).  The tables are
 * resampled to the pipe's LUT sizes.  LUT loads go through MMIO, not the DSB, which nothing else here uses yet.
 */
static u16
xg_colour_f32_q16(u32 bits)
{
	const u32 e = (bits >> 23) & 0xff;
	u64 m, v;
	int sh;

	if ((bits & 0x80000000u) || e == 0)
		return (0);
	if (e == 0xff)
		return (0xffff);
	m = (u64)((bits & 0x7fffffu) | 0x800000u) * 65535u;
	sh = 150 - (int)e;
	if (sh <= 0)
		return (0xffff);
	if (sh >= 63)
		return (0);
	v = (m + (1ull << (sh - 1))) >> sh;
	return (v > 0xffff ? 0xffff : (u16)v);
}

/* S31.32 sign-magnitude, as struct drm_color_ctm wants it */
static u64
xg_colour_f32_s3132(u32 bits)
{
	const u32 e = (bits >> 23) & 0xff;
	const u64 sign = (u64)(bits >> 31) << 63;
	u64 m, mag;
	int sh;

	if (e == 0)
		return (0);
	m = (u64)((bits & 0x7fffffu) | 0x800000u);
	sh = (int)e - 118;	/* value * 2^32 = m * 2^(e - 150 + 32) */
	if (e == 0xff || sh >= 40)
		mag = 0x7fffffffffffffffull;
	else if (sh >= 0)
		mag = m << sh;
	else if (sh > -63)
		mag = m >> -sh;
	else
		mag = 0;
	return (sign | (mag & 0x7fffffffffffffffull));
}

/* n RGB entries (float bits) resampled to size entries */
static struct drm_property_blob *
xg_colour_lut_blob(struct drm_device *dev, const u32 *rgb, unsigned int n, unsigned int size)
{
	struct drm_property_blob *blob;
	struct drm_color_lut *lut;
	unsigned int i, ch;

	if (n < 2 || size < 2)
		return (NULL);
	blob = drm_property_create_blob(dev, sizeof(*lut) * size, NULL);
	if (IS_ERR(blob))
		return (blob);
	lut = blob->data;
	for (i = 0; i < size; i++) {
		const u64 pos = (u64)i * (n - 1) * 65536u / (size - 1);
		const unsigned int j = (unsigned int)(pos >> 16) < n - 1 ? (unsigned int)(pos >> 16) : n - 2;
		const s64 f = (s64)(pos - ((u64)j << 16));
		u16 out[3];

		for (ch = 0; ch < 3; ch++) {
			const s64 a = xg_colour_f32_q16(rgb[3 * j + ch]), b = xg_colour_f32_q16(rgb[3 * (j + 1) + ch]);
			s64 v = a + (((b - a) * f) >> 16);

			out[ch] = (u16)(v < 0 ? 0 : v > 0xffff ? 0xffff : v);
		}
		lut[i].red = out[0];
		lut[i].green = out[1];
		lut[i].blue = out[2];
		lut[i].reserved = 0;
	}
	return (blob);
}

static struct drm_property_blob *
xg_colour_ctm_blob(struct drm_device *dev, const struct xg_pipe_colour *c, int *offsets)
{
	struct drm_property_blob *blob;
	struct drm_color_ctm *ctm;
	unsigned int r, k;

	blob = drm_property_create_blob(dev, sizeof(*ctm), NULL);
	if (IS_ERR(blob))
		return (blob);
	ctm = blob->data;
	*offsets = 0;
	for (r = 0; r < 3; r++) {
		for (k = 0; k < 3; k++) {
			const unsigned int rr = (c->matrix_mode & 2) ? k : r, cc = (c->matrix_mode & 2) ? r : k;
			const u32 bits = (c->matrix_mode & 1) ? c->matrix[rr * 3 + cc] : c->matrix[rr * 4 + cc];

			ctm->matrix[r * 3 + k] = xg_colour_f32_s3132(bits);
		}
		if (((c->matrix_mode & 1) ? c->matrix[9 + r] : c->matrix[r * 4 + 3]) & 0x7fffffffu)
			*offsets = 1;
	}
	return (blob);
}

int
xg_display_kms_colour(const struct xg_pipe_colour *c, unsigned int *us_out)
{
	struct intel_display *display = gXgKmsDisplay;
	struct intel_crtc *crtc = gXgKmsCrtc;
	struct drm_property_blob *pre = NULL, *ctm = NULL, *post = NULL;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct drm_crtc_state *cs;
	unsigned int dsz, gsz;
	char line[200];
	int ret, offsets = 0;
	u64 t0;

	if (c == NULL || c->version != XG_PIPE_COLOUR_VERSION || c->npre > XG_PIPE_COLOUR_MAX ||
	    c->npost > XG_PIPE_COLOUR_MAX)
		return (-EINVAL);
	if (!gXgKmsCommitted || display == NULL || crtc == NULL)
		return (-EAGAIN);
	dsz = DISPLAY_INFO(display)->color.degamma_lut_size;
	gsz = DISPLAY_INFO(display)->color.gamma_lut_size;
	if ((c->flags & XG_PIPE_COLOUR_PRE) && dsz)
		pre = xg_colour_lut_blob(display->drm, c->pre, c->npre, dsz);
	if ((c->flags & XG_PIPE_COLOUR_MATRIX))
		ctm = xg_colour_ctm_blob(display->drm, c, &offsets);
	if ((c->flags & XG_PIPE_COLOUR_POST) && gsz)
		post = xg_colour_lut_blob(display->drm, c->post, c->npost, gsz);
	if (IS_ERR(pre) || IS_ERR(ctm) || IS_ERR(post)) {
		ret = -ENOMEM;
		goto blobs;
	}
	t0 = ktime_get_ns();
	mutex_lock(&gXgKmsModeLock);
	display->params.enable_dsb = false;
	state = drm_atomic_state_alloc(display->drm);
	if (state == NULL) {
		mutex_unlock(&gXgKmsModeLock);
		ret = -ENOMEM;
		goto blobs;
	}
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
	to_intel_atomic_state(state)->internal = true;
retry:
	cs = drm_atomic_get_crtc_state(state, &crtc->base);
	if (IS_ERR(cs)) {
		ret = PTR_ERR(cs);
		goto out;
	}
	cs->color_mgmt_changed |= drm_property_replace_blob(&cs->degamma_lut, pre);
	cs->color_mgmt_changed |= drm_property_replace_blob(&cs->ctm, ctm);
	cs->color_mgmt_changed |= drm_property_replace_blob(&cs->gamma_lut, post);
	ret = cs->color_mgmt_changed ? drm_atomic_commit(state) : 0;
out:
	if (ret == -EDEADLK) {
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (ret == 0)
		xg_kms_update_joiner();
	mutex_unlock(&gXgKmsModeLock);
	if (us_out != NULL)
		*us_out = (unsigned int)((ktime_get_ns() - t0) / 1000);
	snprintf(line, sizeof(line), "kms: colour degamma %u->%u ctm %s%s gamma %u->%u: %d in %llu us",
	    pre ? c->npre : 0, pre ? dsz : 0, ctm ? "set" : "off", offsets ? " (offsets ignored)" : "",
	    post ? c->npost : 0, post ? gsz : 0, ret, (unsigned long long)((ktime_get_ns() - t0) / 1000));
	xg_disp_line(display, line);
blobs:
	if (!IS_ERR_OR_NULL(pre))
		drm_property_blob_put(pre);
	if (!IS_ERR_OR_NULL(ctm))
		drm_property_blob_put(ctm);
	if (!IS_ERR_OR_NULL(post))
		drm_property_blob_put(post);
	return (ret);
}

/*
 * K3: commit fixed mode n from the adapter's setDisplayMode.  Same rules as the K2 boot commit (DRRS off, 8 bpc, PSR
 * off, the placeholder stays on the primary plane), plus DSC forced above 60 Hz: on its own i915 drops 240 Hz to
 * 6 bpc rather than compress (§30.9).  A mode that needs the joiner is refused: the accel writes PLANE_SURF_1_A only,
 * so pipe B's half of a joined 300 Hz frame would stay on the placeholder.  Blocking, about 1 s (a full modeset, as
 * NVKMS does for every refresh change); the caller is between IOFramebuffer's mode-change notifications, so the accel
 * does not flip meanwhile.
 */
static unsigned int
xg_kms_set_mode(void *ctx, unsigned int fb_index, unsigned int mode_id)
{
	if (xg_i915_pm_is_suspended())	/* system sleep: the device is in D3 */
		return (XG_KMS_ERR_NOT_READY);
	const struct drm_display_mode *m;
	struct intel_crtc_state *cs;
	char tag[48], line[160];
	int hz;
	unsigned int rc;

	(void)ctx;
	if (!gXgKmsCommitted)
		return (XG_KMS_ERR_NOT_READY);
	if (fb_index != 0)
		return (XG_KMS_ERR_NOT_FOUND);
	if (mode_id >= gXgKmsModeCount)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	m = gXgKmsModes[mode_id];
	hz = drm_mode_vrefresh(m);
	(void)line;
	mutex_lock(&gXgKmsModeLock);
	if ((int)mode_id == gXgKmsModeCurrent) {
		mutex_unlock(&gXgKmsModeLock);
		return (XG_KMS_OK);
	}
	gXgKmsCommitted = 2;	/* set_mode in flight; the commit below sets it back to 1 */
	/* J1: join when this raster or the desktop on the plane is too much for one pipe (300 Hz, HiDPI at 240) */
	gXgKmsEdp->force_joined_pipes = xg_kms_needs_joiner(m, gXgKmsFb->width, gXgKmsFb->height) ? 2 : 0;
	snprintf(tag, sizeof(tag), "K3 %dx%d@%d/8bpc%s%s", m->hdisplay, m->vdisplay, hz, hz > 60 ? "+dsc" : "",
	    gXgKmsEdp->force_joined_pipes ? "+joiner" : "");
	xg_kms_check_one(gXgKmsDisplay, gXgKmsCrtc, gXgKmsEdp, gXgKmsFb, m, hz > 60, 8, true, tag);
	xg_kms_update_joiner();
	cs = to_intel_crtc_state(gXgKmsCrtc->base.state);
	if (gXgKmsCommitted == 1 && cs->hw.adjusted_mode.crtc_clock == m->clock) {
		gXgKmsModeCurrent = (int)mode_id;
		rc = XG_KMS_OK;
	} else {
		gXgKmsCommitted = 1;
		rc = XG_KMS_ERR_BUSY;
	}
	mutex_unlock(&gXgKmsModeLock);
	return (rc);
}

/* B1: the panel's backlight, as a percent of its own min..max */
static unsigned int
xg_kms_backlight_pct(const struct intel_panel *panel)
{
	u32 min = panel->backlight.min, max = panel->backlight.max, level = panel->backlight.level;

	if (max <= min)
		return (0);
	if (level <= min)
		return (0);
	return ((unsigned int)(((u64)(level - min) * 100 + (max - min) / 2) / (max - min)));
}

static unsigned int
xg_kms_backlight(void *ctx, int set_percent, unsigned int *percent_out)
{
	if (xg_i915_pm_is_suspended())	/* system sleep: the device is in D3 */
		return (XG_KMS_ERR_NOT_READY);
	struct intel_connector *conn = gXgKmsEdp;
	struct drm_device *dev;
	struct intel_panel *panel;
	char line[160];

	(void)ctx;
	if (!READ_ONCE(gXgKmsModesReady) || conn == NULL)
		return (XG_KMS_ERR_NOT_READY);
	panel = &conn->panel;
	if (!panel->backlight.present)
		return (XG_KMS_ERR_UNSUPPORTED);
	dev = conn->base.dev;
	drm_modeset_lock(&dev->mode_config.connection_mutex, NULL);
	/*
	 * 55 (sleep-blank): XG_KMS_BACKLIGHT_OFF (-3) turns the backlight dark now -- PWM duty 0, level and the enable bit
	 * kept, so the next brightness (or i915's own enable at resume) lights it again at the saved level.  Used by
	 * XeGfxDisplay at display-off / sleep entry; intel_backlight_set_acpi() never goes below the panel minimum.
	 */
	if (set_percent == -3) {
		if (panel->backlight.enabled && conn->base.state != NULL && conn->base.state->crtc != NULL) {
			mutex_lock(&to_i915(dev)->display.backlight.lock);
			intel_backlight_set_pwm_level(conn->base.state, intel_backlight_invert_pwm_level(conn, 0));
			mutex_unlock(&to_i915(dev)->display.backlight.lock);
			gXgBlDark = 1;
			pr_info("XEGFX_DISP: kms: B3 backlight dark (PWM 0, level %u kept)\n", panel->backlight.level);
		}
		if (percent_out != NULL)
			*percent_out = gXgBlDark ? 0 : xg_kms_backlight_pct(panel);
		drm_modeset_unlock(&dev->mode_config.connection_mutex);
		return (XG_KMS_OK);
	}
	if (set_percent >= 0) {
		if (set_percent > 100)
			set_percent = 100;
		/* HP: macOS re-sends the same brightness at every AC/battery switch; skip the PWM rewrite when unchanged */
		if (panel->backlight.enabled && !gXgBlDark && (unsigned int)set_percent == xg_kms_backlight_pct(panel))
			set_percent = -2;
		else {
			intel_backlight_set_acpi(conn->base.state, (u32)set_percent, 100);
			gXgBlDark = 0;
		}
	}
	if (percent_out != NULL)
		*percent_out = xg_kms_backlight_pct(panel);
	if (set_percent >= 0) {
		snprintf(line, sizeof(line), "kms: B1 backlight %d%% -> level %u (min %u max %u, enabled %d)", set_percent,
		    panel->backlight.level, panel->backlight.min, panel->backlight.max, panel->backlight.enabled ? 1 : 0);
		pr_info("XEGFX_DISP: %s\n", line);
	}
	drm_modeset_unlock(&dev->mode_config.connection_mutex);
	return (XG_KMS_OK);
}

/*
 * E3: the adapter's vblank thread sleeps here instead of on a free-running timer.  A vblank reference per call keeps
 * the pipe's vblank interrupt on while the adapter keeps asking (i915 disables it at the first vblank with no
 * reference, vblank_disable_immediate); drm_handle_vblank() wakes the queue at every vblank, and drm_crtc_vblank_off()
 * at a modeset wakes it too and fails the next get until the pipe is back.
 */
static unsigned int
xg_kms_wait_vblank(void *ctx, unsigned long long last, unsigned int timeout_us, unsigned long long *count_out,
    unsigned long long *age_ns_out)
{
	if (xg_i915_pm_is_suspended())	/* system sleep: the device is in D3 */
		return (XG_KMS_ERR_NOT_READY);
	struct drm_crtc *crtc;
	struct drm_vblank_crtc *vb;
	ktime_t t;
	s64 age;
	u64 c;

	(void)ctx;
	if (count_out == NULL || age_ns_out == NULL || timeout_us == 0 || timeout_us > 1000000U)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	if (!READ_ONCE(gXgKmsModesReady) || gXgKmsCrtc == NULL)
		return (XG_KMS_ERR_NOT_READY);
	crtc = &gXgKmsCrtc->base;
	if (drm_crtc_vblank_get(crtc) != 0)
		return (XG_KMS_ERR_BUSY);
	vb = drm_crtc_vblank_crtc(crtc);
	(void)wait_event_timeout(vb->queue, drm_crtc_vblank_count(crtc) != last || !READ_ONCE(vb->enabled),
	    usecs_to_jiffies(timeout_us));
	c = drm_crtc_vblank_count_and_time(crtc, &t);
	drm_crtc_vblank_put(crtc);
	age = ktime_to_ns(ktime_sub(ktime_get(), t));
	*count_out = c;
	*age_ns_out = age > 0 ? (unsigned long long)age : 0;
	return (c != last ? XG_KMS_OK : XG_KMS_ERR_BUSY);
}

/* one plane-only commit: fb on the primary plane, its whole size as the source, the current raster as the target */
static int
xg_kms_plane_commit(struct drm_framebuffer *fb)
{
	struct intel_display *display = gXgKmsDisplay;
	struct intel_crtc *crtc = gXgKmsCrtc;
	struct drm_plane *primary = crtc->base.primary;
	const struct drm_display_mode *mode = &crtc->base.state->mode;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct drm_plane_state *ps;
	int ext = gXgExtOn ? 1 : 0;	/* X1: 1 = pipe B mirrors fb, 2 = retry with pipe B's plane off */
	int ret;

	state = drm_atomic_state_alloc(display->drm);
	if (state == NULL)
		return (-ENOMEM);
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
	to_intel_atomic_state(state)->internal = true;
retry:
	if (ext != 0) {
		ret = xg_kms_ext_add_plane(state, gXgExtCrtc, ext == 1 ? fb : NULL, &gXgExtCrtc->base.state->mode);
		if (ret)
			goto out;
	}
	ps = drm_atomic_get_plane_state(state, primary);
	if (IS_ERR(ps)) {
		ret = PTR_ERR(ps);
		goto out;
	}
	ret = drm_atomic_set_crtc_for_plane(ps, &crtc->base);
	if (ret)
		goto out;
	drm_atomic_set_fb_for_plane(ps, fb);
	ps->src_x = ps->src_y = 0;
	ps->src_w = (u32)fb->width << 16;
	ps->src_h = (u32)fb->height << 16;
	ps->crtc_x = ps->crtc_y = 0;
	ps->crtc_w = mode->hdisplay;
	ps->crtc_h = mode->vdisplay;
	ret = drm_atomic_commit(state);
out:
	if (ret == -EDEADLK) {
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (ret != 0 && ext == 1) {
		/* X1: pipe B refused this desktop (scaler limits, bandwidth): keep pipe A, turn the mirror's plane off */
		char line[128];

		snprintf(line, sizeof(line), "kms: X1 mirror plane %ux%u refused (%d); pipe B plane off", fb->width,
		    fb->height, ret);
		xg_disp_line(display, line);
		drm_atomic_state_clear(state);
		ext = 2;
		goto retry;
	}
	if (ret == 0 && ext == 2) {
		gXgExtOn = 0;
		xg_disp_line(display, "kms: X1 mirror off");
	}
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return (ret);
}

/*
 * A1: a scaled desktop.  The adapter's scanout and WindowServer's frames are width x height at `pitch`; the plane
 * reads them at that size (the accel still writes only PLANE_SURF, and refuses a frame whose pitch is not the plane's
 * stride) and the plane scaler stretches or shrinks them onto the raster.  No modeset: the pipe and the link stay.
 */
static unsigned int
xg_kms_set_plane(void *ctx, unsigned int width, unsigned int height, unsigned int pitch)
{
	if (xg_i915_pm_is_suspended())	/* system sleep: the device is in D3 */
		return (XG_KMS_ERR_NOT_READY);
	struct drm_mode_fb_cmd2 cmd = {};
	struct drm_framebuffer *fb;
	char line[160];
	u64 t0;
	int ret;

	(void)ctx;
	if (!gXgKmsCommitted || gXgKmsObj == NULL || gXgKmsFb == NULL)
		return (XG_KMS_ERR_NOT_READY);
	if (width < 320 || height < 200 || width > XG_KMS_PLANE_MAX_W || height > XG_KMS_PLANE_MAX_H ||
	    pitch < width * 4U || (pitch & 63U) != 0 || (unsigned long long)pitch * height >
	    (unsigned long long)XG_KMS_PLANE_MAX_W * 4U * XG_KMS_PLANE_MAX_H)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	mutex_lock(&gXgKmsModeLock);
	if (gXgKmsFb->width == width && gXgKmsFb->height == height && gXgKmsFb->pitches[0] == pitch &&
	    gXgKmsFb->modifier == DRM_FORMAT_MOD_LINEAR) {
		mutex_unlock(&gXgKmsModeLock);
		return (XG_KMS_OK);
	}
	cmd.width = width;
	cmd.height = height;
	cmd.pixel_format = DRM_FORMAT_XRGB8888;
	cmd.pitches[0] = pitch;
	fb = intel_framebuffer_create(intel_bo_to_drm_bo(gXgKmsObj), &cmd);
	if (IS_ERR(fb)) {
		mutex_unlock(&gXgKmsModeLock);
		snprintf(line, sizeof(line), "kms: A1 setPlane %ux%u pitch %u: framebuffer create failed (%ld)", width, height,
		    pitch, PTR_ERR(fb));
		xg_disp_line(gXgKmsDisplay, line);
		return (XG_KMS_ERR_BAD_ARGUMENT);
	}
	t0 = ktime_get_ns();
	{
		/*
		 * J1: a desktop one pipe cannot carry needs the joiner, and taking the joiner on or off is a modeset --
		 * the same fixed mode again, with the new placeholder on the plane.  Otherwise a plane-only commit.
		 */
		const struct drm_display_mode *m = gXgKmsModeCurrent >= 0 ? gXgKmsModes[gXgKmsModeCurrent] : NULL;
		int join = m != NULL && xg_kms_needs_joiner(m, width, height);

		if (m != NULL && join != gXgKmsJoined) {
			char tag[48];
			int hz = drm_mode_vrefresh(m);

			gXgKmsEdp->force_joined_pipes = join ? 2 : 0;
			snprintf(tag, sizeof(tag), "J1 %dx%d@%d desktop %ux%u%s", m->hdisplay, m->vdisplay, hz, width, height,
			    join ? "+joiner" : "");
			gXgKmsLastCommitRet = -EINVAL;
			xg_kms_check_one(gXgKmsDisplay, gXgKmsCrtc, gXgKmsEdp, fb, m, hz > 60, 8, true, tag);
			ret = gXgKmsLastCommitRet;
		} else
			ret = xg_kms_plane_commit(fb);
		if (ret == 0)
			xg_kms_update_joiner();
	}
	snprintf(line, sizeof(line), "kms: A1 setPlane %ux%u pitch %u -> raster %dx%d: %d in %llu us", width, height, pitch,
	    gXgKmsCrtc->base.state->mode.hdisplay, gXgKmsCrtc->base.state->mode.vdisplay, ret,
	    (unsigned long long)((ktime_get_ns() - t0) / 1000));
	xg_disp_line(gXgKmsDisplay, line);
	drm_framebuffer_put(fb);	/* on success the committed plane state holds its own reference */
	if (ret == 0)
		gXgKmsFb = fb;
	mutex_unlock(&gXgKmsModeLock);
	return (ret == 0 ? XG_KMS_OK : XG_KMS_ERR_UNSUPPORTED);
}

/*
 * §32.16 Tile4 scanout: the plane's layout, Tile4 (1) or linear (0).  WindowServer's frames are drawn Tile4 into their
 * own pages (a linear render target costs 8-13x the GPU time) and the accel flips them as before, writing only
 * PLANE_SURF; i915 must then scan the plane as Tile4.  This re-commits the placeholder at the same size and pitch with
 * the other modifier -- plane-only, no modeset, the joiner state stays -- so i915 programs PLANE_CTL's tiling, the
 * stride in tile units and pipe B's offset, and the joiner delta is re-read.  With DPT off (enable_dpt=0, set at boot)
 * a Tile4 plane reads the GGTT directly, as the accel's slots need.  want < 0 only reports; *cur gets the layout.
 * Called by the accel's flip worker (thread context, sleeps) when a frame's layout differs from the plane's.
 */
/*
 * §37.14 (docs/37-RENDER-COMPRESSION.md): a third layout, 2 = Tile4 with render compression
 * (I915_FORMAT_MOD_4_TILED_MTL_RC_CCS: plane 0 the Tile4 main surface, plane 1 the packed CCS at ccs_off with
 * ccs_pitch bytes per row -- main pitch / 8, one 64-byte block per four tiles across and 32 rows down).  The accel's
 * flips then point PLANE_SURF at the plugin's compressed images, which have the CCS at the same offset, so the
 * PLANE_AUX_DIST i915 programs here holds for every one of them.  The boot placeholder has no room for a CCS, so this
 * layout commits its own, made on first use (zero CCS = uncompressed) and grown if a larger one is asked for.
 */
static struct drm_i915_gem_object *gXgKmsCcsObj;	/* our reference; the committed fb holds its own */
static u64 gXgKmsCcsObjBytes;

static int
xg_kms_layout_of(const struct drm_framebuffer *fb)
{
	if (fb->modifier == I915_FORMAT_MOD_4_TILED_MTL_RC_CCS)
		return (2);
	return (fb->modifier == I915_FORMAT_MOD_4_TILED ? 1 : 0);
}

int xg_display_kms_plane_layout2(int want, int *cur, unsigned int ccs_off, unsigned int ccs_pitch);
int
xg_display_kms_plane_layout2(int want, int *cur, unsigned int ccs_off, unsigned int ccs_pitch)
{
	struct drm_mode_fb_cmd2 cmd = {};
	struct drm_framebuffer *fb, *old;
	struct drm_i915_gem_object *obj;
	char line[200];
	u64 t0, mod;
	int ret;

	if (!gXgKmsCommitted || gXgKmsObj == NULL || gXgKmsFb == NULL)
		return (-EAGAIN);
	mutex_lock(&gXgKmsModeLock);
	old = gXgKmsFb;
	if (want < 0 || (want == xg_kms_layout_of(old) &&
	    (want != 2 || (old->offsets[1] == ccs_off && old->pitches[1] == ccs_pitch)))) {
		if (cur != NULL)
			*cur = xg_kms_layout_of(old);
		mutex_unlock(&gXgKmsModeLock);
		return (0);
	}
	mod = want == 2 ? I915_FORMAT_MOD_4_TILED_MTL_RC_CCS : want ? I915_FORMAT_MOD_4_TILED : DRM_FORMAT_MOD_LINEAR;
	if (want && (old->pitches[0] % 128U) != 0) {	/* Tile4 rows are 128 bytes wide */
		mutex_unlock(&gXgKmsModeLock);
		return (-EINVAL);
	}
	cmd.width = old->width;
	cmd.height = old->height;
	cmd.pixel_format = DRM_FORMAT_XRGB8888;
	cmd.pitches[0] = old->pitches[0];
	cmd.flags = DRM_MODE_FB_MODIFIERS;
	cmd.modifier[0] = mod;
	obj = gXgKmsObj;
	if (want == 2) {
		const u64 need = PAGE_ALIGN((u64)ccs_off + (u64)ccs_pitch * DIV_ROUND_UP(cmd.height, 32U));

		if (ccs_pitch != DIV_ROUND_UP(cmd.pitches[0], 4U * 128U) * 64U || (ccs_off % 4096U) != 0 ||
		    ccs_off < (u64)cmd.pitches[0] * cmd.height) {
			mutex_unlock(&gXgKmsModeLock);
			snprintf(line, sizeof(line), "kms: RC CCS layout refused: ccs at %u pitch %u for %ux%u pitch %u",
			    ccs_off, ccs_pitch, cmd.width, cmd.height, cmd.pitches[0]);
			xg_disp_line(gXgKmsDisplay, line);
			return (-EINVAL);
		}
		if (gXgKmsCcsObj == NULL || gXgKmsCcsObjBytes < need) {
			struct drm_i915_gem_object *n = i915_gem_object_create_shmem(to_i915(gXgKmsFb->dev), need);

			if (IS_ERR(n)) {
				mutex_unlock(&gXgKmsModeLock);
				xg_disp_line(gXgKmsDisplay, "kms: RC CCS layout: placeholder object failed");
				return ((int)PTR_ERR(n));
			}
			if (gXgKmsCcsObj != NULL)
				i915_gem_object_put(gXgKmsCcsObj);	/* a committed fb over it keeps its own reference */
			gXgKmsCcsObj = n;
			gXgKmsCcsObjBytes = need;
		}
		obj = gXgKmsCcsObj;
		cmd.offsets[1] = ccs_off;
		cmd.pitches[1] = ccs_pitch;
		cmd.modifier[1] = mod;
		cmd.handles[1] = cmd.handles[0];
	}
	fb = intel_framebuffer_create(intel_bo_to_drm_bo(obj), &cmd);
	if (IS_ERR(fb)) {
		mutex_unlock(&gXgKmsModeLock);
		snprintf(line, sizeof(line), "kms: layout %d: framebuffer create failed (%ld)", want, PTR_ERR(fb));
		xg_disp_line(gXgKmsDisplay, line);
		return ((int)PTR_ERR(fb));
	}
	t0 = ktime_get_ns();
	ret = xg_kms_plane_commit(fb);
	if (ret == 0)
		xg_kms_update_joiner();
	snprintf(line, sizeof(line), "kms: layout %s %ux%u pitch %u%s: %d in %llu us",
	    want == 2 ? "Tile4 RC CCS" : want ? "Tile4" : "linear", cmd.width, cmd.height, cmd.pitches[0],
	    want == 2 ? " (ccs offset/pitch set)" : "", ret, (unsigned long long)((ktime_get_ns() - t0) / 1000));
	xg_disp_line(gXgKmsDisplay, line);
	drm_framebuffer_put(fb);	/* on success the committed plane state holds its own reference */
	if (ret == 0)
		gXgKmsFb = fb;
	if (cur != NULL)
		*cur = xg_kms_layout_of(gXgKmsFb);
	mutex_unlock(&gXgKmsModeLock);
	return (ret);
}

/* §32.16: the two-layout entry point the accel has always called (1 = Tile4, 0 = linear) */
int xg_display_kms_plane_layout(int want, int *cur);
int
xg_display_kms_plane_layout(int want, int *cur)
{
	return (xg_display_kms_plane_layout2(want < 0 ? -1 : want != 0, cur, 0, 0));
}

/*
 * C1 hardware cursor (native-display docs/32-FRAME-RATE.md §32.18).  Without one WindowServer draws the pointer into
 * every 3840x2400 composite, so it moves only as often as a whole frame completes.  The cursor plane is i915's, but
 * i915 moves it with a full atomic commit while the pipe is joined (intel_legacy_cursor_update has no joiner fast
 * path), far too slow per mouse event.  So i915 enables the plane once -- a 128x128 ARGB framebuffer straddling the
 * joiner seam, which makes it allocate DDB and watermarks for the cursor on both pipes -- and from then on the cursor
 * is ours on the registers, as PLANE_SURF is the accel's: CUR_BASE points at our own contiguous WC buffer (GGTT-mapped
 * like a KAPI scanout buffer), CUR_POS/CUR_CTL are written per pipe, CUR_BASE last (the arming write).  Every commit
 * re-applies them (xg_kms_update_joiner).  The plane is not scaled, so the image is scaled here to the raster, and
 * positions come in desktop pixels (what IOFramebuffer hands the adapter, hot spot already taken off) and are scaled
 * the same way.  KAPI reserved[6] cursorImage(ctx, argb, w, h, pitch bytes): straight-alpha ARGB, w = 0 hides it;
 * reserved[7] cursorMove(ctx, x, y, visible).  Thread context; cursorMove only writes registers.
 */
#define XG_CUR_DIM	128U
#define XG_CUR_BYTES	(XG_CUR_DIM * XG_CUR_DIM * 4U)
static DEFINE_SPINLOCK(gXgCurLock);
static xg_vm_xmem_t		 gXgCurMem;
static unsigned int		*gXgCurKva;
static unsigned long long	 gXgCurGgtt;
static struct drm_framebuffer	*gXgCurFb;	/* i915's placeholder: the committed cursor plane state holds it */
static int			 gXgCurOn;	/* the plane is enabled by i915 and our buffer is mapped */
static unsigned int		 gXgCurCtl[2];	/* CUR_CTL as i915 programmed it for pipes A and B */
static int			 gXgCurX, gXgCurY, gXgCurVis, gXgCurHave;	/* raster pixels */
static unsigned long long	 gXgCurMoves, gXgCurImages;

#define XG_CUR_CTL(p)	_MMIO(0x70080 + 0x1000 * (p))
#define XG_CUR_BASE(p)	_MMIO(0x70084 + 0x1000 * (p))
#define XG_CUR_POS(p)	_MMIO(0x70088 + 0x1000 * (p))

/* the cursor registers from our state, both halves when joined; under gXgCurLock */
static void
xg_kms_cursor_write_locked(void)
{
	const struct drm_display_mode *mode;
	int pipes, pw, ph, p;

	if (!gXgCurOn || gXgKmsCrtc == NULL)
		return;
	mode = &gXgKmsCrtc->base.state->mode;
	pipes = gXgKmsJoined ? 2 : 1;
	pw = mode->hdisplay / pipes;
	ph = mode->vdisplay;
	for (p = 0; p < pipes; p++) {
		const int x = gXgCurX - p * pw, y = gXgCurY;
		const int on = gXgCurVis && gXgCurHave && x < pw && x + (int)XG_CUR_DIM > 0 && y < ph &&
		    y + (int)XG_CUR_DIM > 0;
		const unsigned int pos = (y < 0 ? (1U << 31) | ((unsigned int)-y << 16) : (unsigned int)y << 16) |
		    (x < 0 ? (1U << 15) | (unsigned int)-x : (unsigned int)x);

		intel_de_write_fw(gXgKmsDisplay, XG_CUR_CTL(p), on ? gXgCurCtl[p] : 0);
		intel_de_write_fw(gXgKmsDisplay, XG_CUR_POS(p), pos);
		intel_de_write_fw(gXgKmsDisplay, XG_CUR_BASE(p), (unsigned int)gXgCurGgtt);
	}
}

void
xg_kms_cursor_reapply(void)
{
	unsigned long fl;
	int p;

	spin_lock_irqsave(&gXgCurLock, fl);
	/* right after a commit the registers hold i915's state: a pipe that joined since has its CUR_CTL now */
	for (p = 0; gXgCurOn && p < (gXgKmsJoined ? 2 : 1); p++) {
		const unsigned int c = intel_de_read(gXgKmsDisplay, XG_CUR_CTL(p));

		if (c != 0)
			gXgCurCtl[p] = c;
	}
	xg_kms_cursor_write_locked();
	spin_unlock_irqrestore(&gXgCurLock, fl);
}

/* commit i915's cursor plane once with a placeholder straddling the seam, then take the registers over */
static int
xg_kms_cursor_enable(void)
{
	struct intel_display *display = gXgKmsDisplay;
	struct intel_crtc *crtc = gXgKmsCrtc;
	struct drm_i915_private *i915 = to_i915(display->drm);
	struct drm_mode_fb_cmd2 cmd = {};
	struct drm_i915_gem_object *obj;
	struct drm_framebuffer *fb;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct drm_plane_state *ps;
	const struct drm_display_mode *mode;
	unsigned long long pa = 0;
	void *kva = NULL;
	u64 t0 = ktime_get_ns();
	char line[160];
	int ret;

	if (gXgCurMem == NULL) {
		gXgCurMem = xg_vm_x_alloc(XG_CUR_BYTES, 0x00000000fffff000ULL, XG_VM_CACHE_WC, &kva, &pa);
		if (gXgCurMem == NULL || kva == NULL || pa == 0 || pa + XG_CUR_BYTES > 0x100000000ULL ||
		    xg_scanout_ggtt_map(XG_CUR_BYTES, pa, &gXgCurGgtt) != 0) {
			if (gXgCurMem != NULL)
				xg_vm_x_release(gXgCurMem);
			gXgCurMem = NULL;
			xg_disp_line(display, "kms: C1 cursor: no contiguous buffer below 4 GiB, or no GGTT range");
			return (-ENOMEM);
		}
		gXgCurKva = kva;
		memset(gXgCurKva, 0, XG_CUR_BYTES);
		xg_vm_x_flush(gXgCurKva, XG_CUR_BYTES);
	}
	obj = i915_gem_object_create_shmem(i915, XG_CUR_BYTES);
	if (IS_ERR(obj))
		return ((int)PTR_ERR(obj));
	cmd.width = cmd.height = XG_CUR_DIM;
	cmd.pixel_format = DRM_FORMAT_ARGB8888;
	cmd.pitches[0] = XG_CUR_DIM * 4U;
	fb = intel_framebuffer_create(intel_bo_to_drm_bo(obj), &cmd);
	i915_gem_object_put(obj);	/* the framebuffer holds its own reference */
	if (IS_ERR(fb))
		return ((int)PTR_ERR(fb));
	mode = &crtc->base.state->mode;
	state = drm_atomic_state_alloc(display->drm);
	if (state == NULL) {
		drm_framebuffer_put(fb);
		return (-ENOMEM);
	}
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
	to_intel_atomic_state(state)->internal = true;
	if (!gXgKmsJoined)
		state->legacy_cursor_update = true;
retry:
	ps = drm_atomic_get_plane_state(state, crtc->base.cursor);
	if (IS_ERR(ps)) {
		ret = PTR_ERR(ps);
		goto out;
	}
	ret = drm_atomic_set_crtc_for_plane(ps, &crtc->base);
	if (ret)
		goto out;
	drm_atomic_set_fb_for_plane(ps, fb);
	ps->src_x = ps->src_y = 0;
	ps->src_w = ps->src_h = XG_CUR_DIM << 16;
	ps->crtc_x = mode->hdisplay / 2 - (int)XG_CUR_DIM / 2;	/* across the seam: both joined pipes get it */
	ps->crtc_y = 0;
	ps->crtc_w = ps->crtc_h = XG_CUR_DIM;
	ret = drm_atomic_commit(state);
out:
	if (ret == -EDEADLK) {
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (ret == 0) {
		gXgCurFb = fb;
		gXgCurCtl[0] = intel_de_read(display, XG_CUR_CTL(0));
		gXgCurCtl[1] = gXgKmsJoined ? intel_de_read(display, XG_CUR_CTL(1)) : 0;
	}
	drm_framebuffer_put(fb);	/* on success the committed plane state holds its own reference */
	snprintf(line, sizeof(line), "kms: C1 cursor plane %s: %d in %llu us, CUR_CTL A 0x%x B 0x%x, our buffer at GGTT 0x%llx",
	    ret == 0 ? "enabled" : "refused", ret,
	    (unsigned long long)((ktime_get_ns() - t0) / 1000),
	    gXgCurCtl[0], gXgCurCtl[1], gXgCurGgtt);
	xg_disp_line(display, line);
	if (ret == 0 && (gXgCurCtl[0] == 0 || (gXgKmsJoined && gXgCurCtl[1] == 0)))
		ret = -ENODEV;	/* i915 did not turn it on where we need it */
	return (ret);
}

/* the desktop-to-raster scale as a 16.16 fraction (the plane scaler's: the cursor plane is not scaled) */
static unsigned int
xg_kms_cursor_scale_x(void)
{
	return ((unsigned int)(((unsigned long long)gXgKmsCrtc->base.state->mode.hdisplay << 16) / gXgKmsFb->width));
}
static unsigned int
xg_kms_cursor_scale_y(void)
{
	return ((unsigned int)(((unsigned long long)gXgKmsCrtc->base.state->mode.vdisplay << 16) / gXgKmsFb->height));
}

static unsigned int
xg_kms_cursor_image(void *ctx, const unsigned int *argb, unsigned int width, unsigned int height, unsigned int pitch)
{
	if (xg_i915_pm_is_suspended())	/* system sleep: the device is in D3 */
		return (XG_KMS_ERR_NOT_READY);
	unsigned int sx, sy, ow, oh, ox, oy;
	unsigned long fl;
	unsigned int *buf;

	(void)ctx;
	if (!gXgKmsCommitted || gXgKmsFb == NULL || gXgKmsCrtc == NULL)
		return (XG_KMS_ERR_NOT_READY);
	if (width == 0 || argb == NULL) {
		spin_lock_irqsave(&gXgCurLock, fl);
		gXgCurHave = 0;
		xg_kms_cursor_write_locked();
		spin_unlock_irqrestore(&gXgCurLock, fl);
		return (XG_KMS_OK);
	}
	if (height == 0 || width > 512 || height > 512 || pitch < width * 4U)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	/* X1: the cursor plane is pipe A's only; mirrored, WindowServer draws the pointer into the frame (both pipes) */
	if (READ_ONCE(gXgExtOn) && !gXgCurOn)
		return (XG_KMS_ERR_UNSUPPORTED);
	sx = xg_kms_cursor_scale_x();
	sy = xg_kms_cursor_scale_y();
	ow = (unsigned int)(((unsigned long long)width * sx + 0xffffU) >> 16);
	oh = (unsigned int)(((unsigned long long)height * sy + 0xffffU) >> 16);
	if (ow == 0 || oh == 0 || ow > XG_CUR_DIM || oh > XG_CUR_DIM)
		return (XG_KMS_ERR_UNSUPPORTED);	/* WindowServer draws this one itself */
	mutex_lock(&gXgKmsModeLock);
	if (!gXgCurOn) {
		int ret = xg_kms_cursor_enable();

		if (ret != 0) {
			mutex_unlock(&gXgKmsModeLock);
			return (XG_KMS_ERR_UNSUPPORTED);
		}
		gXgCurOn = 1;
	}
	mutex_unlock(&gXgKmsModeLock);
	/*
	 * Bilinear, premultiplied: each raster pixel samples the desktop image at its centre.  Written straight into
	 * the buffer the plane scans (one frame may show half of the old shape at a shape change).
	 */
	buf = gXgCurKva;
	for (oy = 0; oy < XG_CUR_DIM; oy++) {
		for (ox = 0; ox < XG_CUR_DIM; ox++) {
			unsigned int out = 0;

			if (ox < ow && oy < oh) {
				/* source position of this pixel's centre, 16.16 */
				const long long fx = ((((long long)ox << 16) + 0x8000) << 16) / sx - 0x8000;
				const long long fy = ((((long long)oy << 16) + 0x8000) << 16) / sy - 0x8000;
				const int x0 = fx < 0 ? 0 : (int)(fx >> 16), y0 = fy < 0 ? 0 : (int)(fy >> 16);
				const int x1 = x0 + 1 < (int)width ? x0 + 1 : x0, y1 = y0 + 1 < (int)height ? y0 + 1 : y0;
				const unsigned int wx = fx < 0 ? 0 : (unsigned int)(fx & 0xffff), wy = fy < 0 ? 0 : (unsigned int)(fy & 0xffff);
				unsigned long long acc[4] = { 0, 0, 0, 0 };
				int k, c;

				for (k = 0; k < 4; k++) {
					const int xx = (k & 1) ? x1 : x0, yy = (k & 2) ? y1 : y0;
					const unsigned int p = (xx < (int)width && yy < (int)height) ?
					    *(const unsigned int *)((const char *)argb + (size_t)yy * pitch + (size_t)xx * 4U) : 0;
					const unsigned int a = p >> 24;
					const unsigned long long w = (unsigned long long)((k & 1) ? wx : 0x10000U - wx) *
					    ((k & 2) ? wy : 0x10000U - wy);

					acc[3] += w * a;
					acc[2] += w * ((((p >> 16) & 255U) * a + 127U) / 255U);
					acc[1] += w * ((((p >> 8) & 255U) * a + 127U) / 255U);
					acc[0] += w * (((p & 255U) * a + 127U) / 255U);
				}
				for (c = 0; c < 4; c++) {
					unsigned long long v = (acc[c] + (1ULL << 31)) >> 32;

					out |= (unsigned int)(v > 255 ? 255 : v) << (8 * c);
				}
			}
			buf[oy * XG_CUR_DIM + ox] = out;
		}
	}
	xg_vm_x_flush(buf, XG_CUR_BYTES);
	__sync_synchronize();
	spin_lock_irqsave(&gXgCurLock, fl);
	gXgCurHave = 1;
	gXgCurImages++;
	xg_kms_cursor_write_locked();
	spin_unlock_irqrestore(&gXgCurLock, fl);
	return (XG_KMS_OK);
}

static unsigned int
xg_kms_cursor_move(void *ctx, int x, int y, unsigned int visible)
{
	if (xg_i915_pm_is_suspended())	/* system sleep: the device is in D3 */
		return (XG_KMS_ERR_NOT_READY);
	unsigned long fl;

	(void)ctx;
	if (!gXgCurOn || gXgKmsFb == NULL || gXgKmsCrtc == NULL)
		return (XG_KMS_ERR_NOT_READY);
	spin_lock_irqsave(&gXgCurLock, fl);
	gXgCurX = (int)(((long long)x * (long long)xg_kms_cursor_scale_x()) >> 16);
	gXgCurY = (int)(((long long)y * (long long)xg_kms_cursor_scale_y()) >> 16);
	gXgCurVis = visible != 0;
	gXgCurMoves++;
	xg_kms_cursor_write_locked();
	spin_unlock_irqrestore(&gXgCurLock, fl);
	return (XG_KMS_OK);
}

static void
xg_kms_check_one(struct intel_display *display, struct intel_crtc *crtc, struct intel_connector *conn,
    struct drm_framebuffer *fb, const struct drm_display_mode *mode, bool force_dsc, int max_bpc, bool commit,
    const char *tag)
{
	struct intel_dp *dp = enc_to_intel_dp(intel_attached_encoder(conn));
	struct intel_plane *primary = to_intel_plane(crtc->base.primary);
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct intel_crtc_state *cs;
	struct intel_encoder *encoder;
	bool saved_force_dsc = dp->force_dsc_en;
	int fastset_ok = -1;
	char line[320];
	int ret;

	state = drm_atomic_state_alloc(display->drm);
	if (state == NULL)
		return;
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
	to_intel_atomic_state(state)->internal = true;
	dp->force_dsc_en = force_dsc;
retry:
	cs = intel_atomic_get_crtc_state(state, crtc);
	if (IS_ERR(cs)) {
		ret = PTR_ERR(cs);
		goto out;
	}
	ret = drm_atomic_add_affected_planes(state, &crtc->base);
	if (ret)
		goto out;
	if (mode == NULL) {
		cs->uapi.color_mgmt_changed = true;	/* as intel_initial_commit() */
		for_each_intel_encoder_mask(display->drm, encoder, cs->uapi.encoder_mask) {
			if (encoder->initial_fastset_check == NULL)
				continue;
			fastset_ok = encoder->initial_fastset_check(encoder, cs) ? 1 : 0;
			if (!fastset_ok && (ret = drm_atomic_add_affected_connectors(state, &crtc->base)) != 0)
				goto out;
		}
	} else {
		struct drm_connector_state *cn = drm_atomic_get_connector_state(state, &conn->base);

		if (IS_ERR(cn)) {
			ret = PTR_ERR(cn);
			goto out;
		}
		ret = drm_atomic_set_crtc_for_connector(cn, &crtc->base);
		if (ret == 0)
			ret = drm_atomic_set_mode_for_crtc(&cs->uapi, mode);
		if (ret)
			goto out;
		if (max_bpc > 0)
			cn->max_requested_bpc = max_bpc;
		cs->uapi.active = true;
		/*
		 * Always a full modeset.  J1 commits the same raster with the joiner turned on or off; DRM sees an equal
		 * mode, leaves mode_changed clear, and i915 then keeps the old pipe config and refuses the plane (-EINVAL
		 * in ~25 us: a 3840x2400 desktop on one 240 Hz pipe).
		 */
		cs->uapi.mode_changed = true;
	}
	if (fb != NULL) {
		struct drm_plane_state *ps = drm_atomic_get_plane_state(state, &primary->base);
		int w = mode != NULL ? mode->hdisplay : fb->width, h = mode != NULL ? mode->vdisplay : fb->height;

		if (IS_ERR(ps)) {
			ret = PTR_ERR(ps);
			goto out;
		}
		ret = drm_atomic_set_crtc_for_plane(ps, &crtc->base);
		if (ret)
			goto out;
		drm_atomic_set_fb_for_plane(ps, fb);
		ps->src_x = ps->src_y = 0;
		ps->src_w = (u32)fb->width << 16;
		ps->src_h = (u32)fb->height << 16;
		ps->crtc_x = ps->crtc_y = 0;
		ps->crtc_w = w;
		ps->crtc_h = h;
	}
	if (commit) {
		u64 t0 = ktime_get_ns();

		ret = drm_atomic_commit(state);
		gXgKmsLastCommitRet = ret;
		if (ret == 0)
			gXgKmsCommitted = 1;
		snprintf(line, sizeof(line), "kms: commit %s -> %d in %llu us", tag, ret,
		    (unsigned long long)((ktime_get_ns() - t0) / 1000));
		if (ret != -EDEADLK)
			xg_disp_line(display, line);
	} else
		ret = drm_atomic_check_only(state);
out:
	if (ret == -EDEADLK) {
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (ret == 0) {
		struct intel_atomic_state *is = to_intel_atomic_state(state);
		const struct intel_cdclk_state *cd = intel_atomic_get_new_cdclk_state(is);
		const struct drm_connector_state *ncs = drm_atomic_get_new_connector_state(state, &conn->base);
		const struct intel_plane_state *pps = intel_atomic_get_new_plane_state(is, primary);
		const struct skl_ddb_entry *ddb;

		cs = intel_atomic_get_new_crtc_state(is, crtc);
		ddb = &cs->wm.skl.plane_ddb[primary->id];
		snprintf(line, sizeof(line), "kms: %s %s ok: %s initial_fastset %d clock %d kHz port_clock %d lanes %d "
		    "bpp %d max_bpc %d dsc %d bpp_x16 %u slices %u joiner 0x%x psr %d cdclk %d%s plane %s ddb %u..%u",
		    commit ? "committed" : "check", tag, intel_crtc_needs_modeset(cs) ? "modeset" : cs->update_pipe ? "fastset" : "unchanged", fastset_ok,
		    cs->hw.adjusted_mode.crtc_clock, cs->port_clock, cs->lane_count, cs->pipe_bpp,
		    ncs != NULL ? ncs->max_bpc : -1,
		    cs->dsc.compression_enable ? 1 : 0, cs->dsc.compressed_bpp_x16, cs->dsc.slice_count, cs->joiner_pipes,
		    cs->has_psr ? 1 : 0, cd != NULL ? cd->logical.cdclk : display->cdclk.hw.cdclk,
		    cd != NULL ? "" : " (unchanged)",
		    pps == NULL ? "-" : pps->uapi.visible ? "visible" : "off", ddb->start, ddb->end);
	} else
		snprintf(line, sizeof(line), "kms: %s %s failed: %d", commit ? "commit" : "check", tag, ret);
	xg_disp_line(display, line);
	dp->force_dsc_en = saved_force_dsc;
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
}

/* every input of the bpp / link-rate choice, as intel_dp_compute_config_limits() and intel_dp_max_bpp() see them */
static void
xg_kms_diag(struct intel_display *display, struct intel_connector *conn)
{
	struct intel_dp *dp = enc_to_intel_dp(intel_attached_encoder(conn));
	const struct drm_display_info *info = &conn->base.display_info;
	char line[320];
	int i, n = 0;

	snprintf(line, sizeof(line), "kms: diag edid_bpc %d max_requested_bpc %d vbt_edp_bpp %d use_max_params %d "
	    "edp_rev 0x%02x force_rate %d force_lanes %d force_dsc %d enable_psr %d",
	    info->bpc, conn->base.state != NULL ? conn->base.state->max_requested_bpc : -1, conn->panel.vbt.edp.bpp,
	    dp->use_max_params ? 1 : 0, dp->edp_dpcd[0], dp->link.force_rate, dp->link.force_lane_count,
	    dp->force_dsc_en ? 1 : 0, display->params.enable_psr);
	xg_disp_line(display, line);
	n = snprintf(line, sizeof(line), "kms: diag common_rates %d:", dp->num_common_rates);
	for (i = 0; i < dp->num_common_rates && n < (int)sizeof(line) - 12; i++)
		n += snprintf(line + n, sizeof(line) - n, " %d", intel_dp_common_rate(dp, i));
	n += snprintf(line + n, sizeof(line) - n, " max_rate %d max_lanes %d", intel_dp_max_link_rate(dp),
	    intel_dp_max_lane_count(dp));
	xg_disp_line(display, line);
	{
		u8 bpcs[DP_DSC_RECEIVER_CAP_SIZE];
		int nb = drm_dp_dsc_sink_supported_input_bpcs(conn->dp.dsc_dpcd, bpcs);

		snprintf(line, sizeof(line), "kms: diag dsc sink %d slices %u input_bpcs %d (max %u) edp_out_bpp_x16 %u vbt_dsc %d",
		    drm_dp_sink_supports_dsc(conn->dp.dsc_dpcd) ? 1 : 0,
		    drm_dp_dsc_sink_max_slice_count(conn->dp.dsc_dpcd, true), nb, nb > 0 ? bpcs[0] : 0,
		    drm_edp_dsc_sink_output_bpp(conn->dp.dsc_dpcd), conn->panel.vbt.edp.dsc_disable ? 0 : 1);
	}
	xg_disp_line(display, line);
}

/*
 * A1/A2 (HP): HDMI/DP audio groundwork, NVRAM xegfx-disp-audio -> compat.linuxkpi.i915_xegfx_audio.
 *
 * The display audio codec (iDisp, HDA codec address 2, 8086:281D on this machine per the Windows device log) sits on
 * the PCH HDA link but is powered and fed by the display engine.  On Linux the HDA driver binds to i915's audio
 * component and calls get_power (POWER_DOMAIN_AUDIO_PLAYBACK; AUD_FREQ_CNTRL restored; AUD_PIN_BUF_ENABLE on
 * display 10+) and codec_wake_override around its controller reset, so the codec answers on the link; i915 6.2+
 * then hands the ELD over the component only (it no longer writes the hardware ELD buffer).  macOS has no component:
 * K1 skips intel_audio_init/register, and VoodooHDA reads the ELD with HDA verbs (GET_HDMI_ELDD), which only sees
 * the hardware ELD buffer.  So:
 *   level 1 (A1): hold an AUDIO_PLAYBACK wakeref for the boot, AUD_FREQ_CNTRL = the gen12 value i915 uses, set
 *                 AUD_PIN_BUF_ENABLE, pulse the codec wake signal (i915_audio_component_get_power + codec_wake_override).
 *   level 2 (A2): level 1, plus the X1 commit asks for audio from the EDID (force_audio AUTO instead of OFF; i915's
 *                 own intel_audio_codec_enable then sets AUDIO_OUTPUT_ENABLE and AUD_CONFIG), and the ELD i915
 *                 computed is written to the hardware ELD buffer with ELD valid set (the i915 <= 6.1 hsw sequence).
 *                 A commit refused with audio is retried without (the 743c6aac behaviour).
 *   level 3 (A3, hdmi-audio x3): level 2, plus CDCLK held at >= 2 x BCLK (192 MHz) for the boot, the
 *                 glk_force_audio_cdclk() commit (force_min_cdclk).  BSpec: "The CD clock frequency must be at least
 *                 twice the frequency of the Azalia BCLK" (intel_audio_min_cdclk applies it only to a crtc with audio,
 *                 so with the eDP alone this machine runs CDCLK 172.8 MHz, below the iDisp link's requirement).
 * x3 also: the codec-wake pulse is repeated after each hardware ELD write (the audio commit may have raised CDCLK
 * after the A1 pulse), and an X3 set_mode with audio rewrites the ELD (intel_audio_codec_enable invalidates it).
 * Level 0 (NVRAM absent) runs none of this.  The HDA side is not here: an HDA driver must probe codec 2 after this.
 */
#include <drm/drm_eld.h>
#include <drm/drm_edid.h>	/* X3: struct edid (extensions) */
#include "intel_audio_regs.h"
#include "intel_display_power.h"

#define XG_AUD_FREQ_GEN12	((2U << 14) | (1U << 4))	/* AUD_FREQ_8T | PULLCLKS(0) | BCLK_96M, intel_audio.c */

static int		gXgAudioLevel = -1;
static int		gXgAudioPowered;
static intel_wakeref_t	gXgAudioWakeref;
static int		gXgAudioReleased;	/* patch 45: wakeref dropped for system sleep */

int
xg_display_audio_level(void)
{
	int level = 0;

	if (gXgAudioLevel >= 0)
		return (gXgAudioLevel);
	getenv_int("compat.linuxkpi.i915_xegfx_audio", &level);
	if (level < 0 || level > 3)
		level = 0;
	gXgAudioLevel = level;
	return (level);
}

static void
xg_audio_regs_line(struct intel_display *display, const char *what)
{
	char line[256];

	snprintf(line, sizeof(line), "audio: %s: PWR_WELL_CTL2 0x%08x AUD_FREQ_CNTRL 0x%08x AUD_PIN_BUF_CTL 0x%08x "
	    "AUD_CHICKENBIT 0x%08x AUD_PIN_ELD_CP_VLD 0x%08x AUD_TS_CDCLK M 0x%08x N 0x%08x", what,
	    intel_de_read(display, _MMIO(0x45404))	/* HSW_PWR_WELL_CTL2 */, intel_de_read(display, AUD_FREQ_CNTRL),
	    intel_de_read(display, AUD_PIN_BUF_CTL), intel_de_read(display, HSW_AUD_CHICKENBIT),
	    intel_de_read(display, HSW_AUD_PIN_ELD_CP_VLD), intel_de_read(display, AUD_TS_CDCLK_M),
	    intel_de_read(display, AUD_TS_CDCLK_N));
	xg_disp_line(display, line);
}

/* A1: the register half of i915_audio_component_get_power + codec_wake_override(true then false); audio mutex held */
static void
xg_audio_codec_regs(struct intel_display *display)
{
	if (intel_de_read(display, AUD_FREQ_CNTRL) != XG_AUD_FREQ_GEN12)
		intel_de_write(display, AUD_FREQ_CNTRL, XG_AUD_FREQ_GEN12);
	intel_de_rmw(display, AUD_PIN_BUF_CTL, 0, AUD_PIN_BUF_ENABLE);
	intel_de_rmw(display, HSW_AUD_CHICKENBIT, SKL_AUD_CODEC_WAKE_SIGNAL, 0);
	usleep_range(1000, 1500);
	intel_de_rmw(display, HSW_AUD_CHICKENBIT, 0, SKL_AUD_CODEC_WAKE_SIGNAL);
	usleep_range(1000, 1500);
	intel_de_rmw(display, HSW_AUD_CHICKENBIT, SKL_AUD_CODEC_WAKE_SIGNAL, 0);
	usleep_range(1000, 1500);
}

/*
 * A3 (hdmi-audio x3): glk_force_audio_cdclk(i915, true) without the GLK check: one internal atomic commit that sets
 * the global cdclk state's force_min_cdclk to 2 x 96 MHz.  i915 then picks the next CDCLK step (MTL table: 192 MHz)
 * and keeps it for later commits and across S0ix (global state).  Probe thread, no modeset locks held.
 */
static void
xg_audio_force_cdclk(struct intel_display *display)
{
	struct drm_i915_private *i915 = to_i915(display->drm);
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct intel_cdclk_state *cdclk_state;
	struct intel_crtc *crtc;
	unsigned int before = display->cdclk.hw.cdclk;
	char line[160];
	int ret;

	crtc = intel_first_crtc(i915);
	if (crtc == NULL)
		return;
	state = drm_atomic_state_alloc(display->drm);
	if (state == NULL)
		return;
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
	to_intel_atomic_state(state)->internal = true;
retry:
	ret = drm_modeset_lock(&crtc->base.mutex, &ctx);
	if (ret == 0) {
		cdclk_state = intel_atomic_get_cdclk_state(to_intel_atomic_state(state));
		if (IS_ERR(cdclk_state))
			ret = PTR_ERR(cdclk_state);
		else {
			cdclk_state->force_min_cdclk = 2 * 96000;
			ret = drm_atomic_commit(state);
		}
	}
	if (ret == -EDEADLK) {
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	snprintf(line, sizeof(line), "audio: A3 cdclk >= 192 MHz (2 x BCLK): %u -> %u kHz, commit %d", before,
	    display->cdclk.hw.cdclk, ret);
	xg_disp_line(display, line);
}

/* A1: once, on the probe thread after the K2 commit (thread context, sleeping allowed) */
static void
xg_audio_power_up(struct intel_display *display)
{
	struct drm_i915_private *i915 = to_i915(display->drm);

	if (xg_display_audio_level() < 1 || gXgAudioPowered)
		return;
	if (xg_display_audio_level() >= 3)
		xg_audio_force_cdclk(display);
	xg_audio_regs_line(display, "A1 before");
	gXgAudioWakeref = intel_display_power_get(i915, POWER_DOMAIN_AUDIO_PLAYBACK);
	gXgAudioPowered = 1;
	mutex_lock(&display->audio.mutex);
	xg_audio_codec_regs(display);
	mutex_unlock(&display->audio.mutex);
	xg_audio_regs_line(display, "A1 after (AUDIO_PLAYBACK held for the boot)");
}

/*
 * A2: the hardware ELD buffer of the transcoder, as hsw_audio_codec_enable() did up to Linux 6.1: ELD invalid, write
 * address 0, the ELD dwords (zero padded to the buffer size), then ELD valid + output enable.  Returns bytes written.
 */
static int
xg_audio_write_hw_eld(struct intel_display *display, const struct intel_crtc_state *cs)
{
	const enum transcoder t = cs->cpu_transcoder;
	const u32 *eld = (const u32 *)cs->eld;
	int size, len, i;

	if (!cs->has_audio || t < TRANSCODER_A || t > TRANSCODER_D)
		return (0);
	mutex_lock(&display->audio.mutex);
	size = REG_FIELD_GET(IBX_ELD_BUFFER_SIZE_MASK, intel_de_read(display, HSW_AUD_DIP_ELD_CTRL(t)));	/* dwords */
	if (size <= 0 || size > 32) {
		mutex_unlock(&display->audio.mutex);
		return (-EINVAL);
	}
	len = min(drm_eld_size(cs->eld), size * 4) / 4;
	intel_de_rmw(display, HSW_AUD_PIN_ELD_CP_VLD, AUDIO_ELD_VALID(t), 0);
	intel_de_rmw(display, HSW_AUD_DIP_ELD_CTRL(t), IBX_ELD_ADDRESS_MASK, 0);
	for (i = 0; i < len; i++)
		intel_de_write(display, HSW_AUD_EDID_DATA(t), eld[i]);
	for (; i < size; i++)
		intel_de_write(display, HSW_AUD_EDID_DATA(t), 0);
	intel_de_rmw(display, HSW_AUD_PIN_ELD_CP_VLD, 0, AUDIO_ELD_VALID(t) | AUDIO_OUTPUT_ENABLE(t));
	mutex_unlock(&display->audio.mutex);
	return (len * 4);
}

static void
xg_audio_ext_eld(struct intel_display *display, struct intel_crtc *crtc)
{
	const struct intel_crtc_state *cs = to_intel_crtc_state(crtc->base.state);
	const enum transcoder t = cs->cpu_transcoder;
	char line[256];
	int n;

	if (!cs->has_audio) {
		xg_disp_line(display, "audio: A2 X1 output has no audio (DVI sink, no audio in the EDID, or no ELD)");
		return;
	}
	n = xg_audio_write_hw_eld(display, cs);
	if (n > 0)
		xg_x3_by_crtc(crtc)->eldbytes = n;	/* X4: per transcoder */
	if (n > 0 && gXgAudioPowered) {
		/* x3: wake the codec again now that its pin has presence + ELD (and CDCLK is >= 192 MHz with audio) */
		mutex_lock(&display->audio.mutex);
		xg_audio_codec_regs(display);
		mutex_unlock(&display->audio.mutex);
	}
	snprintf(line, sizeof(line), "audio: A2 X1 transcoder %d hw ELD %d bytes (ELD size %d, ver %u, mnl %u, sads %u, "
	    "spk 0x%02x, conn %s) AUD_PIN_ELD_CP_VLD 0x%08x AUD_CFG 0x%08x AUD_DIP_ELD_CTRL 0x%08x", (int)t, n,
	    drm_eld_size(cs->eld), (unsigned)(cs->eld[DRM_ELD_VER] >> 3), (unsigned)drm_eld_mnl(cs->eld),
	    (unsigned)drm_eld_sad_count(cs->eld), (unsigned)cs->eld[DRM_ELD_SPEAKER],
	    drm_eld_get_conn_type(cs->eld) == DRM_ELD_CONN_TYPE_DP ? "DP" : "HDMI",
	    intel_de_read(display, HSW_AUD_PIN_ELD_CP_VLD), intel_de_read(display, HSW_AUD_CFG(t)),
	    intel_de_read(display, HSW_AUD_DIP_ELD_CTRL(t)));
	xg_disp_line(display, line);
}

/*
 * hdmi-audio x3: i915_audio_component_codec_wake_override(enable) for the HDA driver, through XeGfxResident's
 * callPlatformFunction("xgAudioCodecWake").  Linux holds the override on around the HDA controller reset so the display
 * codec announces itself in STATESTS.  Only once A1 holds the audio power; -ENODEV otherwise.  Thread context.
 */
int
xg_display_audio_codec_wake(int enable)
{
	struct intel_display *display = gXgKmsDisplay;
	static int logged;
	char line[96];

	if (display == NULL || !gXgAudioPowered)
		return (-ENODEV);
	mutex_lock(&display->audio.mutex);
	intel_de_rmw(display, HSW_AUD_CHICKENBIT, SKL_AUD_CODEC_WAKE_SIGNAL, 0);
	usleep_range(1000, 1500);
	if (enable) {
		intel_de_rmw(display, HSW_AUD_CHICKENBIT, 0, SKL_AUD_CODEC_WAKE_SIGNAL);
		usleep_range(1000, 1500);
	}
	mutex_unlock(&display->audio.mutex);
	if (logged < 16) {
		logged++;
		snprintf(line, sizeof(line), "audio: codec wake override %s (HDA driver request)", enable ? "on" : "off");
		xg_disp_line(display, line);
	}
	return (0);
}

void
xg_display_audio_resume(void)
{
	struct intel_display *display = gXgKmsDisplay;

	gXgBlDark = 0;	/* 55: i915's resume enabled the backlight at its saved level (called at every resume) */
	if (display == NULL || !gXgAudioPowered)
		return;
	if (gXgAudioReleased) {
		gXgAudioWakeref = intel_display_power_get(to_i915(display->drm), POWER_DOMAIN_AUDIO_PLAYBACK);
		gXgAudioReleased = 0;
	}
	mutex_lock(&display->audio.mutex);
	xg_audio_codec_regs(display);
	mutex_unlock(&display->audio.mutex);
	{
		unsigned int i;

		for (i = 0; (gXgExtOn || gXgX3On) && i < gXgX3NInst; i++)	/* X4: every external transcoder */
			if (gXgX3Inst[i].crtc != NULL && gXgX3Inst[i].eldbytes > 0 &&
			    to_intel_crtc_state(gXgX3Inst[i].crtc->base.state)->hw.active)
				xg_audio_ext_eld(display, gXgX3Inst[i].crtc);
	}
	xg_audio_regs_line(display, "A1 resume");
}

/*
 * HP S0ix (patch 45): on MTL/ARL POWER_DOMAIN_AUDIO_PLAYBACK lives in PW_2 (xelpdp_pwdoms_pw_2), so the A1 wakeref
 * held for the boot left PW_2 requested through suspend_late (PWR_WELL_CTL2 0x0d, "raw-wakerefs=1 on cleanup"), and the
 * display could not reach DC9 with every well off.  Linux drops the same reference through the audio component's
 * put_power when HDA suspends.  Called before i915's prepare; xg_display_audio_resume takes it again.
 */
void
xg_display_audio_suspend(void)
{
	struct intel_display *display = gXgKmsDisplay;

	if (display == NULL || !gXgAudioPowered || gXgAudioReleased)
		return;
	intel_display_power_put(to_i915(display->drm), POWER_DOMAIN_AUDIO_PLAYBACK, gXgAudioWakeref);
	gXgAudioReleased = 1;
}

/*
 * X5 (extdisp-extend): the accelerator scans WindowServer's frame on an extended pipe directly (zero-copy, a GGTT flip
 * slot) instead of copying it into the adapter's scanout.  It names that GGTT here first ("xgX3Flip", pipe, ggtt), so
 * the adapter's keepalive and the post-commit reapply keep the flipped frame instead of putting the stale scanout back.
 * ggtt 0 ends it (the accel copies again): the scanout goes back on the plane at once.  Any commit of that pipe ends
 * it too (new size or stride); the accel flips again with its next frame if the geometry still fits.
 */
int xg_display_x3_flip(unsigned int pipe, unsigned int ggtt);
int
xg_display_x3_flip(unsigned int pipe, unsigned int ggtt)
{
	unsigned int i;

	for (i = 0; i < gXgX3NInst; i++) {
		struct xg_x3_inst *x = &gXgX3Inst[i];

		if (x->crtc == NULL || (unsigned int)x->crtc->pipe != pipe || !READ_ONCE(gXgX3On))
			continue;
		if (!x->link)
			return (-ENODEV);
		WRITE_ONCE(x->flipsurf, ggtt & ~0xfffU);
		if (ggtt == 0 && x->surf != 0 && gXgKmsDisplay != NULL &&
		    to_intel_crtc_state(x->crtc->base.state)->hw.active)
			intel_de_write(gXgKmsDisplay, _MMIO(XG_PLANE_SURF_1(pipe)), x->surf);
		else if (ggtt != 0)
			x->flips++;
		return (0);
	}
	return (-ENOENT);
}

static void
xg_x3_flip_end(struct intel_crtc *crtc)
{
	unsigned int i;

	for (i = 0; i < XG_X3_MAX_INST; i++)
		if (gXgX3Inst[i].crtc == crtc)
			WRITE_ONCE(gXgX3Inst[i].flipsurf, 0);
}

/*
 * X3p (extdisp-extend 2026-12-16): a pipe B commit re-commits pipe A's primary plane whenever it moves the DBUF/DDB or
 * CDCLK (4K60 on pipe B: cdclk 172800 -> 307200 and back), and i915 then points PLANE_SURF_1_A at the placeholder fb
 * it has in its plane state.  The accel writes PLANE_SURF_1_A only when its frame changes, so after a runtime
 * (re)plug the eDP showed the black placeholder until something redrew (00:55:54: A 0x86a04000 -> 0x17cb000).  At
 * boot A already holds the placeholder, so the same commit is harmless there.  Save A's register before the commit and,
 * if the commit replaced an accel frame with the placeholder, put the frame back (latched at the next vblank).
 */
static u32
xg_kms_surf_a_save(void)
{
	if (gXgKmsDisplay == NULL || gXgKmsCrtc == NULL)
		return (0);
	return (intel_de_read(gXgKmsDisplay, _MMIO(0x7019c)));
}

static void
xg_kms_surf_a_restore(u32 saved, const char *why)
{
	const struct intel_plane_state *pa;
	u32 ph, now;
	char line[160];

	if (saved == 0 || gXgKmsDisplay == NULL || gXgKmsCrtc == NULL ||
	    !to_intel_crtc_state(gXgKmsCrtc->base.state)->hw.active)
		return;
	pa = to_intel_plane_state(gXgKmsCrtc->base.primary->state);
	if (pa->ggtt_vma == NULL || !pa->uapi.visible)
		return;
	ph = intel_plane_ggtt_offset(pa) & ~0xfffU;
	now = intel_de_read(gXgKmsDisplay, _MMIO(0x7019c));
	if ((saved & ~0xfffU) == ph || (now & ~0xfffU) != ph)
		return;		/* A held the placeholder already, or the accel has flipped since */
	intel_de_write(gXgKmsDisplay, _MMIO(0x7019c), saved);
	gXgSurfARestored++;
	snprintf(line, sizeof(line), "kms: X3p %s: PLANE_SURF A placeholder 0x%x -> accel frame 0x%x restored (%u), cdclk %u",
	    why, now, saved, gXgSurfARestored, gXgKmsDisplay->cdclk.hw.cdclk);
	xg_disp_line(gXgKmsDisplay, line);
}

/*
 * X1: pipe B onto one external connector with its own EDID mode, the placeholder on its plane (letterboxed).  HDMI audio
 * is off (force_audio OFF) unless A2 asks for it (audio = 1: force_audio AUTO, i915 decides from the EDID/ELD).
 * The audio mutex is initialised in intel_display_driver_early_probe; there is no audio component (K1 skips
 * intel_audio_init/register), so intel_audio_codec_enable only programs the registers.  8 bpc, no deep colour.
 */
static int
xg_kms_ext_commit(struct intel_display *display, struct intel_crtc *crtc, struct intel_connector *conn,
    const struct drm_display_mode *m, int audio, struct drm_framebuffer *pfb)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct intel_crtc_state *cs;
	struct drm_connector_state *cn;
	char line[256];
	u64 t0 = ktime_get_ns();
	const u32 surfa = xg_kms_surf_a_save();	/* X3p */
	int ret;

	xg_x3_flip_end(crtc);	/* X5: this pipe's new plane state replaces any zero-copy frame */
	state = drm_atomic_state_alloc(display->drm);
	if (state == NULL)
		return (-ENOMEM);
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
	to_intel_atomic_state(state)->internal = true;
retry:
	cs = intel_atomic_get_crtc_state(state, crtc);
	if (IS_ERR(cs)) {
		ret = PTR_ERR(cs);
		goto out;
	}
	cn = drm_atomic_get_connector_state(state, &conn->base);
	if (IS_ERR(cn)) {
		ret = PTR_ERR(cn);
		goto out;
	}
	ret = drm_atomic_set_crtc_for_connector(cn, &crtc->base);
	if (ret == 0)
		ret = drm_atomic_set_mode_for_crtc(&cs->uapi, m);
	if (ret)
		goto out;
	cn->max_requested_bpc = 8;
	to_intel_digital_connector_state(cn)->force_audio = audio ? HDMI_AUDIO_AUTO : HDMI_AUDIO_OFF;
	cs->uapi.active = true;
	cs->uapi.mode_changed = true;
	ret = xg_kms_ext_add_plane(state, crtc, pfb != NULL ? pfb : gXgKmsFb, m);	/* X3: pipe B's own fb */
	if (ret)
		goto out;
	ret = drm_atomic_commit(state);
out:
	if (ret == -EDEADLK) {
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (ret == 0)
		xg_kms_surf_a_restore(surfa, "pipe B commit");
	if (ret == 0) {
		const struct intel_crtc_state *ncs = to_intel_crtc_state(crtc->base.state);

		snprintf(line, sizeof(line), "kms: X1 commit %s pipe %c %dx%d@%d clock %d kHz -> 0 in %llu us: port_clock %d "
		    "bpp %d lanes %d output_types 0x%x cdclk %u desktop %ux%u%s",
		    conn->base.name, pipe_name(crtc->pipe), m->hdisplay, m->vdisplay, drm_mode_vrefresh(m), m->clock,
		    (unsigned long long)((ktime_get_ns() - t0) / 1000), ncs->port_clock, ncs->pipe_bpp, ncs->lane_count,
		    ncs->output_types, display->cdclk.hw.cdclk, pfb != NULL ? pfb->width : gXgKmsFb->width,
		    pfb != NULL ? pfb->height : gXgKmsFb->height,
		    !audio ? "" : ncs->has_audio ? " audio on (A2)" : " audio asked, i915 said no (A2)");
	} else
		snprintf(line, sizeof(line), "kms: X1 commit %s pipe %c %dx%d@%d clock %d kHz%s failed: %d", conn->base.name,
		    pipe_name(crtc->pipe), m->hdisplay, m->vdisplay, drm_mode_vrefresh(m), m->clock,
		    audio ? " with audio (A2)" : "", ret);
	xg_disp_line(display, line);
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return (ret);
}

#include "intel_fifo_underrun.h"	/* X2: pipe A underrun check after the X1 commit */
#include "skl_universal_plane_regs.h"	/* X2: PLANE_BUF_CFG */

/*
 * X2 (extdisp-fix-20261215): the X1 commit is the first non-modeset plane update pipe A gets in a boot (adding pipe B
 * shrinks pipe A's DDB, so i915 re-commits A's planes; A1/colour commits come later and are scaled or colour-only).
 * With display.params.enable_dsb at its default i915 writes that update through the DSB and completes A's flip_done
 * from the DSB interrupt.  On this machine that never came: "[CRTC:82:pipe A] flip_done timed out" after 10 s, A's
 * new DDB/watermarks not on the registers, "CPU pipe A FIFO underrun", eDP dark (16:40 boot, 2026-12-15).  The colour
 * path already turns the DSB off before its commits; X2 does the same before the X1 commit, so A is updated by MMIO
 * under vblank evasion and its flip_done comes from the vblank interrupt.  X2 also resets pipe B's vblank state (K1
 * skips intel_modeset_setup_hw_state's drm_crtc_vblank_reset for the idle pipes: "vblank assertion failure").
 * Only reached with NVRAM xegfx-disp-ext set: with the gate off none of this runs.
 */
static void
xg_kms_ext_prepare(struct intel_display *display, struct intel_crtc *crtc)
{
	char line[160];
	const int dsb = display->params.enable_dsb ? 1 : 0;

	display->params.enable_dsb = false;
	drm_crtc_vblank_reset(&crtc->base);	/* pipe B is off; drm_crtc_vblank_on() at its enable undoes this */
	snprintf(line, sizeof(line), "kms: X2 prepare: DSB %d -> 0 (MMIO plane updates), pipe %c vblank reset, pipe %c underrun "
	    "reporting %s", dsb, pipe_name(crtc->pipe), pipe_name(gXgKmsCrtc->pipe),
	    READ_ONCE(gXgKmsCrtc->cpu_fifo_underrun_disabled) ? "off" : "on");
	xg_disp_line(display, line);
}

/* X2: pipe B off again (connector unbound, plane off); i915 gives pipe A its whole DDB back */
static int
xg_kms_ext_off(struct intel_display *display, struct intel_crtc *crtc, struct intel_connector *conn)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state;
	struct intel_crtc_state *cs;
	struct drm_connector_state *cn;
	char line[160];
	u64 t0 = ktime_get_ns();
	const u32 surfa = xg_kms_surf_a_save();	/* X3p */
	int ret;

	xg_x3_flip_end(crtc);	/* X5: this pipe's new plane state replaces any zero-copy frame */
	state = drm_atomic_state_alloc(display->drm);
	if (state == NULL)
		return (-ENOMEM);
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
	to_intel_atomic_state(state)->internal = true;
retry:
	cs = intel_atomic_get_crtc_state(state, crtc);
	if (IS_ERR(cs)) {
		ret = PTR_ERR(cs);
		goto out;
	}
	cn = drm_atomic_get_connector_state(state, &conn->base);
	if (IS_ERR(cn)) {
		ret = PTR_ERR(cn);
		goto out;
	}
	ret = drm_atomic_set_crtc_for_connector(cn, NULL);
	if (ret == 0)
		ret = drm_atomic_set_mode_for_crtc(&cs->uapi, NULL);
	if (ret == 0)
		ret = xg_kms_ext_add_plane(state, crtc, NULL, NULL);
	if (ret)
		goto out;
	cs->uapi.active = false;
	ret = drm_atomic_commit(state);
out:
	if (ret == -EDEADLK) {
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (ret == 0)
		xg_kms_surf_a_restore(surfa, "pipe B off");
	snprintf(line, sizeof(line), "kms: X2 pipe %c off (%s): %d in %llu us", pipe_name(crtc->pipe), conn->base.name, ret,
	    (unsigned long long)((ktime_get_ns() - t0) / 1000));
	xg_disp_line(display, line);
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return (ret);
}

/*
 * X2: after the X1 commit, is pipe A (the eDP) still good?  Bad = the commit took over 1 s (a flip_done or commit
 * wait timed out) or pipe A keeps underrunning (reported, re-armed once, reported again within 100 ms).  Logs both
 * pipes' primary-plane DDB, committed state vs PLANE_BUF_CFG, so a boot log shows whether the DDB reached the hardware.
 * Returns 0 when pipe A is fine.
 */
static int
xg_kms_ext_health(struct intel_display *display, struct intel_crtc *crtc, u64 commit_us, int urep_before)
{
	struct intel_crtc *a = gXgKmsCrtc;
	const struct intel_crtc_state *sa = to_intel_crtc_state(a->base.state);
	const struct intel_crtc_state *sb = to_intel_crtc_state(crtc->base.state);
	const enum plane_id pa = to_intel_plane(a->base.primary)->id, pb = to_intel_plane(crtc->base.primary)->id;
	char line[256];
	int bad = 0, under = 0;

	if (commit_us > 1000000ULL)
		bad |= 1;
	msleep(100);
	if (urep_before && READ_ONCE(a->cpu_fifo_underrun_disabled)) {
		under = 1;
		intel_set_cpu_fifo_underrun_reporting(to_i915(display->drm), a->pipe, true);
		msleep(100);
		if (READ_ONCE(a->cpu_fifo_underrun_disabled)) {
			under = 2;
			bad |= 2;
		}
	}
	snprintf(line, sizeof(line), "kms: X2 health pipe %c: commit %llu us, underrun %s; ddb A %u..%u hw 0x%08x, B %u..%u "
	    "hw 0x%08x -> %s", pipe_name(a->pipe), (unsigned long long)commit_us,
	    !urep_before ? "not armed" : under == 0 ? "none" : under == 1 ? "once (re-armed, none since)" : "persistent",
	    sa->wm.skl.plane_ddb[pa].start, sa->wm.skl.plane_ddb[pa].end,
	    intel_de_read(display, PLANE_BUF_CFG(a->pipe, pa)), sb->wm.skl.plane_ddb[pb].start,
	    sb->wm.skl.plane_ddb[pb].end, intel_de_read(display, PLANE_BUF_CFG(crtc->pipe, pb)),
	    bad ? "BAD, rolling back" : "ok");
	xg_disp_line(display, line);
	return (bad);
}

/* X1: the EDID's preferred mode if pipe A's 60 Hz can be mirrored onto it, else the largest mode at <= 60 Hz */
static const struct drm_display_mode *
xg_kms_ext_pick(struct drm_connector *dc)
{
	const struct drm_display_mode *m, *best = NULL;

	list_for_each_entry(m, &dc->modes, head) {
		const int hz = drm_mode_vrefresh(m);

		if (m->status != MODE_OK || (m->flags & DRM_MODE_FLAG_INTERLACE) || hz > 61 || hz < 23)
			continue;
		if ((m->type & DRM_MODE_TYPE_PREFERRED) != 0)
			return (m);
		if (best == NULL || m->hdisplay * m->vdisplay > best->hdisplay * best->vdisplay ||
		    (m->hdisplay * m->vdisplay == best->hdisplay * best->vdisplay &&
		    drm_mode_vrefresh(m) > drm_mode_vrefresh(best)))
			best = m;
	}
	return (best);
}

/*
 * X3: the external display's modes, from the connector's probed list (dev->mode_config.mutex held): 23..61 Hz,
 * progressive, at most 3840x2400 and the dot clock limit, deduplicated, the EDID's preferred mode first choice.
 * Returns the index of the mode to boot into, -1 for none.
 */
static int
xg_kms_x3_capture(struct intel_display *display, struct drm_connector *dc, struct intel_connector *conn)
{
	const struct drm_display_mode *m;
	unsigned int i, n = 0;
	int pref = -1, best = -1;

	for (i = 0; i < gXgX3ModeCount; i++)
		if (gXgX3Modes[i] != NULL)
			drm_mode_destroy(display->drm, gXgX3Modes[i]);
	gXgX3ModeCount = 0;
	list_for_each_entry(m, &dc->modes, head) {
		const int hz = drm_mode_vrefresh(m);
		int dup = 0;

		if (n >= XG_X3_MAX_MODES)
			break;
		if (m->status != MODE_OK || (m->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN)) ||
		    hz > 61 || hz < 23 || m->hdisplay < 640 || m->vdisplay < 480 || m->hdisplay > (int)XG_X3_MAX_W ||
		    m->vdisplay > (int)XG_X3_MAX_H || m->clock > (int)display->cdclk.max_dotclk_freq)
			continue;
		for (i = 0; i < n; i++)
			if (drm_mode_equal(gXgX3Modes[i], m))
				dup = 1;
		if (dup)
			continue;
		gXgX3Modes[n] = drm_mode_duplicate(display->drm, m);
		if (gXgX3Modes[n] == NULL)
			break;
		if (pref < 0 && (m->type & DRM_MODE_TYPE_PREFERRED) != 0)
			pref = (int)n;
		if (best < 0 || m->hdisplay * m->vdisplay > gXgX3Modes[best]->hdisplay * gXgX3Modes[best]->vdisplay ||
		    (m->hdisplay * m->vdisplay == gXgX3Modes[best]->hdisplay * gXgX3Modes[best]->vdisplay &&
		    hz > drm_mode_vrefresh(gXgX3Modes[best])))
			best = (int)n;
		n++;
	}
	gXgX3ModeCount = n;
	gXgX3EdidLen = 0;
	if (conn->detect_edid != NULL) {
		const struct edid *e = drm_edid_raw(conn->detect_edid);

		if (e != NULL) {
			unsigned int len = 128U * (1U + e->extensions);

			if (len > XG_X3_EDID_MAX)
				len = XG_X3_EDID_MAX;
			memcpy(gXgX3Edid, e, len);
			gXgX3EdidLen = len;
		}
	}
	return (pref >= 0 ? pref : best);
}

static unsigned int
xg_kms_x3_pitch(unsigned int w)
{
	return ((w * 4U + 255U) & ~255U);	/* the KAPI scanout pitch (xg_kms_alloc_scanout) */
}

/* X3: a placeholder fb for mode n over gXgX3Obj (made on first use, grown when a larger mode needs it) */
static struct drm_framebuffer *
xg_kms_x3_fb(struct intel_display *display, unsigned int w, unsigned int h)
{
	struct drm_mode_fb_cmd2 cmd = {};
	struct drm_framebuffer *fb;
	unsigned long long need = PAGE_ALIGN((unsigned long long)xg_kms_x3_pitch(w) * h);

	if (gXgX3Obj == NULL || gXgX3ObjBytes < need) {
		struct drm_i915_gem_object *obj = i915_gem_object_create_shmem(to_i915(display->drm), need);

		if (IS_ERR(obj))
			return (ERR_PTR(PTR_ERR(obj)));
		if (gXgX3Obj != NULL)
			i915_gem_object_put(gXgX3Obj);	/* a committed fb keeps the old one alive */
		gXgX3Obj = obj;
		gXgX3ObjBytes = need;
	}
	cmd.width = w;
	cmd.height = h;
	cmd.pixel_format = DRM_FORMAT_XRGB8888;
	cmd.pitches[0] = xg_kms_x3_pitch(w);
	fb = intel_framebuffer_create(intel_bo_to_drm_bo(gXgX3Obj), &cmd);
	return (fb);
}

void xg_display_ext_nub_publish(void);	/* xg_kext.cpp: the XeGfxExtDisplayNub with the X3 KAPI */

/* ---- X3 KAPI ("xegfx-kms-ext-kapi" on XeGfxExtDisplayNub), thread context only ------------------------------- */
#define XG_X3_KAPI_MAGIC	0x58474b58U	/* 'XGKX' */
#define XG_X3_KAPI_VERSION	1U

struct xg_x3_info {			/* 32 u32 */
	unsigned int	size;		/* caller: 128 */
	unsigned int	connected;	/* 1: pipe B runs an extended display */
	unsigned int	conn_type;	/* XG_KMS_CONN_HDMI / _DP */
	unsigned int	pipe;		/* 1 = B */
	unsigned int	mode_count;
	int		mode_cur;
	int		mode_pref;
	unsigned int	width, height, refresh_mhz, pitch;	/* the plane now */
	unsigned int	edid_len;
	unsigned int	surf_ggtt;	/* presented GGTT offset, 0 = placeholder */
	unsigned int	width_mm, height_mm;
	unsigned int	presents, reapplied;
	unsigned int	reserved[15];
};

struct xg_x3_mode {			/* 16 u32 */
	unsigned int	clock_khz;
	unsigned int	hdisplay, hsync_start, hsync_end, htotal;
	unsigned int	vdisplay, vsync_start, vsync_end, vtotal;
	unsigned int	refresh_mhz;
	unsigned int	flags;		/* 1 hsync+, 2 vsync+, 4 preferred, 8 current */
	unsigned int	reserved[5];
};

_Static_assert(sizeof(struct xg_x3_info) == 128, "xg_x3_info must stay 32 words");
_Static_assert(sizeof(struct xg_x3_mode) == 64, "xg_x3_mode must stay 16 words");

static unsigned int
xg_x3_get_info(void *ctx, struct xg_x3_info *out)
{
	const struct drm_framebuffer *fb;
	const struct drm_display_mode *m;

	struct xg_x3_inst *x = xg_x3_ctx(ctx);

	(void)x;
	if (out == NULL || out->size != sizeof(*out))
		return (XG_KMS_ERR_BAD_ARGUMENT);
	memset(out, 0, sizeof(*out));
	out->size = sizeof(*out);
	xg_x3_lock(x);	/* X3k: the hotplug worker replaces the mode list under this lock */
	fb = gXgX3Fb;
	if (!gXgX3On || (gXgExtConn == NULL && gXgX3Link) || fb == NULL || gXgX3ModeCur < 0) {	/* X4: idle pipe C */
		xg_x3_unlock();
		return (XG_KMS_ERR_NOT_READY);
	}
	m = gXgX3Modes[gXgX3ModeCur];
	out->connected = gXgX3Link ? 1 : 0;	/* X3k: 0 while unplugged (the framebuffer stays) */
	out->reserved[0] = gXgX3Gen;		/* X3k: bumps at every unplug / replug */
	out->conn_type = gXgExtConn != NULL && gXgExtConn->base.connector_type == DRM_MODE_CONNECTOR_HDMIA ?
	    XG_KMS_CONN_HDMI : XG_KMS_CONN_DP;
	out->pipe = (unsigned int)gXgExtCrtc->pipe;
	out->mode_count = gXgX3ModeCount;
	out->mode_cur = gXgX3ModeCur;
	out->mode_pref = gXgX3ModePref;
	out->width = fb->width;
	out->height = fb->height;
	out->refresh_mhz = (unsigned int)((unsigned long long)m->clock * 1000000ULL /
	    ((unsigned long long)m->htotal * m->vtotal));
	out->pitch = fb->pitches[0];
	out->edid_len = gXgX3EdidLen;
	out->surf_ggtt = gXgX3Surf;
	out->width_mm = gXgExtConn != NULL ? gXgExtConn->base.display_info.width_mm : 0;
	out->height_mm = gXgExtConn != NULL ? gXgExtConn->base.display_info.height_mm : 0;
	out->presents = gXgX3Presents;
	out->reapplied = gXgX3Reapplied;
	xg_x3_unlock();
	return (XG_KMS_OK);
}

static unsigned int
xg_x3_get_edid(void *ctx, void *buf, unsigned int buf_size, unsigned int *out_size)
{
	struct xg_x3_inst *x = xg_x3_ctx(ctx);

	(void)x;
	if (buf == NULL || out_size == NULL)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	xg_x3_lock(x);	/* X3k */
	if (!gXgX3On || gXgX3EdidLen < 128) {
		xg_x3_unlock();
		return (XG_KMS_ERR_NOT_FOUND);
	}
	*out_size = gXgX3EdidLen < buf_size ? gXgX3EdidLen : (buf_size & ~127U);
	memcpy(buf, gXgX3Edid, *out_size);
	xg_x3_unlock();
	return (XG_KMS_OK);
}

static unsigned int
xg_x3_get_mode(void *ctx, unsigned int n, struct xg_x3_mode *out)
{
	const struct drm_display_mode *m;

	struct xg_x3_inst *x = xg_x3_ctx(ctx);

	(void)x;
	if (out == NULL)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	if (!gXgX3On)
		return (XG_KMS_ERR_NOT_READY);
	xg_x3_lock(x);	/* X3k */
	if (n >= gXgX3ModeCount) {
		xg_x3_unlock();
		return (XG_KMS_ERR_NOT_FOUND);
	}
	m = gXgX3Modes[n];
	memset(out, 0, sizeof(*out));
	out->clock_khz = (unsigned int)m->clock;
	out->hdisplay = m->hdisplay;
	out->hsync_start = m->hsync_start;
	out->hsync_end = m->hsync_end;
	out->htotal = m->htotal;
	out->vdisplay = m->vdisplay;
	out->vsync_start = m->vsync_start;
	out->vsync_end = m->vsync_end;
	out->vtotal = m->vtotal;
	out->refresh_mhz = (unsigned int)((unsigned long long)m->clock * 1000000ULL /
	    ((unsigned long long)m->htotal * m->vtotal));
	out->flags = ((m->flags & DRM_MODE_FLAG_PHSYNC) ? 1U : 0U) | ((m->flags & DRM_MODE_FLAG_PVSYNC) ? 2U : 0U) |
	    ((int)n == gXgX3ModePref ? 4U : 0U) | ((int)n == gXgX3ModeCur ? 8U : 0U);
	xg_x3_unlock();
	return (XG_KMS_OK);
}

/* X3: the surface on PLANE_SURF_1_B; caller holds gXgKmsModeLock */
static unsigned int
xg_x3_write_surf_locked(unsigned int ggtt)
{
	if (!gXgX3On || gXgExtCrtc == NULL || !to_intel_crtc_state(gXgExtCrtc->base.state)->hw.active)
		return (XG_KMS_ERR_NOT_READY);
	gXgX3Surf = ggtt;
	if (READ_ONCE(gXgX3C->flipsurf) != 0)	/* X5: the accel scans WindowServer's frame directly: keep it */
		ggtt = READ_ONCE(gXgX3C->flipsurf);
	if ((intel_de_read(gXgKmsDisplay, _MMIO(XG_PLANE_SURF_1(gXgExtCrtc->pipe))) & ~0xfffU) != ggtt)
		intel_de_write(gXgKmsDisplay, _MMIO(XG_PLANE_SURF_1(gXgExtCrtc->pipe)), ggtt);
	return (XG_KMS_OK);
}

/*
 * X3 present(handle): pipe B scans KAPI scanout `handle` from byte `offset` (4 KiB aligned) at the plane's committed
 * size and stride.  Handle 0 puts the placeholder back.  Cheap when nothing changed (one register read): the adapter
 * calls it about once a second to undo an i915 commit or a resume that restored the placeholder.
 */
static unsigned int
xg_x3_present(void *ctx, unsigned int handle, unsigned int offset)
{
	const struct drm_framebuffer *fb;
	unsigned long long ggtt = 0, need, have = 0;
	unsigned int slot, rc;

	struct xg_x3_inst *x = xg_x3_ctx(ctx);

	(void)x;
	if (xg_i915_pm_is_suspended())
		return (XG_KMS_ERR_NOT_READY);
	if (!xg_kms_scanout_thread_ok())
		return (XG_KMS_ERR_NOT_READY);
	if ((offset & 0xfffU) != 0)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	if (handle != 0) {
		slot = XG_KMS_SCANOUT_HANDLE_SLOT(handle);
		if ((handle & 0xffU) == 0 || slot >= XG_KMS_SCANOUT_MAX)
			return (XG_KMS_ERR_BAD_ARGUMENT);
		mutex_lock(&gXgScanoutLock);
		if (gXgScanout[slot].used && gXgScanout[slot].handle == handle) {
			ggtt = gXgScanout[slot].ggtt;
			have = gXgScanout[slot].size;
		}
		mutex_unlock(&gXgScanoutLock);
		if (ggtt == 0)
			return (XG_KMS_ERR_NOT_FOUND);
	}
	if (!xg_x3_trylock(x))
		return (XG_KMS_ERR_BUSY);	/* a commit is running; the adapter tries again */
	fb = gXgX3Fb;
	if (fb == NULL) {
		xg_x3_unlock();
		return (XG_KMS_ERR_NOT_READY);
	}
	need = (unsigned long long)fb->pitches[0] * fb->height;
	if (handle != 0 && (ggtt + offset > 0xffffffffULL || (unsigned long long)offset + need > have)) {
		xg_x3_unlock();
		return (XG_KMS_ERR_BAD_ARGUMENT);
	}
	if (handle == 0) {
		const struct intel_plane_state *ps = to_intel_plane_state(gXgExtCrtc->base.primary->state);

		/* the committed placeholder back (nothing to do when the plane has no pinned fb) */
		rc = ps->ggtt_vma != NULL ? xg_x3_write_surf_locked(intel_plane_ggtt_offset(ps) & ~0xfffU) : XG_KMS_OK;
		gXgX3Surf = 0;
	} else {
		const unsigned int before = gXgX3Surf;

		rc = xg_x3_write_surf_locked((unsigned int)(ggtt + offset));
		if (rc == XG_KMS_OK && before != gXgX3Surf) {
			char line[128];

			gXgX3Presents++;
			snprintf(line, sizeof(line), "kms: X3 present handle 0x%x +0x%x -> PLANE_SURF %c 0x%x (%ux%u pitch %u)",
			    handle, offset, pipe_name(gXgExtCrtc->pipe), gXgX3Surf, fb->width, fb->height, fb->pitches[0]);
			xg_disp_line(gXgKmsDisplay, line);
		}
	}
	xg_x3_unlock();
	return (rc);
}

/*
 * X3 set_mode(n): a modeset of pipe B onto captured mode n with a placeholder of that size (the adapter presents its
 * scanout again afterwards).  The X2 health check guards pipe A; a refused or unhealthy commit goes back to the
 * previous mode.  ~100 ms .. 1 s, sleeps.
 */
static unsigned int
xg_x3_set_mode(void *ctx, unsigned int n)
{
	struct intel_display *display = gXgKmsDisplay;
	struct drm_framebuffer *fb;
	const struct drm_display_mode *m;
	char line[160];
	int ret, urep;
	u64 t0;

	struct xg_x3_inst *x = xg_x3_ctx(ctx);

	(void)x;
	if (xg_i915_pm_is_suspended())
		return (XG_KMS_ERR_NOT_READY);
	if (!gXgX3On || display == NULL)
		return (XG_KMS_ERR_NOT_READY);
	xg_x3_lock(x);
	if (!gXgX3Link) {		/* X3k: unplugged */
		xg_x3_unlock();
		return (XG_KMS_ERR_NOT_READY);
	}
	if (n >= gXgX3ModeCount) {	/* X4: checked under the lock (the hotplug worker replaces the list) */
		xg_x3_unlock();
		return (XG_KMS_ERR_BAD_ARGUMENT);
	}
	if ((int)n == gXgX3ModeCur) {
		xg_x3_unlock();
		return (XG_KMS_OK);
	}
	m = gXgX3Modes[n];
	fb = xg_kms_x3_fb(display, m->hdisplay, m->vdisplay);
	if (IS_ERR(fb)) {
		xg_x3_unlock();
		return (XG_KMS_ERR_NO_MEMORY);
	}
	urep = !READ_ONCE(gXgKmsCrtc->cpu_fifo_underrun_disabled);
	gXgX3Surf = 0;		/* the commit puts the placeholder on the plane */
	t0 = ktime_get_ns();
	ret = xg_kms_ext_commit(display, gXgExtCrtc, gXgExtConn, m, gXgAudioEldBytes > 0, fb);
	if (ret != 0 && gXgAudioEldBytes > 0)
		ret = xg_kms_ext_commit(display, gXgExtCrtc, gXgExtConn, m, 0, fb);
	if (ret == 0 && xg_kms_ext_health(display, gXgExtCrtc, (ktime_get_ns() - t0) / 1000, urep) != 0)
		ret = -EIO;
	if (ret == 0) {
		drm_framebuffer_put(gXgX3Fb);
		gXgX3Fb = fb;
		gXgX3ModeCur = (int)n;
		if (gXgAudioEldBytes > 0 && to_intel_crtc_state(gXgExtCrtc->base.state)->has_audio) {
			/* x3: the audio commit invalidated the hardware ELD (hsw_audio_codec_enable); write it again */
			xg_disp_line(display, "audio: A2 X3 set_mode: ELD rewritten for the new mode");
			xg_audio_ext_eld(display, gXgExtCrtc);
		}
	} else {
		/* back to the mode that worked, on its own placeholder */
		const struct drm_display_mode *old = gXgX3Modes[gXgX3ModeCur];

		drm_framebuffer_put(fb);
		(void)xg_kms_ext_commit(display, gXgExtCrtc, gXgExtConn, old, 0, gXgX3Fb);
	}
	xg_kms_update_joiner();
	snprintf(line, sizeof(line), "kms: X3 set_mode %u %dx%d@%d -> %d in %llu us", n, m->hdisplay, m->vdisplay,
	    drm_mode_vrefresh(m), ret, (unsigned long long)((ktime_get_ns() - t0) / 1000));
	xg_disp_line(display, line);
	xg_x3_unlock();
	return (ret == 0 ? XG_KMS_OK : XG_KMS_ERR_UNSUPPORTED);
}

/* X3: as E3's waitVblank, for pipe B */
static unsigned int
xg_x3_wait_vblank(void *ctx, unsigned long long last, unsigned int timeout_us, unsigned long long *count_out,
    unsigned long long *age_ns_out)
{
	struct drm_crtc *crtc;
	struct drm_vblank_crtc *vb;
	ktime_t t;
	s64 age;
	u64 c;

	struct xg_x3_inst *x = xg_x3_ctx(ctx);

	(void)x;
	if (xg_i915_pm_is_suspended())
		return (XG_KMS_ERR_NOT_READY);
	if (count_out == NULL || age_ns_out == NULL || timeout_us == 0 || timeout_us > 1000000U)
		return (XG_KMS_ERR_BAD_ARGUMENT);
	if (!gXgX3On || x->crtc == NULL)
		return (XG_KMS_ERR_NOT_READY);
	crtc = &x->crtc->base;
	if (drm_crtc_vblank_get(crtc) != 0)
		return (XG_KMS_ERR_BUSY);
	vb = drm_crtc_vblank_crtc(crtc);
	(void)wait_event_timeout(vb->queue, drm_crtc_vblank_count(crtc) != last || !READ_ONCE(vb->enabled),
	    usecs_to_jiffies(timeout_us));
	c = drm_crtc_vblank_count_and_time(crtc, &t);
	drm_crtc_vblank_put(crtc);
	age = ktime_to_ns(ktime_sub(ktime_get(), t));
	*count_out = c;
	*age_ns_out = age > 0 ? (unsigned long long)age : 0;
	return (c != last ? XG_KMS_OK : XG_KMS_ERR_BUSY);
}

/*
 * X3 fallback (hardware 12-15 18:29: XeGfxDisplay 0.6.0 refused the KAPI and never presented, so pipe B scanned its
 * empty placeholder -- a black monitor with the backlight on).  If no XeGfxExtFramebuffer has presented a surface
 * XG_X3_WATCH_MS after the extended commit, pipe B becomes the X1 mirror instead: the same mode, the panel's
 * placeholder letterboxed on its plane, gXgExtOn = 1 so the accel's J1 path writes PLANE_SURF_1_B with every frame.
 * gXgX3On goes to 0 first, so a late adapter gets NOT_READY from getInfo/present and stays out (macOS keeps one display).
 */
#include <linux/workqueue.h>
#define XG_X3_WATCH_MS		30000U
static struct delayed_work	gXgX3Watch;
static int			gXgX3WatchInit;

static void
xg_x3_watch_fn(struct work_struct *w)
{
	struct intel_display *display = gXgKmsDisplay;
	struct intel_crtc *crtc = gXgX3Inst[0].crtc;
	const struct drm_display_mode *m;
	char line[192];
	int ret, urep, audio;
	u64 t0;

	(void)w;
	if (display == NULL || crtc == NULL || gXgX3Inst[0].conn == NULL)
		return;
	if (xg_i915_pm_is_suspended()) {
		schedule_delayed_work(&gXgX3Watch, msecs_to_jiffies(5000));
		return;
	}
	mutex_lock(&gXgKmsModeLock);
	if (!gXgX3On || gXgX3Presents != 0 || gXgX3ModeCur < 0) {
		mutex_unlock(&gXgKmsModeLock);
		return;
	}
	gXgX3On = 0;		/* the extended display is given up for this boot */
	gXgX3Surf = 0;
	m = gXgX3Modes[gXgX3ModeCur];
	urep = !READ_ONCE(gXgKmsCrtc->cpu_fifo_underrun_disabled);
	audio = gXgAudioEldBytes > 0;
	t0 = ktime_get_ns();
	ret = xg_kms_ext_commit(display, crtc, gXgExtConn, m, audio, NULL);	/* NULL: the panel's placeholder, letterboxed */
	if (ret != 0 && audio)
		ret = xg_kms_ext_commit(display, crtc, gXgExtConn, m, 0, NULL);
	if (ret == 0 && xg_kms_ext_health(display, crtc, (ktime_get_ns() - t0) / 1000, urep) != 0) {
		if (xg_kms_ext_off(display, crtc, gXgExtConn) == 0 && urep)
			intel_set_cpu_fifo_underrun_reporting(to_i915(display->drm), gXgKmsCrtc->pipe, true);
		ret = -EIO;
	}
	if (ret == 0)
		gXgExtOn = 1;	/* X1: J1 now keeps PLANE_SURF_1_B on every frame */
	xg_kms_update_joiner();
	snprintf(line, sizeof(line), "kms: X3 no extended framebuffer presented in %u s: pipe %c falls back to the X1 mirror "
	    "-> %d%s", XG_X3_WATCH_MS / 1000U, pipe_name(crtc->pipe), ret, ret == 0 ? "" : " (pipe B off)");
	xg_disp_line(display, line);
	mutex_unlock(&gXgKmsModeLock);
}

/* ---- X3k: the hotplug poll ---------------------------------------------------------------------------------------- */
static struct delayed_work	gXgX3Hp;
static int			gXgX3HpInit;

/*
 * X3k / X4: one instance's step of the hotplug poll, gXgKmsModeLock held and gXgX3C selected.  A linked instance watches
 * its connector for an unplug (two dead samples).  An unlinked one takes its own connector back when it is live again,
 * and at ext=3 (X4) also any other external connector no other instance holds (two live samples of the same one).
 */
static int
xg_x3_conn_taken(const struct xg_x3_inst *self, const struct intel_connector *c)
{
	unsigned int i;

	for (i = 0; i < gXgX3NInst; i++)
		if (&gXgX3Inst[i] != self && gXgX3Inst[i].conn == c)
			return (1);
	return (0);
}

static void
xg_x3_hp_one(struct intel_display *display)
{
	struct intel_crtc *crtc = gXgExtCrtc;
	struct intel_connector *conn = gXgExtConn, *cand = NULL;
	struct intel_encoder *enc;
	char line[200];
	unsigned int i;

	if (crtc == NULL)
		return;
	if (gXgX3HpSlept) {
		gXgX3HpSlept = 0;
		snprintf(line, sizeof(line), "kms: X3k wake: re-checking the external connector (pipe %c)",
		    pipe_name(crtc->pipe));
		xg_disp_line(display, line);
	}
	if (gXgX3Link) {
		if (conn == NULL || (enc = intel_attached_encoder(conn)) == NULL)
			return;
		if (intel_digital_port_connected(enc)) {
			gXgX3HpMiss = 0;
			return;
		}
		if (++gXgX3HpMiss < 2)	/* two equal samples in a row (~2 s) before anything changes */
			return;
		gXgX3HpMiss = 0;
		{
			const int ret = xg_kms_ext_off(display, crtc, conn);

			gXgAudioEldBytes = 0;	/* X3k + audio: the pin's ELD went with the pipe (the disable cleared ELD valid) */
			gXgX3Link = 0;
			gXgX3Surf = 0;
			gXgX3Gen++;
			snprintf(line, sizeof(line), "kms: X3k %s unplugged: pipe %c off -> %d (gen %u)", conn->base.name,
			    pipe_name(crtc->pipe), ret, gXgX3Gen);
			xg_disp_line(display, line);
			xg_kms_update_joiner();	/* X4: the other extended pipe gets its surface back */
		}
		return;
	}
	if (conn != NULL && (enc = intel_attached_encoder(conn)) != NULL && intel_digital_port_connected(enc))
		cand = conn;
	for (i = 0; cand == NULL && (gXgX3Multi || conn == NULL) && i < gXgX3NCand; i++) {	/* X6: never bound */
		struct intel_connector *c = gXgX3Cand[i];

		if (c == conn || xg_x3_conn_taken(gXgX3C, c))
			continue;
		enc = intel_attached_encoder(c);
		if (enc == NULL || !(enc->base.possible_crtcs & drm_crtc_mask(&crtc->base)))
			continue;
		if (intel_digital_port_connected(enc))
			cand = c;
	}
	if (cand == NULL) {
		gXgX3HpMiss = 0;
		gXgX3HpCand = NULL;
		return;
	}
	if (cand != gXgX3HpCand) {
		gXgX3HpCand = cand;
		gXgX3HpMiss = 1;
		return;
	}
	if (++gXgX3HpMiss < 2)
		return;
	if (gXgX3HpRetryAt && (int)(gXgX3HpTicks - (unsigned int)gXgX3HpRetryAt) < 0)
		return;	/* a failed replug is retried every 5 s, not every second */
	gXgX3HpMiss = 0;
	conn = cand;
	gXgExtConn = conn;	/* X4: this pipe now serves that connector */
	{
		struct drm_device *dev = display->drm;
		struct drm_connector *dc = &conn->base;
		struct drm_framebuffer *fb;
		const struct drm_display_mode *m;
		int pick, n, ret, urep, audio;
		u64 t0;

		mutex_lock(&dev->mode_config.mutex);
		dc->force = DRM_FORCE_UNSPECIFIED;
		(void)drm_helper_probe_detect(dc, NULL, false);
		n = dc->funcs->fill_modes(dc, 8192, 8192);
		pick = conn->detect_edid != NULL ? xg_kms_x3_capture(display, dc, conn) : -1;
		mutex_unlock(&dev->mode_config.mutex);
		/* the capture replaced the mode list: the indexes getInfo/getMode hand out must follow it at once */
		if (conn->detect_edid != NULL) {
			gXgX3ModeCur = gXgX3ModePref = pick;	/* -1: getInfo answers NOT_READY (the adapter stays offline) */
			gXgX3Gen++;
		}
		if (pick < 0) {
			gXgX3HpRetryAt = (int)gXgX3HpTicks + 5;
			snprintf(line, sizeof(line), "kms: X3k %s plugged but no usable mode (edid %d, modes %d): retry in 5 s",
			    dc->name, conn->detect_edid != NULL, n);
			xg_disp_line(display, line);
			return;
		}
		m = gXgX3Modes[pick];
		fb = xg_kms_x3_fb(display, m->hdisplay, m->vdisplay);
		if (IS_ERR(fb)) {
			gXgX3HpRetryAt = (int)gXgX3HpTicks + 5;
			xg_disp_line(display, "kms: X3k replug: no placeholder framebuffer; retry in 5 s");
			return;
		}
		urep = !READ_ONCE(gXgKmsCrtc->cpu_fifo_underrun_disabled);
		xg_kms_ext_prepare(display, crtc);
		t0 = ktime_get_ns();
		/* X3k + audio (A2/A3): the replug commit asks for audio as the boot commit does; refused -> without */
		audio = xg_display_audio_level() >= 2;
		ret = xg_kms_ext_commit(display, crtc, conn, m, audio, fb);
		if (ret != 0 && audio) {
			audio = 0;
			ret = xg_kms_ext_commit(display, crtc, conn, m, 0, fb);
		}
		if (ret == 0 && xg_kms_ext_health(display, crtc, (ktime_get_ns() - t0) / 1000, urep) != 0) {
			(void)xg_kms_ext_off(display, crtc, conn);
			ret = -EIO;
		}
		if (ret == 0) {
			if (gXgX3Fb != NULL)
				drm_framebuffer_put(gXgX3Fb);
			gXgX3Fb = fb;
			gXgX3ModeCur = gXgX3ModePref = pick;
			gXgX3Surf = 0;
			gXgX3Link = 1;
			gXgX3HpRetryAt = 0;
			gXgX3Gen++;
			xg_kms_update_joiner();
			if (audio && to_intel_crtc_state(crtc->base.state)->has_audio) {
				xg_disp_line(display, "audio: A2 X3k replug: ELD written for the new monitor");
				xg_audio_ext_eld(display, crtc);	/* hardware ELD + codec wake pulse (x3) */
			}
		} else {
			drm_framebuffer_put(fb);
			gXgX3HpRetryAt = (int)gXgX3HpTicks + 5;
			xg_kms_update_joiner();	/* X4: the other extended pipe gets its surface back */
		}
		snprintf(line, sizeof(line), "kms: X3k %s replugged: %dx%d@%d, %u mode(s), EDID %u B -> %d (gen %u)", dc->name,
		    m->hdisplay, m->vdisplay, drm_mode_vrefresh(m), gXgX3ModeCount, gXgX3EdidLen, ret, gXgX3Gen);
		xg_disp_line(display, line);
	}
}

static void
xg_x3_hp_fn(struct work_struct *w)
{
	struct intel_display *display = gXgKmsDisplay;
	unsigned int i;

	(void)w;
	if (display == NULL || gXgX3Inst[0].crtc == NULL || !READ_ONCE(gXgX3On))	/* X6: conn may still be NULL */
		return;		/* the X3 watchdog fell back to the mirror, or X3 never came up: stop polling */
	if (xg_i915_pm_is_suspended()) {
		/*
		 * X3k sleep (with S2: from the first suspend step to the end of resume): no register is read.  The poll keeps
		 * its 1 s cadence, and the first sample after wake compares the live state with the link state again, so a
		 * monitor unplugged or plugged in while the machine slept is handled like a runtime unplug / replug.
		 */
		for (i = 0; i < gXgX3NInst; i++) {
			gXgX3Inst[i].hpmiss = 0;
			gXgX3Inst[i].hpslept = 1;
		}
		goto again;
	}
	gXgX3HpTicks++;
	mutex_lock(&gXgKmsModeLock);
	for (i = 0; i < gXgX3NInst; i++) {
		gXgX3C = &gXgX3Inst[i];
		xg_x3_hp_one(display);
	}
	gXgX3C = &gXgX3Inst[0];
	mutex_unlock(&gXgKmsModeLock);
again:
	schedule_delayed_work(&gXgX3Hp, msecs_to_jiffies(1000));
}

struct xg_x3_kapi {
	unsigned int	magic, version, size, flags;
	unsigned int	(*get_info)(void *, struct xg_x3_info *);
	unsigned int	(*get_edid)(void *, void *, unsigned int, unsigned int *);
	unsigned int	(*get_mode)(void *, unsigned int, struct xg_x3_mode *);
	unsigned int	(*set_mode)(void *, unsigned int);
	unsigned int	(*present)(void *, unsigned int, unsigned int);
	unsigned int	(*wait_vblank)(void *, unsigned long long, unsigned int, unsigned long long *,
			    unsigned long long *);
	unsigned long long reserved[8];
	void		*ctx;
};

_Static_assert(sizeof(struct xg_x3_kapi) == 136, "xg_x3_kapi must stay 136 bytes");

static const struct xg_x3_kapi gXgX3Kapi[XG_X3_MAX_INST] = {
    {
	.magic = XG_X3_KAPI_MAGIC,
	.version = XG_X3_KAPI_VERSION,
	.size = sizeof(struct xg_x3_kapi),
	.flags = 0,
	.get_info = xg_x3_get_info,
	.get_edid = xg_x3_get_edid,
	.get_mode = xg_x3_get_mode,
	.set_mode = xg_x3_set_mode,
	.present = xg_x3_present,
	.wait_vblank = xg_x3_wait_vblank,
	.ctx = &gXgX3Inst[0],
    },
    {
	.magic = XG_X3_KAPI_MAGIC,
	.version = XG_X3_KAPI_VERSION,
	.size = sizeof(struct xg_x3_kapi),
	.flags = 0,
	.get_info = xg_x3_get_info,
	.get_edid = xg_x3_get_edid,
	.get_mode = xg_x3_get_mode,
	.set_mode = xg_x3_set_mode,
	.present = xg_x3_present,
	.wait_vblank = xg_x3_wait_vblank,
	.ctx = &gXgX3Inst[1],
    },
};

const void *xg_display_ext_kapi(void);
const void *
xg_display_ext_kapi(void)
{
	return (gXgX3On ? (const void *)&gXgX3Kapi[0] : NULL);
}

/* X4: the table for extended instance n (0: pipe B, 1: pipe C at ext=3), NULL when that instance is not set up */
const void *xg_display_ext_kapi_n(unsigned int n);
const void *
xg_display_ext_kapi_n(unsigned int n)
{
	if (!gXgX3On || n >= gXgX3NInst || gXgX3Inst[n].crtc == NULL)
		return (NULL);
	return (&gXgX3Kapi[n]);
}

void xg_display_ext_nub_publish_n(unsigned int n);	/* xg_kext.cpp: XeGfxExtDisplayNub n (fb-index n + 1) */

/*
 * X4: instance 1 (pipe C) when the setup filled it, or else idle: no connector yet, link 0, two stand-in modes
 * (3840x2160@60 and 1920x1080@60, CEA timings) and a 3840x2160 placeholder that is never committed.  Its
 * XeGfxExtFramebuffer then starts offline with a scanout large enough for a 4K monitor, and the hotplug poll gives
 * pipe C to the first external connector that turns live and is not pipe B's.
 */
static int
xg_x3_idle_setup(struct intel_display *display, unsigned int idx, struct intel_crtc *crtc)
{
	static const int t[2][9] = {
		{ 594000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250 },
		{ 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125 },
	};
	struct xg_x3_inst *x = &gXgX3Inst[idx];
	struct drm_framebuffer *fb;
	char line[160];
	unsigned int i;

	if (x->crtc != NULL)
		return (0);	/* a second display was connected at boot */
	mutex_lock(&gXgKmsModeLock);
	gXgX3C = x;
	for (i = 0; i < x->modecount; i++)	/* a connector that was probed for pipe C but not committed */
		if (x->modes[i] != NULL)
			drm_mode_destroy(display->drm, x->modes[i]);
	x->modecount = 0;
	for (i = 0; i < 2; i++) {
		struct drm_display_mode *m = drm_mode_create(display->drm);

		if (m == NULL)
			break;
		m->clock = t[i][0];
		m->hdisplay = t[i][1];
		m->hsync_start = t[i][2];
		m->hsync_end = t[i][3];
		m->htotal = t[i][4];
		m->vdisplay = t[i][5];
		m->vsync_start = t[i][6];
		m->vsync_end = t[i][7];
		m->vtotal = t[i][8];
		m->flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC;
		m->type = DRM_MODE_TYPE_DRIVER;
		drm_mode_set_name(m);
		x->modes[i] = m;
		x->modecount = i + 1;
	}
	fb = x->modecount == 2 ? xg_kms_x3_fb(display, 3840, 2160) : ERR_PTR(-ENOMEM);
	if (IS_ERR(fb)) {
		for (i = 0; i < x->modecount; i++)
			drm_mode_destroy(display->drm, x->modes[i]);
		x->modecount = 0;
		gXgX3C = &gXgX3Inst[0];
		mutex_unlock(&gXgKmsModeLock);
		xg_disp_line(display, "kms: X4 idle pipe setup failed");
		return (-ENOMEM);
	}
	x->fb = fb;
	x->modecur = x->modepref = 0;
	x->link = 0;
	x->edidlen = 0;
	x->crtc = crtc;
	x->conn = NULL;
	gXgX3C = &gXgX3Inst[0];
	mutex_unlock(&gXgKmsModeLock);
	snprintf(line, sizeof(line), "kms: X4 pipe %c idle (no display for it at boot): waits for a live external connector "
	    "(%u candidate(s))", pipe_name(crtc->pipe), gXgX3NCand);
	xg_disp_line(display, line);
	return (0);
}

/*
 * X1: once, on the probe thread right after the K2 commit.  No hotplug: the external display must be connected at
 * boot.  HPD may not be armed (K1 skips intel_hpd_init), so an HDMI connector the live status calls disconnected is
 * probed anyway with DDC (connector forced on); only a real EDID counts as connected.
 */
static void
xg_kms_ext_setup(struct intel_display *display)
{
	struct drm_device *dev = display->drm;
	struct drm_connector_list_iter it;
	struct drm_connector *dc;
	struct intel_crtc *crtc, *crtcs[XG_X3_MAX_INST] = { NULL, NULL };
	char line[200];
	int level = xg_display_ext_level(), done = 0;
	const int x3 = xg_display_extend_level() >= 1;	/* X3: extended desktop instead of the mirror */
	unsigned int k = 0;	/* X4: the instance the next connected connector goes to */

	if (level < 1 || gXgKmsFb == NULL || gXgKmsCrtc == NULL)
		return;
	crtc = intel_crtc_for_pipe(display, PIPE_B);
	if (crtc == NULL || crtc == gXgKmsCrtc || to_intel_crtc_state(crtc->base.state)->hw.active || gXgKmsJoined) {
		xg_disp_line(display, "kms: X1 skipped: pipe B missing, busy or joined");
		return;
	}
	crtcs[0] = crtc;
	if (x3 && level >= 3) {	/* X4: a second extended display on pipe C */
		struct intel_crtc *c = intel_crtc_for_pipe(display, PIPE_C);

		if (c == NULL || c == gXgKmsCrtc || to_intel_crtc_state(c->base.state)->hw.active)
			xg_disp_line(display, "kms: X4 pipe C missing or busy: one extended display only");
		else
			crtcs[1] = c;
	}
	gXgX3Multi = crtcs[1] != NULL;
	gXgX3NInst = gXgX3Multi ? 2U : 1U;
	drm_connector_list_iter_begin(dev, &it);
	drm_for_each_connector_iter(dc, &it) {
		struct intel_connector *conn = to_intel_connector(dc);
		struct intel_encoder *enc = intel_attached_encoder(conn);
		const struct drm_display_mode *m, *mirror_m;
		struct drm_framebuffer *x3fb = NULL;
		int live, n, edid, audio, ret, urep, x3pick = -1;
		u64 t0;

		if (dc->connector_type == DRM_MODE_CONNECTOR_eDP || enc == NULL)
			continue;
		if (dc->connector_type != DRM_MODE_CONNECTOR_HDMIA &&
		    !(level >= 2 && dc->connector_type == DRM_MODE_CONNECTOR_DisplayPort))
			continue;
		if (x3 && gXgX3NCand < XG_X3_MAX_CAND)	/* X6: also with one pipe (cold hotplug) */
			gXgX3Cand[gXgX3NCand++] = conn;	/* X4: the hotplug poll may give it a pipe later */
		if (done)
			continue;
		gXgX3C = &gXgX3Inst[k];	/* X4: probe thread, nothing else uses the X3 state yet */
		crtc = crtcs[k];
		if (!(enc->base.possible_crtcs & drm_crtc_mask(&crtc->base)))
			continue;
		mutex_lock(&dev->mode_config.mutex);
		live = drm_helper_probe_detect(dc, NULL, false);
		if (live != connector_status_connected && dc->connector_type == DRM_MODE_CONNECTOR_HDMIA)
			dc->force = DRM_FORCE_ON;
		n = dc->funcs->fill_modes(dc, 8192, 8192);
		edid = conn->detect_edid != NULL;
		m = edid ? xg_kms_ext_pick(dc) : NULL;
		mirror_m = m;
		if (x3 && m != NULL) {
			x3pick = xg_kms_x3_capture(display, dc, conn);
			if (x3pick >= 0)
				m = gXgX3Modes[x3pick];
		}
		mutex_unlock(&dev->mode_config.mutex);
		snprintf(line, sizeof(line), "kms: X1 connector %s encoder %s: live %d edid %d modes %d%s pick %dx%d@%d",
		    dc->name, enc->base.name, live, edid, n, dc->force == DRM_FORCE_ON ? " (forced DDC probe)" : "",
		    m ? m->hdisplay : 0, m ? m->vdisplay : 0, m ? drm_mode_vrefresh(m) : 0);
		xg_disp_line(display, line);
		if (m == NULL) {
			dc->force = DRM_FORCE_UNSPECIFIED;
			continue;
		}
		if (x3pick >= 0) {
			x3fb = xg_kms_x3_fb(display, m->hdisplay, m->vdisplay);
			if (IS_ERR(x3fb)) {
				snprintf(line, sizeof(line), "kms: X3 placeholder %dx%d failed (%ld): mirroring instead",
				    m->hdisplay, m->vdisplay, PTR_ERR(x3fb));
				xg_disp_line(display, line);
				x3fb = NULL;
			}
		} else if (x3) {
			xg_disp_line(display, "kms: X3 no usable extended mode (<= 3840x2400, 23..61 Hz): mirroring instead");
		}
		if (x3fb == NULL && k > 0) {	/* X4: the second pipe is never a mirror */
			dc->force = DRM_FORCE_UNSPECIFIED;
			continue;
		}
		if (x3fb == NULL)
			m = mirror_m;	/* X1's own choice for the mirror */
		if (m == NULL) {
			dc->force = DRM_FORCE_UNSPECIFIED;
			continue;
		}
		xg_x3_lock(&gXgX3Inst[k]);
		urep = !READ_ONCE(gXgKmsCrtc->cpu_fifo_underrun_disabled);
		xg_kms_ext_prepare(display, crtc);	/* X2 */
		t0 = ktime_get_ns();
		/* A2: with audio first; a refused audio commit falls back to the 743c6aac commit (audio off) */
		audio = xg_display_audio_level() >= 2;
		ret = xg_kms_ext_commit(display, crtc, conn, m, audio, x3fb);
		if (ret != 0 && audio) {
			audio = 0;
			ret = xg_kms_ext_commit(display, crtc, conn, m, 0, x3fb);
		}
		/* X2: keep the eDP: a mirror that broke pipe A is taken down again (the internal panel wins) */
		if (ret == 0 && xg_kms_ext_health(display, crtc, (ktime_get_ns() - t0) / 1000, urep) != 0) {
			if (xg_kms_ext_off(display, crtc, conn) == 0 && urep)
				intel_set_cpu_fifo_underrun_reporting(to_i915(display->drm), gXgKmsCrtc->pipe, true);
			ret = -EIO;
			audio = 0;
			done = 1;	/* no second connector: one try per boot */
		}
		if (ret == 0 && x3fb != NULL) {
			/* X3: pipe B is its own display; no J1/X1 mirror (gXgExtOn stays 0) */
			gXgExtCrtc = crtc;
			gXgExtConn = conn;
			gXgX3Fb = x3fb;
			gXgX3ModeCur = gXgX3ModePref = x3pick;
			gXgX3Link = 1;
			gXgX3On = 1;
			xg_kms_update_joiner();
			snprintf(line, sizeof(line), "kms: X3 extend ON pipe %c %s %dx%d@%d pitch %u, %u mode(s), EDID %u B",
			    pipe_name(crtc->pipe), dc->name, m->hdisplay, m->vdisplay, drm_mode_vrefresh(m), x3fb->pitches[0],
			    gXgX3ModeCount, gXgX3EdidLen);
			xg_disp_line(display, line);
			if (++k >= gXgX3NInst)	/* X4: both pipes have a display */
				done = 1;
		} else if (ret == 0) {
			gXgExtCrtc = crtc;
			gXgExtConn = conn;
			gXgExtOn = 1;
			xg_kms_update_joiner();	/* the delta, a new gen, the log line */
			done = 1;
		} else {
			if (x3fb != NULL)
				drm_framebuffer_put(x3fb);
			dc->force = DRM_FORCE_UNSPECIFIED;
		}
		xg_x3_unlock();
		if (ret == 0 && audio)
			xg_audio_ext_eld(display, crtc);
	}
	drm_connector_list_iter_end(&it);
	gXgX3C = &gXgX3Inst[0];
	/*
	 * X6 (cold hotplug, hardware 12-16 02:41): nothing connected at boot (or no commit worked, pipe A untouched).  With
	 * the extended desktop on, pipe B starts idle as pipe C does (X4): its XeGfxExtFramebuffer starts offline, the
	 * hotplug poll scans every external connector, and the first live one gets the whole X3 setup (EDID, modes, commit
	 * with audio, ELD) at runtime.  The X3 watchdog is not armed (there was no boot display to fall back from).
	 */
	if (x3 && !gXgX3On && !gXgExtOn && !done && gXgX3NCand > 0 && xg_x3_idle_setup(display, 0, crtcs[0]) == 0) {
		gXgX3On = 1;
		gXgX3Cold = 1;
		xg_disp_line(display, "kms: X6 cold hotplug: no external display at boot; pipe B idle, the hotplug poll will "
		    "set it up on the first plug");
	}
	if (gXgX3Multi && (!gXgX3On || xg_x3_idle_setup(display, 1, crtcs[1]) != 0)) {
		gXgX3Multi = 0;	/* X4: no extended display at all, or no idle instance: one pipe as before */
		gXgX3NInst = 1;
	}
	if (!done && k == 0 && !gXgX3Cold)
		xg_disp_line(display, "kms: X1 no external display mirrored (none connected at boot, or every commit refused)");
	if (gXgX3On) {
		xg_display_ext_nub_publish();	/* X3: the second IOFramebuffer's nub */
		if (gXgX3Multi)
			xg_display_ext_nub_publish_n(1);	/* X4: the third IOFramebuffer's nub (pipe C) */
		if (!gXgX3WatchInit) {
			INIT_DELAYED_WORK(&gXgX3Watch, xg_x3_watch_fn);
			gXgX3WatchInit = 1;
		}
		if (!gXgX3Cold)	/* X6: no boot display to fall back from */
			schedule_delayed_work(&gXgX3Watch, msecs_to_jiffies(XG_X3_WATCH_MS));
		if (xg_display_hotplug_level() >= 1 || gXgX3Cold) {	/* X3k: unplug / replug at runtime (X6: always when cold) */
			if (!gXgX3HpInit) {
				INIT_DELAYED_WORK(&gXgX3Hp, xg_x3_hp_fn);
				gXgX3HpInit = 1;
			}
			schedule_delayed_work(&gXgX3Hp, msecs_to_jiffies(5000));
			xg_disp_line(display, "kms: X3k hotplug poll armed (1 s, live status, NVRAM xegfx-disp-hotplug=1)");
		}
	}
}

/*
 * Fastboot (boot-arg xegfxfastboot, default 0 = the K2 boot commit exactly as before).  Without it the panel goes
 * black at the takeover: the K2 commit is a full modeset (pipe, port and panel power off and on, ~1.1 s) onto a
 * placeholder whose pages are zero, and it stays black until XeGfxDisplay's first present.
 *   bit 0: copy the boot console image (boot.efi's logo and the kernel's progress bar, still on the GOP framebuffer)
 *          into the placeholder before the commit, so the plane keeps showing the logo.
 *   bit 1: when the firmware pipe already runs the panel's preferred mode, commit the read-out state with the
 *          placeholder on the plane, as intel_initial_commit() does (i915 fastboot: a plane update or fastset, no
 *          power cycle).  Refused or failed: the full 60 Hz modeset follows, as before.
 * Only the preferred-mode boot path; a K4 boot (saved desktop differs) is unchanged.
 */
static int
xg_kms_fastboot_level(void)
{
	int v = 0;

	getenv_int("xegfxfastboot", &v);
	return (v & 3);
}

extern int xg_boot_console(unsigned long long *phys, unsigned int *w, unsigned int *h, unsigned int *rowbytes,
    unsigned int *depth);

static void
xg_kms_fastboot_copy(struct intel_display *display, struct drm_i915_gem_object *obj, const struct drm_framebuffer *fb)
{
	unsigned long long phys;
	unsigned int w, h, rb, depth, y, pitch = fb->pitches[0];
	u64 t0 = ktime_get_ns();
	u8 *src, *dst;
	char line[200];

	if (obj == NULL || xg_boot_console(&phys, &w, &h, &rb, &depth) != 0) {
		xg_disp_line(display, "kms: fastboot copy skipped: the boot console is not the firmware's any more");
		return;
	}
	if (w != fb->width || h != fb->height || depth != 32 || rb < w * 4U || (u64)pitch * h > obj->base.size) {
		snprintf(line, sizeof(line), "kms: fastboot copy skipped: console %ux%u depth %u rowbytes %u, plane %ux%u",
		    w, h, depth, rb, fb->width, fb->height);
		xg_disp_line(display, line);
		return;
	}
	/* the console's own memory type (WC); the kernel keeps drawing the progress bar there until IOGraphics takes it */
	src = ioremap_wc(phys, (unsigned long)rb * h);
	if (src == NULL) {
		xg_disp_line(display, "kms: fastboot copy skipped: console map failed");
		return;
	}
	dst = i915_gem_object_pin_map_unlocked(obj, I915_MAP_WB);
	if (IS_ERR(dst)) {
		iounmap(src);
		xg_disp_line(display, "kms: fastboot copy skipped: placeholder map failed");
		return;
	}
	for (y = 0; y < h; y++)
		memcpy(dst + (size_t)y * pitch, src + (size_t)y * rb, (size_t)w * 4U);
	__i915_gem_object_flush_map(obj, 0, (unsigned long)pitch * h);	/* display reads uncached */
	i915_gem_object_unpin_map(obj);
	iounmap(src);
	snprintf(line, sizeof(line), "kms: fastboot copy: console %ux%u rowbytes %u -> placeholder pitch %u in %llu us",
	    w, h, rb, pitch, (unsigned long long)((ktime_get_ns() - t0) / 1000));
	xg_disp_line(display, line);
}

/*
 * fastboot bit 1 needs vblank interrupts on the inherited pipe.  K1 skips intel_sanitize_crtc(), which is where i915
 * turns vblank on for every pipe the firmware lit (drm_crtc_vblank_reset + intel_crtc_vblank_on); a full modeset
 * turns it on in crtc_enable, a fastset never does.  Without it every later commit on pipe A waited the 10 s
 * flip_done timeout (12-17 02:53: readout commit, C1 cursor, A1 setPlane) and the plane was reprogrammed outside
 * vblank evasion (white strips).  Do what sanitize does, then prove a vblank arrives within 100 ms; if none does,
 * turn it off again and let the caller take the full modeset.
 */
static bool
xg_kms_fastboot_vblank_on(struct intel_display *display, struct intel_crtc *crtc)
{
	const struct intel_crtc_state *cs = to_intel_crtc_state(crtc->base.state);
	u64 c0, c1;
	int i;
	char line[160];

	/*
	 * 50: the pipe's DE interrupt enables.  gen8_de_irq_postinstall() sets IER only for pipes whose power domain
	 * i915 already counted as on; at K1 that was not yet pipe A, and a full modeset sets it later through the
	 * power well's post_enable.  A fastset never does, so vblank stayed silent (03:18: the counter moved once, from
	 * the enable-time hardware read, and flip_done waited 10 s).  Do what post_enable does for this pipe.
	 */
	gen8_irq_power_well_post_enable(to_i915(display->drm), BIT(crtc->pipe));
	drm_crtc_vblank_reset(&crtc->base);
	intel_crtc_vblank_on(cs);
	if (drm_crtc_vblank_get(&crtc->base) != 0) {
		intel_crtc_vblank_off(cs);
		xg_disp_line(display, "kms: fastboot skipped: vblank get failed on the firmware pipe");
		return (false);
	}
	/* two counted interrupts, not one: enabling vblank already bumps the counter once from the hardware frame count */
	c0 = drm_crtc_vblank_count(&crtc->base);
	for (i = 0; i < 10 && drm_crtc_vblank_count(&crtc->base) < c0 + 2; i++)
		msleep(10);
	c1 = drm_crtc_vblank_count(&crtc->base);
	drm_crtc_vblank_put(&crtc->base);
	if (c1 < c0 + 2) {
		intel_crtc_vblank_off(cs);
		xg_disp_line(display, "kms: fastboot skipped: no vblank interrupts on the firmware pipe within 100 ms");
		return (false);
	}
	snprintf(line, sizeof(line), "kms: fastboot vblank on: %s counter %llu -> %llu", crtc->base.name,
	    (unsigned long long)c0, (unsigned long long)c1);
	xg_disp_line(display, line);
	return (true);
}

/* a fastset waits for one or two vblanks; anything near the 10 s flip_done timeout means it did not latch cleanly */
#define XG_FASTBOOT_MAX_US	150000ULL

/*
 * 50: the fastset commit, nonblocking, with flip_done waited for at most 150 ms in real time.  Only a true fastset
 * (no modeset) is committed: check first, -EAGAIN when i915 wants a modeset or an encoder refuses initial_fastset.
 * If flip_done does not come in time, complete it ourselves so the next commit (the fallback modeset) does not wait
 * drm's 10 s dependency timeout on it (03:18: 2 x 10 s); its event, if armed later, completes it again (harmless).
 */
static int
xg_kms_fastboot_commit(struct intel_display *display, struct intel_crtc *crtc, struct drm_framebuffer *fb,
    unsigned long long *us_out, const char **what)
{
	struct intel_plane *primary = to_intel_plane(crtc->base.primary);
	struct drm_crtc_commit *commit = NULL;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *state, *hold = NULL;
	struct intel_crtc_state *cs;
	struct drm_plane_state *ps;
	struct intel_encoder *encoder;
	u64 t0 = ktime_get_ns(), t1 = 0, t2 = 0;
	int ret, hw = -1, wst = -1, inl = 0, dsb = -1;
	struct drm_i915_private *i915 = to_i915(display->drm);
	bool saved_dsb = i915->display.params.enable_dsb;

	*what = "-";
	/*
	 * 53: no DSB for this commit.  A commit that only updates planes (no modeset, no fastset, no scaler) is
	 * executed by the Display State Buffer (intel_atomic_dsb_finish: use_dsb) and its flip event is sent only from
	 * the DSB interrupt (intel_update_crtc -> crtc->dsb_event -> intel_dsb_irq_handler).  No other commit in this
	 * port takes that path (K2/K3 are modesets, the cursor is a legacy update); 04:55 showed the tail running past
	 * 20 ms and never reaching flip_done.  Without DSB i915 uses vblank evasion + MMIO + intel_crtc_arm_vblank_event,
	 * the path every other commit here uses.  Restored before returning.
	 */
	state = drm_atomic_state_alloc(display->drm);
	if (state == NULL)
		return (-ENOMEM);
	i915->display.params.enable_dsb = false;
	drm_modeset_acquire_init(&ctx, 0);
	state->acquire_ctx = &ctx;
	to_intel_atomic_state(state)->internal = true;
retry:
	cs = intel_atomic_get_crtc_state(state, crtc);
	if (IS_ERR(cs)) {
		ret = PTR_ERR(cs);
		goto out;
	}
	ret = drm_atomic_add_affected_planes(state, &crtc->base);
	if (ret)
		goto out;
	/*
	 * 52: no color_mgmt_changed (intel_initial_commit sets it to load i915's default LUT).  With it, a no-modeset
	 * commit sends its event from a drm_vblank_work (intel_crtc_needs_vblank_work) instead of arming it at
	 * intel_pipe_update_end; the firmware's LUT is what the panel shows now anyway, and the colour path (K-colour)
	 * programs WindowServer's gamma later.  The event then goes the way the K2 modeset's does.
	 */
	for_each_intel_encoder_mask(display->drm, encoder, cs->uapi.encoder_mask)
		if (encoder->initial_fastset_check != NULL && !encoder->initial_fastset_check(encoder, cs)) {
			ret = -EAGAIN;
			goto out;
		}
	ps = drm_atomic_get_plane_state(state, &primary->base);
	if (IS_ERR(ps)) {
		ret = PTR_ERR(ps);
		goto out;
	}
	ret = drm_atomic_set_crtc_for_plane(ps, &crtc->base);
	if (ret)
		goto out;
	drm_atomic_set_fb_for_plane(ps, fb);
	ps->src_x = ps->src_y = 0;
	ps->src_w = (u32)fb->width << 16;
	ps->src_h = (u32)fb->height << 16;
	ps->crtc_x = ps->crtc_y = 0;
	ps->crtc_w = fb->width;
	ps->crtc_h = fb->height;
	ret = drm_atomic_check_only(state);
	if (ret == 0 && intel_crtc_needs_modeset(cs))
		ret = -EAGAIN;	/* a modeset here would only repeat the fallback's blank, without its 8 bpc/DRRS rules */
	if (ret == 0) {
		*what = cs->update_pipe ? "fastset" : "unchanged";
		t1 = ktime_get_ns();
		hold = drm_atomic_state_get(state);	/* 52: keeps commit_work addressable after the commit returns */
		ret = drm_atomic_nonblocking_commit(state);
		t2 = ktime_get_ns();
		if (ret == 0 && cs->uapi.commit != NULL)
			commit = drm_crtc_commit_get(cs->uapi.commit);
	}
out:
	if (ret == -EDEADLK) {
		if (hold != NULL) {
			drm_atomic_state_put(hold);
			hold = NULL;
		}
		drm_atomic_state_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (ret == 0)
		gXgKmsCommitted = 1;
	drm_atomic_state_put(state);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (commit != NULL) {
		/*
		 * 51: the 150 ms bound starts when the commit is queued.  drm_atomic_nonblocking_commit() pins the
		 * placeholder for scanout before it returns (prepare_fb: 36.9 MB shmem object, cache level + GGTT bind),
		 * while the panel still shows the firmware plane; 03:40 spent the whole budget there and gave up at 152 ms.
		 */
		/*
		 * 52: 04:02 timed out with hw_done unset (i915 signals hw_done only after flip_done, so that alone does not
		 * say whether the i915_flip work ever started).  After 20 ms, if commit_work is still only queued, take it
		 * off the queue and run the commit tail here, as a blocking commit would; if it is running, keep waiting
		 * up to the 150 ms bound.  The log says which (work state 2 = queued, 3 = running, 0 = done).
		 */
		if (wait_for_completion_timeout(&commit->flip_done, msecs_to_jiffies(20)) == 0 && hold != NULL) {
			wst = atomic_read(&hold->commit_work.state);
			if (cancel_work(&hold->commit_work)) {
				inl = 1;
				hold->commit_work.func(&hold->commit_work);	/* intel_atomic_commit_work: the tail */
			}
		}
		if (!completion_done(&commit->flip_done) &&
		    wait_for_completion_timeout(&commit->flip_done, usecs_to_jiffies(XG_FASTBOOT_MAX_US) + 1) == 0) {
			hw = try_wait_for_completion(&commit->hw_done) ? 1 : 0;
			complete_all(&commit->flip_done);
			ret = -ETIMEDOUT;
		}
		drm_crtc_commit_put(commit);
	}
	if (hold != NULL) {
		dsb = cs->use_dsb ? 1 : 0;	/* cs is held by hold; the tail sets use_dsb in intel_atomic_dsb_finish */
		drm_atomic_state_put(hold);
	}
	i915->display.params.enable_dsb = saved_dsb;
	*us_out = (ktime_get_ns() - t0) / 1000;
	if (t1 != 0) {
		char line[200];

		snprintf(line, sizeof(line), "kms: fastboot timing: check %llu us, prepare+queue %llu us, flip_done wait %llu us; "
		    "work state at 20 ms %d%s%s; use_dsb %d", (unsigned long long)((t1 - t0) / 1000),
		    (unsigned long long)((t2 - t1) / 1000), (unsigned long long)((ktime_get_ns() - t2) / 1000), wst,
		    inl ? ", tail run inline" : "", hw < 0 ? "" : hw ? "; hw_done yes" : "; hw_done no", dsb);
		xg_disp_line(display, line);
	}
	return (ret);
}

/* fastboot bit 1: the firmware pipe drives the eDP in the preferred mode m */
static bool
xg_kms_fastboot_match(struct intel_crtc *active, struct intel_connector *edp, const struct drm_display_mode *m)
{
	const struct intel_crtc_state *s = to_intel_crtc_state(active->base.state);
	const struct drm_display_mode *a = &s->hw.adjusted_mode;

	return (edp->base.state != NULL && edp->base.state->crtc == &active->base && s->hw.active &&
	    a->crtc_hdisplay == m->hdisplay && a->crtc_vdisplay == m->vdisplay && a->crtc_htotal == m->htotal &&
	    a->crtc_vtotal == m->vtotal && abs(a->crtc_clock - m->clock) <= m->clock / 100 && !s->joiner_pipes);
}

void
xg_display_kms_check(struct intel_display *display)
{
	struct drm_i915_private *i915 = to_i915(display->drm);
	struct drm_connector_list_iter it;
	struct drm_connector *dc;
	struct intel_connector *edp = NULL;
	struct intel_crtc *crtc, *active = NULL;
	struct drm_framebuffer *fb = NULL;
	struct drm_mode_fb_cmd2 cmd = {};
	struct drm_i915_gem_object *obj;
	const struct drm_display_mode *m;
	const struct drm_display_mode *booted = NULL;
	unsigned long debug = __drm_debug;
	char tag[48];

	for_each_intel_crtc(display->drm, crtc)
		if (active == NULL && to_intel_crtc_state(crtc->base.state)->hw.active)
			active = crtc;
	drm_connector_list_iter_begin(display->drm, &it);
	drm_for_each_connector_iter(dc, &it)
		if (edp == NULL && dc->connector_type == DRM_MODE_CONNECTOR_eDP)
			edp = to_intel_connector(dc);
	drm_connector_list_iter_end(&it);
	if (active == NULL || edp == NULL) {
		xg_disp_line(display, active == NULL ? "kms: check skipped: no active pipe" : "kms: check skipped: no eDP");
		return;
	}
	xg_kms_diag(display, edp);

	/* the adapter's scanout geometry; K2 commits with this, the accel keeps writing PLANE_SURF over it */
	/* HP: the panel's own preferred size (ArrowWhatever hardcoded its 2560x1600 panel here) */
	{
		const struct drm_display_mode *pm = intel_panel_preferred_fixed_mode(edp);

		cmd.width = (pm != NULL && pm->hdisplay > 0) ? pm->hdisplay : 1920;
		cmd.height = (pm != NULL && pm->vdisplay > 0) ? pm->vdisplay : 1200;
	}
	cmd.pixel_format = DRM_FORMAT_XRGB8888;
	cmd.pitches[0] = cmd.width * 4;
	/* sized for the largest scaled desktop (A1), so every placeholder size is a framebuffer over the same pages */
	obj = i915_gem_object_create_shmem(i915, PAGE_ALIGN(XG_KMS_PLANE_MAX_W * 4U * XG_KMS_PLANE_MAX_H));
	if (IS_ERR(obj))
		xg_disp_line(display, "kms: placeholder fb: shmem object failed; checking with the plane off");
	else {
		fb = intel_framebuffer_create(intel_bo_to_drm_bo(obj), &cmd);
		if (xg_display_kms_level() >= 3 && !IS_ERR(fb))
			gXgKmsObj = obj;	/* keep our reference for setPlane */
		else
			i915_gem_object_put(obj);
		if (IS_ERR(fb)) {
			xg_disp_line(display, "kms: placeholder fb: framebuffer create failed; checking with the plane off");
			fb = NULL;
		}
	}

	/* drm.debug only for the K2a checks: at kms=3 its output made the boot commit take 12.7 s instead of 1 s */
	if (xg_display_kms_level() == 2)
		__drm_debug |= BIT(DRM_UT_KMS) | BIT(DRM_UT_ATOMIC);
	/* K2 boots skip the checks: K2a.3 answered them, and with drm.debug on they cost ~30 s of stage 4's budget */
	if (xg_display_kms_level() == 2)
		xg_kms_check_one(display, active, edp, fb, NULL, false, 0, false, "readout");
	/*
	 * K2a.2 showed why every mode came out as HBR3 x4 at 18 bpp: the VBT declares seamless DRRS, so
	 * intel_dp_mode_clock() sizes the link for the panel's highest fixed mode (300 Hz, 1.387 GHz) and a refresh change
	 * is only an M/N update -- and 300 Hz uncompressed only fits HBR3 x4 at 6 bpc.  K2a.3 checks the plan for K2/K3
	 * with DRRS off (each mode sized for itself, a full modeset per refresh change, as NVKMS does): every fixed mode
	 * as i915 would pick it, at 8 bpc (the firmware's and NVKMS's input depth), and the high refresh rates with DSC.
	 */
	xg_disp_line(display, edp->panel.vbt.drrs_type == DRRS_TYPE_SEAMLESS ?
	    "kms: VBT DRRS seamless -> off for the K2a.3 checks" : "kms: VBT DRRS not seamless");
	edp->panel.vbt.drrs_type = DRRS_TYPE_NONE;
	list_for_each_entry(m, &edp->panel.fixed_modes, head) {
		if (xg_display_kms_level() != 2)
			break;
		int hz = drm_mode_vrefresh(m);

		snprintf(tag, sizeof(tag), "%dx%d@%d", m->hdisplay, m->vdisplay, hz);
		xg_kms_check_one(display, active, edp, fb, m, false, 0, false, tag);
		snprintf(tag, sizeof(tag), "%dx%d@%d/8bpc", m->hdisplay, m->vdisplay, hz);
		xg_kms_check_one(display, active, edp, fb, m, false, 8, false, tag);
		if (hz > 60) {
			snprintf(tag, sizeof(tag), "%dx%d@%d/8bpc+dsc", m->hdisplay, m->vdisplay, hz);
			xg_kms_check_one(display, active, edp, fb, m, true, 8, false, tag);
		}
	}
	/*
	 * K2 (kms=3): the first commit of i915's own, where intel_initial_commit() would make it -- before the adapter
	 * publishes its nub.  A full modeset onto the panel's preferred mode (60 Hz) with what K2a.3 checked: DRRS off,
	 * 8 bpc (2.16 GHz x4, 24 bpp, no DSC), PSR off, the placeholder framebuffer on the primary plane (prepare_fb pins
	 * it into the GGTT; its pages are zero, so the panel shows black until the first flip).  The accel then writes
	 * PLANE_SURF_1_A over it exactly as it wrote over the firmware's plane: same format, size and stride, and the
	 * watermarks/DDB are now i915's.  NVKMS takes the panel the same way (docs/31 §31.4: black takeover, then a full
	 * modeset at 60 Hz).  Nothing commits without a placeholder fb: the plane would come back off.
	 */
	if (xg_display_kms_level() >= 3) {
		m = intel_panel_preferred_fixed_mode(edp);
		if (fb == NULL || m == NULL)
			xg_disp_line(display, fb == NULL ? "kms: commit skipped: no placeholder fb" :
			    "kms: commit skipped: no fixed mode");
		else {
			unsigned int bw, bh;
			const struct drm_display_mode *want = xg_kms_boot_pick(edp, m, &bw, &bh);

			/*
			 * K4: straight into the mode the adapter last set -- the refresh WindowServer will ask for and the
			 * desktop on the plane, joined when one pipe cannot carry it -- so the desktop comes up without the
			 * 60 Hz commit, a refresh modeset and a joiner modeset after it.  The same rules as K3/J1 (8 bpc, DSC
			 * above 60 Hz, PSR off).  A refused commit leaves the pipe as it was; the 60 Hz commit follows.
			 */
			if (want != NULL && (want != m || bw != fb->width || bh != fb->height)) {
				struct drm_mode_fb_cmd2 bcmd = {};
				struct drm_framebuffer *bfb = fb;
				int hz = drm_mode_vrefresh(want);

				if (bw != fb->width || bh != fb->height) {
					bcmd.width = bw;
					bcmd.height = bh;
					bcmd.pixel_format = DRM_FORMAT_XRGB8888;
					bcmd.pitches[0] = bw * 4U;
					bfb = gXgKmsObj != NULL ? intel_framebuffer_create(intel_bo_to_drm_bo(gXgKmsObj), &bcmd) :
					    ERR_PTR(-ENOENT);
				}
				if (IS_ERR(bfb))
					xg_disp_line(display, "kms: K4 boot mode: no placeholder at the saved desktop; 60 Hz");
				else {
					gXgKmsDisplay = display;	/* xg_kms_needs_joiner() reads its limits */
					edp->force_joined_pipes = xg_kms_needs_joiner(want, bw, bh) ? 2 : 0;
					snprintf(tag, sizeof(tag), "K4 %dx%d@%d desktop %ux%u%s", want->hdisplay, want->vdisplay, hz,
					    bw, bh, edp->force_joined_pipes ? "+joiner" : "");
					gXgKmsLastCommitRet = -EINVAL;
					xg_kms_check_one(display, active, edp, bfb, want, hz > 60, 8, true, tag);
					if (gXgKmsLastCommitRet == 0) {
						if (bfb != fb) {
							drm_framebuffer_put(fb);
							fb = bfb;
						}
						booted = want;
						gXgBootSaved = 1;
					} else {
						if (bfb != fb)
							drm_framebuffer_put(bfb);
						edp->force_joined_pipes = 0;
						xg_disp_line(display, "kms: K4 boot mode refused; the panel's preferred mode instead");
					}
				}
			}
			if (booted == NULL && (xg_kms_fastboot_level() & 1))
				xg_kms_fastboot_copy(display, gXgKmsObj, fb);
			if (booted == NULL && (xg_kms_fastboot_level() & 2)) {
				if (xg_kms_fastboot_match(active, edp, m)) {
					if (xg_kms_fastboot_vblank_on(display, active)) {
						unsigned long long us;
						const char *what;
						int rc = xg_kms_fastboot_commit(display, active, fb, &us, &what);
						char line[160];

						snprintf(line, sizeof(line), "kms: fastboot commit %s: %d, flip_done in %llu us%s", what, rc,
						    us, rc == 0 ? "" : "; the full modeset instead");
						xg_disp_line(display, line);
						if (rc == 0)
							booted = m;
					}
				} else
					xg_disp_line(display, "kms: fastboot skipped: the firmware pipe is not the eDP's preferred mode");
			}
			if (booted == NULL) {
				snprintf(tag, sizeof(tag), "%dx%d@%d/8bpc", m->hdisplay, m->vdisplay, drm_mode_vrefresh(m));
				xg_kms_check_one(display, active, edp, fb, m, false, 8, true, tag);
				booted = m;
			}
		}
	}
	__drm_debug = debug;
	if (xg_display_kms_level() >= 3 && gXgKmsCommitted) {
		xg_kms_capture_fixed_modes(display, active, edp, fb, booted);
		/*
		 * K3: setMode runs on the adapter's thread.  i915 lets only the probe thread touch the display until
		 * intel_display_driver_register() opens it to all, and K1 skips register; open it here instead.
		 */
		intel_display_driver_enable_user_access(display);
		xg_kms_update_joiner();
		wmb();
		WRITE_ONCE(gXgKmsModesReady, 1);
	}
	/* A1 (HP): power the display audio codec for the HDA link (NVRAM xegfx-disp-audio >= 1; off: nothing) */
	if (xg_display_kms_level() >= 3 && gXgKmsCommitted)
		xg_audio_power_up(display);
	/* X1 (HP): an external display connected at boot mirrors the desktop on pipe B */
	if (xg_display_kms_level() >= 3 && gXgKmsCommitted)
		xg_kms_ext_setup(display);
	if (fb != NULL)
		drm_framebuffer_put(fb);	/* a committed plane state holds its own reference */
	if (xg_display_kms_level() >= 3)
		xg_display_kms_dump(display);	/* the crtc as i915 now knows it, after the commit */
}

/* core19: debug.xegfx_psr.  set < 0: read (-2 when the display is not adopted); else write display->params.enable_psr */
int xg_display_psr_param(int set);
int
xg_display_psr_param(int set)
{
	if (gXgKmsDisplay == NULL)
		return (-2);
	if (set >= 0)
		gXgKmsDisplay->params.enable_psr = set;
	return (gXgKmsDisplay->params.enable_psr < 0 ? 0 : gXgKmsDisplay->params.enable_psr);
}

/*
 * core19c: PSR1 frontbuffer hook and status.
 *
 * Linux (intel_psr.c DOC, intel_psr_invalidate/intel_psr_flush) leans on the hardware for plane flips: any write to a
 * plane/pipe/cursor register (PLANE_SURF, CUR_BASE/CUR_POS; i915 never sets PIPE_MISC[21] PSR_MASK_PIPE_REG_WRITE or
 * CHICKEN_PIPESL_1[11] SKL_PSR_MASK_PLANE_FLIP) exits PSR1 and the hardware re-enters it after idle frames.  Memory
 * writes are NOT tracked (EDP_PSR_DEBUG masks MEMUP), so i915 calls intel_psr_invalidate()/intel_psr_flush() with a
 * non-flip origin, and the flush ends in psr_force_hw_tracking_exit() (CURSURFLIVE = 0) plus psr.work, which re-arms PSR.
 * The accel's zero-copy flips and the cursor are register writes (tracked).  Its CPU-copy path into the scanout buffer
 * is a memory write that, for an unchanged PLANE_SURF, never touches a register: that is the one place the display has
 * to be told.  The accel calls the "xgPsrFlush" platform function after such a copy; it is ORIGIN_DIRTYFB for the pipe.
 * Cheap and a no-op while PSR is off (the default).
 */
#include "intel_psr.h"
#include "intel_psr_regs.h"
#include "intel_frontbuffer.h"

int xg_i915_is_d0(void);			/* xg_i915_pm.c: PMCSR says D0 */
static unsigned long long gXgPsrFlushes;	/* flushes that reached intel_psr_flush */
static unsigned long long gXgPsrFlushNoop;	/* flushes dropped: not adopted, PSR off, or GPU not in D0 */

int xg_display_psr_flush(unsigned int pipe);
int
xg_display_psr_flush(unsigned int pipe)
{
	struct intel_display *display = gXgKmsDisplay;

	if (display == NULL || pipe >= 4 || display->params.enable_psr <= 0 || !xg_i915_is_d0()) {
		gXgPsrFlushNoop++;
		return (0);
	}
	intel_psr_flush(display, INTEL_FRONTBUFFER_ALL_MASK(pipe), ORIGIN_DIRTYFB);
	gXgPsrFlushes++;
	return (0);
}

static const char *
xg_psr1_state(u32 st)
{
	static const char *const n[8] = { "IDLE", "SRDONACK", "SRDENT", "BUFOFF", "BUFON", "AUXACK", "SRDOFFACK", "?7" };

	return (n[(st & EDP_PSR_STATUS_STATE_MASK) >> 29]);
}

/* debug.xegfx_psr_info text.  The caller holds xg_pm_enter(0); registers are read only in D0 (like intel_psr_status). */
int xg_display_psr_text(char *out, int max);
int
xg_display_psr_text(char *out, int max)
{
	struct intel_display *display = gXgKmsDisplay;
	struct intel_encoder *encoder;
	int n = 0, d0, found = 0;

#define XGP(...) do { if (n < max - 1) { n += snprintf(out + n, max - n, __VA_ARGS__); if (n > max - 1) n = max - 1; } } while (0)
	if (max < 2)
		return (-ENOSPC);
	out[0] = 0;
	if (display == NULL)
		return (-ENODEV);
	d0 = xg_i915_is_d0();
	XGP("psr: enable_psr %d (0 off, 1 PSR1 only, 2 PSR2 allowed; applies at the next modeset) flush hook %llu calls, %llu ignored%s\n",
	    display->params.enable_psr, gXgPsrFlushes, gXgPsrFlushNoop, d0 ? "" : "; device not in D0: registers not read");
	for_each_intel_encoder_with_psr(display->drm, encoder) {
		struct intel_dp *dp = enc_to_intel_dp(encoder);
		struct intel_psr *psr = &dp->psr;
		enum transcoder tr = psr->transcoder;

		found++;
		mutex_lock(&psr->lock);
		XGP("%s: sink psr %d psr2 %d panel-replay %d source %d sink_not_reliable %d\n", encoder->base.name,
		    psr->sink_support, psr->sink_psr2_support, psr->sink_panel_replay_support, psr->source_support,
		    psr->sink_not_reliable);
		XGP("%s: enabled %d active %d paused %d psr2 %d selective-fetch %d panel-replay %d pipe %c transcoder %s "
		    "busy_frontbuffer_bits 0x%x\n", encoder->base.name, psr->enabled, psr->active, psr->paused,
		    psr->sel_update_enabled, psr->psr2_sel_fetch_enabled, psr->panel_replay_enabled, pipe_name(psr->pipe),
		    transcoder_name(tr), psr->busy_frontbuffer_bits);
		if (psr->enabled && d0) {
			u32 ctl = intel_de_read(display, EDP_PSR_CTL(display, tr));
			u32 st = intel_de_read(display, EDP_PSR_STATUS(display, tr));

			XGP("%s: EDP_PSR_CTL 0x%08x (%s) EDP_PSR_STATUS 0x%08x live %s (state %u) link %u perf-count %u\n",
			    encoder->base.name, ctl, (ctl & EDP_PSR_ENABLE) ? "enabled" : "disabled", st,
			    psr->sel_update_enabled ? "see PSR2_STATUS" : xg_psr1_state(st),
			    (st & EDP_PSR_STATUS_STATE_MASK) >> 29, (st & EDP_PSR_STATUS_LINK_MASK) >> 26,
			    intel_de_read(display, EDP_PSR_PERF_CNT(display, tr)) & EDP_PSR_PERF_CNT_MASK);
		}
		mutex_unlock(&psr->lock);
	}
	if (!found)
		XGP("psr: no encoder with PSR support (no eDP sink PSR capability, or PSR source support off)\n");
#undef XGP
	return (n);
}
