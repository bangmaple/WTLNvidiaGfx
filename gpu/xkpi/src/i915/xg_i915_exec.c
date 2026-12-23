// SPDX-License-Identifier: MIT
/*
 * XeGfx stages 4 and 5: after i915 attaches, report whether its GTs are usable (probe returns 0 even when GuC
 * loading failed and the GT was wedged), then run one kernel-context request on every uabi engine (stage 5), then
 * have every engine write a dword the CPU can read back (stage 6).
 * <wtl> project: xegfx | author: watchthelight </wtl>
 */
#include <linux/pci.h>
#include <linux/string.h>

#include "i915_drv.h"
#include "i915_request.h"
#include "gt/intel_engine.h"
#include "gt/intel_engine_pm.h"
#include "gt/intel_gpu_commands.h"
#include "gt/intel_ring.h"
#include "gt/intel_gt.h"
#include "gt/uc/intel_uc.h"
#include "gt/intel_gtt.h"
#include "i915_gem_gtt.h"

#include "xg_i915.h"
#include "gt/intel_rps.h"
#include "gt/intel_timeline.h"
#include "i915_active.h"
#include <linux/dma-fence.h>
#include <linux/slab.h>
#include "gt/uc/intel_guc_slpc.h"

static struct drm_i915_private *
xg_i915_find(struct pci_dev **pdevp)
{
	struct pci_dev *pdev = NULL;

	while ((pdev = lkpi_pci_get_device(PCI_VENDOR_ID_INTEL, PCI_ANY_ID, pdev)) != NULL)
		if (pdev_to_i915(pdev) != NULL) {
			*pdevp = pdev;
			return (pdev_to_i915(pdev));
		}
	return (NULL);
}

struct drm_i915_private *
xg_i915_dev(void)
{
	struct pci_dev *pdev = NULL;

	return (xg_i915_find(&pdev));
}

extern int xg_media_gt_error;			/* intel_gt.c, XeGfx M1 fallback */
extern unsigned int xg_media_guc_load_status;	/* intel_guc_fw.c, XeGfx M1 */

int
xg_i915_state(struct xg_i915_state *st)
{
	struct drm_i915_private *i915;
	struct intel_engine_cs *engine;
	struct intel_uc_fw_ver *v;
	struct pci_dev *pdev;
	struct intel_gt *gt;
	unsigned int id;

	memset(st, 0, sizeof(*st));
	st->render_minor = -1;
	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	for_each_gt(gt, i915, id) {
		st->gts++;
		if (intel_gt_is_wedged(gt))
			st->wedged |= 1 << id;
	}
	gt = to_gt(i915);
	st->guc_status = __intel_uc_fw_status(&gt->uc.guc.fw);
	st->huc_status = __intel_uc_fw_status(&gt->uc.huc.fw);
	st->gsc_status = __intel_uc_fw_status(&gt->uc.gsc.fw);
	st->guc_submission = intel_uc_uses_guc_submission(&gt->uc);
	v = &gt->uc.guc.fw.file_selected.ver;
	st->guc_ver = v->major << 16 | (v->minor & 0xff) << 8 | (v->patch & 0xff);
	/* XeGfx M1: the standalone media GT, when xegfx.media_gt brought it up */
	st->media_guc_status = st->media_huc_status = st->media_gsc_status = -1;
	st->media_guc_submission = st->media_huc_auth = -1;
	if ((gt = i915->media_gt) != NULL) {
		st->media_guc_status = __intel_uc_fw_status(&gt->uc.guc.fw);
		st->media_huc_status = __intel_uc_fw_status(&gt->uc.huc.fw);
		st->media_gsc_status = __intel_uc_fw_status(&gt->uc.gsc.fw);
		st->media_guc_submission = intel_uc_uses_guc_submission(&gt->uc);
		st->media_huc_auth = (intel_huc_is_authenticated(&gt->uc.huc, INTEL_HUC_AUTH_BY_GUC) ? 1 : 0) |
		    (intel_huc_is_authenticated(&gt->uc.huc, INTEL_HUC_AUTH_BY_GSC) ? 2 : 0);
	}
	st->media_gt_error = xg_media_gt_error;
	st->media_guc_load_status = xg_media_guc_load_status;
	for_each_uabi_engine(engine, i915)
		st->engines++;
	if (i915->drm.render != NULL)
		st->render_minor = i915->drm.render->index;
	pci_dev_put(pdev);
	return (0);
}

