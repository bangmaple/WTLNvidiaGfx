/*
 * XeGfx: FreeBSD VM pages, objects, pmap and kernel VA for drm-kmod and LinuxKPI on XNU (design: docs/xg_vm.md).
 * <wtl> project: xegfx | author: watchthelight </wtl>
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/proc.h>
#include <sys/refcount.h>
#include <sys/sleepqueue.h>
#include <sys/sglist.h>
#include <sys/fbio.h>
#include <machine/atomic.h>
#include <machine/cpufunc.h>

/* pctrie's lock-free (SMR) lookups are not used on XNU; the locked API below is FreeBSD's own code */
#define	_SYS_SMR_H_
#include <sys/_smr.h>
#include <sys/smr_types.h>

extern unsigned long long mach_absolute_time(void);
/*
 * §37.17 (native-display docs/37-RENDER-COMPRESSION.md): where a userptr hold's time goes, read as debug.xegfx_uhold.
 * During WindowServer's genie, first pins of new imports (i915_gem_object_userptr_submit_init inside execbuffer)
 * took 60 % of the execbuffer time, ~7.6 us a page.  mach_absolute_time units; prepare and physseg come from the
 * IOKit side (xg_vm.cpp), runs is the per-page USER run loop below, unwire the per-page release.
 */
volatile unsigned long long xg_uhold_n, xg_uhold_pages, xg_uhold_t_total, xg_uhold_t_runs, xg_uhold_t_prepare,
    xg_uhold_t_physseg, xg_uhold_t_max, xg_uhold_new_runs, xg_uhold_shared, xg_unwire_pages, xg_unwire_t;

void xg_unimpl(const char *name) __dead2;
static inline void smr_enter(smr_t smr) { xg_unimpl("smr_enter (lock-free pctrie lookup)"); }
static inline void smr_exit(smr_t smr) { }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wimplicit-int-conversion"
#pragma clang diagnostic ignored "-Wconditional-uninitialized"
#include <kern/subr_pctrie.c>
#pragma clang diagnostic pop

/* machine/pmap.h inlines (invlpg, PCID) read per-CPU fields the shim has no use for; they are never called here */
#define	XG_PCPU_pcid_invlpg_workaround()	0
#define	XG_PCPU_zpcpu_offset()			0
#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>
#include <vm/vm_pageout.h>
#include <vm/vm_phys.h>
#include <vm/vm_radix.h>
#include <vm/swap_pager.h>
#include <vm/uma.h>
#include <dev/vt/vt.h>
#include "xg_vm_xnu.h"
#include "xg_vmap.h"
#include "xg_xnu.h"
#include "xg_vm_pool.h"

static MALLOC_DEFINE(M_XGVM, "xgvm", "XeGfx VM shim");

/* ---- globals FreeBSD and LinuxKPI read directly ---- */
struct kva_layout_s kva_layout;
long physmem;
struct vm_object kernel_object_store;
struct proc *pageproc;		/* no page daemon: curproc is never pageproc */

static const struct pagerops xg_vm_nullpager;
/* no pager methods: inline helpers such as vm_pager_page_unswapped find NULL and do nothing */
const struct pagerops *pagertab[16] = { [0 ... 15] = &xg_vm_nullpager };

/* no vt(4): an empty console device whose framebuffer drm_os_freebsd may freeze and unfreeze */
static struct fb_info xg_vm_fb;
static struct vt_device xg_vm_vd = { .vd_softc = &xg_vm_fb };
struct vt_device *main_vd = &xg_vm_vd;

/* XNU x86_64 kernel VA and user VA limits */
#define	XG_VM_KM_LOW	0xffffff8000000000ul
#define	XG_VM_KM_HIGH	0xfffffffffffff000ul
#define	XG_VM_MAXUSER	0x00007ffffffff000ul

/*
 * Physical page runs. Every page the shim hands out lives in a run: one IOKit allocation (or a registered fictitious
 * range) with its struct vm_page array, so m + i is the next physical page as FreeBSD callers expect. Runs sit in a
 * pctrie keyed by physical address; PHYS_TO_VM_PAGE is a less-or-equal lookup.
 */
#define	XG_RUN_PAGES	1	/* vm_page_alloc*: CPU access through the DMAP */
#define	XG_RUN_KMEM	2	/* kmem_alloc_contig: also has a kernel mapping */
#define	XG_RUN_FICT	3	/* vm_phys_fictitious_reg_range: device memory, no backing */
#define	XG_RUN_USER	4	/* one wired page of a process (vm_fault_quick_hold_pages, X5) */
/* page of an XG_RUN_USER run: vm_page_unwire*() must never hand it to vm_page_free() (see xg_vm_user_unwire) */
#define	XG_VPO_USERHOLD	0x40	/* shim-only oflags bit; the standard VPO_* bits are 0x01..0x08 */
#define	XG_VPO_NTZERO	0x20	/* zeroed with non-temporal stores and not written since: no line of it is cached */

/* one IOKit wiring of a user range; every page run made from it holds a reference, the last one unwires the range */
struct xg_vm_hold {
	volatile u_int	refs;
	xg_vm_xmem_t	xm;
};

struct xg_vm_run {
	uint64_t	pa;		/* trie key */
	u_long		npages;
	volatile u_long	nlive;		/* pages not freed yet */
	int		kind;
	xg_vm_xmem_t	xm;
	char		*kva;		/* the IOKit allocation's kernel mapping */
	struct xg_vm_hold *hold;	/* USER; PAGES runs cut from one scattered allocation (core16) */
	struct xg_vm_run *next;		/* core16: the next run of a scattered allocation, used while it is set up;
					   core17: the next run in the shmem pool */
	int		pool;		/* core17: a shmem run, kept in the pool when its last page is freed */
	struct vm_page	pages[];
};

/* kernel VA the shim made: kmem_alloc_contig, pmap_mapdev_attr and kva_alloc ranges, keyed by address */
#define	XG_KM_KMEM	1
#define	XG_KM_DEV	2
#define	XG_KM_KVA	3
#define	XG_KM_PAGES	4	/* a page run's mapping: what PHYS_TO_DMAP returns for its pages */
#define	XG_KM_PMAP	5	/* a kept one-page mapping of a physical page the shim did not allocate */

struct xg_vm_sub {			/* one pmap_qenter mapping inside a kva_alloc range */
	struct xg_vm_sub *next;
	vm_offset_t	va;
	int		npages;
	xg_vm_xmem_t	xm;
};

struct xg_vm_kmap {
	uint64_t	kva;		/* trie key */
	vm_size_t	size;
	int		kind;
	vm_paddr_t	pa;		/* KMEM, DEV */
	xg_vm_xmem_t	xm;		/* allocation, mapping or reservation */
	struct xg_vm_run *run;		/* KMEM */
	vm_paddr_t	*pas;		/* KVA: page entered in each slot, 0 when empty */
	struct xg_vm_sub *subs;		/* KVA */
};

static struct mtx xg_vm_mtx;		/* both tries and the kva sub lists */
static struct pctrie xg_vm_runs;
static struct pctrie xg_vm_kmaps;
static struct sx xg_vm_devsx;		/* device pager objects by handle */
static TAILQ_HEAD(, vm_object) xg_vm_devobjs = TAILQ_HEAD_INITIALIZER(xg_vm_devobjs);
static volatile u_long xg_vm_npages;	/* pages the shim holds, for vm_free_count */
static volatile u_int xg_vm_state;	/* 0 cold, 1 initialising, 2 up */

static void *
xg_vm_node_alloc(struct pctrie *ptree)
{
	void *n = malloc(pctrie_node_size(), M_XGVM, M_NOWAIT);

	if (n != NULL)
		pctrie_zone_init(n, 0, 0);
	return (n);
}

static void
xg_vm_node_free(struct pctrie *ptree, void *node)
{
	free(node, M_XGVM);
}

PCTRIE_DEFINE(XG_VM_RUN, xg_vm_run, pa, xg_vm_node_alloc, xg_vm_node_free);
PCTRIE_DEFINE(XG_VM_KMAP, xg_vm_kmap, kva, xg_vm_node_alloc, xg_vm_node_free);

/* physical page -> kept kernel mapping, for PHYS_TO_DMAP of pages outside the shim's runs */
struct xg_vm_pmap {
	uint64_t	pa;		/* trie key, page aligned */
	void		*kva;
	xg_vm_xmem_t	xm;
};
PCTRIE_DEFINE(XG_VM_PMAP, xg_vm_pmap, pa, xg_vm_node_alloc, xg_vm_node_free);
static struct pctrie xg_vm_pmaps;
static struct mtx xg_vm_pool_mtx;	/* core17 shmem pool, below xg_vm_page_release() */
static xg_call_t xg_vm_pool_call;
static void xg_vm_pool_drain(void *p0, void *p1);
static int xg_vm_kmap_insert(struct xg_vm_kmap *k);
static struct xg_vm_kmap *xg_vm_kmap_find_locked(vm_offset_t va);
static struct xg_vm_kmap *xg_vm_kmap_take(vm_offset_t kva, int kind);
void linux_free_pages(struct vm_page *page, unsigned int order);	/* LinuxKPI's struct page is vm_page */

/* object page tries (vm_radix.h) */
void *
vm_radix_node_alloc(struct pctrie *ptree)
{
	return (xg_vm_node_alloc(ptree));
}

void
vm_radix_node_free(struct pctrie *ptree, void *node)
{
	xg_vm_node_free(ptree, node);
}

static void
xg_vm_object_init(vm_object_t obj, objtype_t type, vm_pindex_t size)
{
	rw_init(&obj->lock, "vmobject");
	vm_radix_init(&obj->rtree);
	LIST_INIT(&obj->shadow_head);
	obj->type = type;
	obj->size = size;
	obj->ref_count = 1;
	obj->memattr = VM_MEMATTR_DEFAULT;
	switch (type) {
	case OBJT_DEVICE:
	case OBJT_SG:
		obj->flags = OBJ_FICTITIOUS | OBJ_UNMANAGED;
		break;
	case OBJT_MGTDEVICE:
		obj->flags = OBJ_FICTITIOUS;
		break;
	case OBJT_PHYS:
		obj->flags = OBJ_UNMANAGED;
		break;
	case OBJT_SWAP:
		obj->flags = OBJ_SWAP;
		break;
	default:
		obj->flags = 0;
		break;
	}
}

static void
xg_vm_setup(void)
{
	mtx_init(&xg_vm_mtx, "xgvm", NULL, MTX_DEF);
	mtx_init(&xg_vm_pool_mtx, "xgvmpool", NULL, MTX_DEF);
	xg_vm_pool_call = thread_call_allocate_with_options(xg_vm_pool_drain, NULL, XG_TC_PRIORITY_KERNEL, 0);
	sx_init(&xg_vm_devsx, "xgvmdev");
	pctrie_init(&xg_vm_runs);
	pctrie_init(&xg_vm_kmaps);
	pctrie_init(&xg_vm_pmaps);
	/* no direct map: PHYS_TO_DMAP and friends are lookups (shim machine/vmparam.h, xg_vm_phys_to_kva) */
	kva_layout.dmap_low = 0;
	kva_layout.dmap_high = 0;
	kva_layout.km_low = XG_VM_KM_LOW;
	kva_layout.km_high = XG_VM_KM_HIGH;
	kva_layout.kva_min = XG_VM_KM_LOW;
	kva_layout.kva_max = XG_VM_KM_HIGH;
	physmem = (long)atop(xg_vm_x_memsize());
	xg_vm_object_init(&kernel_object_store, OBJT_PHYS, atop(XG_VM_KM_HIGH - XG_VM_KM_LOW));
}

/* idempotent; the kext start calls it, every entry point below checks it */
void
xg_vm_init(void)
{
	if (atomic_load_acq_int(&xg_vm_state) == 2)
		return;
	if (atomic_cmpset_int(&xg_vm_state, 0, 1)) {
		xg_vm_setup();
		atomic_store_rel_int(&xg_vm_state, 2);
		return;
	}
	while (atomic_load_acq_int(&xg_vm_state) != 2)
		cpu_spinwait();
}

static int
xg_vm_cache(vm_memattr_t ma)
{
	switch (ma) {
	case VM_MEMATTR_WRITE_COMBINING:
		return (XG_VM_CACHE_WC);
	case VM_MEMATTR_UNCACHEABLE:
	case VM_MEMATTR_WEAK_UNCACHEABLE:
		return (XG_VM_CACHE_UC);
	case VM_MEMATTR_WRITE_THROUGH:
		return (XG_VM_CACHE_WT);
	case VM_MEMATTR_WRITE_BACK:
		return (XG_VM_CACHE_WB);
	default:
		return (XG_VM_CACHE_DEFAULT);
	}
}

/* ---- busy lock and wiring (vm_page.c semantics, no page queues: nothing is ever paged out) ---- */
static void
xg_vm_wakeup(void *chan)
{
	sleepq_lock(chan);
	sleepq_broadcast(chan, SLEEPQ_SLEEP, 0, 0);
	sleepq_release(chan);
}

static bool
xg_vm_tryxbusy(vm_page_t m)
{
	return (atomic_cmpset_acq_int(&m->busy_lock, VPB_UNBUSIED, VPB_CURTHREAD_EXCLUSIVE) != 0);
}

static bool
xg_vm_trysbusy(vm_page_t m)
{
	u_int x = atomic_load_int(&m->busy_lock);

	for (;;) {
		if ((x & VPB_BIT_SHARED) == 0)
			return (false);
		if (atomic_fcmpset_acq_int(&m->busy_lock, &x, x + VPB_ONE_SHARER))
			return (true);
	}
}

static bool
xg_vm_trybusy(vm_page_t m, int allocflags)
{
	if ((allocflags & (VM_ALLOC_SBUSY | VM_ALLOC_IGN_SBUSY)) != 0)
		return (xg_vm_trysbusy(m));
	return (xg_vm_tryxbusy(m));
}

static void
xg_vm_sunbusy(vm_page_t m)
{
	u_int x = atomic_load_int(&m->busy_lock);

	for (;;) {
		if (VPB_SHARERS(x) > 1) {
			if (atomic_fcmpset_int(&m->busy_lock, &x, x - VPB_ONE_SHARER))
				return;
			continue;
		}
		if (atomic_fcmpset_rel_int(&m->busy_lock, &x, VPB_UNBUSIED)) {
			if ((x & VPB_BIT_WAITERS) != 0)
				xg_vm_wakeup(m);
			return;
		}
	}
}

static void
xg_vm_busy_release(vm_page_t m)
{
	if ((atomic_load_int(&m->busy_lock) & VPB_BIT_SHARED) != 0)
		xg_vm_sunbusy(m);
	else
		vm_page_xunbusy(m);
}

/* LinuxKPI trylock_page: i915 userptr put_pages takes it before set_page_dirty (N-270 hit the stub) */
int
vm_page_tryxbusy(vm_page_t m)
{
	return (xg_vm_tryxbusy(m));
}

void
vm_page_xunbusy_hard(vm_page_t m)
{
	atomic_store_rel_int(&m->busy_lock, VPB_UNBUSIED);
	xg_vm_wakeup(m);
}

static void
xg_vm_wire(vm_page_t m)
{
	atomic_add_int(&m->ref_count, 1);
}

