// SPDX-License-Identifier: MIT
/*
 * Zero-copy scanout: reserved GGTT slots whose PTEs point at the compositor's own frame pages.  The accelerator
 * (XeGfxAccel) writes PLANE_SURF_1_A itself; this file only owns the GGTT side - reserve, PTE writes, invalidate.
 * A frame that the display scans out of its own memory is not copied at all, so this is the end of the CPU
 * copy path. <wtl> project: xegfx | author: watchthelight </wtl>
 */
#include <linux/pci.h>
#include <linux/string.h>
#include <linux/io.h>

#include "i915_drv.h"
#include "gt/intel_gt.h"
#include "gt/intel_gtt.h"
#include "i915_gem_gtt.h"
#include "gem/i915_gem_object.h"

#include "xg_i915.h"

extern struct drm_i915_private *xg_i915_dev(void);

static struct drm_mm_node gXgFlipNode[XG_FLIP_MAX_SLOTS];
static unsigned int gXgFlipSlots;
static unsigned long long gXgFlipBytes;

static struct i915_ggtt *
xg_flip_ggtt(struct drm_i915_private **i915p)
{
	struct drm_i915_private *i915 = xg_i915_dev();

	if (i915 == NULL)
		return (NULL);
	*i915p = i915;
	return (to_gt(i915)->ggtt);
}

/* reserve `slots` GGTT slots of `surface_bytes` each, below 4 GiB (PLANE_SURF is 32-bit); 0 or -errno */
int
xg_flip_init(unsigned long long surface_bytes, unsigned int slots, unsigned long long *ggtt_out,
    unsigned int *count_out)
{
	struct i915_ggtt *ggtt;
	struct drm_i915_private *i915;
	unsigned long long size;
	unsigned int i, done = 0;
	int err = 0;

	if (ggtt_out == NULL || count_out == NULL || surface_bytes == 0)
		return (-EINVAL);
	if ((ggtt = xg_flip_ggtt(&i915)) == NULL)
		return (-ENODEV);
	size = round_up(surface_bytes, I915_GTT_PAGE_SIZE);
	if (slots > XG_FLIP_MAX_SLOTS)
		slots = XG_FLIP_MAX_SLOTS;
	if (gXgFlipSlots != 0 && gXgFlipBytes < size)
		return (-ENOSPC);	/* X5: the slots are one size; never re-insert nodes that are already in the GGTT */
	if (gXgFlipSlots != 0 && slots <= gXgFlipSlots) {	/* already reserved, large enough */
		for (i = 0; i < gXgFlipSlots; i++)
			ggtt_out[i] = gXgFlipNode[i].start;
		*count_out = gXgFlipSlots;
		return (0);
	}
	/* X5 (extdisp-extend): grow the set -- the external displays' zero-copy flips take slots after the panel's */
	if (gXgFlipSlots != 0)
		size = gXgFlipBytes;
	done = gXgFlipSlots;
	for (i = 0; i < done; i++)
		ggtt_out[i] = gXgFlipNode[i].start;
	mutex_lock(&ggtt->vm.mutex);
	for (i = done; i < slots; i++) {
		err = i915_gem_gtt_insert(&ggtt->vm, NULL, &gXgFlipNode[i], size, I915_GTT_PAGE_SIZE,
		    I915_COLOR_UNEVICTABLE, 0x80000000ULL, 0x100000000ULL, PIN_NOEVICT);
		if (err)
			break;
		ggtt_out[i] = gXgFlipNode[i].start;
		done++;
	}
	mutex_unlock(&ggtt->vm.mutex);
	if (done == 0)
		return (err != 0 ? err : -ENOSPC);
	gXgFlipSlots = done;
	gXgFlipBytes = size;
	*count_out = done;
	return (0);
}

/* point slot's PTEs at these physical pages (4 KiB each), then one TLB invalidate for the whole slot */
int
xg_flip_map(unsigned int slot, unsigned long long surface_bytes, const unsigned long long *phys,
    unsigned int npages)
{
	struct i915_ggtt *ggtt;
	struct drm_i915_private *i915;
	unsigned long long size;
	unsigned int i, need;
	unsigned int pat;

	if (slot >= gXgFlipSlots || phys == NULL || surface_bytes == 0)
		return (-EINVAL);
	if ((ggtt = xg_flip_ggtt(&i915)) == NULL)
		return (-ENODEV);
	size = round_up(surface_bytes, I915_GTT_PAGE_SIZE);
	need = (unsigned int)(size >> 12);
	if (npages < need)
		return (-EINVAL);
	/* system-memory scanout: uncached, which on this platform encodes as a plain phys|PRESENT PTE */
	pat = i915_gem_get_pat_index(i915, I915_CACHE_NONE);
	for (i = 0; i < need; i++) {
		u64 pte = ggtt->vm.pte_encode((dma_addr_t)(phys[i] & ~0xfffull), pat, 0);
		writeq(pte, (u64 __iomem *)ggtt->gsm + (gXgFlipNode[slot].start >> 12) + i);
	}
	ggtt->invalidate(ggtt);
	return (0);
}

