/*
 * XeGfx: FreeBSD malloc(9), contigmalloc and UMA zones on XNU's IOMalloc family. FreeBSD's free() takes no size and
 * XNU's IOFree needs one, so every block carries a 16-byte header with its size.
 * <wtl> project: xegfx | author: watchthelight </wtl>
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <vm/vm.h>
#include <vm/uma.h>
#include <machine/atomic.h>
#include <machine/cpu.h>
#include "xg_xnu.h"

MALLOC_DEFINE(M_TEMP, "temp", "misc temporary data buffers");
MALLOC_DEFINE(M_DEVBUF, "devbuf", "device driver memory");

#define XG_HDR		16
#define XG_MAGIC	0x5867414cu	/* "XgAL" */
/* pool: 0 for an IOMalloc block, XG_POOL_NOBLOCK for an OSMalloc_noblock block, else 1 + the reserve class it came from */
#define XG_POOL_NOBLOCK	0xffffu
struct xg_hdr { size_t size; uint32_t magic; uint32_t pool; };
size_t malloc_usable_size(const void *addr);

/*
 * M_NOWAIT reserve. Linux GFP_ATOMIC callers allocate under spinlocks (i915_active_add_request in execbuffer), and
 * IOMalloc may block for a zone refill there: N-237 panicked "blocking while holding a spinlock". So M_NOWAIT takes
 * a preallocated block of its size class under a spin word and never enters the allocator; a thread call tops the
 * classes up from a context that may sleep.
 */
#define XG_NW_CLASSES	7		/* 64 .. 4096 bytes including the header */
#define XG_NW_CAP	512
#define XG_NW_LOW	128
struct xg_nw_class {
	volatile u_int	lock;
	int		count;
	void		*items[XG_NW_CAP];
};
static struct xg_nw_class xg_nw[XG_NW_CLASSES];
static xg_call_t xg_nw_call;
static volatile u_int xg_nw_state;	/* 0 cold, 1 starting, 2 up */
static volatile u_int xg_nw_pending, xg_nw_misses;
/*
 * patch 59 (replaces core10's patch 57): an M_NOWAIT reserve miss went to IOMalloc, which may sleep. That is right for the
 * many M_NOWAIT callers that run where sleeping is allowed (the shim VM layer under its sleepable mtx/rw locks: core10's
 * "never sleep" broke them, NULL -> GEM -ENOMEM -> WindowServer aborts), and wrong under a spinlock (12-17 20:54 panic
 * "thread_invoke: preemption_level 1", i915_active_add_request; that caller itself is fixed by patch 58). So the miss
 * path now asks the thread: preemption on and not in an interrupt -> IOMalloc; otherwise OSMalloc_noblock (kalloc that
 * never sleeps), and NULL only if that is empty too (Linux GFP_ATOMIC semantics).
 */
extern boolean_t preemption_enabled(void);
/* libkern/OSMalloc.h is not on the shim's include path: the three KPI exports (com.apple.kpi.libkern) */
typedef struct __OSMallocTag__ *OSMallocTag;
extern OSMallocTag OSMalloc_Tagalloc(const char *name, uint32_t flags);
extern void *OSMalloc_noblock(uint32_t size, OSMallocTag tag);
extern void OSFree(void *addr, uint32_t size, OSMallocTag tag);
#define OSMT_DEFAULT	0x00
static OSMallocTag xg_noblock_tag;
static volatile u_int xg_noblock_allocs, xg_noblock_fails;
static volatile u_int xg_contig_fails;	/* contigmalloc (so kmalloc above a page) found no contiguous block */
static volatile u_long xg_contig_fail_max;

static size_t
xg_nw_size(int c)
{
	return ((size_t)64 << c);
}

static int
xg_nw_class_of(size_t total)
{
	for (int c = 0; c < XG_NW_CLASSES; c++)
		if (total <= xg_nw_size(c))
			return (c);
	return (-1);
}

static void
xg_nw_lock(struct xg_nw_class *k)
{
	struct xg_spin s = { 0, 0, 0 };

	while (!atomic_cmpset_acq_int(&k->lock, 0, 1)) {
		cpu_spinwait();
		xg_spin_note(&s, "nowait reserve", NULL, __FILE__, __LINE__, 0);
	}
}