/* _vm_page_busy_sleep: true when it slept (and dropped the object lock if locked) */
static bool
xg_vm_busy_sleep(vm_object_t obj, vm_page_t m, vm_pindex_t pindex, int allocflags, bool locked)
{
	bool xsleep = (allocflags & (VM_ALLOC_SBUSY | VM_ALLOC_IGN_SBUSY)) != 0;
	u_int x;

	if (atomic_load_int(&m->busy_lock) == VPB_UNBUSIED)
		return (false);
	sleepq_lock(m);
	x = atomic_load_int(&m->busy_lock);
	do {
		if (x == VPB_UNBUSIED || (xsleep && (x & VPB_BIT_SHARED) != 0) ||
		    m->object != obj || m->pindex != pindex) {
			sleepq_release(m);
			return (false);
		}
		if ((x & VPB_BIT_WAITERS) != 0)
			break;
	} while (!atomic_fcmpset_int(&m->busy_lock, &x, x | VPB_BIT_WAITERS));
	if (locked)
		VM_OBJECT_WUNLOCK(obj);
	sleepq_add(m, NULL, "vmpba", 0, 0);
	sleepq_wait(m, PVM);
	return (true);
}

bool
vm_page_busy_acquire(vm_page_t m, int allocflags)
{
	vm_object_t obj = atomic_load_ptr(&m->object);
	bool locked;

	for (;;) {
		if (xg_vm_trybusy(m, allocflags)) {
			if ((allocflags & VM_ALLOC_WIRED) != 0)
				xg_vm_wire(m);
			return (true);
		}
		if ((allocflags & VM_ALLOC_NOWAIT) != 0)
			return (false);
		/* VM_OBJECT_WOWNED without _rw_wowned, which the lock shim does not export */
		locked = obj != NULL && !(obj->lock.rw_lock & RW_LOCK_READ) &&
		    RW_OWNER(obj->lock.rw_lock) == (uintptr_t)curthread;
		if (xg_vm_busy_sleep(obj, m, m->pindex, allocflags, locked) && locked)
			VM_OBJECT_WLOCK(obj);
		if ((allocflags & VM_ALLOC_WAITFAIL) != 0)
			return (false);
	}
}

/* ---- page runs ---- */
static void
xg_vm_page_init(vm_page_t m, vm_paddr_t pa, vm_memattr_t ma)
{
	m->phys_addr = pa;
	m->a.queue = PQ_NONE;
	m->oflags = VPO_UNMANAGED;
	m->busy_lock = VPB_UNBUSIED;
	TAILQ_INIT(&m->md.pv_list);
	m->md.pat_mode = ma;
}

static struct xg_vm_run *
xg_vm_run_new(u_long npages, int kind)
{
	struct xg_vm_run *r;

	r = malloc(sizeof(*r) + npages * sizeof(struct vm_page), M_XGVM, M_NOWAIT | M_ZERO);
	if (r != NULL) {
		r->npages = npages;
		r->nlive = npages;
		r->kind = kind;
	}
	return (r);
}

/*
 * Lock-free pfn -> run table.  XNU gives us no direct map, so every page_address() and pfn_to_page() has to find the
 * page's run: two lookups per 4 KB page when an object is flushed and two more when it is freed, each one xg_vm_mtx plus
 * a walk of the run trie.  Runs never overlap, so a plain table says the same.  The trie stays the authority: a page
 * without an entry (above the limit, or no memory for a leaf) is looked up there as before.
 *
 * Only XG_RUN_PAGES runs are entered.  They go away when their last page is freed, so whoever asks about a page it owns
 * cannot race with that.  XG_RUN_USER runs can be retired by another thread's unwire and stay behind the mutex.
 */
#define	XG_PT_LEAF_SHIFT	(PAGE_SHIFT + 9)
#define	XG_PT_L1		(1ul << (36 - XG_PT_LEAF_SHIFT))	/* 64 GB */
static uintptr_t *xg_pt[XG_PT_L1];
extern int xg_perf_fast;
extern unsigned long xg_pt_leaves, xg_pt_slow;

/* xg_vm_mtx held; run == NULL clears */
static void
xg_pt_set(const struct xg_vm_run *r, struct xg_vm_run *run)
{
	vm_paddr_t pa = r->pa;
	uintptr_t *leaf;
	u_long i;

	if (r->kind != XG_RUN_PAGES)
		return;
	for (i = 0; i < r->npages; i++, pa += PAGE_SIZE) {
		if ((pa >> XG_PT_LEAF_SHIFT) >= XG_PT_L1)
			return;
		leaf = xg_pt[pa >> XG_PT_LEAF_SHIFT];
		if (leaf == NULL) {
			if (run == NULL)
				continue;
			leaf = malloc(PAGE_SIZE, M_XGVM, M_NOWAIT | M_ZERO);
			if (leaf == NULL)
				continue;
			xg_pt_leaves++;
			atomic_store_rel_ptr((volatile uintptr_t *)&xg_pt[pa >> XG_PT_LEAF_SHIFT], (uintptr_t)leaf);
		}
		atomic_store_rel_ptr(&leaf[(pa >> PAGE_SHIFT) & 511], (uintptr_t)run);
	}
}

static inline struct xg_vm_run *
xg_pt_get(vm_paddr_t pa)
{
	uintptr_t *leaf;

	if ((xg_perf_fast & 2) == 0 || (pa >> XG_PT_LEAF_SHIFT) >= XG_PT_L1)
		return (NULL);
	leaf = (uintptr_t *)atomic_load_acq_ptr((volatile uintptr_t *)&xg_pt[pa >> XG_PT_LEAF_SHIFT]);
	if (leaf == NULL)
		return (NULL);
	return ((struct xg_vm_run *)atomic_load_acq_ptr(&leaf[(pa >> PAGE_SHIFT) & 511]));
}

static int
xg_vm_run_insert(struct xg_vm_run *r)
{
	struct xg_vm_run *prev;
	int error;

	mtx_lock(&xg_vm_mtx);
	prev = XG_VM_RUN_PCTRIE_LOOKUP_LE(&xg_vm_runs, r->pa + ptoa(r->npages) - 1);
	if (prev != NULL && prev->pa + ptoa(prev->npages) > r->pa)
		error = EBUSY;
	else
		error = XG_VM_RUN_PCTRIE_INSERT(&xg_vm_runs, r);
	if (error == 0)
		xg_pt_set(r, r);
	mtx_unlock(&xg_vm_mtx);
	return (error);
}

static struct xg_vm_run *
xg_vm_run_find(vm_paddr_t pa)
{
	struct xg_vm_run *r;

	if ((r = xg_pt_get(pa)) != NULL)
		return (r);
	xg_vm_init();
	mtx_lock(&xg_vm_mtx);
	xg_pt_slow++;
	r = XG_VM_RUN_PCTRIE_LOOKUP_LE(&xg_vm_runs, pa);
	if (r != NULL && pa >= r->pa + ptoa(r->npages))
		r = NULL;
	mtx_unlock(&xg_vm_mtx);
	return (r);
}

static void
xg_vm_hold_put(struct xg_vm_hold *h)
{
	if (h != NULL && atomic_fetchadd_int(&h->refs, -1) == 1) {
		xg_vm_x_release(h->xm);
		free(h, M_XGVM);
	}
}

/*
 * X5 user page holds (see vm_fault_quick_hold_pages below) share one-page USER runs between every userptr object
 * that pins the same page, and each pin adds one to the page's wiring.  LinuxKPI's put_page -> linux_free_pages
 * -> vm_page_unwire*() must then not free the page (the run is ours, not an object page).  Accelerated
 * WindowServer hits this a lot: ANV imports the same IOSurface through several userptr objects at once.
 *
 * The pin and the unwire both take xg_vm_mtx, and the unwire does its vm_page_drop() inside the same critical
 * section that retires the run.  Invariants that makes true:
 *   - a USER run in the page trie always has at least one wiring: a pin either finds it (and keeps it alive) or
 *     finds no run and creates a fresh one;
 *   - only the drop that takes the last wiring removes the run from the trie and retires it, so a thread that
 *     just dropped a non-last wiring never touches the page after unlocking (it may be freed by the last drop);
 *   - the caller of an unwire holds one wiring, so the vm_page itself is alive when the marker is read.
 * Run lifetime is unchanged: the run's hold completes the IOKit wiring when the run is gone (outside the lock).
 */
static struct xg_vm_run *
xg_vm_run_lookup_locked(vm_paddr_t pa)
{
	struct xg_vm_run *r;

	r = XG_VM_RUN_PCTRIE_LOOKUP_LE(&xg_vm_runs, pa);
	if (r != NULL && pa >= r->pa + ptoa(r->npages))
		r = NULL;
	return (r);
}

/* wire one page for a userptr hold; the page belongs to a USER run afterwards.  Returns NULL if it is not user memory. */
static vm_page_t
xg_vm_user_page_hold(vm_paddr_t pa, struct xg_vm_hold *h, int i, vm_offset_t start, int n)
{
	struct xg_vm_run *r;

	for (;;) {
		mtx_lock(&xg_vm_mtx);
		r = xg_vm_run_lookup_locked(pa);
		if (r != NULL) {
			if (r->kind != XG_RUN_USER) {
				/* a shim page mapped into a process (a GEM buffer's own pages): i915 refuses such userptrs too */
				static volatile u_int logs;

				mtx_unlock(&xg_vm_mtx);
				if (atomic_fetchadd_int(&logs, 1) < 8)
					printf("xegfx: userptr hold: page %d of 0x%lx (+%d) is a shim page (run kind %d), not user memory\n",
					    i, (unsigned long)start, n, (int)r->kind);
				return (NULL);
			}
			if (r->npages != 1)
				panic("xegfx: vm: user run for page %p (pa 0x%lx) has %lu pages", &r->pages[0],
				    (u_long)pa, (u_long)r->npages);
			if (VPRC_WIRE_COUNT(r->pages[0].ref_count) == 0)
				panic("xegfx: vm: pinning user page %p (pa 0x%lx) with no wiring", &r->pages[0],
				    (u_long)pa);
			atomic_add_int(&r->pages[0].ref_count, 1);
			mtx_unlock(&xg_vm_mtx);
			atomic_add_64(&xg_uhold_shared, 1);	/* §37.17 */
			return (&r->pages[0]);
		}
		mtx_unlock(&xg_vm_mtx);
		if ((r = xg_vm_run_new(1, XG_RUN_USER)) == NULL)
			return (NULL);
		r->pa = pa;
		r->hold = h;
		xg_vm_page_init(&r->pages[0], pa, VM_MEMATTR_DEFAULT);
		r->pages[0].oflags |= XG_VPO_USERHOLD;
		r->pages[0].ref_count = 1;
		atomic_add_int(&h->refs, 1);
		if (xg_vm_run_insert(r) == 0) {
			atomic_add_64(&xg_uhold_new_runs, 1);	/* §37.17 */
			return (&r->pages[0]);
		}
		atomic_subtract_int(&h->refs, 1);	/* another hold inserted this page first: wire that one */
		free(r, M_XGVM);
	}
}

/*
 * Drop one wiring of a user page and, when it was the last one, retire its run.  The drop happens under xg_vm_mtx:
 * "drop the wiring" and "the run has no wiring left" have to be one decision, or two objects over the same page
 * go away at the same time and the loser walks into a freed run (it would read m->phys_addr and m->oflags after
 * the winner freed the run, and an unrelated run can reuse that address).
 * The caller still holds one wiring of m, so m itself is alive here until the drop.
 * TRUE means "this is a shim USER page; never hand it to vm_page_free()".
 */
static bool
xg_vm_user_unwire(vm_page_t m)
{
	struct xg_vm_run *r, *dead = NULL;
	struct xg_vm_hold *h = NULL;
	u_int old;
	bool ours;

	if ((m->oflags & XG_VPO_USERHOLD) == 0)
		return (false);
	const unsigned long long xg_t0 = mach_absolute_time();	/* §37.17 */
	xg_vm_init();
	mtx_lock(&xg_vm_mtx);
	r = xg_vm_run_lookup_locked(m->phys_addr);
	ours = r != NULL && r->kind == XG_RUN_USER && atop(m->phys_addr - r->pa) < r->npages &&
	    m == &r->pages[atop(m->phys_addr - r->pa)];
	old = vm_page_drop(m, 1);
	if (VPRC_WIRE_COUNT(old) == 0) {
		mtx_unlock(&xg_vm_mtx);
		panic("xegfx: vm: unwire of unwired user page %p (pa 0x%lx, ref 0x%x)", m,
		    (u_long)m->phys_addr, old);
	}
	if (ours && VPRC_WIRE_COUNT(old) == 1) {
		/* last wiring: the run is finished here and no pin can find it in the trie any more */
		XG_VM_RUN_PCTRIE_REMOVE(&xg_vm_runs, r->pa);
		dead = r;
		h = r->hold;
		r->hold = NULL;
		atomic_set_long(&r->nlive, 0);
	}
	mtx_unlock(&xg_vm_mtx);
	if (!ours) {
		/* invariant break, not a race: a marked page always lives in a USER run.  Print outside the lock. */
		static volatile u_int logs;

		if (atomic_fetchadd_int(&logs, 1) < 8)
			printf("xegfx: vm: user page %p (pa 0x%lx, ref 0x%x) has no USER run\n", m,
			    (u_long)m->phys_addr, old);
	}
	if (dead != NULL) {
		/*
		 * The run is already out of the trie (a pin cannot find it again), so it is finished here rather than
		 * in xg_vm_run_destroy(); the hold release may sleep and runs outside the lock.
		 */
		if (h != NULL)
			xg_vm_hold_put(h);
		free(dead, M_XGVM);
	}
	atomic_add_64(&xg_unwire_pages, 1); atomic_add_64(&xg_unwire_t, mach_absolute_time() - xg_t0);	/* §37.17 */
	return (true);
}

static void
xg_vm_run_destroy(struct xg_vm_run *r)
{
	struct xg_vm_kmap *k;

	if (r->kind == XG_RUN_PAGES && (k = xg_vm_kmap_take((vm_offset_t)r->kva, XG_KM_PAGES)) != NULL)
		free(k, M_XGVM);
	mtx_lock(&xg_vm_mtx);
	xg_pt_set(r, NULL);
	XG_VM_RUN_PCTRIE_REMOVE(&xg_vm_runs, r->pa);
	mtx_unlock(&xg_vm_mtx);
	if (r->kind == XG_RUN_USER) {
		/* unreachable: the last unwire retires USER runs in xg_vm_user_unwire(); kept for completeness */
		xg_vm_hold_put(r->hold);
		free(r, M_XGVM);
		return;
	}
	if (r->kind != XG_RUN_FICT)
		atomic_subtract_long(&xg_vm_npages, r->npages);
	if (r->hold != NULL)
		xg_vm_hold_put(r->hold);	/* a piece of a scattered allocation: the last piece releases it */
	else
		xg_vm_x_release(r->xm);
	free(r, M_XGVM);
}

/* physmask for IOBufferMemoryDescriptor: the address bits allowed under high, low bits cleared for alignment */
static uint64_t
xg_vm_physmask(vm_paddr_t high, u_long alignment)
{
	uint64_t mask;

	/* the largest 2^n - 1 not above high; the exact limit is checked after the allocation */
	if (high == ~(vm_paddr_t)0 || ((high + 1) & high) == 0)
		mask = high;
	else
		mask = (1ull << (flsll(high + 1) - 1)) - 1;
	if (alignment > PAGE_SIZE)
		mask &= ~((uint64_t)alignment - 1);
	return (mask & ~(uint64_t)PAGE_MASK);
}