int
xg_i915_exec(struct xg_i915_exec *ex, int timeout_ms)
{
	struct drm_i915_private *i915;
	struct intel_engine_cs *engine;
	struct i915_request *rq;
	struct pci_dev *pdev;
	ktime_t t0;
	long t;
	int n;

	memset(ex, 0, sizeof(*ex));
	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	for_each_uabi_engine(engine, i915) {
		if ((n = ex->engines) >= XG_I915_MAX_ENGINES)
			break;
		ex->engines++;
		strscpy(ex->name[n], engine->name, sizeof(ex->name[n]));
		t0 = ktime_get();
		rq = intel_engine_create_kernel_request(engine);
		if (IS_ERR(rq)) {
			ex->err[n] = PTR_ERR(rq);
			continue;
		}
		i915_request_get(rq);
		i915_request_add(rq);
		t = i915_request_wait(rq, 0, msecs_to_jiffies(timeout_ms));
		ex->ns[n] = ktime_to_ns(ktime_sub(ktime_get(), t0));
		i915_request_put(rq);
		if (t < 0)
			ex->err[n] = (int)t;
		else
			ex->done++;
	}
	pci_dev_put(pdev);
	return (0);
}

/* a slot past i915's own status page users (I915_GEM_HWS_SCRATCH is only written on gen2-6) */
#define XG_HWS_SLOT	(I915_GEM_HWS_SCRATCH + 1)

int
xg_i915_store(struct xg_i915_store *sd, int timeout_ms)
{
	struct drm_i915_private *i915;
	struct intel_engine_cs *engine;
	struct i915_request *rq;
	struct pci_dev *pdev;
	u32 *cs, *slot;
	long t;
	int n;

	memset(sd, 0, sizeof(*sd));
	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	for_each_uabi_engine(engine, i915) {
		if (!intel_engine_can_store_dword(engine))
			continue;
		if ((n = sd->engines) >= XG_I915_MAX_ENGINES)
			break;
		sd->engines++;
		strscpy(sd->name[n], engine->name, sizeof(sd->name[n]));
		sd->want[n] = 0x58670000 | (n << 8) | engine->uabi_class;
		slot = &engine->status_page.addr[XG_HWS_SLOT];
		intel_write_status_page(engine, XG_HWS_SLOT, 0);
		rq = intel_engine_create_kernel_request(engine);
		if (IS_ERR(rq)) {
			sd->err[n] = PTR_ERR(rq);
			continue;
		}
		cs = intel_ring_begin(rq, 4);
		if (IS_ERR(cs)) {
			sd->err[n] = PTR_ERR(cs);
			i915_request_add(rq);
			continue;
		}
		*cs++ = MI_STORE_DWORD_IMM_GEN4 | MI_USE_GGTT;
		*cs++ = i915_ggtt_offset(engine->status_page.vma) + XG_HWS_SLOT * sizeof(u32);
		*cs++ = 0;
		*cs++ = sd->want[n];
		intel_ring_advance(rq, cs);
		i915_request_get(rq);
		i915_request_add(rq);
		t = i915_request_wait(rq, 0, msecs_to_jiffies(timeout_ms));
		i915_request_put(rq);
		drm_clflush_virt_range(slot, sizeof(*slot));
		sd->got[n] = intel_read_status_page(engine, XG_HWS_SLOT);
		if (t < 0)
			sd->err[n] = (int)t;
		else if (sd->got[n] != sd->want[n])
			sd->err[n] = -EIO;
		else
			sd->ok++;
	}
	pci_dev_put(pdev);
	return (0);
}

/*
 * With display disabled i915 never takes over the firmware's plane, so the GGTT range the boot surface scans out of
 * is free for the next pin: once WindowServer composites into it (X6), a context or ring placed there means our
 * frame copy writes over GPU state (N-251, N-255 froze about a minute in). Reserve it, PTEs left as they are.
 */