static void
xg_nw_unlock(struct xg_nw_class *k)
{
	atomic_store_rel_int(&k->lock, 0);
}

static void
xg_nw_refill(void *p0, void *p1)
{
	for (int c = 0; c < XG_NW_CLASSES; c++) {
		struct xg_nw_class *k = &xg_nw[c];

		for (;;) {
			void *b;

			xg_nw_lock(k);
			if (k->count >= XG_NW_CAP / 2) {
				xg_nw_unlock(k);
				break;
			}
			xg_nw_unlock(k);
			if ((b = IOMalloc(xg_nw_size(c))) == NULL)
				break;
			xg_nw_lock(k);
			if (k->count < XG_NW_CAP) {
				k->items[k->count++] = b;
				b = NULL;
			}
			xg_nw_unlock(k);
			if (b != NULL)
				IOFree(b, xg_nw_size(c));
		}
	}
	atomic_store_rel_int(&xg_nw_pending, 0);
}

static void
xg_nw_kick(void)
{
	if (xg_nw_call != NULL && atomic_cmpset_int(&xg_nw_pending, 0, 1))
		thread_call_enter1_delayed(xg_nw_call, NULL, 0);
}

/* from the first M_WAITOK allocation: that context may sleep, so the reserve is filled there once */
static void
xg_nw_start(void)
{
	if (!atomic_cmpset_int(&xg_nw_state, 0, 1))
		return;
	xg_nw_call = thread_call_allocate_with_options(xg_nw_refill, NULL, XG_TC_PRIORITY_KERNEL, 0);
	xg_noblock_tag = OSMalloc_Tagalloc("org.watchthelight.XeGfx.nowait", OSMT_DEFAULT);
	xg_nw_refill(NULL, NULL);
	atomic_store_rel_int(&xg_nw_state, 2);
}

static struct xg_hdr *
xg_nw_take(size_t total)
{
	int c = xg_nw_class_of(total);
	struct xg_nw_class *k;
	struct xg_hdr *h = NULL;
	int left = 0;

	if (c < 0)
		return (NULL);
	k = &xg_nw[c];
	xg_nw_lock(k);
	if (k->count > 0) {
		h = k->items[--k->count];
		left = k->count;
	}
	xg_nw_unlock(k);
	if (h == NULL)
		atomic_add_int(&xg_nw_misses, 1);
	if (left < XG_NW_LOW)
		xg_nw_kick();
	if (h != NULL)
		h->pool = (uint32_t)c + 1;
	return (h);
}

/* true when the block went back to its class; a full class leaves it to the caller's IOFree */
static bool
xg_nw_give(struct xg_hdr *h)
{
	struct xg_nw_class *k = &xg_nw[h->pool - 1];
	bool kept = false;

	xg_nw_lock(k);
	if (k->count < XG_NW_CAP) {
		k->items[k->count++] = h;
		kept = true;
	}
	xg_nw_unlock(k);
	return (kept);
}

/* patch 57: shim stage 1 (sleepable, before any driver code): the reserve and the noblock tag exist before the
 * first M_NOWAIT request, so M_NOWAIT never needs IOMalloc */
void
xg_mem_init(void)
{
	xg_nw_start();
}

void
malloc_init(void *data)
{
}

void
malloc_uninit(void *data)
{
}

static int xg_mem_refused_logged;

static void
xg_mem_refused(size_t size, struct malloc_type *type)
{
	if (xg_mem_refused_logged < 8) {
		xg_mem_refused_logged++;
		printf("xegfx: malloc(%zu, %s) refused/failed - returning NULL (caller sees -ENOMEM), as Linux does\n",
		    size, type ? type->ks_shortdesc : "?");
	}
}