/* make a run with pa, kva and npages set findable: its page records, its DMAP range (PAGES) and the run trie */
static int
xg_vm_run_publish(struct xg_vm_run *r, vm_memattr_t ma)
{
	struct xg_vm_kmap *pk = NULL;
	u_long i;

	/* page runs take their attribute after zeroing (pmap_page_set_memattr), kmem runs are mapped with it */
	for (i = 0; i < r->npages; i++)
		xg_vm_page_init(&r->pages[i], r->pa + ptoa(i), r->kind == XG_RUN_KMEM ? ma : VM_MEMATTR_DEFAULT);
	if (r->kind == XG_RUN_PAGES) {
		/* the run's mapping, so DMAP_TO_PHYS and VIRT_IN_DMAP find its pages' addresses */
		if ((pk = malloc(sizeof(*pk), M_XGVM, M_NOWAIT | M_ZERO)) == NULL)
			return (ENOMEM);
		pk->kva = (uint64_t)r->kva;
		pk->size = ptoa(r->npages);
		pk->kind = XG_KM_PAGES;
		pk->pa = r->pa;
		pk->run = r;
	}
	if (xg_vm_run_insert(r) != 0) {
		free(pk, M_XGVM);
		return (EBUSY);
	}
	if (pk != NULL && xg_vm_kmap_insert(pk) != 0) {
		mtx_lock(&xg_vm_mtx);
		xg_pt_set(r, NULL);
		XG_VM_RUN_PCTRIE_REMOVE(&xg_vm_runs, r->pa);
		mtx_unlock(&xg_vm_mtx);
		free(pk, M_XGVM);
		return (ENOMEM);
	}
	atomic_add_long(&xg_vm_npages, r->npages);
	return (0);
}

/* one contiguous IOKit allocation, checked against FreeBSD's low/high/boundary limits */
static struct xg_vm_run *
xg_vm_run_alloc(u_long npages, vm_paddr_t low, vm_paddr_t high, u_long alignment, vm_paddr_t boundary,
    vm_memattr_t ma, int kind, void **kvap, unsigned long long *iokit_t)
{
	struct xg_vm_run *r;
	unsigned long long pa;
	void *kva;
	vm_size_t size = ptoa(npages);

	xg_vm_init();
	if (npages == 0 || (alignment & (alignment - 1)) != 0 || (boundary & (boundary - 1)) != 0)
		return (NULL);
	if ((r = xg_vm_run_new(npages, kind)) == NULL)
		return (NULL);
	if (iokit_t != NULL)
		*iokit_t -= mach_absolute_time();
	r->xm = xg_vm_x_alloc(size, xg_vm_physmask(high, alignment), kind == XG_RUN_KMEM ? xg_vm_cache(ma) :
	    XG_VM_CACHE_DEFAULT, &kva, &pa);
	if (iokit_t != NULL)
		*iokit_t += mach_absolute_time();
	if (r->xm == NULL)
		goto fail;
	if (pa < low || pa + size - 1 > high || (alignment > 1 && (pa & (alignment - 1)) != 0) ||
	    (boundary != 0 && (pa & ~(boundary - 1)) != ((pa + size - 1) & ~(boundary - 1)))) {
		printf("xegfx: vm: %lu pages at 0x%llx miss [0x%lx, 0x%lx] align 0x%lx boundary 0x%lx\n", npages,
		    pa, (u_long)low, (u_long)high, alignment, (u_long)boundary);
		goto fail;
	}
	r->pa = pa;
	r->kva = kva;
	if (xg_vm_run_publish(r, ma) != 0)
		goto fail;
	if (kvap != NULL)
		*kvap = kva;
	return (r);
fail:
	xg_vm_x_release(r->xm);
	free(r, M_XGVM);
	return (NULL);
}

/*
 * gpu-kernel-core17: a pool of freed shmem runs.  core16c measured (newbo 64 MB, agebench): IOKit 787-1051 ns per
 * fresh page plus 214-603 ns of run setup, 60-70 % of get_pages, and it grows when XNU's free list is low (vm_stat:
 * ~5000 free pages; every IOBufferMemoryDescriptor is kernel_memory_allocate(KMA_ZERO) + an IO-wire UPL of the same
 * pages).  GPU clients free and reallocate the same sizes every frame (Graphite MSAA targets, newbo), so each freed
 * byte went back to XNU and came straight back through that path.  Now a shmem run whose last page is freed stays
 * published (trie, DMAP range, IOKit buffer) in this pool, up to debug.xegfx_shmem_pool MB; xg_vm_alloc_shmem takes
 * pooled runs first, re-initialises their page records and zeroes them with memset (the pages held another
 * client's data, so the memset is required here).  The pool drains (runs go back to IOKit) 1 s after its last put
 * or take, from a thread call (sleepable).  debug.xegfx_shmem_pool=0: no new puts or takes, the rest drains in
 * 1 s = core16c.
 * gpu-kernel-core18: on a live desktop the GPU never pauses for 1 s, so core17's pool stayed at its cap (126 MB
 * wired) whatever the rest of the system needed.  The thread call now ticks every XG_VM_POOL_IDLE while the pool
 * holds runs and asks xg_vm_pool_keep() (xg_vm_pool.h) how much to keep: nothing at memorystatus warn/critical
 * (then no pooling for XG_VM_POOL_COOL), otherwise all but the pages that sat unused for the whole tick.
 * debug.xegfx_shmem_pool_policy=0: core17's rule.
 */
int xg_vm_shmem_pool = 128;	/* MB */
volatile unsigned long long xg_sp_pool_hits, xg_sp_pool_pages, xg_sp_pool_t, xg_sp_pool_zero_t, xg_sp_pool_ins_t;
volatile unsigned long long xg_sp_pool_puts, xg_sp_pool_drops, xg_sp_pool_drains;
int xg_vm_shmem_pool_policy = 1;	/* core18: 0 = core17's idle rule only */
volatile u_long xg_sp_pool_ret_pages, xg_sp_pool_press_n, xg_sp_pool_press_pages, xg_sp_pool_cool_refused;
int xg_vm_pool_level = -1;		/* the last memorystatus level the tick read */
unsigned long long xg_vm_pool_cool_until;	/* xg_vm_pool_mtx: mach_absolute_time; pooling off until then */
static u_long xg_vm_pool_low;		/* xg_vm_pool_mtx: smallest xg_vm_pool_npages since the last tick */
extern int xg_vm_pressure_level(void);	/* xnu/xg_kext.cpp: kern.memorystatus_vm_pressure_level, sleeps */
u_long xg_vm_pool_npages;		/* xg_vm_pool_mtx */
static struct xg_vm_run *xg_vm_pool;	/* xg_vm_pool_mtx, linked by next */
static unsigned long long xg_vm_pool_used;	/* xg_vm_pool_mtx: mach_absolute_time of the last put or take */
static int xg_vm_pool_armed;		/* xg_vm_pool_mtx: the drain call is scheduled */

/* true when the run went to the pool; otherwise the caller destroys it.  Takes a mutex only (free paths may sleep) */
static bool
xg_vm_pool_put(struct xg_vm_run *r)
{
	u_long cap = (u_long)MAX(xg_vm_shmem_pool, 0) * (1024 * 1024 / PAGE_SIZE);
	unsigned long long now;
	bool arm;

	if (!r->pool || xg_vm_pool_call == NULL)
		return (false);
	mtx_lock(&xg_vm_pool_mtx);
	now = mach_absolute_time();
	if (!xg_vm_pool_open(xg_vm_shmem_pool_policy, now, xg_vm_pool_cool_until)) {
		mtx_unlock(&xg_vm_pool_mtx);
		atomic_add_64(&xg_sp_pool_cool_refused, 1);
		return (false);
	}
	if (xg_vm_pool_npages + r->npages > cap) {
		mtx_unlock(&xg_vm_pool_mtx);
		atomic_add_64(&xg_sp_pool_drops, 1);
		return (false);
	}
	r->next = xg_vm_pool;
	xg_vm_pool = r;
	xg_vm_pool_npages += r->npages;
	xg_vm_pool_used = now;
	arm = !xg_vm_pool_armed;
	xg_vm_pool_armed = 1;
	mtx_unlock(&xg_vm_pool_mtx);
	if (arm)
		thread_call_enter1_delayed(xg_vm_pool_call, NULL, now + XG_VM_POOL_IDLE);
	atomic_add_64(&xg_sp_pool_puts, 1);
	return (true);
}

/* pooled runs holding at least want pages if the pool has them (the last one may go past want), linked by next */
/*
 * A cached memset of a page the GPU reads uncached is paid for twice: the zeroes are written into the cache and then
 * clflushed out of it line by line.  Non-temporal stores put them in memory directly (and evict a cached line).
 */
static void
xg_vm_zero_nt(void *p, size_t len)
{
	char *c = p, *e = c + len;

	for (; c < e; c += 64)
		__asm__ __volatile__(
		    "movnti %1, (%0)\n\tmovnti %1, 8(%0)\n\tmovnti %1, 16(%0)\n\tmovnti %1, 24(%0)\n\t"
		    "movnti %1, 32(%0)\n\tmovnti %1, 40(%0)\n\tmovnti %1, 48(%0)\n\tmovnti %1, 56(%0)"
		    : : "r" (c), "r" (0ul) : "memory");
	__asm__ __volatile__("sfence" : : : "memory");
}

/* take the mark: true if the page needs no flush.  Also called by CPU writers, to drop it. */
int	xg_vm_page_take_ntzero(vm_page_t m);
int
xg_vm_page_take_ntzero(vm_page_t m)
{
	if ((m->oflags & XG_VPO_NTZERO) == 0)
		return (0);
	m->oflags &= ~XG_VPO_NTZERO;
	return (1);
}

static struct xg_vm_run *
xg_vm_pool_take(u_long want, u_long *got)
{
	struct xg_vm_run *head = NULL, **tail = &head, *r;
	u_long n = 0;

	mtx_lock(&xg_vm_pool_mtx);
	while (n < want && (r = xg_vm_pool) != NULL) {
		xg_vm_pool = r->next;
		xg_vm_pool_npages -= r->npages;
		n += r->npages;
		*tail = r;
		tail = &r->next;
	}
	*tail = NULL;
	if (head != NULL)
		xg_vm_pool_used = mach_absolute_time();
	if (xg_vm_pool_npages < xg_vm_pool_low)
		xg_vm_pool_low = xg_vm_pool_npages;
	mtx_unlock(&xg_vm_pool_mtx);
	*got = n;
	return (head);
}

/*
 * thread call, every XG_VM_POOL_IDLE while the pool holds runs: keep what xg_vm_pool_keep() says, give the rest back
 * to IOKit.  Kept are the newest runs (the list head, where takes come from); the tail sat unused the longest.
 */
static void
xg_vm_pool_drain(void *p0, void *p1)
{
	struct xg_vm_pool_tick t;
	struct xg_vm_run *list, **pp, *r;
	unsigned long long now;
	u_long keep, kept, ret;
	bool more;

	t.policy = xg_vm_shmem_pool_policy;
	t.pool_mb = xg_vm_shmem_pool;
	/* sysctlbyname: sleepable, so before the pool mutex; core17's rule does not need it */
	t.level = t.policy ? xg_vm_pressure_level() : 1;
	if (t.policy)
		xg_vm_pool_level = t.level;
	mtx_lock(&xg_vm_pool_mtx);
	now = mach_absolute_time();
	t.npages = xg_vm_pool_npages;
	t.low = xg_vm_pool_low;
	t.idle = now - xg_vm_pool_used;
	keep = xg_vm_pool_keep(&t, now, &xg_vm_pool_cool_until);
	for (pp = &xg_vm_pool, kept = 0; *pp != NULL && kept + (*pp)->npages <= keep; pp = &(*pp)->next)
		kept += (*pp)->npages;
	list = *pp;
	*pp = NULL;
	ret = xg_vm_pool_npages - kept;
	xg_vm_pool_npages = kept;
	xg_vm_pool_low = kept;
	more = xg_vm_pool != NULL;
	xg_vm_pool_armed = more;
	mtx_unlock(&xg_vm_pool_mtx);
	if (more)
		thread_call_enter1_delayed(xg_vm_pool_call, NULL, now + XG_VM_POOL_IDLE);
	if (t.policy && t.pool_mb > 0 && t.level >= XG_VM_POOL_WARN) {
		atomic_add_64(&xg_sp_pool_press_n, 1);
		atomic_add_64(&xg_sp_pool_press_pages, ret);
	}
	if (list != NULL) {
		atomic_add_64(&xg_sp_pool_drains, 1);
		atomic_add_64(&xg_sp_pool_ret_pages, ret);
	}
	while ((r = list) != NULL) {
		list = r->next;
		xg_vm_run_destroy(r);
	}
}

static void
xg_vm_page_release(vm_page_t m)
{
	struct xg_vm_run *r = xg_vm_run_find(m->phys_addr);
	u_long old;

	if (r == NULL)
		panic("xegfx: vm: free of page %p (pa 0x%lx) the shim does not own", m, (u_long)m->phys_addr);
	if (r->kind == XG_RUN_FICT)
		return;
	if (r->kind == XG_RUN_USER) {
		/* the last unwire retires USER runs in xg_vm_user_unwire(); getting here would leak the run */
		static volatile u_int logs;

		if (atomic_fetchadd_int(&logs, 1) < 8)
			printf("xegfx: vm: page_release on USER page %p (pa 0x%lx)\n", m, (u_long)m->phys_addr);
		return;
	}
	/* a pooled run is still findable with nlive 0: a second free of its page must not wrap nlive */
	if ((old = atomic_fetchadd_long(&r->nlive, -1)) == 0)
		panic("xegfx: vm: free of page %p (pa 0x%lx) that is already free", m, (u_long)m->phys_addr);
	if (old == 1 && !xg_vm_pool_put(r))
		xg_vm_run_destroy(r);
}

static void
xg_vm_zero(vm_page_t m)
{
	memset(PHYS_TO_DMAP(VM_PAGE_TO_PHYS(m)), 0, PAGE_SIZE);
}

vm_page_t
PHYS_TO_VM_PAGE(vm_paddr_t pa)
{
	struct xg_vm_run *r = xg_vm_run_find(pa);

	return (r == NULL ? NULL : &r->pages[atop(pa - r->pa)]);
}

vm_page_t
vm_page_alloc_noobj_contig_domain(int domain, int req, u_long npages, vm_paddr_t low, vm_paddr_t high,
    u_long alignment, vm_paddr_t boundary, vm_memattr_t memattr)
{
	struct xg_vm_run *r;
	u_long i;

	for (;;) {
		r = xg_vm_run_alloc(npages, low, high, MAX(alignment, PAGE_SIZE), boundary, memattr, XG_RUN_PAGES,
		    NULL, NULL);
		if (r != NULL)
			break;
		if ((req & (VM_ALLOC_WAITOK | VM_ALLOC_WAITFAIL)) == 0)
			return (NULL);
		vm_wait(NULL);
		if ((req & VM_ALLOC_WAITFAIL) != 0)
			return (NULL);
	}
	for (i = 0; i < npages; i++) {
		vm_page_t m = &r->pages[i];

		if ((req & VM_ALLOC_WIRED) != 0)
			m->ref_count = 1;
		if ((req & VM_ALLOC_NOFREE) != 0)
			m->flags |= PG_NOFREE;
		if ((req & VM_ALLOC_ZERO) != 0) {
			xg_vm_zero(m);
			m->flags |= PG_ZERO;
		}
		if (memattr != VM_MEMATTR_DEFAULT)
			pmap_page_set_memattr(m, memattr);
	}
	return (&r->pages[0]);
}

vm_page_t
vm_page_alloc_noobj_contig(int req, u_long npages, vm_paddr_t low, vm_paddr_t high, u_long alignment,
    vm_paddr_t boundary, vm_memattr_t memattr)
{
	return (vm_page_alloc_noobj_contig_domain(0, req, npages, low, high, alignment, boundary, memattr));
}

vm_page_t
vm_page_alloc_noobj(int req)
{
	return (vm_page_alloc_noobj_contig_domain(0, req, 1, 0, ~(vm_paddr_t)0, PAGE_SIZE, 0,
	    VM_MEMATTR_DEFAULT));
}

/* nothing the shim could evict to make a contiguous run: report a shortage so callers vm_wait and retry */
int
vm_page_reclaim_contig(int req, u_long npages, vm_paddr_t low, vm_paddr_t high, u_long alignment,
    vm_paddr_t boundary)
{
	return (ENOMEM);
}

