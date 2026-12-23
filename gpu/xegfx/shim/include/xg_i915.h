/* XeGfx: what stages 4 and 5 ask i915 after its attach (gpu/xkpi/src/i915/xg_i915_exec.c). Plain C types only, so
 * the kext side can include it.
 * <wtl> project: xegfx | author: watchthelight </wtl> */
#ifndef _XG_I915_H_
#define _XG_I915_H_
#ifdef __cplusplus
extern "C" {
#endif

#define XG_I915_MAX_ENGINES	16

struct xg_i915_state {
	int		gts;		/* GTs i915 brought up (MTL/ARL: primary and media) */
	int		wedged;		/* bit n: GT n is wedged, so probe "passed" but nothing will run */
	int		guc_status;	/* enum intel_uc_fw_status of GT 0; 10 is RUNNING */
	int		huc_status;
	int		gsc_status;
	int		guc_submission;	/* 1 when requests go through the GuC */
	unsigned int	guc_ver;	/* major << 16 | minor << 8 | patch of the loaded image */
	int		engines;	/* uabi engines */
	int		render_minor;	/* -1 without a render node */
	/* XeGfx M1 (Fromnowon 0030): GT 1 (media), -1 when it was not brought up */
	int		media_guc_status;
	int		media_huc_status;
	int		media_gsc_status;
	int		media_guc_submission;
	int		media_huc_auth;	/* bit 0: clear media (GuC), bit 1: PXP (GSC) */
	int		media_gt_error;	/* XeGfx M1 fallback: errno of a GT1 bring-up that failed and was dropped, 0 if none */
	unsigned int	media_guc_load_status;	/* GUC_STATUS of GT1's failed GuC load, 0 if none */
};

struct xg_i915_exec {
	int		engines;
	int		done;		/* requests that completed inside the timeout */
	char		name[XG_I915_MAX_ENGINES][16];
	long long	ns[XG_I915_MAX_ENGINES];	/* add to completion */
	int		err[XG_I915_MAX_ENGINES];	/* 0, or the negative errno of create or wait */
};

struct xg_i915_store {
	int		engines;	/* engines tried (i915 says they can store a dword) */
	int		ok;		/* engines whose write the CPU read back */
	char		name[XG_I915_MAX_ENGINES][16];
	unsigned int	want[XG_I915_MAX_ENGINES];
	unsigned int	got[XG_I915_MAX_ENGINES];
	int		err[XG_I915_MAX_ENGINES];
};

/* all return 0 with the report filled, or -ENODEV when no i915 device is bound */
int xg_i915_state(struct xg_i915_state *st);
/* one kernel-context request per uabi engine, each waited for at most timeout_ms; sleeps */
int xg_i915_exec(struct xg_i915_exec *ex, int timeout_ms);
/* install the GEM map ioctls ('N' 0x40/0x41, NullMoth's Darwin libdrm ABI) on the DRM nodes */
void xg_i915_map_init(void);
/* every engine writes a value into its own status page with MI_STORE_DWORD_IMM through the GGTT; the CPU reads it */
int xg_i915_store(struct xg_i915_store *sd, int timeout_ms);
/* keep i915 off the GGTT range the boot surface scans out of (Hybrid, display disabled); 0 or a negative errno */
int xg_i915_reserve_bootfb(unsigned long long offset, unsigned long long size);
/* 1 when every uabi engine is idle, 0 busy, -ENODEV without an i915 device; does not sleep */
int xg_i915_idle(void);
int xg_i915_gt_text(char *out, int max);
/* core19c: debug.xegfx_dc text (DC_STATE_EN, allowed mask, DMC counters, power wells); the caller holds xg_pm_enter(0) */
int xg_i915_dc_text(char *out, int max);
int xg_i915_gt_act_mhz(void);
int xg_i915_gt_min_mhz(int set_mhz);
int xg_i915_slpc_fw(int set, unsigned int *status, int *waiters);
int xg_i915_gt_max_mhz(void);
void *xg_i915_flip_snapshot(void);
int xg_i915_flip_snap_wait(void *snap, unsigned int timeout_ms, unsigned int *fences);
void xg_i915_flip_snap_free(void *snap);
#define XG_FLIP_MAX_SLOTS	8
/* zero-copy scanout: reserve GGTT slots, then point one slot's PTEs at a frame's physical pages; 0 or -errno */
int xg_flip_init(unsigned long long surface_bytes, unsigned int slots, unsigned long long *ggtt_out,
    unsigned int *count_out);
/* §37.14: every 4 KiB page of a GEM object the plugin pinned for scanout (XG_DRM_IOCTL_BO_SCANOUT), by its token */
int xg_scanout_bo_phys(unsigned int token, unsigned long long *phys, unsigned int cap, unsigned int *npages,
    unsigned long long *bytes);
int xg_flip_map(unsigned int slot, unsigned long long surface_bytes, const unsigned long long *phys,
    unsigned int npages);
int xg_flip_unmap(unsigned int slot, unsigned long long surface_bytes);

/* M3d core scanout: own GGTT slots for KAPI-allocated, physically contiguous buffers.  Both return 0 or -errno;
 * unmap is idempotent for an offset that is no longer mapped. */
#define XG_SCANOUT_GGTT_MAX	4	/* X3/X4 (extdisp-extend): panel scanout, C1 cursor, two external display scanouts */
int xg_scanout_ggtt_map(unsigned long long size, unsigned long long pa, unsigned long long *ggtt_out);
int xg_scanout_ggtt_unmap(unsigned long long ggtt_offset, unsigned long long size);

#ifdef __cplusplus
}
#endif
#endif