void *
(malloc)(size_t size, struct malloc_type *type, int flags)
{
	struct xg_hdr *h;

	if (size > SIZE_MAX - XG_HDR)
		return (NULL);
	/*
	 * XeGfx (core-idrfix): sizes come from userland too (kmalloc_array(args->count_handles, ...) in the syncobj
	 * ioctls, execbuf/query arrays). Linux fails such requests (kvmalloc refuses > INT_MAX, kmalloc returns NULL);
	 * FreeBSD's M_WAITOK "cannot fail", so a huge count panicked below. Refuse > INT_MAX outright, and let a failed
	 * large (> 1 MiB) M_WAITOK request return NULL: every Linux caller checks it. Small M_WAITOK failures still panic
	 * (true exhaustion, where FreeBSD would sleep forever).
	 */
	if (size > INT_MAX) {
		xg_mem_refused(size, type);
		return (NULL);
	}
	if ((flags & M_NOWAIT) && atomic_load_acq_int(&xg_nw_state) == 2 &&
	    (h = xg_nw_take(size + XG_HDR)) != NULL) {
		if (flags & M_ZERO)
			memset(h, 0, size + XG_HDR);
		h->pool = (uint32_t)xg_nw_class_of(size + XG_HDR) + 1;
	} else {
		if ((flags & M_NOWAIT) == 0 && xg_nw_state == 0)
			xg_nw_start();
		if ((flags & M_NOWAIT) && (!preemption_enabled() || ml_at_interrupt_context())) {
			/* this thread may not sleep (spinlock, critical section, interrupt): never IOMalloc (patch 59) */
			h = (xg_noblock_tag != NULL && size + XG_HDR <= UINT32_MAX) ?
			    OSMalloc_noblock((uint32_t)(size + XG_HDR), xg_noblock_tag) : NULL;
			if (h == NULL) {
				atomic_add_int(&xg_noblock_fails, 1);
				return (NULL);
			}
			atomic_add_int(&xg_noblock_allocs, 1);
			if (flags & M_ZERO)
				memset(h, 0, size + XG_HDR);
			h->size = size;
			h->magic = XG_MAGIC;
			h->pool = XG_POOL_NOBLOCK;
			return ((char *)h + XG_HDR);
		}
		h = (flags & M_ZERO) ? IOMallocZero(size + XG_HDR) : IOMalloc(size + XG_HDR);
		if (h == NULL) {
			if ((flags & M_WAITOK) && size <= 1024 * 1024)
				panic("xegfx: malloc(%zu, %s) failed with M_WAITOK", size, type ? type->ks_shortdesc : "?");
			if (flags & M_WAITOK)
				xg_mem_refused(size, type);
			return (NULL);
		}
		h->pool = 0;
	}
	h->size = size;
	h->magic = XG_MAGIC;
	return ((char *)h + XG_HDR);
}

/*
 * contigmalloc blocks are recorded by address: LinuxKPI's kmalloc hands every request above a page to contigmalloc
 * but frees it with plain free(), which FreeBSD resolves through its slab lookup (N-218 panicked in free() on a
 * 13.6 KiB drm device). Contig blocks are page-aligned and header blocks never are, so only aligned pointers look here.
 */
#define XG_CONTIG_BUCKETS 1024
struct xg_contig { void *addr; unsigned long size; struct xg_contig *next; };
static struct xg_contig *xg_contig_tab[XG_CONTIG_BUCKETS];
static volatile u_int xg_contig_lock;

static u_int
xg_contig_bucket(const void *p)
{
	return ((u_int)(((uintptr_t)p >> PAGE_SHIFT) & (XG_CONTIG_BUCKETS - 1)));
}

static void
xg_contig_lock_acquire(void)
{
	struct xg_spin s = { 0, 0, 0 };

	while (!atomic_cmpset_acq_int(&xg_contig_lock, 0, 1)) {
		cpu_spinwait();
		xg_spin_note(&s, "contig table", NULL, __FILE__, __LINE__, 0);
	}
}

static void
xg_contig_lock_release(void)
{
	atomic_store_rel_int(&xg_contig_lock, 0);
}

/* the block's size, 0 if p is not a contigmalloc block; remove drops the record */
static unsigned long
xg_contig_find(const void *p, bool remove)
{
	struct xg_contig **pp, *c;
	unsigned long size = 0;

	if (p == NULL || ((uintptr_t)p & PAGE_MASK) != 0)
		return (0);
	xg_contig_lock_acquire();
	for (pp = &xg_contig_tab[xg_contig_bucket(p)]; (c = *pp) != NULL; pp = &c->next) {
		if (c->addr == p) {
			size = c->size;
			if (remove)
				*pp = c->next;
			break;
		}
	}
	xg_contig_lock_release();
	if (remove && c != NULL)
		IOFree(c, sizeof(*c));
	return (size);
}