/* XNU frees memory on its own schedule; give it a tick */
void
vm_wait(vm_object_t obj)
{
	pause("vmwait", hz / 100 + 1);
}

/* XNU's free count is not in the KPI: report what the shim does not hold of half of RAM */
u_int
vm_free_count(void)
{
	long half = physmem / 2, held = (long)xg_vm_npages;

	return (held >= half ? 0 : (u_int)MIN(half - held, UINT_MAX));
}

void
swap_pager_status(int *total, int *used)
{
	*total = 0;
	*used = 0;
}

/* ---- fictitious pages ---- */
void
vm_page_initfake(vm_page_t m, vm_paddr_t paddr, vm_memattr_t memattr)
{
	if ((m->flags & PG_FICTITIOUS) == 0) {
		m->phys_addr = paddr;
		m->a.queue = PQ_NONE;
		m->flags = PG_FICTITIOUS;
		m->oflags = VPO_UNMANAGED;
		m->busy_lock = VPB_CURTHREAD_EXCLUSIVE;
		m->ref_count = 1;
		TAILQ_INIT(&m->md.pv_list);
	}
	pmap_page_set_memattr(m, memattr);
}

vm_page_t
vm_page_getfake(vm_paddr_t paddr, vm_memattr_t memattr)
{
	vm_page_t m = malloc(sizeof(*m), M_XGVM, M_WAITOK | M_ZERO);

	vm_page_initfake(m, paddr, memattr);
	return (m);
}

void
vm_page_updatefake(vm_page_t m, vm_paddr_t paddr, vm_memattr_t memattr)
{
	m->phys_addr = paddr;
	pmap_page_set_memattr(m, memattr);
}

void
vm_page_putfake(vm_page_t m)
{
	if (m->object != NULL)
		atomic_swap_int(&m->busy_lock, VPB_FREED);
	free(m, M_XGVM);
}

int
vm_phys_fictitious_reg_range(vm_paddr_t start, vm_paddr_t end, vm_memattr_t memattr)
{
	struct xg_vm_run *r;
	u_long i, n;

	xg_vm_init();
	if (start >= end || (start & PAGE_MASK) != 0)
		return (EINVAL);
	n = atop(end - start);
	r = malloc(sizeof(*r) + n * sizeof(struct vm_page), M_XGVM, M_WAITOK | M_ZERO);
	r->pa = start;
	r->npages = n;
	r->nlive = n;
	r->kind = XG_RUN_FICT;
	for (i = 0; i < n; i++) {
		vm_page_initfake(&r->pages[i], start + ptoa(i), memattr);
		r->pages[i].oflags &= ~VPO_UNMANAGED;
		r->pages[i].busy_lock = VPB_UNBUSIED;
	}
	if (xg_vm_run_insert(r) != 0) {
		free(r, M_XGVM);
		return (EBUSY);
	}
	return (0);
}

void
vm_phys_fictitious_unreg_range(vm_paddr_t start, vm_paddr_t end)
{
	struct xg_vm_run *r = xg_vm_run_find(start);

	if (r == NULL || r->kind != XG_RUN_FICT || r->pa != start || r->pa + ptoa(r->npages) != end) {
		printf("xegfx: vm: unregister of unknown fictitious range 0x%lx-0x%lx\n", (u_long)start, (u_long)end);
		return;
	}
	xg_vm_run_destroy(r);
}

/* ---- page state ---- */
void
vm_page_dirty_KBI(vm_page_t m)
{
	m->dirty = VM_PAGE_BITS_ALL;
}

void
vm_page_reference(vm_page_t m)
{
	vm_page_aflag_set(m, PGA_REFERENCED);
}

void
vm_page_valid(vm_page_t m)
{
	if (vm_page_xbusied(m))
		m->valid = VM_PAGE_BITS_ALL;
	else
		atomic_set_8((volatile uint8_t *)&m->valid, VM_PAGE_BITS_ALL);
}

/*
 * xegfx-shrink-20261222 (0.0.56): a swap store for shmem (OBJT_SWAP) objects.  Shim pages are wired IOKit memory
 * for as long as they sit in an object, put_pages or not, so i915's shrinker could never give memory back.  Under
 * macOS memory pressure i915_gem_shrink() (xkpi overlay i915_gem_shrinker.c, XG_SHRINK_SWAP passes only) puts an
 * idle BO's pages and hands its object to xg_vm_object_swapout(): each unwired page is copied into pageable kernel
 * memory (IOMallocPageable: XNU compresses or swaps it) unless it is all zero, then freed.  Any later insert of a
 * page at a stored index (get_pages -> vm_page_grab_valid) copies it back (xg_vm_swap_in).  The store hangs off
 * un_pager.swp.swp_priv, which nothing else in the shim uses; no store = one NULL test per insert.
 */
struct xg_vm_swap {
	char		*kva;		/* IOMallocPageable, len bytes: ptoa(object size) */
	vm_size_t	len;
	u_long		nstored;	/* bits set */
	uint64_t	last_in;	/* xegfx-shrink-20261222b: mach_absolute_time of the latest restore (0 = none) */
	uint64_t	bits[];		/* one per page index */
};
#define	XG_SHRINK_STORE_MAX	(1ul << 30)	/* all stores; the IOKit pageable map is 4 GB, shared */
#define	XG_SHRINK_OBJ_MAX	(256ul << 20)	/* one store: IOMallocPageable takes up to 512 MB */
extern void *IOMallocPageable(vm_size_t size, vm_size_t alignment);
extern void IOFreePageable(void *address, vm_size_t size);
int xg_shrink_enable = 1;			/* debug.xegfx_shrink */
volatile u_long xg_shrink_store_bytes;		/* live store VA */
/*
 * xegfx-shrink-20261222b: an object whose stored pages came back within XG_SHRINK_HOT_NS is in active GPU use
 * (0.0.56 measured a 128 MB BO restored right after its swapout, ~40% of all stored pages refaulted): the next
 * passes skip it instead of copying it out and back again.  The store record (no VA) stays on the object after
 * its last page comes back so the time survives; it goes with the object.
 * xegfx-shrink-20261222c: the 120 s window was not enough: 0.0.57 under a held warning level evicted the same BOs
 * again every 10 s pass once the window ran out (73% of stored pages restored).  A BO the GPU read back once is in
 * a working set the shrinker cannot see (no ACTIVE VMA at pass time), so it stays resident until it is freed.
 */
volatile u_long xg_shrink_st_hot;		/* swapout candidates skipped: restored before */
volatile u_long xg_shrink_st_objs, xg_shrink_st_freed, xg_shrink_st_zero, xg_shrink_st_stored, xg_shrink_st_restored,
    xg_shrink_st_busy, xg_shrink_st_wired, xg_shrink_st_nostore, xg_shrink_st_discarded, xg_shrink_st_kept;
const char xg_shrink_marker[] __attribute__((used)) = "xegfx-shrink-20261222d";

/* the i915 shrinker asks before it puts a BO's pages, so a full store does not cost a refault for nothing */
bool
xg_vm_swap_room(u_long bytes)
{
	return (xg_shrink_enable && bytes != 0 && bytes <= XG_SHRINK_OBJ_MAX &&
	    xg_shrink_store_bytes + bytes <= XG_SHRINK_STORE_MAX);
}

static inline bool
xg_vm_swap_test(struct xg_vm_swap *sw, vm_pindex_t i)
{
	return ((sw->bits[i / 64] & (1ull << (i % 64))) != 0);
}

/* object write locked: no page left in the store; give its VA back, keep the record (last_in) */
static void
xg_vm_swap_drop_kva(struct xg_vm_swap *sw)
{
	if (sw->kva == NULL)
		return;
	IOFreePageable(sw->kva, sw->len);
	atomic_subtract_long(&xg_shrink_store_bytes, sw->len);
	sw->kva = NULL;
}

/* the object is write locked (or dying); frees the store and its record */
static void
xg_vm_swap_free(vm_object_t object)
{
	struct xg_vm_swap *sw = object->un_pager.swp.swp_priv;

	if (sw == NULL)
		return;
	object->un_pager.swp.swp_priv = NULL;
	xg_vm_swap_drop_kva(sw);
	free(sw, M_XGVM);
}

/* unlocked peek by the i915 shrinker before it puts a BO's pages: stale reads only shift one pass */
bool
xg_vm_object_hot(vm_object_t object)
{
	struct xg_vm_swap *sw;

	if (object == NULL || object->type != OBJT_SWAP || (sw = object->un_pager.swp.swp_priv) == NULL ||
	    sw->last_in == 0)
		return (false);
	atomic_add_long(&xg_shrink_st_hot, 1);
	return (true);
}

/* object write locked: m was just inserted at m->pindex; bring its stored contents back */
static void
xg_vm_swap_in(vm_page_t m, vm_object_t object)
{
	struct xg_vm_swap *sw = object->un_pager.swp.swp_priv;
	vm_pindex_t i = m->pindex;

	if (sw->kva == NULL || i >= object->size || !xg_vm_swap_test(sw, i))
		return;
	memcpy(PHYS_TO_DMAP(VM_PAGE_TO_PHYS(m)), sw->kva + ptoa(i), PAGE_SIZE);	/* may fault the store in */
	sw->bits[i / 64] &= ~(1ull << (i % 64));
	m->flags &= ~PG_ZERO;
	m->oflags &= ~XG_VPO_NTZERO;
	m->valid = VM_PAGE_BITS_ALL;	/* xg_vm_grab_valid / vm_page_grab_iter zero only pages not valid */
	m->dirty = VM_PAGE_BITS_ALL;
	atomic_add_long(&xg_shrink_st_restored, 1);
	sw->last_in = mach_absolute_time();
	if (--sw->nstored == 0)
		xg_vm_swap_drop_kva(sw);
}

/* object write locked: drop stored pages in [start, end) (end 0 = to the end), as vm_object_page_remove does */
static void
xg_vm_swap_discard(vm_object_t object, vm_pindex_t start, vm_pindex_t end)
{
	struct xg_vm_swap *sw = object->un_pager.swp.swp_priv;
	vm_pindex_t i;

	if (end == 0 || end > object->size)
		end = object->size;
	for (i = start; i < end && sw->nstored != 0; i++)
		if (xg_vm_swap_test(sw, i)) {
			sw->bits[i / 64] &= ~(1ull << (i % 64));
			sw->nstored--;
			atomic_add_long(&xg_shrink_st_discarded, 1);
		}
	if (sw->nstored == 0)
		xg_vm_swap_drop_kva(sw);
}

static bool
xg_vm_page_is_zero(const void *p)
{
	const uint64_t *w = p;
	u_int i;

	for (i = 0; i < PAGE_SIZE / sizeof(*w); i += 4)
		if ((w[i] | w[i + 1] | w[i + 2] | w[i + 3]) != 0)
			return (false);
	return (true);
}

/* ---- pages in objects ---- */
static void
xg_vm_insert_done(vm_page_t m, vm_object_t object)
{
	object->resident_page_count++;
	if ((object->flags & OBJ_UNMANAGED) == 0 && (m->flags & PG_FICTITIOUS) == 0)
		m->oflags &= ~VPO_UNMANAGED;
	if (object->type == OBJT_SWAP && __predict_false(object->un_pager.swp.swp_priv != NULL))
		xg_vm_swap_in(m, object);
}

static void
xg_vm_remove_done(vm_page_t m)
{
	m->object->resident_page_count--;
	m->object = NULL;
}

int
vm_page_iter_insert(vm_page_t m, vm_object_t object, vm_pindex_t pindex, struct pctrie_iter *pages)
{
	m->object = object;
	m->pindex = pindex;
	m->ref_count |= VPRC_OBJREF;
	if (vm_radix_iter_insert(pages, m) != 0) {
		m->object = NULL;
		m->pindex = 0;
		m->ref_count &= ~VPRC_OBJREF;
		return (1);
	}
	xg_vm_insert_done(m, object);
	return (0);
}

static int
xg_vm_insert(vm_page_t m, vm_object_t object, vm_pindex_t pindex)
{
	m->object = object;
	m->pindex = pindex;
	m->ref_count |= VPRC_OBJREF;
	if (vm_radix_insert(&object->rtree, m) != 0) {
		m->object = NULL;
		m->pindex = 0;
		m->ref_count &= ~VPRC_OBJREF;
		return (1);
	}
	xg_vm_insert_done(m, object);
	return (0);
}

/* the caller holds the page xbusy; true when the object's reference was the page's last */
static bool
xg_vm_remove_xbusy(vm_page_t m)
{
	vm_radix_remove(&m->object->rtree, m->pindex);
	xg_vm_remove_done(m);
	return (vm_page_drop(m, VPRC_OBJREF) == VPRC_OBJREF);
}

bool
vm_page_remove(vm_page_t m)
{
	bool dropped = xg_vm_remove_xbusy(m);

	vm_page_xunbusy(m);
	return (dropped);
}

bool
vm_page_iter_remove(struct pctrie_iter *pages, vm_page_t m)
{
	bool dropped;

	vm_radix_iter_remove(pages);
	xg_vm_remove_done(m);
	dropped = vm_page_drop(m, VPRC_OBJREF) == VPRC_OBJREF;
	vm_page_xunbusy(m);
	return (dropped);
}

void
vm_page_replace(vm_page_t mnew, vm_object_t object, vm_pindex_t pindex, vm_page_t mold)
{
	bool dropped;

	mnew->object = object;
	mnew->pindex = pindex;
	atomic_set_int(&mnew->ref_count, VPRC_OBJREF);
	if (vm_radix_replace(&object->rtree, mnew) != mold)
		panic("xegfx: vm: vm_page_replace: %p was not at index %lu", mold, (u_long)pindex);
	mold->object = NULL;
	dropped = vm_page_drop(mold, VPRC_OBJREF) == VPRC_OBJREF;
	vm_page_xunbusy(mold);
	if (dropped)
		vm_page_free(mold);
}

void
vm_page_free(vm_page_t m)
{
	if ((m->oflags & XG_VPO_USERHOLD) != 0) {
		/* xg_vm_user_unwire() keeps these away from here; last line of defence, losing one here leaks its run */
		static volatile u_int logs;

		if (atomic_fetchadd_int(&logs, 1) < 8)
			printf("xegfx: vm: refusing to free user-held page %p (pa 0x%lx)\n", m,
			    (u_long)m->phys_addr);
		return;
	}
	m->flags &= ~PG_ZERO;
	if (m->object != NULL) {
		VM_OBJECT_ASSERT_WLOCKED(m->object);
		vm_radix_remove(&m->object->rtree, m->pindex);
		xg_vm_remove_done(m);
		m->ref_count &= ~VPRC_OBJREF;
	}
	/* fictitious pages are never freed (vm_page_free_prep) */
	if ((m->flags & PG_FICTITIOUS) != 0) {
		if (m->busy_lock != VPB_UNBUSIED)
			vm_page_xunbusy(m);
		return;
	}
	if (VPRC_WIRE_COUNT(m->ref_count) != 0)
		panic("xegfx: vm: freeing wired page %p (ref 0x%x)", m, m->ref_count);
	if ((m->flags & PG_NOFREE) != 0)
		panic("xegfx: vm: freeing NOFREE page %p", m);
	if ((atomic_swap_int(&m->busy_lock, VPB_FREED) & VPB_BIT_WAITERS) != 0)
		xg_vm_wakeup(m);
	m->a.flags = 0;
	m->valid = 0;
	m->dirty = 0;
	xg_vm_page_release(m);
}