/* drop the slot's PTEs back to scratch, then one TLB invalidate (clear_range is a no-op on gen8+) */
int
xg_flip_unmap(unsigned int slot, unsigned long long surface_bytes)
{
	struct i915_ggtt *ggtt;
	struct drm_i915_private *i915;
	unsigned long long size;

	if (slot >= gXgFlipSlots || surface_bytes == 0)
		return (-EINVAL);
	if ((ggtt = xg_flip_ggtt(&i915)) == NULL)
		return (-ENODEV);
	size = round_up(surface_bytes, I915_GTT_PAGE_SIZE);
	if (ggtt->vm.scratch_range != NULL)
		ggtt->vm.scratch_range(&ggtt->vm, gXgFlipNode[slot].start, size);
	ggtt->invalidate(ggtt);
	return (0);
}

/*
 * M3d: GGTT slots for KAPI scanout buffers.  A KAPI buffer is physically
 * contiguous (IOKit) and must be visible to the display as one GGTT range
 * below 4 GiB, because PLANE_SURF is 32-bit.  These slots are separate from
 * the compositor's xg_flip_* slots: a scanout buffer stays mapped until KAPI
 * freeScanout, while a flip slot is re-pointed every frame.
 */
static struct drm_mm_node gXgScanoutNode[XG_SCANOUT_GGTT_MAX];
static unsigned long long gXgScanoutBytes[XG_SCANOUT_GGTT_MAX];
static unsigned int gXgScanoutUsed;

/* reserve one slot, then fill its PTEs with the contiguous physical range; 0 or -errno */
int
xg_scanout_ggtt_map(unsigned long long size, unsigned long long pa, unsigned long long *ggtt_out)
{
	struct i915_ggtt *ggtt;
	struct drm_i915_private *i915;
	unsigned long long offset;
	unsigned int slot, i, npages, pat;
	int err;

	if (ggtt_out == NULL || size == 0 || (size & 0xfffULL) != 0 || (pa & 0xfffULL) != 0)
		return (-EINVAL);
	if ((ggtt = xg_flip_ggtt(&i915)) == NULL)
		return (-ENODEV);
	if (ggtt->gsm == NULL)
		return (-ENODEV);

	mutex_lock(&ggtt->vm.mutex);
	for (slot = 0; slot < XG_SCANOUT_GGTT_MAX; slot++)
		if ((gXgScanoutUsed & (1U << slot)) == 0)
			break;
	if (slot == XG_SCANOUT_GGTT_MAX) {
		mutex_unlock(&ggtt->vm.mutex);
		return (-ENOSPC);
	}
	err = i915_gem_gtt_insert(&ggtt->vm, NULL, &gXgScanoutNode[slot], size, I915_GTT_PAGE_SIZE,
	    I915_COLOR_UNEVICTABLE, 0x80000000ULL, 0x100000000ULL, PIN_NOEVICT);
	if (err != 0) {
		mutex_unlock(&ggtt->vm.mutex);
		return (err);
	}
	offset = gXgScanoutNode[slot].start;
	gXgScanoutBytes[slot] = size;
	gXgScanoutUsed |= 1U << slot;
	mutex_unlock(&ggtt->vm.mutex);

	/* same encoding as xg_flip_map(): system-memory scanout is uncached */
	pat = i915_gem_get_pat_index(i915, I915_CACHE_NONE);
	npages = (unsigned int)(size >> 12);
	for (i = 0; i < npages; i++) {
		u64 pte = ggtt->vm.pte_encode((dma_addr_t)(pa + ((unsigned long long)i << 12)), pat, 0);

		writeq(pte, (u64 __iomem *)ggtt->gsm + (offset >> 12) + i);
	}
	ggtt->invalidate(ggtt);
	*ggtt_out = offset;
	return (0);
}

