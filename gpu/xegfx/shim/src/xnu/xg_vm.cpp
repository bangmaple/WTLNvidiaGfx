/*
 * XeGfx vm: IOKit memory for the FreeBSD VM shim (physical page runs, kernel mappings with a cache mode, VA
 * reservations that pmap_qenter fills in place).
 * <wtl> project: xegfx | author: watchthelight </wtl>
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <mach/vm_param.h>
#include "xg_vm_xnu.h"
#include <libkern/OSAtomic.h>
#include <sys/proc.h>
extern "C" int xg_printf(const char *, ...) __attribute__((__format__(__printf__, 1, 2)));
static SInt32 xg_vm_hold_logs;
extern "C" volatile unsigned long long xg_uhold_t_prepare, xg_uhold_t_physseg;	/* §37.17, xg_vm.c */

/* osfmk/i386/pmap.h: the bounds of XNU's direct map; exported by the kernel but not declared in the SDK */

struct xg_vm_xmem {
	IOMemoryDescriptor *md;
	IOMemoryMap *map;
	bool prepared;		/* md is wired (a user page hold): complete() before the release */
};

static IOOptionBits
xg_vm_cacheopt(int cache)
{
	switch (cache) {
	case XG_VM_CACHE_WB:
		return kIOMapCopybackCache;
	case XG_VM_CACHE_WC:
	case XG_VM_CACHE_WC_RAM:
		return kIOMapWriteCombineCache;
	case XG_VM_CACHE_UC:
		return kIOMapInhibitCache;
	case XG_VM_CACHE_WT:
		return kIOMapWriteThruCache;
	default:
		return kIOMapDefaultCache;
	}
}

static xg_vm_xmem_t
xg_vm_xnew(IOMemoryDescriptor *md, IOMemoryMap *map)
{
	xg_vm_xmem_t xm = (xg_vm_xmem_t)IOMallocZero(sizeof(*xm));

	if (xm == nullptr) {
		if (map)
			map->release();
		if (md)
			md->release();
		return nullptr;
	}
	xm->md = md;
	xm->map = map;
	return xm;
}

extern "C" xg_vm_xmem_t
xg_vm_x_alloc(unsigned long long size, unsigned long long physmask, int cache, void **kva, unsigned long long *pa)
{
	IOBufferMemoryDescriptor *bmd;
	IOByteCount len = 0;
	addr64_t p;

	/* MapperNone: physmask and the returned address are host physical, not VT-d addresses */
	bmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut |
	    kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone | xg_vm_cacheopt(cache), size, physmask);
	if (bmd == nullptr)
		return nullptr;
	p = bmd->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
	if (p == 0 || len < size) {
		IOLog("XeGfx: vm: buffer of %llu bytes is not contiguous (%llu)\n", size, (unsigned long long)len);
		bmd->release();
		return nullptr;
	}
	*kva = bmd->getBytesNoCopy();
	*pa = p;
	return xg_vm_xnew(bmd, nullptr);
}

/*
 * gpu-kernel-core16: npages of wired, zeroed RAM with no physical contiguity; pa[] gets each page's host physical
 * address.  Without kIOMemoryPhysicallyContiguous, IOKernelAllocateWithPhysicalRestrict(contiguous false, maxPhys
 * above the last page) calls kernel_memory_allocate(KMA_ZERO): vm_page_alloc_list() grabs free pages one by one and
 * pmap_zero_page()s each.  The contiguous path (kmem_alloc_contig -> cpm_allocate) scans the vm_pages array under
 * the global page-queue and free locks and may steal in-use pages; it gets slower as RAM fragments.  The mask keeps
 * IOBMD on that same physical (wired, KMA_ZERO) path; MapperNone: the addresses are host physical.
 */
extern "C" xg_vm_xmem_t
xg_vm_x_alloc_pages(unsigned int npages, void **kva, unsigned long long *pa)
{
	IOBufferMemoryDescriptor *bmd;
	IOByteCount len;
	addr64_t p;
	unsigned int i = 0;

	bmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryMapperNone,
	    ptoa_64(npages), 0xfffffffffffff000ULL);
	if (bmd == nullptr)
		return nullptr;
	while (i < npages) {
		len = 0;
		p = bmd->getPhysicalSegment(ptoa_64(i), &len, kIOMemoryMapperNone);
		if (p == 0 || (p & PAGE_MASK) != 0 || len < PAGE_SIZE) {
			IOLog("XeGfx: vm: page %u of a %u-page buffer has no physical page (0x%llx, %llu)\n", i, npages,
			    (unsigned long long)p, (unsigned long long)len);
			bmd->release();
			return nullptr;
		}
		for (; len >= PAGE_SIZE && i < npages; len -= PAGE_SIZE, p += PAGE_SIZE)
			pa[i++] = p;
	}
	*kva = bmd->getBytesNoCopy();
	return xg_vm_xnew(bmd, nullptr);
}