bool
vm_page_unwire_noq(vm_page_t m)
{
	u_int old;

	/*
	 * Shim X5 user pages drop their wiring and retire their run inside xg_vm_user_unwire(); they must never be
	 * handed to vm_page_free() (that was the "freeing wired page ... (ref 0x1)" panic).
	 */
	if (xg_vm_user_unwire(m))
		return (false);
	old = vm_page_drop(m, 1);
	if (VPRC_WIRE_COUNT(old) == 0)
		panic("xegfx: vm: unwire of unwired page %p (pa 0x%lx, ref 0x%x)", m, (u_long)m->phys_addr, old);
	return (VPRC_WIRE_COUNT(old) == 1);
}

/* no page queues: the last wiring of an object page leaves it in the object, the last reference frees it */
void
vm_page_unwire(vm_page_t m, uint8_t queue)
{
	u_int old;

	if (xg_vm_user_unwire(m))
		return;
	old = vm_page_drop(m, 1);
	if (VPRC_WIRE_COUNT(old) == 0)
		panic("xegfx: vm: unwire of unwired page %p (pa 0x%lx, ref 0x%x)", m, (u_long)m->phys_addr, old);
	if ((old & ~VPRC_BLOCKED) == 1)
		vm_page_free(m);
}

/* a new zero-filled page at pindex; the object is write locked, WAITFAIL may drop it to wait */
static vm_page_t
xg_vm_alloc_obj(vm_object_t object, vm_pindex_t pindex, int req, struct pctrie_iter *pages)
{
	vm_page_t m;

	m = vm_page_alloc_noobj_contig_domain(0, req & (VM_ALLOC_ZERO | VM_ALLOC_NOFREE), 1, 0,
	    ~(vm_paddr_t)0, PAGE_SIZE, 0, object->memattr);
	if (m == NULL) {
		if ((req & VM_ALLOC_WAITFAIL) != 0) {
			VM_OBJECT_WUNLOCK(object);
			vm_wait(object);
			VM_OBJECT_WLOCK(object);
			if (pages != NULL)
				pctrie_iter_reset(pages);
		}
		return (NULL);
	}
	m->busy_lock = VPB_CURTHREAD_EXCLUSIVE;
	if ((pages != NULL ? vm_page_iter_insert(m, object, pindex, pages) : xg_vm_insert(m, object, pindex)) !=
	    0) {
		m->busy_lock = VPB_UNBUSIED;
		vm_page_free(m);
		return (NULL);
	}
	if ((req & VM_ALLOC_WIRED) != 0)
		xg_vm_wire(m);
	if ((req & VM_ALLOC_SBUSY) != 0)
		m->busy_lock = VPB_SHARERS_WORD(1);
	return (m);
}

static int
xg_vm_grab_pflags(int allocflags)
{
	int pflags = allocflags & ~(VM_ALLOC_NOWAIT | VM_ALLOC_WAITOK | VM_ALLOC_WAITFAIL | VM_ALLOC_NOBUSY |
	    VM_ALLOC_IGN_SBUSY | VM_ALLOC_NOCREAT);

	if ((allocflags & VM_ALLOC_NOWAIT) == 0)
		pflags |= VM_ALLOC_WAITFAIL;
	if ((allocflags & VM_ALLOC_IGN_SBUSY) != 0)
		pflags |= VM_ALLOC_SBUSY;
	return (pflags);
}

/* vm_page_grab_sleep: true when the caller should look the page up again */
static bool
xg_vm_grab_sleep(vm_object_t object, vm_page_t m, vm_pindex_t pindex, int allocflags)
{
	if ((allocflags & VM_ALLOC_NOWAIT) != 0)
		return (false);
	if ((allocflags & VM_ALLOC_NOCREAT) == 0)
		vm_page_reference(m);
	if (xg_vm_busy_sleep(object, m, pindex, allocflags, true))
		VM_OBJECT_WLOCK(object);
	return ((allocflags & VM_ALLOC_WAITFAIL) == 0);
}

vm_page_t
vm_page_grab_iter(vm_object_t object, vm_pindex_t pindex, int allocflags, struct pctrie_iter *pages)
{
	vm_page_t m;

	VM_OBJECT_ASSERT_WLOCKED(object);
	for (;;) {
		m = vm_radix_iter_lookup(pages, pindex);
		if (m != NULL) {
			if (xg_vm_trybusy(m, allocflags)) {
				if ((allocflags & VM_ALLOC_WIRED) != 0)
					xg_vm_wire(m);
				break;
			}
			if (!xg_vm_grab_sleep(object, m, pindex, allocflags))
				return (NULL);
			pctrie_iter_reset(pages);
			continue;
		}
		if ((allocflags & VM_ALLOC_NOCREAT) != 0)
			return (NULL);
		m = xg_vm_alloc_obj(object, pindex, xg_vm_grab_pflags(allocflags), pages);
		if (m != NULL) {
			if ((allocflags & VM_ALLOC_ZERO) != 0 && (m->flags & PG_ZERO) == 0 && !vm_page_all_valid(m))
				pmap_zero_page(m);	/* xegfx-shrink-20261222: not a page restored from the swap store */
			break;
		}
		if ((allocflags & (VM_ALLOC_NOWAIT | VM_ALLOC_WAITFAIL)) != 0)
			return (NULL);
	}
	if ((allocflags & VM_ALLOC_NOBUSY) != 0) {
		if ((allocflags & VM_ALLOC_IGN_SBUSY) != 0)
			xg_vm_sunbusy(m);
		else
			vm_page_xunbusy(m);
	}
	return (m);
}

/*
 * gemini-gpu-20261219: shmem (swap object) pages in multi-page runs.  i915's shmem get_pages grabs an object's pages
 * one at a time (linuxkpi shmem_read_mapping_page_gfp -> vm_page_grab_valid), and every missing page used to be its
 * own physically contiguous IOBufferMemoryDescriptor: ~7 us a page, ~120 ms inside execbuffer (eb_pin_vma) for the
 * first bind of a 64 MB object.  Chrome's Skia Graphite allocates fresh 20-50 MB MSAA colour/depth targets almost
 * every frame of an animation (gemini.google.com), so each submit took ~60 ms and the GPU sat idle.
 * On a miss in a swap object, allocate the hole that follows pindex (at most xg_vm_shmem_run pages, never past the
 * object's end) as ONE run, zero it once, and insert its pages valid and unbusied, as pages a put_pages left behind;
 * the next grabs find them.  pindex's page is returned exclusive-busied, like xg_vm_alloc_obj().  Pages of a run are
 * freed one by one (nlive), as for any multi-page run.  XNU's contiguous scan can be slow when RAM is fragmented: a
 * failed or slow (> 20 ms) run allocation turns runs off for 60 s (single pages, the old path).
 */
int xg_vm_shmem_run = 64;	/* pages per allocation (core16: 256 KB, core15: 16); 0 or 1 = one IOKit allocation per page */
volatile unsigned long long xg_vm_srun_runs, xg_vm_srun_pages, xg_vm_srun_fallbacks, xg_vm_srun_backoffs;
/*
 * gpu-kernel-core15: where a fresh shmem page's time goes, read by debug.xegfx_shmem_t (xg_kext.cpp); mach_absolute_time
 * units = ns on x86.  grab: every vm_page_grab_valid() on a swap object (the per-page call of i915's shmem get_pages,
 * run allocation included); iokit: xg_vm_x_alloc (IOBufferMemoryDescriptor, contiguous) of shmem runs, failed tries
 * included; setup: the rest of xg_vm_run_alloc (run record, page records, run/kmap tries); zero: the run memset;
 * insert: the run's pages into the object.  debug.xegfx_shmem_zcheck=1 (diagnostic, default 0): before the memset,
 * look at the run as IOKit returned it and count runs that were not already all zero (dirty 0 over many runs = XNU
 * zero-fills these buffers itself, so the memset is a second zeroing).
 */
volatile unsigned long long xg_sp_grab_n, xg_sp_grab_t, xg_sp_iokit_t, xg_sp_setup_t, xg_sp_zero_t, xg_sp_ins_t;
volatile unsigned long long xg_sp_zc_runs, xg_sp_zc_dirty, xg_sp_zc_t;
int xg_vm_shmem_zcheck;
/*
 * gpu-kernel-core16.  Both are runtime switches (debug.xegfx_shmem_contig, debug.xegfx_shmem_memset):
 * shmem_contig 0: a shmem allocation is one page-granular IOKit buffer (xg_vm_x_alloc_pages), cut into runs of
 *   physically adjacent pages.  i915 needs no contiguity here: shmem_sg_alloc_table() starts a new sg entry at every
 *   pfn gap and PTEs are written per page.  core15 (1) asked IOKit for contiguous runs, i.e. XNU's cpm_allocate()
 *   scan of the vm_pages array, whose cost grew with uptime (1012 -> 1588 ns/page in 3 h, fragmentation).
 * shmem_memset 0: no second zeroing.  Both IOKit paths zero by contract: IOBufferMemoryDescriptor with a physical
 *   mask -> IOKernelAllocateWithPhysicalRestrict() always passes KMA_ZERO, and cpm_allocate() (contiguous) and
 *   vm_page_alloc_list() (page-granular) pmap_zero_page() every page for KMA_ZERO (xnu-12377 iokit/Kernel/IOLib.cpp,
 *   osfmk/vm/vm_resident.c).  core15's zcheck agreed: 39172 runs, 0 not already zero.  1 = core15's memset.
 * xg_sp_segs: physical pieces (runs) per allocation, i.e. how fragmented the pages IOKit returned are.
 */
int xg_vm_shmem_contig, xg_vm_shmem_memset;
volatile unsigned long long xg_sp_segs;
static volatile unsigned long long xg_vm_srun_until;	/* mach_absolute_time: no runs before this */
#define	XG_VM_SRUN_SLOW	20000000ull	/* mach_absolute_time units are ns on x86 */
#define	XG_VM_SRUN_COOL	60000000000ull

/*
 * core16: npages zeroed pages from one page-granular IOKit allocation, as runs of physically adjacent pages linked
 * by r->next in page order.  The runs share the allocation through a hold (one reference per run, plus the
 * builder's until it is done); the last freed page of the last run releases it.
 */
static struct xg_vm_run *
xg_vm_run_alloc_scattered(u_long npages, unsigned long long *iokit_t)
{
	struct xg_vm_hold *h;
	struct xg_vm_run *head = NULL, **tail = &head, *r, *n;
	unsigned long long *pa;
	char *kva;
	u_long i, j;

	xg_vm_init();
	if ((pa = malloc(npages * sizeof(*pa), M_XGVM, M_NOWAIT)) == NULL)
		return (NULL);
	if ((h = malloc(sizeof(*h), M_XGVM, M_NOWAIT | M_ZERO)) == NULL) {
		free(pa, M_XGVM);
		return (NULL);
	}
	*iokit_t -= mach_absolute_time();
	h->xm = xg_vm_x_alloc_pages((unsigned int)npages, (void **)&kva, pa);
	*iokit_t += mach_absolute_time();
	if (h->xm == NULL) {
		free(h, M_XGVM);
		free(pa, M_XGVM);
		return (NULL);
	}
	h->refs = 1;
	for (i = 0; i < npages; i = j) {
		for (j = i + 1; j < npages && pa[j] == pa[j - 1] + PAGE_SIZE; j++)
			;
		if ((r = xg_vm_run_new(j - i, XG_RUN_PAGES)) == NULL)
			goto fail;
		r->pa = pa[i];
		r->kva = kva + ptoa(i);
		r->hold = h;
		atomic_add_int(&h->refs, 1);
		if (xg_vm_run_publish(r, VM_MEMATTR_DEFAULT) != 0) {
			atomic_subtract_int(&h->refs, 1);
			free(r, M_XGVM);
			goto fail;
		}
		*tail = r;
		tail = &r->next;
	}
	free(pa, M_XGVM);
	xg_vm_hold_put(h);
	return (head);
fail:
	for (r = head; r != NULL; r = n) {
		n = r->next;
		xg_vm_run_destroy(r);
	}
	free(pa, M_XGVM);
	xg_vm_hold_put(h);
	return (NULL);
}

static vm_page_t
xg_vm_alloc_shmem(vm_object_t object, vm_pindex_t pindex, int req, struct pctrie_iter *pages)
{
	struct xg_vm_run *r = NULL, *s, *n;
	u_long max = (u_long)MAX(xg_vm_shmem_run, 0), hole, i, used, pieces = 0, got;
	unsigned long long t0, t1, iokit;
	bool pooled = false, nt;
	vm_page_t m;

	if (max < 2 || (object->flags & OBJ_SWAP) == 0 || object->memattr != VM_MEMATTR_DEFAULT ||
	    pindex + 1 >= object->size || mach_absolute_time() < xg_vm_srun_until)
		return (xg_vm_alloc_obj(object, pindex, req, pages));
	max = MIN(max, (u_long)(object->size - pindex));
	for (hole = 1; hole < max && vm_radix_lookup(&object->rtree, pindex + hole) == NULL; hole++)
		;
	if (hole < 2)
		return (xg_vm_alloc_obj(object, pindex, req, pages));
	t0 = mach_absolute_time();
	iokit = 0;
	if (xg_vm_shmem_pool > 0 && (r = xg_vm_pool_take(hole, &got)) != NULL) {
		/* core17: freed runs, still published; fresh page records as xg_vm_run_publish() makes them */
		pooled = true;
		hole = MIN(hole, got);
		for (s = r; s != NULL; s = s->next) {
			for (i = 0; i < s->npages; i++) {
				bzero(&s->pages[i], sizeof(s->pages[i]));
				xg_vm_page_init(&s->pages[i], s->pa + ptoa(i), VM_MEMATTR_DEFAULT);
			}
			s->nlive = s->npages;
		}
		t1 = mach_absolute_time();
		atomic_add_64(&xg_sp_pool_t, t1 - t0);
	} else {
		for (; hole >= 2; hole >>= 1) {
			r = xg_vm_shmem_contig ? xg_vm_run_alloc(hole, 0, ~(vm_paddr_t)0, PAGE_SIZE, 0,
			    VM_MEMATTR_DEFAULT, XG_RUN_PAGES, NULL, &iokit) : xg_vm_run_alloc_scattered(hole, &iokit);
			if (r != NULL)
				break;
			atomic_add_64(&xg_vm_srun_fallbacks, 1);
		}
		t1 = mach_absolute_time();
		atomic_add_64(&xg_sp_iokit_t, iokit);
		atomic_add_64(&xg_sp_setup_t, t1 - t0 - iokit);
		if (r == NULL || t1 - t0 > XG_VM_SRUN_SLOW) {
			xg_vm_srun_until = t1 + XG_VM_SRUN_COOL;
			atomic_add_64(&xg_vm_srun_backoffs, 1);
		}
		if (r == NULL)
			return (xg_vm_alloc_obj(object, pindex, req, pages));
		for (s = r; s != NULL; s = s->next)
			s->pool = 1;
	}
	for (s = r; s != NULL && xg_vm_shmem_zcheck && !pooled; s = s->next) {
		const uint64_t *w = (const uint64_t *)s->kva, *e = w + ptoa(s->npages) / sizeof(*w);
		uint64_t acc = 0;

		t0 = mach_absolute_time();
		while (w < e)
			acc |= *w++;
		atomic_add_64(&xg_sp_zc_runs, 1);
		if (acc != 0)
			atomic_add_64(&xg_sp_zc_dirty, 1);
		atomic_add_64(&xg_sp_zc_t, mach_absolute_time() - t0);
	}
	t0 = mach_absolute_time();
	nt = pooled && (xg_perf_fast & 4) != 0;
	for (s = r; s != NULL && (xg_vm_shmem_memset || pooled); s = s->next) {
		if (nt)
			xg_vm_zero_nt(s->kva, ptoa(s->npages));
		else
			memset(s->kva, 0, ptoa(s->npages));
	}
	t1 = mach_absolute_time();
	atomic_add_64(pooled ? &xg_sp_pool_zero_t : &xg_sp_zero_t, t1 - t0);
	for (used = 0, s = r, i = 0; used < hole; used++) {
		if (i == s->npages) {		/* scattered: the next physical piece */
			s = s->next;
			i = 0;
		}
		m = &s->pages[i++];
		m->flags |= PG_ZERO;
		if (nt)
			m->oflags |= XG_VPO_NTZERO;	/* xg_vm_swap_in() drops it when it restores the page */
		if (used > 0)
			m->valid = VM_PAGE_BITS_ALL;
		m->busy_lock = used == 0 ? VPB_CURTHREAD_EXCLUSIVE : VPB_UNBUSIED;
		if (xg_vm_insert(m, object, pindex + used) != 0) {
			m->busy_lock = VPB_UNBUSIED;
			break;
		}
	}
	atomic_add_64(pooled ? &xg_sp_pool_ins_t : &xg_sp_ins_t, mach_absolute_time() - t1);
	/* never inserted: drop each run's live count; a run's last release frees it, so read next and npages first */
	for (s = r, i = 0; s != NULL; s = n) {
		u_long j, np = s->npages;

		n = s->next;
		pieces++;
		for (j = 0; j < np; j++, i++)
			if (i >= used)
				xg_vm_page_release(&s->pages[j]);
	}
	if (pages != NULL)
		pctrie_iter_reset(pages);
	if (used == 0)
		return (xg_vm_alloc_obj(object, pindex, req, pages));
	if (pooled) {
		atomic_add_64(&xg_sp_pool_hits, 1);
		atomic_add_64(&xg_sp_pool_pages, used);
	} else {
		atomic_add_64(&xg_vm_srun_runs, 1);
		atomic_add_64(&xg_vm_srun_pages, used);
		atomic_add_64(&xg_sp_segs, pieces);
	}
	m = &r->pages[0];
	if ((req & VM_ALLOC_WIRED) != 0)
		xg_vm_wire(m);
	if ((req & VM_ALLOC_SBUSY) != 0)
		m->busy_lock = VPB_SHARERS_WORD(1);
	return (m);
}