/* drop the slot's PTEs to scratch, remove its reservation; 0 also when already gone */
int
xg_scanout_ggtt_unmap(unsigned long long ggtt_offset, unsigned long long size)
{
	struct i915_ggtt *ggtt;
	struct drm_i915_private *i915;
	unsigned long long offset, bytes;
	unsigned int slot;

	if (size == 0)
		return (-EINVAL);
	if ((ggtt = xg_flip_ggtt(&i915)) == NULL)
		return (-ENODEV);

	mutex_lock(&ggtt->vm.mutex);
	for (slot = 0; slot < XG_SCANOUT_GGTT_MAX; slot++)
		if ((gXgScanoutUsed & (1U << slot)) != 0 && gXgScanoutNode[slot].start == ggtt_offset)
			break;
	if (slot == XG_SCANOUT_GGTT_MAX) {
		mutex_unlock(&ggtt->vm.mutex);
		return (0);	/* idempotent: already unmapped */
	}
	if (gXgScanoutBytes[slot] != size) {
		mutex_unlock(&ggtt->vm.mutex);
		return (-EINVAL);	/* refuse to unmap a different view */
	}
	offset = gXgScanoutNode[slot].start;
	bytes = gXgScanoutBytes[slot];
	mutex_unlock(&ggtt->vm.mutex);

	/* leave no present PTE behind when this platform has no scratch page */
	if (ggtt->vm.scratch_range == NULL)
		return (-ENOTSUP);
	ggtt->vm.scratch_range(&ggtt->vm, offset, bytes);
	ggtt->invalidate(ggtt);

	mutex_lock(&ggtt->vm.mutex);
	drm_mm_remove_node(&gXgScanoutNode[slot]);
	gXgScanoutBytes[slot] = 0;
	gXgScanoutUsed &= ~(1U << slot);
	mutex_unlock(&ggtt->vm.mutex);
	return (0);
}

/* §37.15: where i915's MMIO window starts, so the irq-off watchdog can print a stuck read as a register offset */
unsigned long
xg_mmio_regs_base(void)
{
	struct drm_i915_private *i915 = xg_i915_dev();

	return (i915 != NULL ? (unsigned long)i915->uncore.regs : 0ul);
}

/*
 * System sleep (xg_i915_pm.c): i915_ggtt_resume() refills the whole GGTT with scratch and rebinds only i915's own
 * VMAs, so the PTEs written by hand above (compositor flip slots, KAPI scanout buffers) would point at scratch after
 * wake.  Save them before suspend and write them back after resume.
 */
struct xg_pte_save {
	u64		start;
	unsigned int	n;
	u64		*pte;
};
static struct xg_pte_save gXgPteSave[XG_FLIP_MAX_SLOTS + XG_SCANOUT_GGTT_MAX];
static unsigned int gXgPteSaveN;

static void
xg_pte_save_one(struct i915_ggtt *ggtt, u64 start, u64 size)
{
	struct xg_pte_save *s;
	unsigned int i;

	if (gXgPteSaveN >= ARRAY_SIZE(gXgPteSave) || size == 0)
		return;
	s = &gXgPteSave[gXgPteSaveN];
	s->n = (unsigned int)(size >> 12);
	s->start = start;
	s->pte = kvmalloc_array(s->n, sizeof(u64), GFP_KERNEL);
	if (s->pte == NULL)
		return;
	for (i = 0; i < s->n; i++)
		s->pte[i] = readq((u64 __iomem *)ggtt->gsm + (start >> 12) + i);
	gXgPteSaveN++;
}

void
xg_flip_pm_save(void)
{
	struct drm_i915_private *i915;
	struct i915_ggtt *ggtt = xg_flip_ggtt(&i915);
	unsigned int i;

	gXgPteSaveN = 0;
	if (ggtt == NULL)
		return;
	for (i = 0; i < gXgFlipSlots; i++)
		if (drm_mm_node_allocated(&gXgFlipNode[i]))
			xg_pte_save_one(ggtt, gXgFlipNode[i].start, gXgFlipNode[i].size);
	for (i = 0; i < XG_SCANOUT_GGTT_MAX; i++)
		if ((gXgScanoutUsed & (1U << i)) && drm_mm_node_allocated(&gXgScanoutNode[i]))
			xg_pte_save_one(ggtt, gXgScanoutNode[i].start, gXgScanoutBytes[i]);
	pr_info("XEGFX: pm: saved %u manual GGTT ranges\n", gXgPteSaveN);
}

void
xg_flip_pm_restore(void)
{
	struct drm_i915_private *i915;
	struct i915_ggtt *ggtt = xg_flip_ggtt(&i915);
	unsigned int i, j;

	for (i = 0; i < gXgPteSaveN; i++) {
		struct xg_pte_save *s = &gXgPteSave[i];

		if (ggtt != NULL && s->pte != NULL)
			for (j = 0; j < s->n; j++)
				writeq(s->pte[j], (u64 __iomem *)ggtt->gsm + (s->start >> 12) + j);
		kvfree(s->pte);
		s->pte = NULL;
	}
	if (ggtt != NULL && gXgPteSaveN != 0)
		ggtt->invalidate(ggtt);
	pr_info("XEGFX: pm: restored %u manual GGTT ranges\n", gXgPteSaveN);
	gXgPteSaveN = 0;
}
