/*
 * XeGfx vm: the IOKit half of the FreeBSD VM shim (shim/src/xnu/xg_vm.cpp), with plain C types so both the FreeBSD
 * side and the XNU side can include it. Every handle owns IOKit objects and is freed with xg_vm_x_release().
 * <wtl> project: xegfx | author: watchthelight </wtl>
 */
#ifndef _XG_VM_XNU_H_
#define _XG_VM_XNU_H_
#ifdef __cplusplus
extern "C" {
#endif

typedef struct xg_vm_xmem *xg_vm_xmem_t;

/* cache modes, translated from VM_MEMATTR_* on the FreeBSD side */
#define	XG_VM_CACHE_DEFAULT	0	/* IOKit default: WB for RAM, UC for device memory */
#define	XG_VM_CACHE_WB		1
#define	XG_VM_CACHE_WC		2
#define	XG_VM_CACHE_UC		3
#define	XG_VM_CACHE_WT		4
/*
 * WC that reaches the PTEs of a RAM range too (XeGfx M1). For a physical descriptor IOKit takes the cache mode of a
 * mapping from the descriptor's own options (device pager WIMG), not from the kIOMap* option of createMappingInTask:
 * XG_VM_CACHE_WC on RAM therefore maps write-back. This one sets both.
 */
#define	XG_VM_CACHE_WC_RAM	5
/* the physical pages' own cache attribute behind a resident kernel mapping: wc 1 write-combining, 0 copyback (must be
 * restored before the pages are freed); returns the number of pages that failed (XeGfx M1, see xg_vm.cpp) */
int xg_vm_x_cachemode(void *va, unsigned long long len, int wc);

/* wired, physically contiguous RAM below physmask (its low zero bits give the alignment) */
xg_vm_xmem_t xg_vm_x_alloc(unsigned long long size, unsigned long long physmask, int cache, void **kva,
    unsigned long long *pa);
/* core16: npages of wired, zeroed RAM, any physical layout; pa[] gets each page (xg_vm.cpp) */
xg_vm_xmem_t xg_vm_x_alloc_pages(unsigned int npages, void **kva, unsigned long long *pa);
/* kernel mapping of a physical range (device memory or RAM) */
xg_vm_xmem_t xg_vm_x_map_phys(unsigned long long pa, unsigned long long size, int cache, void **kva);
/* kernel VA reserved by a pageable buffer mapping, filled later by xg_vm_x_map_at() */
xg_vm_xmem_t xg_vm_x_reserve(unsigned long long size, void **kva);
/* map n pages (physical addresses pa[]) over va, which lies inside the reservation resv */
xg_vm_xmem_t xg_vm_x_map_at(xg_vm_xmem_t resv, void *va, const unsigned long long *pa, unsigned int n, int cache);
/* put the reservation's own backing back over [va, va + size) */
int xg_vm_x_unmap_at(xg_vm_xmem_t resv, void *va, unsigned long long size);
void xg_vm_x_release(xg_vm_xmem_t xm);
/* wire npages of the calling process from uaddr (page aligned); pa[] gets each page; released by xg_vm_x_release */
xg_vm_xmem_t xg_vm_x_hold_user(unsigned long long uaddr, unsigned int npages, int writable, unsigned long long *pa);
/* map n physical ranges, in order, into the kernel at an address IOKit picks; *kva gets it */
xg_vm_xmem_t xg_vm_x_map_kernel(const unsigned long long *pa, const unsigned long long *len, unsigned int n, int cache,
    void **kva);
/* map n physical ranges, in order, into the calling process (writable or read-only); *uaddr gets the address */
xg_vm_xmem_t xg_vm_x_map_user(const unsigned long long *pa, const unsigned long long *len, unsigned int n, int cache,
    int writable, unsigned long long *uaddr);

/* physical address behind a wired kernel VA, 0 when none; may block (it wires the page for the lookup) */
unsigned long long xg_vm_x_kextract(const void *va);
unsigned long long xg_vm_x_memsize(void);
/* write back and invalidate CPU caches for a kernel range */
void xg_vm_x_flush(void *va, unsigned long long len);

/*
 * §37.17 (native-display docs/37-RENDER-COMPRESSION.md): an IOSurface's IOMemoryDescriptor, handed over by the
 * accelerator for an import by surface (xg_i915_map.c).  retain/drop keep it alive (drop completes it when it was
 * prepared); prepare_ranges wires it and returns its physical ranges, neighbours merged (at most cap of them).
 */
void xg_md_retain(void *md);
void xg_md_drop(void *md, int prepared);
unsigned long long xg_md_length(void *md);
int xg_md_prepare_ranges(void *md, unsigned long long size, unsigned long long *pa, unsigned long long *len,
    unsigned int cap, unsigned int *n);
void *xg_current_task(void);

#ifdef __cplusplus
}
#endif
#endif