/* swap objects have no backing store here, so a missing page is a zero-filled one (vm_page_zero_invalid) */
static int xg_vm_grab_valid(vm_page_t *mp, vm_object_t object, vm_pindex_t pindex, int allocflags);

int
vm_page_grab_valid(vm_page_t *mp, vm_object_t object, vm_pindex_t pindex, int allocflags)
{
	unsigned long long t0;
	int rv;

	if ((object->flags & OBJ_SWAP) == 0)
		return (xg_vm_grab_valid(mp, object, pindex, allocflags));
	t0 = mach_absolute_time();
	rv = xg_vm_grab_valid(mp, object, pindex, allocflags);
	atomic_add_64(&xg_sp_grab_t, mach_absolute_time() - t0);
	atomic_add_64(&xg_sp_grab_n, 1);
	return (rv);
}

static int
xg_vm_grab_valid(vm_page_t *mp, vm_object_t object, vm_pindex_t pindex, int allocflags)
{
	struct pctrie_iter pages;
	vm_page_t m;
	int pflags;

	VM_OBJECT_ASSERT_WLOCKED(object);
	vm_page_iter_init(&pages, object);
	pflags = (allocflags & ~(VM_ALLOC_NOBUSY | VM_ALLOC_SBUSY | VM_ALLOC_WIRED | VM_ALLOC_IGN_SBUSY)) |
	    VM_ALLOC_WAITFAIL;
	for (;;) {
		m = vm_radix_iter_lookup(&pages, pindex);
		if (m != NULL) {
			if (!xg_vm_trybusy(m, vm_page_all_valid(m) ? allocflags : 0)) {
				(void)xg_vm_grab_sleep(object, m, pindex, allocflags);
				pctrie_iter_reset(&pages);
				continue;
			}
			if (vm_page_all_valid(m))
				goto out;
			if ((allocflags & VM_ALLOC_NOCREAT) != 0) {
				xg_vm_busy_release(m);
				*mp = NULL;
				return (VM_PAGER_FAIL);
			}
			break;
		}
		if ((allocflags & VM_ALLOC_NOCREAT) != 0) {
			*mp = NULL;
			return (VM_PAGER_FAIL);
		}
		if ((m = xg_vm_alloc_shmem(object, pindex, pflags, &pages)) != NULL)
			break;
	}
	/* xegfx-shrink-20261222: a page xg_vm_swap_in() restored on insert is already valid; zero only the others */
	if (!vm_page_all_valid(m)) {
		if ((m->flags & PG_ZERO) == 0)
			pmap_zero_page(m);
		m->valid = VM_PAGE_BITS_ALL;
	}
out:
	if ((allocflags & VM_ALLOC_WIRED) != 0)
		xg_vm_wire(m);
	if ((allocflags & VM_ALLOC_SBUSY) != 0 && vm_page_xbusied(m))
		atomic_store_rel_int(&m->busy_lock, VPB_SHARERS_WORD(1));
	else if ((allocflags & VM_ALLOC_NOBUSY) != 0)
		xg_vm_busy_release(m);
	*mp = m;
	return (VM_PAGER_OK);
}

void
vm_page_iter_init(struct pctrie_iter *pages, vm_object_t object)
{
	vm_radix_iter_init(pages, &object->rtree);
}

void
vm_page_iter_limit_init(struct pctrie_iter *pages, vm_object_t object, vm_pindex_t limit)
{
	vm_radix_iter_limit_init(pages, &object->rtree, limit);
}

/* ---- objects ---- */
static vm_object_t
xg_vm_object_new(objtype_t type, vm_pindex_t size, void *handle)
{
	vm_object_t obj = malloc(sizeof(*obj), M_XGVM, M_WAITOK | M_ZERO);

	xg_vm_object_init(obj, type, size);
	obj->handle = handle;
	return (obj);
}

/* drop every page; wired pages lose the object's reference and are freed by their last unwire */
static void
xg_vm_object_free_pages(vm_object_t obj)
{
	struct pctrie_iter pages;
	vm_page_t m;

	VM_OBJECT_WLOCK(obj);
	vm_page_iter_init(&pages, obj);
restart:
	VM_RADIX_FOREACH(m, &pages) {
		if (!vm_page_busy_acquire(m, VM_ALLOC_WAITFAIL)) {
			pctrie_iter_reset(&pages);
			goto restart;
		}
		if (vm_page_iter_remove(&pages, m))
			vm_page_free(m);
		else if ((m->flags & PG_FICTITIOUS) != 0 && xg_vm_run_find(m->phys_addr) == NULL)
			vm_page_putfake(m);	/* a vm_page_getfake page (dev_pager_free_page) */
	}
	VM_OBJECT_WUNLOCK(obj);
}

/*
 * xegfx-shrink-20261222: move a shmem object's unwired pages into its swap store and free them.  The caller (i915
 * shrinker, XG_SHRINK_SWAP pass) holds the BO's dma_resv and has just put the BO's pages, so no get_pages can run;
 * a page still wired or busy (somebody else uses it) stays.  Returns pages freed; *zero and *stored split them.
 * Sleeps (IOMallocPageable, faults on the store); never called with a spin lock or in a critical section.
 */
u_long
xg_vm_object_swapout(vm_object_t object, u_long *zero_out, u_long *stored_out)
{
	struct pctrie_iter pages;
	struct xg_vm_swap *sw, *nsw = NULL;
	char *nkva = NULL;
	u_long freed = 0, zero = 0, stored = 0, busy = 0, wired = 0, kept = 0, nw;
	vm_size_t len;
	char *kva;
	void *src;
	vm_page_t m;

	*zero_out = *stored_out = 0;
	if (!xg_shrink_enable || object == NULL || object->type != OBJT_SWAP || (object->flags & OBJ_SWAP) == 0)
		return (0);
	VM_OBJECT_WLOCK(object);
	if (object->memattr != VM_MEMATTR_DEFAULT || object->resident_page_count == 0) {
		VM_OBJECT_WUNLOCK(object);
		return (0);
	}
	sw = object->un_pager.swp.swp_priv;
	if (sw == NULL || sw->kva == NULL) {	/* no store, or a record whose pages all came back (20261222b) */
		len = ptoa(object->size);
		nw = howmany(object->size, 64);
		VM_OBJECT_WUNLOCK(object);
		if (len == 0 || len > XG_SHRINK_OBJ_MAX || xg_shrink_store_bytes + len > XG_SHRINK_STORE_MAX ||
		    (kva = IOMallocPageable(len, PAGE_SIZE)) == NULL) {
			atomic_add_long(&xg_shrink_st_nostore, 1);
			return (0);
		}
		atomic_add_long(&xg_shrink_store_bytes, len);
		nsw = malloc(sizeof(*nsw) + nw * sizeof(nsw->bits[0]), M_XGVM, M_WAITOK | M_ZERO);
		nsw->kva = kva;
		nsw->len = len;
		VM_OBJECT_WLOCK(object);
		sw = object->un_pager.swp.swp_priv;
		if (sw == NULL) {
			object->un_pager.swp.swp_priv = nsw;
			nsw = NULL;
		} else if (sw->kva == NULL && sw->len == len) {
			sw->kva = nsw->kva;	/* the record keeps last_in; the VA moves over, accounting unchanged */
			nkva = nsw->kva;
		}
		if (nkva != NULL) {
			free(nsw, M_XGVM);
			nsw = NULL;
		}
	}
	sw = object->un_pager.swp.swp_priv;
	if (sw->kva == NULL) {			/* raced: size changed under us; give up this object */
		VM_OBJECT_WUNLOCK(object);
		if (nsw != NULL) {
			IOFreePageable(nsw->kva, nsw->len);
			atomic_subtract_long(&xg_shrink_store_bytes, nsw->len);
			free(nsw, M_XGVM);
		}
		atomic_add_long(&xg_shrink_st_nostore, 1);
		return (0);
	}
	vm_page_iter_init(&pages, object);
	VM_RADIX_FOREACH(m, &pages) {
		if (vm_page_wired(m) || (m->oflags & XG_VPO_USERHOLD) != 0 ||
		    (m->flags & (PG_FICTITIOUS | PG_NOFREE)) != 0 || m->pindex >= object->size) {
			wired++;
			continue;
		}
		if (!xg_vm_tryxbusy(m)) {
			busy++;
			continue;
		}
		if (vm_page_wired(m)) {		/* wired before the busy: leave it */
			vm_page_xunbusy(m);
			wired++;
			continue;
		}
		if (!vm_page_none_valid(m)) {
			src = PHYS_TO_DMAP(VM_PAGE_TO_PHYS(m));
			if (xg_vm_page_is_zero(src))
				zero++;
			else {
				memcpy(sw->kva + ptoa(m->pindex), src, PAGE_SIZE);
				sw->bits[m->pindex / 64] |= 1ull << (m->pindex % 64);
				sw->nstored++;
				stored++;
			}
		}
		/* contents are safe in the store (or zero): the page leaves the object, its last reference frees it */
		if (vm_page_iter_remove(&pages, m)) {
			vm_page_free(m);
			freed++;
		} else
			kept++;
	}
	if (sw->nstored == 0)
		xg_vm_swap_drop_kva(sw);
	VM_OBJECT_WUNLOCK(object);
	if (nsw != NULL) {		/* lost a race with another swapout of this object */
		IOFreePageable(nsw->kva, nsw->len);
		atomic_subtract_long(&xg_shrink_store_bytes, nsw->len);
		free(nsw, M_XGVM);
	}
	atomic_add_long(&xg_shrink_st_objs, 1);
	atomic_add_long(&xg_shrink_st_freed, freed);
	atomic_add_long(&xg_shrink_st_zero, zero);
	atomic_add_long(&xg_shrink_st_stored, stored);
	atomic_add_long(&xg_shrink_st_busy, busy);
	atomic_add_long(&xg_shrink_st_wired, wired);
	atomic_add_long(&xg_shrink_st_kept, kept);
	*zero_out = zero;
	*stored_out = stored;
	return (freed);
}

static void
xg_vm_object_destroy(vm_object_t obj)
{
	if ((obj->type == OBJT_DEVICE || obj->type == OBJT_MGTDEVICE) && obj->un_pager.devp.ops != NULL)
		obj->un_pager.devp.ops->cdev_pg_dtor(obj->un_pager.devp.handle);
	if (obj->type == OBJT_SWAP && obj->un_pager.swp.swp_priv != NULL)
		xg_vm_swap_free(obj);	/* xegfx-shrink-20261222: before the pages, so no insert can restore into a dying object */
	xg_vm_object_free_pages(obj);
	if (obj->type == OBJT_SG && obj->handle != NULL)
		sglist_free(obj->handle);
	rw_destroy(&obj->lock);
	free(obj, M_XGVM);
}

void
vm_object_reference(vm_object_t obj)
{
	if (obj != NULL)
		refcount_acquire(&obj->ref_count);
}

void
vm_object_deallocate(vm_object_t obj)
{
	bool dev, last;

	if (obj == NULL || obj == kernel_object)
		return;
	dev = obj->type == OBJT_DEVICE || obj->type == OBJT_MGTDEVICE;
	/* device objects leave the handle list under the same lock lookups take, so none revives at zero */
	if (dev)
		sx_xlock(&xg_vm_devsx);
	last = refcount_release(&obj->ref_count);
	if (dev && last && obj->un_pager.devp.handle != NULL)
		TAILQ_REMOVE(&xg_vm_devobjs, obj, pager_object_list);
	if (dev)
		sx_xunlock(&xg_vm_devsx);
	if (last)
		xg_vm_object_destroy(obj);
}

int
vm_object_set_memattr(vm_object_t object, vm_memattr_t memattr)
{
	VM_OBJECT_ASSERT_WLOCKED(object);
	if (object->type == OBJT_DEAD)
		return (KERN_INVALID_ARGUMENT);
	if (!vm_radix_is_empty(&object->rtree))
		return (KERN_FAILURE);
	object->memattr = memattr;
	return (KERN_SUCCESS);
}

/* vm_object.c semantics: wired pages stay but lose their contents unless CLEANONLY, dirty pages stay with it */
void
vm_object_page_remove(vm_object_t object, vm_pindex_t start, vm_pindex_t end, int options)
{
	struct pctrie_iter pages;
	vm_page_t p;

	VM_OBJECT_ASSERT_WLOCKED(object);
	/* xegfx-shrink-20261222: a truncate or purge drops stored contents too (CLEANONLY keeps dirty data) */
	if (object->type == OBJT_SWAP && object->un_pager.swp.swp_priv != NULL && (options & OBJPR_CLEANONLY) == 0)
		xg_vm_swap_discard(object, start, end);
	if (object->resident_page_count == 0)
		return;
	vm_page_iter_limit_init(&pages, object, end);
again:
	pctrie_iter_reset(&pages);
	for (p = vm_radix_iter_lookup_ge(&pages, start); p != NULL; p = vm_radix_iter_step(&pages)) {
		if (!xg_vm_tryxbusy(p)) {
			if (xg_vm_busy_sleep(object, p, p->pindex, 0, true))
				VM_OBJECT_WLOCK(object);
			goto again;
		}
		if ((options & OBJPR_VALIDONLY) != 0 && vm_page_none_valid(p)) {
			vm_page_xunbusy(p);
			continue;
		}
		if (vm_page_wired(p)) {
			if ((options & OBJPR_CLEANONLY) == 0) {
				p->valid = 0;
				p->dirty = 0;
			}
			vm_page_xunbusy(p);
			continue;
		}
		if ((options & OBJPR_CLEANONLY) != 0 && !vm_page_none_valid(p) && p->dirty != 0) {
			vm_page_xunbusy(p);
			continue;
		}
		if (vm_page_iter_remove(&pages, p)) {
			if ((p->flags & PG_FICTITIOUS) != 0 && xg_vm_run_find(p->phys_addr) == NULL)
				vm_page_putfake(p);
			else
				vm_page_free(p);
		}
	}
}

