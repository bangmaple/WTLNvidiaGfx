/*
 * XeGfx M1 (hp-gt1fix2): marker for objects the non-snooping media GT reads (Wa_22016122933). intel_gt.c's
 * intel_gt_coherent_map_type() sets it on objects it returns I915_MAP_WC for on GT1; i915_gem_pages.c maps those with
 * xg_vmap_wc() (lkpi linux_page.c), which makes the pages themselves write-combining. Every other WC map keeps the
 * pages' own attribute, as with the media GT gate off. Bit 20 of drm_i915_gem_object.flags is unused upstream.
 */
#ifndef _XG_MEDIA_WC_H_
#define _XG_MEDIA_WC_H_
#define XG_BO_MEDIA_WC_BIT	20
struct page;
void *xg_vmap_wc(struct page **pages, unsigned int count);
#endif