int
xg_i915_reserve_bootfb(unsigned long long offset, unsigned long long size)
{
	static struct drm_mm_node node;
	struct drm_i915_private *i915;
	struct pci_dev *pdev;
	struct i915_ggtt *ggtt;
	int err;

	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	if (drm_mm_node_allocated(&node))
		return (0);
	ggtt = to_gt(i915)->ggtt;
	offset = round_down(offset, I915_GTT_PAGE_SIZE);
	size = round_up(size, I915_GTT_PAGE_SIZE);
	mutex_lock(&ggtt->vm.mutex);
	err = i915_gem_gtt_reserve(&ggtt->vm, NULL, &node, size, offset, I915_COLOR_UNEVICTABLE, PIN_NOEVICT);
	mutex_unlock(&ggtt->vm.mutex);
	return (err);
}

/*
 * Idle probe for the deferred display flip (K9): has everything the GPU was asked to do finished?  The
 * accelerator's flip worker calls this through "xgFlipQuery" every millisecond before it points the plane at
 * a frame, so a frame is only scanned out once the requests that wrote it are complete.  Thread context only,
 * does not sleep: intel_engine_is_idle just looks at the request queues and the engine's PM state.
 */
int
xg_i915_idle(void)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_i915_find(&pdev);
	struct intel_gt *gt;
	struct intel_engine_cs *engine;
	int id;

	if (!i915)
		return (-ENODEV);
	gt = to_gt(i915);
	for (id = 0; id < I915_NUM_ENGINES; id++) {
		engine = gt->engine[id];
		if (engine && !intel_engine_is_idle(engine))
			return (0);
	}
	return (1);
}

/*
 * GPU clock (native-display docs/32-FRAME-RATE.md §32.13): Dock and Genie animations run 20-50 fps with the flip worker
 * waiting 8-67 ms for each composite, while the same desktop does 100+ fps once the animation is over.  Linux boosts the
 * clock when a client waits for its work; WindowServer no longer waits (E1) and the flip worker only polls, so these
 * report the clock and let it be pinned up from the minimum.  Thread context.
 */
int
xg_i915_gt_text(char *out, int max)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_i915_find(&pdev);
	struct intel_rps *rps;

	if (!i915)
		return (-ENODEV);
	rps = &to_gt(i915)->rps;
	/* no throttle reasons: intel_rps_read_throttle_reason is one of this port's panicking stubs (xg_stubs.c) */
	return (snprintf(out, max, "slpc %d act %u req %u min %u max %u rp0 %u rp1 %u rpn %u boost %u MHz",
	    intel_uc_uses_guc_slpc(&to_gt(i915)->uc) ? 1 : 0, intel_rps_read_actual_frequency(rps),
	    intel_rps_get_requested_frequency(rps), intel_rps_get_min_frequency(rps), intel_rps_get_max_frequency(rps),
	    intel_rps_get_rp0_frequency(rps), intel_rps_get_rp1_frequency(rps), intel_rps_get_rpn_frequency(rps),
	    intel_rps_get_boost_frequency(rps)));
}

/* actual GPU clock in MHz (0 while the GT sleeps: nothing is woken to read it) */
int
xg_i915_gt_act_mhz(void)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_i915_find(&pdev);

	return (i915 ? (int)intel_rps_read_actual_frequency(&to_gt(i915)->rps) : -ENODEV);
}

int
xg_i915_gt_min_mhz(int set_mhz)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_i915_find(&pdev);
	struct intel_rps *rps;
	int err;

	if (!i915)
		return (-ENODEV);
	rps = &to_gt(i915)->rps;
	if (set_mhz > 0) {
		err = intel_rps_set_min_frequency(rps, (u32)set_mhz);
		pr_info("XEGFX: GT min frequency -> %d MHz: %d (now min %u max %u)\n", set_mhz, err,
		    intel_rps_get_min_frequency(rps), intel_rps_get_max_frequency(rps));
		if (err)
			return (err);
	}
	return ((int)intel_rps_get_min_frequency(rps));
}

/* features2-20261223: GuC Balancer/DCC of the render GT; set -1 reads only */
int xg_slpc_strategies(struct intel_guc_slpc *slpc, int set, u32 *status);
int
xg_i915_slpc_fw(int set, unsigned int *status, int *waiters)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_i915_find(&pdev);

	if (!i915 || !intel_uc_uses_guc_slpc(&to_gt(i915)->uc))
		return (-ENODEV);
	*waiters = atomic_read(&to_gt(i915)->uc.guc.slpc.num_waiters);	/* never negative since 0.0.63 */
	return (xg_slpc_strategies(&to_gt(i915)->uc.guc.slpc, set, status));
}