vm_object_t
vm_pager_allocate(objtype_t type, void *handle, vm_ooffset_t size, vm_prot_t prot, vm_ooffset_t off,
    struct ucred *cred)
{
	xg_vm_init();
	switch (type) {
	case OBJT_SWAP:
	case OBJT_PHYS:
	case OBJT_SG:
		/* swap: anonymous, zero-filled on first touch; SG: the sglist is kept as the handle */
		return (xg_vm_object_new(type, OFF_TO_IDX(round_page(off + size)), handle));
	default:
		printf("xegfx: vm: vm_pager_allocate of object type %d is not supported\n", type);
		return (NULL);
	}
}

/* ---- device pager objects (device_pager.c) ---- */
static vm_object_t
xg_vm_dev_find(void *handle)
{
	vm_object_t obj;

	TAILQ_FOREACH(obj, &xg_vm_devobjs, pager_object_list)
		if (obj->handle == handle)
			return (obj);
	return (NULL);
}

vm_object_t
cdev_pager_lookup(void *handle)
{
	vm_object_t obj;

	xg_vm_init();
	sx_slock(&xg_vm_devsx);
	obj = xg_vm_dev_find(handle);
	if (obj != NULL)
		refcount_acquire(&obj->ref_count);
	sx_sunlock(&xg_vm_devsx);
	return (obj);
}

vm_object_t
cdev_pager_allocate(void *handle, enum obj_type tp, const struct cdev_pager_ops *ops, vm_ooffset_t size,
    vm_prot_t prot, vm_ooffset_t foff, struct ucred *cred)
{
	vm_object_t obj;
	vm_pindex_t pindex;
	u_short color;

	xg_vm_init();
	if (handle == NULL || (tp != OBJT_DEVICE && tp != OBJT_MGTDEVICE) || (foff & PAGE_MASK) != 0)
		return (NULL);
	size = round_page(size);
	pindex = OFF_TO_IDX(foff) + OFF_TO_IDX(size);
	if (pindex > OBJ_MAX_SIZE || pindex < OFF_TO_IDX(foff) || pindex < OFF_TO_IDX(size))
		return (NULL);
	/* creation holds the list lock across the constructor, so a racing allocate finds the finished object */
	sx_xlock(&xg_vm_devsx);
	obj = xg_vm_dev_find(handle);
	if (obj != NULL) {
		refcount_acquire(&obj->ref_count);
		if (pindex > obj->size)
			obj->size = pindex;
		sx_xunlock(&xg_vm_devsx);
		return (obj);
	}
	obj = xg_vm_object_new((objtype_t)tp, pindex, handle);
	obj->un_pager.devp.ops = ops;
	if (tp == OBJT_DEVICE)
		obj->flags |= OBJ_PG_DTOR;
	if (ops->cdev_pg_populate != NULL)
		obj->flags |= OBJ_POPULATE;
	if (ops->cdev_pg_ctor(handle, size, prot, foff, cred, &color) != 0) {
		sx_xunlock(&xg_vm_devsx);
		obj->un_pager.devp.ops = NULL;	/* no dtor for a failed ctor */
		obj->type = OBJT_DEAD;
		xg_vm_object_destroy(obj);
		return (NULL);
	}
	obj->flags |= OBJ_COLORED;
	obj->pg_color = color;
	obj->un_pager.devp.handle = handle;
	TAILQ_INSERT_TAIL(&xg_vm_devobjs, obj, pager_object_list);
	sx_xunlock(&xg_vm_devsx);
	return (obj);
}

/* ---- kernel VA ---- */
static int
xg_vm_kmap_insert(struct xg_vm_kmap *k)
{
	int error;

	mtx_lock(&xg_vm_mtx);
	error = XG_VM_KMAP_PCTRIE_INSERT(&xg_vm_kmaps, k);
	mtx_unlock(&xg_vm_mtx);
	return (error);
}

/* the kmap containing va; the caller holds xg_vm_mtx */
static struct xg_vm_kmap *
xg_vm_kmap_find_locked(vm_offset_t va)
{
	struct xg_vm_kmap *k = XG_VM_KMAP_PCTRIE_LOOKUP_LE(&xg_vm_kmaps, va);

	return (k != NULL && va < k->kva + k->size ? k : NULL);
}

static struct xg_vm_kmap *
xg_vm_kmap_take(vm_offset_t kva, int kind)
{
	struct xg_vm_kmap *k;

	mtx_lock(&xg_vm_mtx);
	k = XG_VM_KMAP_PCTRIE_LOOKUP(&xg_vm_kmaps, kva);
	if (k != NULL && k->kind == kind)
		XG_VM_KMAP_PCTRIE_REMOVE(&xg_vm_kmaps, kva);
	else
		k = NULL;
	mtx_unlock(&xg_vm_mtx);
	return (k);
}

void *
kmem_alloc_contig(vm_size_t size, int flags, vm_paddr_t low, vm_paddr_t high, u_long alignment,
    vm_paddr_t boundary, vm_memattr_t memattr)
{
	struct xg_vm_kmap *k;
	struct xg_vm_run *r;
	void *kva;

	size = round_page(size);
	if (size == 0 || (k = malloc(sizeof(*k), M_XGVM, M_NOWAIT | M_ZERO)) == NULL)
		return (NULL);
	r = xg_vm_run_alloc(atop(size), low, high, MAX(alignment, PAGE_SIZE), boundary, memattr, XG_RUN_KMEM,
	    &kva, NULL);
	if (r == NULL) {
		free(k, M_XGVM);
		return (NULL);
	}
	for (u_long i = 0; i < r->npages; i++)
		r->pages[i].ref_count = 1;	/* kernel memory is wired */
	k->kva = (uint64_t)kva;
	k->size = size;
	k->kind = XG_KM_KMEM;
	k->pa = r->pa;
	k->run = r;
	if (xg_vm_kmap_insert(k) != 0) {
		r->nlive = 1;
		xg_vm_run_destroy(r);
		free(k, M_XGVM);
		return (NULL);
	}
	if ((flags & M_ZERO) != 0)
		memset(kva, 0, size);
	return (kva);
}

void
kmem_free(void *addr, vm_size_t size)
{
	struct xg_vm_kmap *k;

	if (addr == NULL)
		return;
	if ((k = xg_vm_kmap_take((vm_offset_t)addr, XG_KM_KMEM)) == NULL) {
		/* linux_free_kmem sends page addresses here too: they sit in the kernel map range on XNU */
		if (xg_vm_virt_in_dmap((vm_offset_t)addr)) {
			linux_free_pages(PHYS_TO_VM_PAGE(pmap_kextract((vm_offset_t)addr)),
			    (unsigned int)(flsl((long)atop(round_page(size))) - 1));
			return;
		}
		panic("xegfx: vm: kmem_free(%p, %lu) of memory kmem_alloc_contig did not return", addr, (u_long)size);
	}
	k->run->nlive = 1;
	xg_vm_run_destroy(k->run);
	free(k, M_XGVM);
}

void *
pmap_mapdev_attr(vm_paddr_t pa, vm_size_t size, int mode)
{
	struct xg_vm_kmap *k;
	vm_paddr_t base = trunc_page(pa);
	vm_size_t len = round_page(pa + size) - base;
	void *kva;

	xg_vm_init();
	if ((k = malloc(sizeof(*k), M_XGVM, M_WAITOK | M_ZERO)) == NULL)
		return (NULL);
	k->xm = xg_vm_x_map_phys(base, len, xg_vm_cache((vm_memattr_t)mode), &kva);
	if (k->xm == NULL) {
		free(k, M_XGVM);
		return (NULL);
	}
	k->kva = (uint64_t)kva;
	k->size = len;
	k->kind = XG_KM_DEV;
	k->pa = base;
	if (xg_vm_kmap_insert(k) != 0) {
		xg_vm_x_release(k->xm);
		free(k, M_XGVM);
		return (NULL);
	}
	return ((char *)kva + (pa - base));
}

void
pmap_unmapdev(void *va, vm_size_t size)
{
	struct xg_vm_kmap *k = xg_vm_kmap_take(trunc_page((vm_offset_t)va), XG_KM_DEV);

	if (k == NULL) {
		printf("xegfx: vm: pmap_unmapdev(%p) of an unknown mapping\n", va);
		return;
	}
	xg_vm_x_release(k->xm);
	free(k, M_XGVM);
}

void *
kva_alloc(vm_size_t size)
{
	struct xg_vm_kmap *k;
	void *kva;

	xg_vm_init();
	size = round_page(size);
	if (size == 0 || (k = malloc(sizeof(*k), M_XGVM, M_NOWAIT | M_ZERO)) == NULL)
		return (NULL);
	k->pas = malloc(atop(size) * sizeof(vm_paddr_t), M_XGVM, M_NOWAIT | M_ZERO);
	if (k->pas == NULL || (k->xm = xg_vm_x_reserve(size, &kva)) == NULL)
		goto fail;
	k->kva = (uint64_t)kva;
	k->size = size;
	k->kind = XG_KM_KVA;
	if (xg_vm_kmap_insert(k) != 0) {
		xg_vm_x_release(k->xm);
		goto fail;
	}
	return (kva);
fail:
	free(k->pas, M_XGVM);
	free(k, M_XGVM);
	return (NULL);
}

/* release the qenter mappings that lie wholly in [va, va + n pages); overwritten PTEs need no unmapping */
static void
xg_vm_subs_drop(struct xg_vm_kmap *k, vm_offset_t va, int n)
{
	struct xg_vm_sub **pp, *s, *dead = NULL;

	mtx_lock(&xg_vm_mtx);
	for (pp = &k->subs; (s = *pp) != NULL;) {
		if (s->va >= va && s->va + ptoa(s->npages) <= va + ptoa(n)) {
			*pp = s->next;
			s->next = dead;
			dead = s;
		} else
			pp = &s->next;
	}
	mtx_unlock(&xg_vm_mtx);
	while ((s = dead) != NULL) {
		dead = s->next;
		xg_vm_x_release(s->xm);
		free(s, M_XGVM);
	}
}

void
kva_free(void *addr, vm_size_t size)
{
	struct xg_vm_kmap *k;

	if (addr == NULL)
		return;
	if ((k = xg_vm_kmap_take((vm_offset_t)addr, XG_KM_KVA)) == NULL)
		panic("xegfx: vm: kva_free(%p) of an address kva_alloc did not return", addr);
	xg_vm_subs_drop(k, k->kva, atop(k->size));
	xg_vm_x_release(k->xm);		/* unmaps the whole range, entered pages included */
	free(k->pas, M_XGVM);
	free(k, M_XGVM);
}

static struct xg_vm_kmap *
xg_vm_kva_range(void *va, int count, const char *who)
{
	struct xg_vm_kmap *k;

	mtx_lock(&xg_vm_mtx);
	k = xg_vm_kmap_find_locked((vm_offset_t)va);
	mtx_unlock(&xg_vm_mtx);
	if (k == NULL || k->kind != XG_KM_KVA || (vm_offset_t)va + ptoa(count) > k->kva + k->size)
		panic("xegfx: vm: %s(%p, %d) outside any kva_alloc range", who, va, count);
	return (k);
}

/*
 * vmap() without kva_alloc: the pages go to an address IOKit picks. Overlaying a kva_alloc reservation with
 * kIOMapOverwrite fails on Tahoe (N-221: pmap_qenter panicked on i915's first vmap, its scratch page).
 */
struct xg_vm_vmap {
	LIST_ENTRY(xg_vm_vmap)	link;
	void			*va;
	xg_vm_xmem_t		xm;
	unsigned int		wc_pages;	/* XeGfx M1: pages set write-combining (xg_vm_vmap_pa_wc), 0 = none */
};
static LIST_HEAD(, xg_vm_vmap) xg_vm_vmaps = LIST_HEAD_INITIALIZER(xg_vm_vmaps);

static void *xg_vm_vmap_pa_cache(const unsigned long long *pa, unsigned int n, int cache);

void *
xg_vm_vmap_pa(const unsigned long long *pa, unsigned int n, int memattr)
{
	return (xg_vm_vmap_pa_cache(pa, n, xg_vm_cache((vm_memattr_t)memattr)));
}

/*
 * XeGfx M1: WC that holds for RAM. The descriptor's cache mode (XG_VM_CACHE_WC_RAM) covers a single contiguous run;
 * for page lists the pages' own attribute is set as well (xg_vm_x_cachemode), and put back in xg_vm_vunmap().
 */
void *
xg_vm_vmap_pa_wc(const unsigned long long *pa, unsigned int n)
{
	struct xg_vm_vmap *v;
	volatile char *va;
	unsigned int bad;

	va = xg_vm_vmap_pa_cache(pa, n, XG_VM_CACHE_WC_RAM);
	if (va == NULL)
		return (NULL);
	bad = (unsigned int)xg_vm_x_cachemode(__DEVOLATILE(void *, va), ptoa(n), 1);
	mtx_lock(&xg_vm_mtx);
	LIST_FOREACH(v, &xg_vm_vmaps, link)
		if (v->va == va) {
			v->wc_pages = n;
			break;
		}
	mtx_unlock(&xg_vm_mtx);
	if (bad != 0)
		printf("xegfx: vm: WC vmap %p: %u of %u pages kept their cache mode\n", va, bad, n);
	return (__DEVOLATILE(void *, va));
}

static void *
xg_vm_vmap_pa_cache(const unsigned long long *pa, unsigned int n, int cache)
{
	unsigned long long *rp, *rl;
	struct xg_vm_vmap *v;
	unsigned int i, nr = 0;
	void *va = NULL;

	if (n == 0)
		return (NULL);
	rp = malloc(n * sizeof(*rp), M_XGVM, M_WAITOK);
	rl = malloc(n * sizeof(*rl), M_XGVM, M_WAITOK);
	for (i = 0; i < n; i++) {
		if (nr > 0 && rp[nr - 1] + rl[nr - 1] == pa[i]) {
			rl[nr - 1] += PAGE_SIZE;
			continue;
		}
		rp[nr] = pa[i];
		rl[nr++] = PAGE_SIZE;
	}
	v = malloc(sizeof(*v), M_XGVM, M_WAITOK | M_ZERO);
	v->xm = xg_vm_x_map_kernel(rp, rl, nr, cache, &va);
	free(rp, M_XGVM);
	free(rl, M_XGVM);
	if (v->xm == NULL) {
		free(v, M_XGVM);
		return (NULL);
	}
	/*
	 * core16b: for a kernel map of physical ranges IOKit resolves only the first page of each range (the M1 WC
	 * path below already had to touch every page); the rest fault in on first touch. Linux vmap() callers write
	 * with interrupts off (GuC CT under spin_lock_irqsave), where that fault is fatal (12-19 21:46 panic in
	 * ct_write, CR2 = map + 0x1000). Touch every page here, in sleepable context, so the map is complete.
	 * The touch must be a write: a read fault enters the page read-only and the later write still faults
	 * (22:04 panic, same ct_write, error code 3 = present + write). lock or $0 writes without changing the byte,
	 * atomically against any other CPU using the pages; vmap maps are always writable (xg_vm_x_map_kernel).
	 */
	for (i = 0; i < n; i++)
		__asm__ __volatile__("lock; orb $0, %0" : "+m" (((volatile char *)va)[ptoa(i)]) : : "memory");
	v->va = va;
	mtx_lock(&xg_vm_mtx);
	LIST_INSERT_HEAD(&xg_vm_vmaps, v, link);
	mtx_unlock(&xg_vm_mtx);
	return (va);
}