static struct xg_hdr *
xg_hdr_of(const void *p)
{
	struct xg_hdr *h = (struct xg_hdr *)((const char *)p - XG_HDR);

	if (h->magic != XG_MAGIC)
		panic("xegfx: free of %p, not a malloc block (magic 0x%x)", p, h->magic);
	return (h);
}

void
free(void *addr, struct malloc_type *type)
{
	struct xg_hdr *h;

	unsigned long csize;

	if (addr == NULL)
		return;
	if ((csize = xg_contig_find(addr, true)) != 0) {
		IOFreeContiguous(addr, csize);
		return;
	}
	h = xg_hdr_of(addr);
	h->magic = 0;
	if (h->pool == XG_POOL_NOBLOCK) {
		OSFree(h, (uint32_t)(h->size + XG_HDR), xg_noblock_tag);
		return;
	}
	if (h->pool != 0) {
		if (!xg_nw_give(h))
			IOFree(h, xg_nw_size((int)h->pool - 1));
		return;
	}
	IOFree(h, h->size + XG_HDR);
}

/* for debug.xegfx_mem: the reserve's fill per class and how often M_NOWAIT found it empty */
void
xg_mem_diag(char *buf, unsigned long len)
{
	int n = snprintf(buf, len, "nowait reserve");

	for (int c = 0; c < XG_NW_CLASSES && n > 0 && (unsigned long)n < len; c++)
		n += snprintf(buf + n, len - n, " %zu:%d", xg_nw_size(c), xg_nw[c].count);
	if (n > 0 && (unsigned long)n < len)
		snprintf(buf + n, len - n, ", misses %u (noblock %u, failed %u); contig fails %u (largest %lu)", xg_nw_misses,
		    xg_noblock_allocs, xg_noblock_fails, xg_contig_fails, xg_contig_fail_max);
}

void
zfree(void *addr, struct malloc_type *type)
{
	if (addr != NULL)
		explicit_bzero(addr, malloc_usable_size(addr));
	free(addr, type);
}

size_t
malloc_usable_size(const void *addr)
{
	unsigned long csize = xg_contig_find(addr, false);

	return (addr == NULL ? 0 : csize != 0 ? csize : xg_hdr_of(addr)->size);
}

size_t
malloc_size(size_t size)
{
	return (size);
}

void *
realloc(void *addr, size_t size, struct malloc_type *type, int flags)
{
	void *n;
	size_t old;

	if (addr == NULL)
		return (malloc(size, type, flags));
	old = malloc_usable_size(addr);
	if (size <= old)
		return (addr);
	if ((n = malloc(size, type, flags)) == NULL)
		return (NULL);
	memcpy(n, addr, old);
	free(addr, type);
	return (n);
}

void *
mallocarray(size_t nmemb, size_t size, struct malloc_type *type, int flags)
{
	if (WOULD_OVERFLOW(nmemb, size)) {	/* XeGfx (core-idrfix): NULL, as Linux's kmalloc_array */
		printf("xegfx: mallocarray(%zu, %zu) overflows - NULL\n", nmemb, size);
		return (NULL);
	}
	return (malloc(nmemb * size, type, flags));
}

void *
malloc_domainset(size_t size, struct malloc_type *type, struct domainset *ds, int flags)
{
	return (malloc(size, type, flags));
}

char *
strdup(const char *s, struct malloc_type *type)
{
	size_t n = strlen(s) + 1;
	char *d = malloc(n, type, M_WAITOK);

	memcpy(d, s, n);
	return (d);
}

/* physically contiguous memory: XNU's allocator gives no physical range control, so a block outside
 * [low, high] or across the boundary is refused (logged) rather than handed out */