/* the highest clock the minimum can be set to (the max soft limit), MHz */
int
xg_i915_gt_max_mhz(void)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_i915_find(&pdev);

	return (i915 ? (int)intel_rps_get_max_frequency(&to_gt(i915)->rps) : -ENODEV);
}

/*
 * Per-frame flip ordering (native-display docs/32-FRAME-RATE.md §32.14).  "Every engine idle" (xg_i915_idle) waits for
 * everybody's work, including work queued after the frame, and a GPU that never goes idle (a video, a game) only ends at
 * the accelerator's timeout, which then shows the frame unfinished.  Instead the accelerator takes a snapshot when the
 * compositor's transaction arrives -- the last request of every active timeline, i.e. everything submitted so far, the
 * composite included (the XeMTL plugin reports "scheduled" only after its execbuffer) -- and the flip worker waits for
 * exactly those fences.  Waiting through dma_fence_wait_timeout also gives the GPU i915's waitboost.
 */
#define XG_FLIP_SNAP_MAX 64
struct xg_flip_snap {
	unsigned int		 n;
	int			 overflow;
	struct dma_fence	*f[XG_FLIP_SNAP_MAX];
};

/* thread context, does not sleep: a spinlock and RCU fence references.  NULL with no i915 or no memory */
void *
xg_i915_flip_snapshot(void)
{
	struct pci_dev *pdev = NULL;
	struct drm_i915_private *i915 = xg_i915_find(&pdev);
	struct intel_gt_timelines *timelines;
	struct intel_timeline *tl;
	struct xg_flip_snap *snap;
	struct dma_fence *extra = NULL;

	if (!i915)
		return (NULL);
	/*
	 * X6b (panic 12-16 02:51, "thread_invoke: preemption_level 1 ... blocking while holding a spinlock"):
	 * i915_active_fence_get() below takes rcu_read_lock(), and LinuxKPI's RCU reads `current`, which allocates the
	 * thread's task_struct (malloc, may block) the first time a thread uses it.  The accelerator also calls this from
	 * the IOAccel family's workloop thread (IOAccelDisplayPipe::event_interrupt_gated -> performTransaction, woken by
	 * the external heads' signalTransactionInterrupt), which had never entered LinuxKPI, so that allocation ran under
	 * timelines->lock.  Make it here, before the spinlock, where this thread may block; no task, no snapshot (the
	 * accelerator then waits for idle instead).
	 */
	if (current == NULL)
		return (NULL);
	snap = kzalloc(sizeof(*snap), GFP_NOWAIT);
	if (snap == NULL)
		return (NULL);
	timelines = &to_gt(i915)->timelines;
	spin_lock(&timelines->lock);
	list_for_each_entry(tl, &timelines->active_list, link) {
		struct dma_fence *f = i915_active_fence_get(&tl->last_request);

		if (f == NULL)
			continue;
		if (snap->n == XG_FLIP_SNAP_MAX) {
			snap->overflow = 1;
			extra = f;	/* a put can free the request: not under the timelines lock */
			break;
		}
		snap->f[snap->n++] = f;
	}
	spin_unlock(&timelines->lock);
	if (extra != NULL)
		dma_fence_put(extra);
	return (snap);
}

/* 1 every fence of the snapshot signalled, 0 timeout, -1 the snapshot overflowed (wait for idle instead).  Sleeps */
int
xg_i915_flip_snap_wait(void *s, unsigned int timeout_ms, unsigned int *fences)
{
	struct xg_flip_snap *snap = s;
	long left = msecs_to_jiffies(timeout_ms ? timeout_ms : 1);
	unsigned int i;

	if (snap == NULL)
		return (-1);
	if (fences != NULL)
		*fences = snap->n;
	for (i = 0; i < snap->n; i++) {
		long r;

		if (dma_fence_is_signaled(snap->f[i]))
			continue;
		r = dma_fence_wait_timeout(snap->f[i], false, left);
		if (r <= 0)
			return (0);
		left = r;
	}
	return (snap->overflow ? -1 : 1);
}

void
xg_i915_flip_snap_free(void *s)
{
	struct xg_flip_snap *snap = s;
	unsigned int i;

	if (snap == NULL)
		return;
	for (i = 0; i < snap->n; i++)
		dma_fence_put(snap->f[i]);
	kfree(snap);
}