int
xg_vm_vunmap(void *va)
{
	struct xg_vm_vmap *v;

	mtx_lock(&xg_vm_mtx);
	LIST_FOREACH(v, &xg_vm_vmaps, link)
		if (v->va == va) {
			LIST_REMOVE(v, link);
			break;
		}
	mtx_unlock(&xg_vm_mtx);
	if (v == NULL)
		return (-1);
	if (v->wc_pages != 0)	/* XeGfx M1: copyback again before the pages can be freed */
		(void)xg_vm_x_cachemode(va, ptoa(v->wc_pages), 0);
	xg_vm_x_release(v->xm);
	free(v, M_XGVM);
	return (0);
}

/* stage 1 runs this before any GPU work: 0, or the negative step that failed (no panic) */
int
xg_vm_vmap_selftest(void)
{
	unsigned long long pa[2];
	volatile uint32_t *a, *b;
	int rc = 0, i;

	a = contigmalloc(2 * PAGE_SIZE, M_XGVM, M_WAITOK | M_ZERO, 0, ~(vm_paddr_t)0, PAGE_SIZE, 0);
	if (a == NULL)
		return (-1);
	for (i = 0; i < 2; i++)
		pa[i] = pmap_kextract((vm_offset_t)a + ptoa(i));
	if (pa[0] == 0 || pa[1] == 0)
		rc = -2;
	else if ((b = xg_vm_vmap_pa(pa, 2, VM_MEMATTR_WRITE_BACK)) == NULL)
		rc = -3;
	else {
		b[0] = 0x58670001;
		b[PAGE_SIZE / 4 + 5] = 0x58670002;
		if (a[0] != 0x58670001 || a[PAGE_SIZE / 4 + 5] != 0x58670002)
			rc = -4;
		if (xg_vm_vunmap((void *)(uintptr_t)b) != 0)
			rc = rc ? rc : -5;
	}
	contigfree((void *)(uintptr_t)a, 2 * PAGE_SIZE, M_XGVM);
	printf("xegfx: vm: vmap selftest %d\n", rc);
	return (rc);
}

/* maps each group of pages with the same memattr in one IOKit mapping over the reserved VA; may block */
void
pmap_qenter(void *va, vm_page_t *ma, int count)
{
	struct xg_vm_kmap *k;
	struct xg_vm_sub *s;
	unsigned long long *pa;
	vm_offset_t base = (vm_offset_t)va;
	int i, j;

	if (count <= 0)
		return;
	k = xg_vm_kva_range(va, count, "pmap_qenter");
	pa = malloc(count * sizeof(*pa), M_XGVM, M_WAITOK);
	for (i = 0; i < count; i++)
		pa[i] = VM_PAGE_TO_PHYS(ma[i]);
	xg_vm_subs_drop(k, base, count);
	for (i = 0; i < count; i = j) {
		for (j = i + 1; j < count && ma[j]->md.pat_mode == ma[i]->md.pat_mode; j++)
			;
		s = malloc(sizeof(*s), M_XGVM, M_WAITOK | M_ZERO);
		s->va = base + ptoa(i);
		s->npages = j - i;
		s->xm = xg_vm_x_map_at(k->xm, (void *)s->va, &pa[i], j - i, xg_vm_cache((vm_memattr_t)ma[i]->md.pat_mode));
		if (s->xm == NULL)
			panic("xegfx: vm: pmap_qenter could not map %d pages at %p", j - i, (void *)s->va);
		mtx_lock(&xg_vm_mtx);
		memcpy(&k->pas[atop(s->va - k->kva)], &pa[i], (j - i) * sizeof(vm_paddr_t));
		s->next = k->subs;
		k->subs = s;
		mtx_unlock(&xg_vm_mtx);
	}
	free(pa, M_XGVM);
}

void
pmap_qremove(void *va, int count)
{
	struct xg_vm_kmap *k;

	if (count <= 0)
		return;
	k = xg_vm_kva_range(va, count, "pmap_qremove");
	if (xg_vm_x_unmap_at(k->xm, va, ptoa(count)) != 0)
		panic("xegfx: vm: pmap_qremove could not unmap %d pages at %p", count, va);
	mtx_lock(&xg_vm_mtx);
	memset(&k->pas[atop((vm_offset_t)va - k->kva)], 0, count * sizeof(vm_paddr_t));
	mtx_unlock(&xg_vm_mtx);
	xg_vm_subs_drop(k, (vm_offset_t)va, count);
}

/* the DMAP is arithmetic, the shim's own ranges are looked up, anything else asks IOKit (which may block) */
vm_paddr_t
pmap_kextract(vm_offset_t va)
{
	struct xg_vm_kmap *k;
	vm_paddr_t pa = 0;
	bool found = false;

	xg_vm_init();
	mtx_lock(&xg_vm_mtx);
	if ((k = xg_vm_kmap_find_locked(va)) != NULL) {
		found = true;
		if (k->kind == XG_KM_KVA)
			pa = k->pas[atop(va - k->kva)] != 0 ? k->pas[atop(va - k->kva)] + (va & PAGE_MASK) : 0;
		else
			pa = k->pa + (va - k->kva);
	}
	mtx_unlock(&xg_vm_mtx);
	return (found ? pa : (vm_paddr_t)xg_vm_x_kextract((const void *)va));
}

/* ---- pmap page operations ---- */
void
pmap_zero_page(vm_page_t m)
{
	xg_vm_zero(m);
}

void
pmap_copy_page(vm_page_t src, vm_page_t dst)
{
	memcpy(PHYS_TO_DMAP(VM_PAGE_TO_PHYS(dst)), PHYS_TO_DMAP(VM_PAGE_TO_PHYS(src)), PAGE_SIZE);
}

/*
 * The attribute applies to later mappings (pmap_qenter, user maps). the page's own kernel mapping stays write-back, so moving
 * a RAM page to WC or UC writes its lines back first, as FreeBSD's pmap does when it changes the DMAP.
 */
void
pmap_page_set_memattr(vm_page_t m, vm_memattr_t ma)
{
	vm_memattr_t old = (vm_memattr_t)m->md.pat_mode;

	m->md.pat_mode = ma;
	if (old != ma && ma != VM_MEMATTR_WRITE_BACK && (m->flags & PG_FICTITIOUS) == 0)
		xg_vm_x_flush(PHYS_TO_DMAP(VM_PAGE_TO_PHYS(m)), PAGE_SIZE);
}

/* no managed (user) mappings exist until GEM mmap lands (docs/xg_vm.md) */
bool
pmap_page_is_mapped(vm_page_t m)
{
	return (false);
}

void
pmap_remove_all(vm_page_t m)
{
}

/* wbinvd reaches this CPU only; every Xe-era CPU has clflush, so drm takes this path only as a fallback */
void
pmap_invalidate_cache(void)
{
	static int warned;

	if (!warned) {
		warned = 1;
		printf("xegfx: vm: pmap_invalidate_cache flushes the current CPU only\n");
	}
	wbinvd();
}

/* ---- user memory ---- */
bool
vm_map_range_valid_KBI(vm_map_t map, vm_offset_t start, vm_offset_t end)
{
	return (start < end && end <= XG_VM_MAXUSER);
}

/* single-page user lookups are not used by the GPU stack; vm_fault_quick_hold_pages below wires whole ranges */
vm_page_t
pmap_extract_and_hold(pmap_t pmap, vm_offset_t va, vm_prot_t prot)
{
	return (NULL);
}

/*
 * X5 user page holds for i915 userptr (ANV's VK_EXT_external_memory_host): the range of the calling process is wired
 * through IOKit (the map argument is the shim's proc0 for every process, so the task comes from the thread), and each
 * page gets a one-page USER run so PHYS_TO_VM_PAGE and the vm_page wire counts work as on FreeBSD. LinuxKPI's
 * put_page unwires a page; its last unwire retires the run (xg_vm_user_unwire(), under the run lock so that a
 * concurrent pin cannot resurrect the page), and the last run of a hold completes the IOKit wiring. A page held twice
 * (two userptr objects over one buffer) is wired again on its existing run.
 */
int
vm_fault_quick_hold_pages(vm_map_t map, vm_offset_t addr, vm_size_t len, vm_prot_t prot, vm_page_t *ma,
    int max_count)
{
	const unsigned long long xg_t0 = mach_absolute_time();
	unsigned long long xg_t1;
	vm_offset_t start = trunc_page(addr), end = round_page(addr + len);
	int n = (int)atop(end - start), i;
	unsigned long long *pa;
	struct xg_vm_hold *h;

	if (len == 0)
		return (0);
	if (n > max_count || end <= start || end > XG_VM_MAXUSER)
		return (-1);
	xg_vm_init();
	if ((pa = malloc(n * sizeof(*pa), M_XGVM, M_WAITOK)) == NULL)
		return (-1);
	if ((h = malloc(sizeof(*h), M_XGVM, M_WAITOK | M_ZERO)) == NULL) {
		free(pa, M_XGVM);
		return (-1);
	}
	h->refs = 1;	/* this function's own; dropped at the end */
	h->xm = xg_vm_x_hold_user(start, (unsigned int)n, (prot & VM_PROT_WRITE) != 0, pa);
	if (h->xm == NULL) {
		free(h, M_XGVM);
		free(pa, M_XGVM);
		return (-1);
	}
	xg_t1 = mach_absolute_time();
	for (i = 0; i < n; i++) {
		vm_page_t m = xg_vm_user_page_hold(pa[i], h, i, start, n);

		if (m == NULL)
			goto fail;
		ma[i] = m;
	}
	free(pa, M_XGVM);
	xg_vm_hold_put(h);
	{	/* §37.17 */
		const unsigned long long t2 = mach_absolute_time(), tot = t2 - xg_t0;
		atomic_add_64(&xg_uhold_n, 1); atomic_add_64(&xg_uhold_pages, (uint64_t)n);
		atomic_add_64(&xg_uhold_t_total, tot); atomic_add_64(&xg_uhold_t_runs, t2 - xg_t1);
		if (tot > xg_uhold_t_max) xg_uhold_t_max = tot;
	}
	return (n);
fail:
	while (--i >= 0)
		vm_page_unwire(ma[i], PQ_NONE);
	free(pa, M_XGVM);
	xg_vm_hold_put(h);
	return (-1);
}

/* GEM mmap into a process needs IOMemoryDescriptor::createMappingInTask on the object's pages (docs/xg_vm.md) */
int
vm_map_find(vm_map_t map, vm_object_t object, vm_ooffset_t offset, vm_offset_t *addr, vm_size_t length,
    vm_offset_t max_addr, int find_space, vm_prot_t prot, vm_prot_t max, int cow)
{
	printf("xegfx: vm: vm_map_find (legacy GEM mmap) is not implemented yet\n");
	return (KERN_NO_SPACE);
}

int
vm_mmap_object(vm_map_t map, vm_offset_t *addr, vm_size_t size, vm_prot_t prot, vm_prot_t maxprot, int flags,
    vm_object_t object, vm_ooffset_t foff, boolean_t writecounted, struct thread *td)
{
	printf("xegfx: vm: vm_mmap_object (DRM mmap) is not implemented yet\n");
	return (ENODEV);
}

int
vm_mmap_to_errno(int rv)
{
	switch (rv) {
	case KERN_SUCCESS:
		return (0);
	case KERN_INVALID_ADDRESS:
	case KERN_NO_SPACE:
		return (ENOMEM);
	case KERN_PROTECTION_FAILURE:
		return (EACCES);
	default:
		return (EINVAL);
	}
}

int
vm_fault_disable_pagefaults(void)
{
	return (curthread_pflags_set(TDP_NOFAULTING | TDP_RESETSPUR));
}

void
vm_fault_enable_pagefaults(int save)
{
	curthread_pflags_restore(save);
}

/*
 * XNU's copyin resolves faults by sleeping; FreeBSD's _nofault variants may fail instead, so they fail inside a
 * critical section (where sleeping is not allowed) and otherwise copy normally.
 */
int
copyin_nofault(const void * __restrict udaddr, void * _Nonnull __restrict kaddr, size_t len)
{
	if (curthread->td_critnest != 0)
		return (EFAULT);
	return (copyin(udaddr, kaddr, len));
}

int
copyout_nofault(const void * _Nonnull __restrict kaddr, void * __restrict udaddr, size_t len)
{
	if (curthread->td_critnest != 0)
		return (EFAULT);
	return (copyout(kaddr, udaddr, len));
}

/* cache zones need uma_zalloc to call the import function, which xg_mem.c's zones do not do yet */
uma_zone_t
uma_zcache_create(const char *name, int size, uma_ctor ctor, uma_dtor dtor, uma_init zinit, uma_fini zfini,
    uma_import zimport, uma_release zrelease, void *arg, int flags)
{
	xg_unimpl("uma_zcache_create");
}

/* ---- the FreeBSD DMAP as lookups: XNU gives kexts no direct map of RAM ---- */

void *
xg_vm_phys_to_kva(vm_paddr_t pa)
{
	struct xg_vm_run *r = xg_vm_run_find(pa);
	struct xg_vm_pmap *p, *n;
	struct xg_vm_kmap *k;
	vm_paddr_t page = trunc_page(pa);
	void *kva;

	if (r != NULL && r->kva != NULL)
		return (r->kva + (pa - r->pa));
	mtx_lock(&xg_vm_mtx);
	p = XG_VM_PMAP_PCTRIE_LOOKUP(&xg_vm_pmaps, page);
	mtx_unlock(&xg_vm_mtx);
	if (p != NULL)
		return ((char *)p->kva + (pa & PAGE_MASK));
	/* first CPU access to a page the shim did not allocate: a one-page IOKit mapping, kept (this may block) */
	if (curthread->td_critnest != 0)
		printf("xegfx: vm: PHYS_TO_DMAP(0x%lx) maps a page inside a critical section\n", (u_long)pa);
	n = malloc(sizeof(*n), M_XGVM, M_WAITOK | M_ZERO);
	k = malloc(sizeof(*k), M_XGVM, M_WAITOK | M_ZERO);
	if ((n->xm = xg_vm_x_map_phys(page, PAGE_SIZE, XG_VM_CACHE_DEFAULT, &kva)) == NULL)
		panic("xegfx: vm: cannot map physical page 0x%lx", (u_long)page);
	n->pa = page;
	n->kva = kva;
	mtx_lock(&xg_vm_mtx);
	p = XG_VM_PMAP_PCTRIE_LOOKUP(&xg_vm_pmaps, page);
	if (p == NULL && XG_VM_PMAP_PCTRIE_INSERT(&xg_vm_pmaps, n) == 0) {
		p = n;
		n = NULL;
	}
	mtx_unlock(&xg_vm_mtx);
	if (n != NULL) {		/* raced with another mapper, or no trie node: use theirs or fail */
		xg_vm_x_release(n->xm);
		free(n, M_XGVM);
		free(k, M_XGVM);
		if (p == NULL)
			panic("xegfx: vm: no memory to record the mapping of 0x%lx", (u_long)page);
		return ((char *)p->kva + (pa & PAGE_MASK));
	}
	k->kva = (uint64_t)kva;
	k->size = PAGE_SIZE;
	k->kind = XG_KM_PMAP;
	k->pa = page;
	k->xm = NULL;		/* owned by the pmap entry */
	if (xg_vm_kmap_insert(k) != 0)
		free(k, M_XGVM);	/* the mapping still works; only DMAP_TO_PHYS falls back to IOKit */
	return ((char *)p->kva + (pa & PAGE_MASK));
}

vm_paddr_t
xg_vm_kva_to_phys(vm_offset_t va)
{
	return (pmap_kextract(va));
}

int
xg_vm_virt_in_dmap(vm_offset_t va)
{
	struct xg_vm_kmap *k;
	int in;

	mtx_lock(&xg_vm_mtx);
	k = xg_vm_kmap_find_locked(va);
	in = k != NULL && (k->kind == XG_KM_PAGES || k->kind == XG_KM_PMAP);
	mtx_unlock(&xg_vm_mtx);
	return (in);
}