extern "C" xg_vm_xmem_t
xg_vm_x_map_phys(unsigned long long pa, unsigned long long size, int cache, void **kva)
{
	IOAddressRange r = { pa, size };
	IOMemoryDescriptor *md;
	IOMemoryMap *map;

	md = IOMemoryDescriptor::withAddressRanges(&r, 1, kIODirectionInOut | kIOMemoryTypePhysical64 |
	    kIOMemoryMapperNone, nullptr);
	if (md == nullptr)
		return nullptr;
	map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | xg_vm_cacheopt(cache), 0, size);
	if (map == nullptr) {
		md->release();
		return nullptr;
	}
	*kva = (void *)map->getVirtualAddress();
	return xg_vm_xnew(md, map);
}

static xg_vm_xmem_t
xg_vm_map_ranges(task_t task, const unsigned long long *pa, const unsigned long long *len, unsigned int n, int cache,
    int writable, unsigned long long *addr);

extern "C" xg_vm_xmem_t
xg_vm_x_map_user(const unsigned long long *pa, const unsigned long long *len, unsigned int n, int cache, int writable,
    unsigned long long *uaddr)
{
	/* the ioctl runs on the caller's thread, so current_task() is the process that asked */
	return xg_vm_map_ranges(current_task(), pa, len, n, cache, writable, uaddr);
}

/* a kernel mapping at an address IOKit picks; overlaying a reserved range (xg_vm_x_map_at) fails inside the pageable
 * submaps that back kva_alloc (N-221) */
extern "C" xg_vm_xmem_t
xg_vm_x_map_kernel(const unsigned long long *pa, const unsigned long long *len, unsigned int n, int cache, void **kva)
{
	unsigned long long a;
	xg_vm_xmem_t xm = xg_vm_map_ranges(kernel_task, pa, len, n, cache, 1, &a);

	*kva = xm ? (void *)a : nullptr;
	return xm;
}

static xg_vm_xmem_t
xg_vm_map_ranges(task_t task, const unsigned long long *pa, const unsigned long long *len, unsigned int n, int cache,
    int writable, unsigned long long *addr)
{
	IOAddressRange *r;
	IOMemoryDescriptor *md;
	IOMemoryMap *map;
	mach_vm_size_t size = 0;

	if (n == 0 || (r = (IOAddressRange *)IOMallocZero(n * sizeof(*r))) == nullptr)
		return nullptr;
	for (unsigned int i = 0; i < n; i++) {
		r[i].address = pa[i];
		r[i].length = len[i];
		size += len[i];
	}
	/*
	 * XeGfx M1: XNU builds a physical descriptor's device pager with the descriptor's cache mode (options bits 28-30,
	 * kIOMemoryBufferCacheMask, XNU-private), defaulting to IODefaultCacheBits(pa): copyback for RAM. The kIOMap*
	 * cache option below only reaches virtual descriptors (IOMemoryDescriptor.cpp memoryReferenceCreate/Map), so a WC
	 * request for RAM came out write-back. XG_VM_CACHE_WC_RAM puts kIOWriteCombineCache into the descriptor as well.
	 */
	md = IOMemoryDescriptor::withAddressRanges(r, n, kIODirectionInOut | kIOMemoryTypePhysical64 |
	    kIOMemoryMapperNone | (cache == XG_VM_CACHE_WC_RAM ? ((IOOptionBits)kIOWriteCombineCache << 28) : 0), nullptr);
	IOFree(r, n * sizeof(*r));
	if (md == nullptr)
		return nullptr;
	map = md->createMappingInTask(task, 0, kIOMapAnywhere | xg_vm_cacheopt(cache) | (writable ? 0 : kIOMapReadOnly),
	    0, size);
	if (map == nullptr) {
		md->release();
		return nullptr;
	}
	*addr = map->getAddress();
	return xg_vm_xnew(md, map);
}

extern "C" xg_vm_xmem_t
xg_vm_x_reserve(unsigned long long size, void **kva)
{
	IOBufferMemoryDescriptor *bmd;
	IOMemoryMap *map;

	/* pageable backing: it claims the address range, its pages exist only if something touches an empty slot */
	bmd = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIOMemoryPageable | kIODirectionInOut,
	    (vm_size_t)size, PAGE_SIZE);
	if (bmd == nullptr)
		return nullptr;
	map = bmd->createMappingInTask(kernel_task, 0, kIOMapAnywhere, 0, size);
	if (map == nullptr) {
		bmd->release();
		return nullptr;
	}
	*kva = (void *)map->getVirtualAddress();
	return xg_vm_xnew(bmd, map);
}