void *
contigmalloc(unsigned long size, struct malloc_type *type, int flags, vm_paddr_t low, vm_paddr_t high,
    unsigned long alignment, vm_paddr_t boundary)
{
	unsigned long long pa = 0;
	void *p;

	if (size > INT_MAX) {	/* XeGfx (core-idrfix): user-sized kmalloc (> PAGE_SIZE lands here); Linux fails it */
		xg_mem_refused(size, type);
		return (NULL);
	}
	size = round_page(size);
	p = IOMallocContiguous(size, MAX(alignment, PAGE_SIZE), &pa);
	if (p == NULL) {
		u_long max;

		if (atomic_fetchadd_int(&xg_contig_fails, 1) < 8)
			printf("xegfx: contigmalloc(%lu) found no contiguous block\n", size);
		while ((max = xg_contig_fail_max) < size && !atomic_cmpset_long(&xg_contig_fail_max, max, size))
			;
		return (NULL);
	}
	if (pa < low || pa + size - 1 > high ||
	    (boundary != 0 && (pa & ~(boundary - 1)) != ((pa + size - 1) & ~(boundary - 1)))) {
		printf("xegfx: contigmalloc(%lu) got 0x%llx, outside [0x%lx, 0x%lx] or boundary 0x%lx\n",
		    size, pa, (u_long)low, (u_long)high, (u_long)boundary);
		IOFreeContiguous(p, size);
		return (NULL);
	}
	if (flags & M_ZERO)
		memset(p, 0, size);
	{
		struct xg_contig *c = IOMalloc(sizeof(*c));
		u_int b = xg_contig_bucket(p);

		if (c == NULL) {
			IOFreeContiguous(p, size);
			return (NULL);
		}
		c->addr = p;
		c->size = size;
		xg_contig_lock_acquire();
		c->next = xg_contig_tab[b];
		xg_contig_tab[b] = c;
		xg_contig_lock_release();
	}
	return (p);
}

void *
contigmalloc_domainset(unsigned long size, struct malloc_type *type, struct domainset *ds, int flags,
    vm_paddr_t low, vm_paddr_t high, unsigned long alignment, vm_paddr_t boundary)
{
	return (contigmalloc(size, type, flags, low, high, alignment, boundary));
}

void
contigfree(void *addr, unsigned long size, struct malloc_type *type)
{
	unsigned long csize = xg_contig_find(addr, true);

	if (addr != NULL)
		IOFreeContiguous(addr, csize != 0 ? csize : round_page(size));
}

/* UMA zones without caching: each item is a malloc block, ctor/dtor and init/fini run on every alloc/free */
struct uma_zone {
	const char *name;
	size_t size;
	uma_ctor ctor;
	uma_dtor dtor;
	uma_init init;
	uma_fini fini;
};

static MALLOC_DEFINE(M_XGUMA, "xguma", "UMA zone items");

unsigned int
uma_get_cache_align_mask(void)
{
	return (CACHE_LINE_SIZE - 1);
}

uma_zone_t
uma_zcreate(const char *name, size_t size, uma_ctor ctor, uma_dtor dtor, uma_init uminit, uma_fini fini,
    int align, uint32_t flags)
{
	uma_zone_t z = malloc(sizeof(*z), M_XGUMA, M_WAITOK | M_ZERO);

	z->name = name;
	z->size = size;
	z->ctor = ctor;
	z->dtor = dtor;
	z->init = uminit;
	z->fini = fini;
	return (z);
}

void
uma_zdestroy(uma_zone_t zone)
{
	free(zone, M_XGUMA);
}

void *
uma_zalloc_arg(uma_zone_t zone, void *arg, int flags)
{
	void *item = malloc(zone->size, M_XGUMA, flags);

	if (item == NULL)
		return (NULL);
	if (zone->init != NULL && zone->init(item, (int)zone->size, flags) != 0)
		goto fail;
	if (zone->ctor != NULL && zone->ctor(item, (int)zone->size, arg, flags) != 0) {
		if (zone->fini != NULL)
			zone->fini(item, (int)zone->size);
		goto fail;
	}
	return (item);
fail:
	free(item, M_XGUMA);
	return (NULL);
}

void
uma_zfree_arg(uma_zone_t zone, void *item, void *arg)
{
	if (item == NULL)
		return;
	if (zone->dtor != NULL)
		zone->dtor(item, (int)zone->size, arg);
	if (zone->fini != NULL)
		zone->fini(item, (int)zone->size);
	free(item, M_XGUMA);
}

void
uma_prealloc(uma_zone_t zone, int itemcnt)
{
}

void
uma_zone_reserve(uma_zone_t zone, int nitems)
{
}