extern "C" xg_vm_xmem_t
xg_vm_x_map_at(xg_vm_xmem_t resv, void *va, const unsigned long long *pa, unsigned int n, int cache)
{
	IOAddressRange *r;
	IOMemoryDescriptor *md;
	IOMemoryMap *map;
	unsigned int i, nr = 0;
	mach_vm_address_t base = resv->map->getAddress();

	if ((mach_vm_address_t)va < base || (mach_vm_address_t)va + ptoa_64(n) > base + resv->map->getLength())
		return nullptr;
	r = (IOAddressRange *)IOMalloc(sizeof(*r) * n);
	if (r == nullptr)
		return nullptr;
	for (i = 0; i < n; i++) {
		if (nr > 0 && r[nr - 1].address + r[nr - 1].length == pa[i]) {
			r[nr - 1].length += PAGE_SIZE;
			continue;
		}
		r[nr].address = pa[i];
		r[nr].length = PAGE_SIZE;
		nr++;
	}
	md = IOMemoryDescriptor::withAddressRanges(r, nr, kIODirectionInOut | kIOMemoryTypePhysical64 |
	    kIOMemoryMapperNone, nullptr);
	IOFree(r, sizeof(*r) * n);
	if (md == nullptr)
		return nullptr;
	/* Overwrite replaces the reservation's entries in place; such a map leaves its PTEs behind when released */
	map = md->createMappingInTask(kernel_task, (mach_vm_address_t)va, kIOMapOverwrite | xg_vm_cacheopt(cache), 0,
	    ptoa_64(n));
	if (map == nullptr) {
		md->release();
		return nullptr;
	}
	return xg_vm_xnew(md, map);
}

extern "C" int
xg_vm_x_unmap_at(xg_vm_xmem_t resv, void *va, unsigned long long size)
{
	IOMemoryMap *map;
	mach_vm_address_t base = resv->map->getAddress();

	if ((mach_vm_address_t)va < base || (mach_vm_address_t)va + size > base + resv->map->getLength())
		return -1;
	/* Unique: a fresh mapping of the reservation's backing, never its own map reused */
	map = resv->md->createMappingInTask(kernel_task, (mach_vm_address_t)va, kIOMapOverwrite | kIOMapUnique,
	    (mach_vm_address_t)va - base, size);
	if (map == nullptr)
		return -1;
	map->release();
	return 0;
}

extern "C" void
xg_vm_x_release(xg_vm_xmem_t xm)
{
	if (xm == nullptr)
		return;
	if (xm->map)
		xm->map->release();
	if (xm->md) {
		if (xm->prepared)
			xm->md->complete();
		xm->md->release();
	}
	IOFree(xm, sizeof(*xm));
}

/*
 * X5 user page holds (userptr, get_user_pages): wire npages of the calling process from uaddr and return each page's
 * physical address. The ioctl runs on the caller's thread, so current_task() is the process whose pointer this is;
 * a kernel thread has no user range to wire and gets nothing.
 */
extern "C" xg_vm_xmem_t
xg_vm_x_hold_user(unsigned long long uaddr, unsigned int npages, int writable, unsigned long long *pa)
{
	task_t task = current_task();
	IOMemoryDescriptor *md;
	xg_vm_xmem_t xm;
	IOReturn ret;

	if (task == kernel_task || npages == 0 || (uaddr & PAGE_MASK) != 0)
		return nullptr;
	const uint64_t t0 = mach_absolute_time();	/* §37.17: debug.xegfx_uhold */
	md = IOMemoryDescriptor::withAddressRange(uaddr, (mach_vm_size_t)npages * PAGE_SIZE,
	    writable ? kIODirectionInOut : kIODirectionOut, task);
	if (md == nullptr)
		return nullptr;
	ret = md->prepare();
	const uint64_t t1 = mach_absolute_time();
	OSAddAtomic64((SInt64)(t1 - t0), (volatile SInt64 *)&xg_uhold_t_prepare);
	if (ret != kIOReturnSuccess) {
		/* N-283: WindowServer's execbuffer gets EFAULT; this says whether wiring the range is what fails */
		if (OSIncrementAtomic(&xg_vm_hold_logs) < 8)
			xg_printf("xegfx: userptr hold: prepare 0x%x for 0x%llx + %u pages (pid %d)\n", ret, uaddr, npages,
			    proc_selfpid());
		md->release();
		return nullptr;
	}
	for (unsigned int i = 0; i < npages; i++) {
		IOByteCount seg = 0;

		pa[i] = md->getPhysicalSegment((IOByteCount)i * PAGE_SIZE, &seg, kIOMemoryMapperNone);
		if (pa[i] == 0 || (pa[i] & PAGE_MASK) != 0) {
			md->complete();
			md->release();
			return nullptr;
		}
	}
	OSAddAtomic64((SInt64)(mach_absolute_time() - t1), (volatile SInt64 *)&xg_uhold_t_physseg);
	if ((xm = (xg_vm_xmem_t)IOMallocZero(sizeof(*xm))) == nullptr) {
		md->complete();
		md->release();
		return nullptr;
	}
	xm->md = md;
	xm->prepared = true;
	return xm;
}

extern "C" unsigned long long
xg_vm_x_kextract(const void *va)
{
	IOMemoryDescriptor *md;
	IOByteCount len = 0;
	addr64_t pa = 0;
	mach_vm_address_t a = (mach_vm_address_t)va;

	md = IOMemoryDescriptor::withAddressRange(trunc_page_64(a), PAGE_SIZE, kIODirectionInOut, kernel_task);
	if (md == nullptr)
		return 0;
	if (md->prepare() == kIOReturnSuccess) {
		pa = md->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
		md->complete();
	}
	md->release();
	return pa != 0 ? pa + (a & PAGE_MASK) : 0;
}

extern "C" unsigned long long
xg_vm_x_memsize(void)
{
	return max_mem;
}

/*
 * XeGfx M1 (hp-gt1fix2): the cache mode of the physical pages behind a kernel mapping, page by page. A device pager
 * object with more than one physical run is entered page by page, and xnu-12377's pmap_enter_object_options_check
 * passes flags 0 there: the PTE takes the page's own attribute (pmap_phys_attributes), never the object's WIMG, so a
 * WC descriptor only works for a single physically contiguous run (ring 130 ns, CT/LRC 0-1 ns on 2026-12-15 02:58).
 * IOSetProcessorCacheMode -> IOMapPages -> pmap_set_cache_attributes() sets that attribute (all PV-tracked mappings
 * follow, the page is flushed when it becomes uncached) and re-enters the PTE. wc 0 puts copyback back; that MUST
 * happen before the pages are freed. Every page must be resident in the mapping (the caller touches them first).
 * Returns the number of pages that failed.
 */
extern "C" int
xg_vm_x_cachemode(void *va, unsigned long long len, int wc)
{
	int bad = 0;

	for (unsigned long long o = 0; o < len; o += PAGE_SIZE)
		if (IOSetProcessorCacheMode(kernel_task, (IOVirtualAddress)va + o, PAGE_SIZE,
		    wc ? kIOWriteCombineCache : kIOCopybackCache) != kIOReturnSuccess)
			bad++;
	return bad;
}

extern "C" void
xg_vm_x_flush(void *va, unsigned long long len)
{
	IOFlushProcessorCache(kernel_task, (IOVirtualAddress)va, (IOByteCount)len);
}

/* §37.17: IOSurface memory descriptors for an import by surface (xg_i915_map.c); see xg_vm_xnu.h */
extern "C" void
xg_md_retain(void *md)
{
	if (md != nullptr)
		((IOMemoryDescriptor *)md)->retain();
}

extern "C" void
xg_md_drop(void *md, int prepared)
{
	IOMemoryDescriptor *m = (IOMemoryDescriptor *)md;

	if (m == nullptr)
		return;
	if (prepared)
		m->complete();
	m->release();
}

extern "C" unsigned long long
xg_md_length(void *md)
{
	return md != nullptr ? (unsigned long long)((IOMemoryDescriptor *)md)->getLength() : 0;
}

extern "C" int
xg_md_prepare_ranges(void *md, unsigned long long size, unsigned long long *pa, unsigned long long *len,
    unsigned int cap, unsigned int *np)
{
	IOMemoryDescriptor *m = (IOMemoryDescriptor *)md;
	unsigned long long off = 0;
	unsigned int n = 0;

	*np = 0;
	if (m == nullptr || size == 0 || cap == 0 || m->prepare() != kIOReturnSuccess)
		return -1;
	while (off < size) {
		IOByteCount seg = 0;
		addr64_t p = m->getPhysicalSegment((IOByteCount)off, &seg, kIOMemoryMapperNone);

		if (p == 0 || seg == 0)
			break;
		if (seg > size - off)
			seg = (IOByteCount)(size - off);
		if (n > 0 && pa[n - 1] + len[n - 1] == p)
			len[n - 1] += seg;
		else {
			if (n == cap)
				break;
			pa[n] = p;
			len[n++] = seg;
		}
		off += seg;
	}
	if (off < size) {
		m->complete();
		return -1;
	}
	*np = n;
	return 0;
}

extern "C" void *
xg_current_task(void)
{
	return (void *)current_task();
}
