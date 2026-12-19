// SPDX-License-Identifier: MIT
/*
 * XeGfx: mmap of GEM objects for a kext. XNU does not let a kext implement mmap(2) on a device node, so userspace
 * maps through two ioctls on the DRM node instead, with the layout and numbers of NullMoth's Darwin libdrm patch
 * (gpu/userland/patches/libdrm-macos.patch), which then works unchanged. The lookup follows i915_gem_mmap(); the
 * object's pages stay pinned for as long as the mapping lives, because nothing here can revoke a mapping.
 * <wtl> project: xegfx | author: watchthelight </wtl>
 */
#include <linux/dma-fence.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/pci.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <drm/drm_file.h>
#include <drm/drm_vma_manager.h>

#include "i915_drv.h"
#include "i915_request.h"
#include "i915_sw_fence.h"
#include "gem/i915_gem_mman.h"
#include "gem/i915_gem_object.h"

#include "xg_drm_sync.h"
#include "xg_i915.h"
#include "xg_vm_xnu.h"

struct xg_drm_mmap {
	u64	offset;	/* the fake offset from DRM_IOCTL_I915_GEM_MMAP_OFFSET */
	u64	size;
	u32	prot;
	u32	flags;
	u64	addr;	/* out */
};

struct xg_drm_munmap {
	u64	addr;
	u64	size;
};

#define XG_DRM_IOCTL_MMAP	_IOWR('N', 0x40, struct xg_drm_mmap)
#define XG_DRM_IOCTL_MUNMAP	_IOW('N', 0x41, struct xg_drm_munmap)
#define XG_PROT_WRITE		0x2	/* PROT_WRITE on Darwin and FreeBSD */

struct xg_map {
	struct list_head		link;
	void				*key;
	u64				addr, size;
	xg_vm_xmem_t			xm;
	struct drm_i915_gem_object	*obj;
};

static LIST_HEAD(xg_maps);
static DEFINE_MUTEX(xg_maps_lock);

/*
 * §37.14 (native-display docs/37-RENDER-COMPRESSION.md): a GEM object the display scans directly -- WindowServer's
 * compressed (I915_FORMAT_MOD_4_TILED_MTL_RC_CCS) scanout images, made by the Metal plugin.  The plugin names the
 * object on its own DRM file; its pages are pinned until it lets go (or the file closes) and handed to the accel by
 * token ("xgScanoutPhys"), which points a flip slot at them.  The token, not the handle, crosses into the accel, so a
 * stale one finds nothing instead of another process's object.
 */
struct xg_drm_bo_scanout {
	u32	handle;	/* in: GEM handle on the caller's file (SCANOUT) */
	u32	token;	/* out (SCANOUT) / in (UNSCANOUT) */
	u64	size;	/* out: the object's size in bytes */
};
#define XG_DRM_IOCTL_BO_SCANOUT		_IOWR('N', 0x48, struct xg_drm_bo_scanout)
#define XG_DRM_IOCTL_BO_UNSCANOUT	_IOW('N', 0x49, struct xg_drm_bo_scanout)

struct xg_scan {
	struct list_head		link;
	void				*key;
	u32				token;
	struct drm_i915_gem_object	*obj;
};

static LIST_HEAD(xg_scans);
static DEFINE_MUTEX(xg_scans_lock);
static u32 xg_scan_next;

extern int (*xg_fd_map_ioctl)(void *lfile, void *key, unsigned long cmd, void *data);
extern void (*xg_fd_map_close)(void *key);

static void
xg_map_free(struct xg_map *m)
{
	xg_vm_x_release(m->xm);
	i915_gem_object_unpin_pages(m->obj);
	i915_gem_object_put(m->obj);
	kfree(m);
}

/*
 * physical ranges for [skip, skip + size) of the object's pages, neighbours merged. The arrays scale with the page
 * count and LinuxKPI's kmalloc above a page is contigmalloc, which fails once XNU's free memory fragments (a 64 MB
 * map needed two 128 KB contiguous blocks), so they come from kvcalloc.
 */
static int
xg_map_ranges(struct sg_table *sgt, u64 skip, u64 size, u64 **pap, u64 **lenp, unsigned int *np)
{
	struct scatterlist *sg;
	unsigned int i, n = 0;
	u64 *pa, *len;

	pa = kvcalloc(sgt->orig_nents, sizeof(*pa), GFP_KERNEL);
	len = kvcalloc(sgt->orig_nents, sizeof(*len), GFP_KERNEL);
	if (pa == NULL || len == NULL) {
		kvfree(pa);
		kvfree(len);
		return -ENOMEM;
	}
	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i) {
		u64 p, l = sg->length;

		if (sg_page(sg) == NULL) {
			kvfree(pa);
			kvfree(len);
			return -ENODEV;	/* stolen memory has no pages to hand out */
		}
		p = page_to_phys(sg_page(sg)) + sg->offset;
		if (skip >= l) {
			skip -= l;
			continue;
		}
		p += skip;
		l -= skip;
		skip = 0;
		l = min(l, size);
		if (n > 0 && pa[n - 1] + len[n - 1] == p)
			len[n - 1] += l;
		else {
			pa[n] = p;
			len[n++] = l;
		}
		size -= l;
		if (size == 0)
			break;
	}
	if (size != 0) {
		kvfree(pa);
		kvfree(len);
		return -EINVAL;
	}
	*pap = pa;
	*lenp = len;
	*np = n;
	return 0;
}

static int
xg_map_mmap(struct file *filp, void *key, struct xg_drm_mmap *a)
{
	struct drm_file *priv = filp->private_data;
	struct drm_device *dev = priv->minor->dev;
	struct drm_vma_offset_node *node;
	struct drm_i915_gem_object *obj = NULL;
	struct i915_mmap_offset *mmo = NULL;
	struct xg_map *m;
	unsigned int n;
	u64 *pa, *len, skip;
	int cache, err;

	if (a->size == 0 || (a->offset | a->size) & ~PAGE_MASK)
		return -EINVAL;
	/*
	 * Lookup lock first, then RCU: the shim's rwlock_t sleeps when contended and an RCU reader here cannot sleep
	 * (N-286 panicked in exactly this spot). i915 takes them the other way round, which is fine where rwlock_t spins.
	 */
	drm_vma_offset_lock_lookup(dev->vma_offset_manager);
	rcu_read_lock();
	node = drm_vma_offset_lookup_locked(dev->vma_offset_manager, a->offset >> PAGE_SHIFT,
	    a->size >> PAGE_SHIFT);
	if (node && drm_vma_node_is_allowed(node, priv) && !node->driver_private) {
		mmo = container_of(node, struct i915_mmap_offset, vma_node);
		obj = i915_gem_object_get_rcu(mmo->obj);
	}
	rcu_read_unlock();
	drm_vma_offset_unlock_lookup(dev->vma_offset_manager);
	if (obj == NULL)
		return node ? -EACCES : -EINVAL;

	switch (mmo->mmap_type) {
	case I915_MMAP_TYPE_WB:
	case I915_MMAP_TYPE_FIXED:	/* system memory only on these parts, where FIXED means WB */
		cache = XG_VM_CACHE_WB;
		break;
	case I915_MMAP_TYPE_WC:
		cache = XG_VM_CACHE_WC;
		break;
	case I915_MMAP_TYPE_UC:
		cache = XG_VM_CACHE_UC;
		break;
	default:
		/* the GTT type needs fault-time fencing through the aperture */
		err = -ENODEV;
		goto put;
	}
	if (i915_gem_object_is_readonly(obj) && (a->prot & XG_PROT_WRITE)) {
		err = -EINVAL;
		goto put;
	}
	skip = (a->offset >> PAGE_SHIFT) - drm_vma_node_start(node);
	skip <<= PAGE_SHIFT;
	if (skip + a->size > obj->base.size) {
		err = -EINVAL;
		goto put;
	}
	if ((err = i915_gem_object_pin_pages_unlocked(obj)) != 0)
		goto put;
	if ((err = xg_map_ranges(obj->mm.pages, skip, a->size, &pa, &len, &n)) != 0)
		goto unpin;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (m == NULL) {
		err = -ENOMEM;
		goto ranges;
	}
	m->xm = xg_vm_x_map_user(pa, len, n, cache, (a->prot & XG_PROT_WRITE) != 0, &m->addr);
	if (m->xm == NULL) {
		kfree(m);
		err = -ENOMEM;
		goto ranges;
	}
	kvfree(pa);
	kvfree(len);
	m->key = key;
	m->size = a->size;
	m->obj = obj;	/* keeps the reference and the page pin */
	mutex_lock(&xg_maps_lock);
	list_add(&m->link, &xg_maps);
	mutex_unlock(&xg_maps_lock);
	a->addr = m->addr;
	return 0;
ranges:
	kvfree(pa);
	kvfree(len);
unpin:
	i915_gem_object_unpin_pages(obj);
put:
	i915_gem_object_put(obj);
	return err;
}

static int
xg_map_munmap(void *key, struct xg_drm_munmap *a)
{
	struct xg_map *m, *found = NULL;

	mutex_lock(&xg_maps_lock);
	list_for_each_entry(m, &xg_maps, link)
		if (m->key == key && m->addr == a->addr && m->size == a->size) {
			list_del(&m->link);
			found = m;
			break;
		}
	mutex_unlock(&xg_maps_lock);
	if (found == NULL)
		return -EINVAL;
	xg_map_free(found);
	return 0;
}

static void
xg_scan_free(struct xg_scan *e)
{
	i915_gem_object_unpin_pages(e->obj);
	i915_gem_object_put(e->obj);
	kfree(e);
}

static int
xg_scan_add(struct file *filp, void *key, struct xg_drm_bo_scanout *a)
{
	struct drm_file *priv = filp->private_data;
	struct drm_i915_gem_object *obj;
	struct xg_scan *e;
	int err;

	if ((obj = i915_gem_object_lookup(priv, a->handle)) == NULL)
		return -ENOENT;
	if ((err = i915_gem_object_pin_pages_unlocked(obj)) != 0) {
		i915_gem_object_put(obj);
		return err;
	}
	if ((e = kzalloc(sizeof(*e), GFP_KERNEL)) == NULL) {
		i915_gem_object_unpin_pages(obj);
		i915_gem_object_put(obj);
		return -ENOMEM;
	}
	e->key = key;
	e->obj = obj;	/* keeps the reference and the page pin */
	mutex_lock(&xg_scans_lock);
	if (++xg_scan_next == 0)
		xg_scan_next = 1;
	e->token = xg_scan_next;
	list_add(&e->link, &xg_scans);
	mutex_unlock(&xg_scans_lock);
	a->token = e->token;
	a->size = obj->base.size;
	return 0;
}

static int
xg_scan_del(void *key, struct xg_drm_bo_scanout *a)
{
	struct xg_scan *e, *found = NULL;

	mutex_lock(&xg_scans_lock);
	list_for_each_entry(e, &xg_scans, link)
		if (e->key == key && e->token == a->token) {
			list_del(&e->link);
			found = e;
			break;
		}
	mutex_unlock(&xg_scans_lock);
	if (found == NULL)
		return -EINVAL;
	xg_scan_free(found);
	return 0;
}

/*
 * "xgScanoutPhys" (xg_kext.cpp): the physical address of every 4 KiB page of token's object, as xg_flip_map takes
 * them; *npages and *bytes say how many there are.  -ENOSPC (with both set) when cap is too small.
 */
int
xg_scanout_bo_phys(unsigned int token, unsigned long long *phys, unsigned int cap, unsigned int *npages,
    unsigned long long *bytes)
{
	struct sg_table *sgt;
	struct scatterlist *sg;
	struct xg_scan *e, *found = NULL;
	unsigned int i, n = 0, need;
	int err = 0;

	if (token == 0 || npages == NULL || bytes == NULL)
		return -EINVAL;
	mutex_lock(&xg_scans_lock);
	list_for_each_entry(e, &xg_scans, link)
		if (e->token == token) {
			found = e;
			break;
		}
	if (found == NULL) {
		mutex_unlock(&xg_scans_lock);
		return -ENOENT;
	}
	*bytes = found->obj->base.size;
	need = (unsigned int)(found->obj->base.size >> 12);
	*npages = need;
	if (phys == NULL || cap < need) {
		mutex_unlock(&xg_scans_lock);
		return -ENOSPC;
	}
	sgt = found->obj->mm.pages;
	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i) {
		u64 p, off;

		if (sg_page(sg) == NULL) {
			err = -ENODEV;
			break;
		}
		p = page_to_phys(sg_page(sg)) + sg->offset;
		for (off = 0; off < sg->length && n < need; off += 4096)
			phys[n++] = p + off;
		if (n == need)
			break;
	}
	mutex_unlock(&xg_scans_lock);
	if (err == 0 && n != need)
		err = -EINVAL;
	return err;
}

/*
 * §37.17 (native-display docs/37-RENDER-COMPRESSION.md): import an IOSurface by its kernel memory, as Apple's
 * IOAcceleratorFamily2 (IOAccelResource2::newResourceWithIOSurface) and NullMoth's surface imports by ID do, instead of
 * pinning the user mapping of it (a userptr object: ~2 us a page on its first execbuffer, half of it the shim's
 * per-page vm_page records, a third building the page list).  ANV cannot import a GEM handle through our fds (it sizes
 * an imported dma-buf with lseek, and the libdrm stand-in's fds are pipes), so the plugin keeps its host-pointer
 * import and announces it instead: the accelerator looks the surface up in the caller's task and hands its
 * IOMemoryDescriptor over ("xgSurfTicket": retained, a one-shot ticket bound to that task); the plugin names the
 * ticket with the pointer and size it is about to import (SURF_EXPECT, on ANV's own DRM file); the matching
 * DRM_IOCTL_I915_GEM_USERPTR on that file then gets an object made of the surface's memory instead of a userptr.
 * Its pages are the descriptor's physical ranges, wired once by prepare(); like a stolen object it has no struct
 * pages, only DMA addresses (nothing maps or clflushes it: no CPU write domain, the coherent PAT a userptr gets), and
 * the descriptor is completed and released with it.  An announcement nobody matched goes after 2 s or with its file.
 */
struct xg_drm_surf_expect {
	u32	ticket;		/* in: from the accelerator */
	u32	pad;
	u64	user_ptr;	/* in: the pointer and size of the userptr import that follows */
	u64	user_size;
};
#define XG_DRM_IOCTL_SURF_EXPECT	_IOW('N', 0x4A, struct xg_drm_surf_expect)

struct xg_ticket {
	struct list_head	link;
	u32			id;
	void			*task;
	void			*md;
	u64			size;	/* the descriptor's, page-rounded */
	u64			born;	/* ns */
	void			*key;	/* once announced: the file, the pointer and the size of the import */
	u64			user_ptr, user_size;
};
#define XG_SURF_SYNC_BUCKETS	256
#define XG_SURF_SYNC_SLOTS	8
#define XG_SURF_SYNC_MAX_EB	64
#define XG_SURF_SYNC_MAX_DEPS	64
#define XG_SURF_SYNC_MAX_DROPS	128
#define XG_SURF_SYNC_TIMEOUT_MS	200

struct xg_surf_sync {
	struct hlist_node		hnode;		/* xg_surf_sync_ht (xg_surf_lock) */
	void				*md;		/* IOSurface's unique IOMemoryDescriptor * */
	unsigned int			refcount;	/* xg_surf_lock */
	u64				next_stamp;	/* xg_surf_exec_lock */
	struct {
		u64			ctx;
		struct dma_fence	*fence;
		u64			stamp;
	} slots[XG_SURF_SYNC_SLOTS];			/* xg_surf_exec_lock */
};

struct xg_surfobj {
	struct list_head		link;
	struct hlist_node		obj_hnode;	/* xg_surfobj_ht (xg_surfobj_ht_lock) */
	struct drm_i915_gem_object	*obj;
	struct xg_surf_sync		*sync;
	void				*md;
	u64				*pa, *len;
	unsigned int			n;
};
static LIST_HEAD(xg_tickets);		/* handed over, not announced yet */
static LIST_HEAD(xg_expects);		/* announced, waiting for their userptr */
static LIST_HEAD(xg_surfobjs);
static struct hlist_head xg_surf_sync_ht[XG_SURF_SYNC_BUCKETS];
static struct hlist_head xg_surfobj_ht[XG_SURF_SYNC_BUCKETS];
static spinlock_t xg_surfobj_ht_lock;
static DEFINE_MUTEX(xg_surf_exec_lock);	/* total-order per-execbuf sync lock (prevents AB-BA cycles) */
static DEFINE_MUTEX(xg_surf_lock);
static u32 xg_ticket_next;
/* debug.xegfx_uhold (xg_kext.cpp) */
u64 xg_surf_imports, xg_surf_pages, xg_surf_ns, xg_surf_ranges, xg_surf_frees, xg_surf_live, xg_surf_fail;
int xg_surf_sync_on = 2;	/* debug.xegfx_surf_sync: 0 off, 1 core14 (first 64 surfaces of an execbuffer), 2 all */
static u64 xg_surf_sync_nodes;
static atomic64_t xg_surf_sync_execs, xg_surf_sync_waits, xg_surf_sync_signaled, xg_surf_sync_same, xg_surf_sync_errs;
static atomic64_t xg_surf_sync_ebs, xg_surf_sync_big, xg_surf_sync_dropped;	/* gpu-kernel-core15 */
static unsigned int xg_surf_sync_max;

static inline unsigned int
xg_ptr_bucket(const void *p)
{
	unsigned long v = (unsigned long)p;

	return (unsigned int)((v >> 6) ^ (v >> 14) ^ (v >> 22)) & (XG_SURF_SYNC_BUCKETS - 1);
}

/* gpu-kernel-core15: one execbuffer with seen IOSurface objects, dropped of them left out (debug.xegfx_surf_sync 1) */
void
xg_surf_sync_note(unsigned int seen, unsigned int dropped)
{
	atomic64_inc(&xg_surf_sync_ebs);
	if (dropped)
		atomic64_add(dropped, &xg_surf_sync_dropped);
	if (seen > READ_ONCE(xg_surf_sync_max))
		WRITE_ONCE(xg_surf_sync_max, seen);	/* racy by one sample at worst */
}

void
xg_surf_sync_stats2(unsigned long long *ebs, unsigned long long *big, unsigned long long *dropped, unsigned int *max)
{
	*ebs = (unsigned long long)atomic64_read(&xg_surf_sync_ebs);
	*big = (unsigned long long)atomic64_read(&xg_surf_sync_big);
	*dropped = (unsigned long long)atomic64_read(&xg_surf_sync_dropped);
	*max = READ_ONCE(xg_surf_sync_max);
}

void
xg_surf_sync_stats(unsigned long long *nodes, unsigned long long *execs, unsigned long long *waits,
    unsigned long long *signaled, unsigned long long *same, unsigned long long *errs)
{
	if (nodes) *nodes = xg_surf_sync_nodes;
	if (execs) *execs = (unsigned long long)atomic64_read(&xg_surf_sync_execs);
	if (waits) *waits = (unsigned long long)atomic64_read(&xg_surf_sync_waits);
	if (signaled) *signaled = (unsigned long long)atomic64_read(&xg_surf_sync_signaled);
	if (same) *same = (unsigned long long)atomic64_read(&xg_surf_sync_same);
	if (errs) *errs = (unsigned long long)atomic64_read(&xg_surf_sync_errs);
}

static struct xg_surf_sync *
xg_surf_sync_get_locked(void *md)
{
	struct xg_surf_sync *s;
	unsigned int b = xg_ptr_bucket(md);

	hlist_for_each_entry(s, &xg_surf_sync_ht[b], hnode)
		if (s->md == md) {
			s->refcount++;
			return s;
		}
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (s == NULL)
		return NULL;
	s->md = md;
	s->refcount = 1;
	hlist_add_head(&s->hnode, &xg_surf_sync_ht[b]);
	xg_surf_sync_nodes++;
	return s;
}

/* with xg_surf_lock held: tickets and announcements older than 2 s move to *stale */
static void
xg_surf_expire_locked(u64 now, struct list_head *stale)
{
	struct xg_ticket *e, *et;

	list_for_each_entry_safe(e, et, &xg_tickets, link)
		if (now - e->born > 2000000000ull)
			list_move(&e->link, stale);
	list_for_each_entry_safe(e, et, &xg_expects, link)
		if (now - e->born > 2000000000ull)
			list_move(&e->link, stale);
}

static void
xg_surf_drop_list(struct list_head *l)
{
	struct xg_ticket *e, *et;

	list_for_each_entry_safe(e, et, l, link) {
		list_del(&e->link);
		xg_md_drop(e->md, 0);
		kfree(e);
	}
}

/* "xgSurfTicket" (xg_kext.cpp): md is the surface's descriptor, task the caller's; 0 and *ticket set, or -errno */
int
xg_surf_ticket(void *md, void *task, unsigned int *ticket, unsigned long long *size)
{
	struct xg_ticket *t;
	const u64 now = ktime_get_ns();
	LIST_HEAD(stale);
	u64 len;

	if (md == NULL || task == NULL || ticket == NULL || size == NULL)
		return -EINVAL;
	len = xg_md_length(md);
	if (len == 0 || len > (4ull << 30))
		return -EINVAL;
	t = kzalloc(sizeof(*t), GFP_KERNEL);
	if (t == NULL)
		return -ENOMEM;
	xg_md_retain(md);
	t->md = md;
	t->task = task;
	t->size = round_up(len, PAGE_SIZE);
	t->born = now;
	mutex_lock(&xg_surf_lock);
	xg_surf_expire_locked(now, &stale);
	if (++xg_ticket_next == 0)
		xg_ticket_next = 1;
	t->id = xg_ticket_next;
	list_add_tail(&t->link, &xg_tickets);
	mutex_unlock(&xg_surf_lock);
	xg_surf_drop_list(&stale);
	*ticket = t->id;
	*size = t->size;
	return 0;
}

/* SURF_EXPECT: the caller's ticket, for the userptr import of [user_ptr, user_ptr + user_size) on this file */
static int
xg_surf_expect(void *key, struct xg_drm_surf_expect *a)
{
	struct xg_ticket *t = NULL, *e;
	void *task = xg_current_task();

	if (a->user_ptr == 0 || a->user_size == 0 || (a->user_ptr & (PAGE_SIZE - 1)) || (a->user_size & (PAGE_SIZE - 1)))
		return -EINVAL;
	mutex_lock(&xg_surf_lock);
	list_for_each_entry(e, &xg_tickets, link)
		if (e->id == a->ticket && e->task == task) {
			t = e;
			break;
		}
	if (t != NULL && a->user_size <= t->size) {
		t->key = key;
		t->user_ptr = a->user_ptr;
		t->user_size = a->user_size;
		t->born = ktime_get_ns();
		list_move_tail(&t->link, &xg_expects);
		mutex_unlock(&xg_surf_lock);
		return 0;
	}
	if (t != NULL)	/* larger than the surface: the plain userptr it will be */
		list_del(&t->link);
	mutex_unlock(&xg_surf_lock);
	if (t != NULL) {
		xg_md_drop(t->md, 0);
		kfree(t);
		return -E2BIG;
	}
	return -ENOENT;
}

static struct xg_surfobj *
xg_surfobj_find(struct drm_i915_gem_object *obj)
{
	struct xg_surfobj *so, *found = NULL;

	mutex_lock(&xg_surf_lock);
	list_for_each_entry(so, &xg_surfobjs, link)
		if (so->obj == obj) {
			found = so;
			break;
		}
	mutex_unlock(&xg_surf_lock);
	return found;
}

static int
xg_surf_get_pages(struct drm_i915_gem_object *obj)
{
	struct xg_surfobj *so = xg_surfobj_find(obj);
	struct scatterlist *sg;
	struct sg_table *st;
	unsigned int i;

	if (so == NULL)
		return -ENODEV;
	st = kmalloc(sizeof(*st), GFP_KERNEL);
	if (st == NULL)
		return -ENOMEM;
	if (sg_alloc_table(st, so->n, GFP_KERNEL)) {
		kfree(st);
		return -ENOMEM;
	}
	for_each_sg(st->sgl, sg, so->n, i) {
		sg->offset = 0;
		sg->length = (unsigned int)so->len[i];
		sg_dma_address(sg) = (dma_addr_t)so->pa[i];
		sg_dma_len(sg) = (unsigned int)so->len[i];
	}
	__i915_gem_object_set_pages(obj, st);
	return 0;
}

static void
xg_surf_put_pages(struct drm_i915_gem_object *obj, struct sg_table *pages)
{
	sg_free_table(pages);
	kfree(pages);
}

static void
xg_surf_release(struct drm_i915_gem_object *obj)
{
	struct xg_surfobj *so = NULL, *e;
	struct xg_surf_sync *free_sync = NULL;
	unsigned long flags;

	mutex_lock(&xg_surf_lock);
	list_for_each_entry(e, &xg_surfobjs, link)
		if (e->obj == obj) {
			spin_lock_irqsave(&xg_surfobj_ht_lock, flags);
			hlist_del_init(&e->obj_hnode);
			spin_unlock_irqrestore(&xg_surfobj_ht_lock, flags);
			list_del(&e->link);
			if (e->sync != NULL) {
				if (--e->sync->refcount == 0) {
					hlist_del(&e->sync->hnode);
					xg_surf_sync_nodes--;
					free_sync = e->sync;
				}
				e->sync = NULL;
			}
			so = e;
			break;
		}
	mutex_unlock(&xg_surf_lock);
	if (free_sync != NULL) {
		unsigned int i;

		for (i = 0; i < XG_SURF_SYNC_SLOTS; i++)
			if (free_sync->slots[i].fence != NULL)
				dma_fence_put(free_sync->slots[i].fence);
		kfree(free_sync);
	}
	if (so == NULL)
		return;
	xg_md_drop(so->md, 1);
	kvfree(so->pa);
	kvfree(so->len);
	kfree(so);
	xg_surf_frees++;
	xg_surf_live--;
}

static const struct drm_i915_gem_object_ops xg_surf_ops = {
	.name = "xg_iosurface",
	.get_pages = xg_surf_get_pages,
	.put_pages = xg_surf_put_pages,
	.release = xg_surf_release,
};

/*
 * DRM_IOCTL_I915_GEM_USERPTR on a file with an announcement for exactly this pointer and size: the object is made of
 * the surface's memory.  -ENOENT when nothing matches (the ioctl goes on to i915 as a plain userptr).
 */
static int
xg_surf_userptr(struct file *filp, void *key, struct drm_i915_gem_userptr *u)
{
	static struct lock_class_key lock_class;
	struct drm_file *file = filp->private_data;
	struct drm_device *dev = file->minor->dev;
	struct xg_ticket *t = NULL, *e;
	struct drm_i915_gem_object *obj;
	struct xg_surfobj *so;
	const u64 t0 = ktime_get_ns();
	unsigned int npages, n = 0;
	u32 handle = 0;
	int err;

	mutex_lock(&xg_surf_lock);
	list_for_each_entry(e, &xg_expects, link)
		if (e->key == key && e->user_ptr == u->user_ptr && e->user_size == u->user_size) {
			list_del(&e->link);
			t = e;
			break;
		}
	mutex_unlock(&xg_surf_lock);
	if (t == NULL)
		return -ENOENT;
	npages = (unsigned int)(t->user_size >> PAGE_SHIFT);
	so = kzalloc(sizeof(*so), GFP_KERNEL);
	if (so != NULL) {
		so->pa = kvcalloc(npages, sizeof(*so->pa), GFP_KERNEL);
		so->len = kvcalloc(npages, sizeof(*so->len), GFP_KERNEL);
	}
	if (so == NULL || so->pa == NULL || so->len == NULL ||
	    xg_md_prepare_ranges(t->md, t->user_size, so->pa, so->len, npages, &n) != 0) {
		if (so != NULL) {
			kvfree(so->pa);
			kvfree(so->len);
			kfree(so);
		}
		xg_md_drop(t->md, 0);
		kfree(t);
		xg_surf_fail++;
		return -ENOENT;	/* a plain userptr after all */
	}
	so->md = t->md;
	so->n = n;
	kfree(t);
	obj = i915_gem_object_alloc();
	if (obj == NULL) {
		xg_md_drop(so->md, 1);
		kvfree(so->pa);
		kvfree(so->len);
		kfree(so);
		xg_surf_fail++;
		return -ENOMEM;
	}
	drm_gem_private_object_init(dev, &obj->base, npages << PAGE_SHIFT);
	i915_gem_object_init(obj, &xg_surf_ops, &lock_class, I915_BO_ALLOC_USER);
	obj->mem_flags = 0;	/* no struct pages: nothing maps, kmaps or clflushes it */
	obj->read_domains = I915_GEM_DOMAIN_CPU | I915_GEM_DOMAIN_GTT;
	obj->write_domain = 0;
	i915_gem_object_set_cache_coherency(obj, I915_CACHE_LLC);	/* as a userptr: the CPU's pages, snooped */
	if (u->flags & I915_USERPTR_READ_ONLY)
		i915_gem_object_set_readonly(obj);
	so->obj = obj;
	INIT_HLIST_NODE(&so->obj_hnode);
	mutex_lock(&xg_surf_lock);
	so->sync = xg_surf_sync_get_locked(so->md);
	if (so->sync != NULL) {
		unsigned long flags;

		spin_lock_irqsave(&xg_surfobj_ht_lock, flags);
		hlist_add_head(&so->obj_hnode, &xg_surfobj_ht[xg_ptr_bucket(obj)]);
		spin_unlock_irqrestore(&xg_surfobj_ht_lock, flags);
	}
	list_add_tail(&so->link, &xg_surfobjs);
	mutex_unlock(&xg_surf_lock);
	xg_surf_live++;
	err = drm_gem_handle_create(file, &obj->base, &handle);
	i915_gem_object_put(obj);	/* the handle holds it now; on error this frees it (xg_surf_release) */
	if (err) {
		xg_surf_fail++;
		return err;
	}
	u->handle = handle;
	xg_surf_imports++;
	xg_surf_pages += npages;
	xg_surf_ranges += n;
	xg_surf_ns += ktime_get_ns() - t0;
	return 0;
}

/* a closing file's announcements go with it */
static void
xg_surf_close(void *key)
{
	struct xg_ticket *e, *et;
	LIST_HEAD(gone);

	mutex_lock(&xg_surf_lock);
	list_for_each_entry_safe(e, et, &xg_expects, link)
		if (e->key == key)
			list_move(&e->link, &gone);
	mutex_unlock(&xg_surf_lock);
	xg_surf_drop_list(&gone);
}

/* the PCI identity libdrm reads on the BSDs and Darwin to enumerate devices (drmParsePciBusInfo) */
static int
xg_pciinfo(struct file *filp, struct drm_pciinfo *pi)
{
	struct drm_file *priv = filp->private_data;
	struct pci_dev *pdev = to_pci_dev(priv->minor->dev->dev);

	pi->domain = pci_domain_nr(pdev->bus);
	pi->bus = pdev->bus->number;
	pi->dev = PCI_SLOT(pdev->devfn);
	pi->func = PCI_FUNC(pdev->devfn);
	pi->vendor_id = pdev->vendor;
	pi->device_id = pdev->device;
	pi->subvendor_id = pdev->subsystem_vendor;
	pi->subdevice_id = pdev->subsystem_device;
	pi->revision_id = pdev->revision;
	return 0;
}

static int
xg_map_ioctl(void *lfile, void *key, unsigned long cmd, void *data)
{
	int err;

	if (cmd == XG_DRM_IOCTL_MMAP)
		err = xg_map_mmap(lfile, key, data);
	else if (cmd == XG_DRM_IOCTL_MUNMAP)
		err = xg_map_munmap(key, data);
	else if (cmd == DRM_IOCTL_GET_PCIINFO)
		err = xg_pciinfo(lfile, data);
	else if (cmd == XG_DRM_IOCTL_BO_SCANOUT)
		err = xg_scan_add(lfile, key, data);
	else if (cmd == XG_DRM_IOCTL_BO_UNSCANOUT)
		err = xg_scan_del(key, data);
	else if (cmd == XG_DRM_IOCTL_SURF_EXPECT)
		err = xg_surf_expect(key, data);	/* §37.17 */
	else if (cmd == DRM_IOCTL_I915_GEM_USERPTR) {	/* §37.17: an announced IOSurface, else i915's own */
		if (list_empty(&xg_expects))
			return ENOTTY;
		err = xg_surf_userptr(lfile, key, data);
		if (err == -ENOENT)
			return ENOTTY;
	}
	else if (cmd == XG_DRM_IOCTL_BO_EXPORT_FENCE || cmd == XG_DRM_IOCTL_BO_IMPORT_FENCE)
		err = xg_drm_bo_fence(((struct file *)lfile)->private_data, cmd == XG_DRM_IOCTL_BO_EXPORT_FENCE, data);
	else
		return ENOTTY;	/* not ours: the drm ioctl path gets it */
	return -err;		/* the shim speaks FreeBSD errno */
}

static void
xg_map_close(void *key)
{
	struct xg_map *m, *t;
	LIST_HEAD(dead);

	mutex_lock(&xg_maps_lock);
	list_for_each_entry_safe(m, t, &xg_maps, link)
		if (m->key == key)
			list_move(&m->link, &dead);
	mutex_unlock(&xg_maps_lock);
	list_for_each_entry_safe(m, t, &dead, link)
		xg_map_free(m);
	xg_surf_close(key);	/* §37.17 */
	{	/* §37.14: the file's scanout pins go with it */
		struct xg_scan *e, *et;
		LIST_HEAD(gone);

		mutex_lock(&xg_scans_lock);
		list_for_each_entry_safe(e, et, &xg_scans, link)
			if (e->key == key)
				list_move(&e->link, &gone);
		mutex_unlock(&xg_scans_lock);
		list_for_each_entry_safe(e, et, &gone, link)
			xg_scan_free(e);
	}
}

/* Fast O(1) predicate for eb_move_to_gpu() to filter IOSurface objects */
bool
xg_is_surf_obj(const struct drm_i915_gem_object *obj)
{
	return obj != NULL && obj->ops == &xg_surf_ops;
}

/*
 * Kernel-level cross-process IOSurface implicit GPU fencing (v2: cycle-free + zero HW semaphore):
 * Called ONCE per execbuffer from eb_move_to_gpu() with all touched xg_surfobj objects.
 * 1. Resolves each obj -> shared xg_surf_sync (keyed by IOSurface's unique IOMemoryDescriptor *).
 * 2. Under a single total-order mutex xg_surf_exec_lock (< 2 us, pure pointer ops):
 *    - Phase A: collects all unsignaled fences from OTHER contexts across all touched surfaces,
 *               deduplicated by fence pointer (and keeping only the latest fence per context).
 *    - Phase B: publishes this execbuf's completion fence (sig) onto all touched surfaces.
 *    Because Phase A + B are atomic across the whole execbuf, concurrent multi-surface execbufs
 *    form a strict total-order DAG (AB-BA cycles are mathematically impossible).
 * 3. Outside all locks, attaches pure software submission-gate dependencies via
 *    i915_sw_fence_await_dma_fence(&rq->submit, dep, 200ms, I915_FENCE_GFP) and marks
 *    I915_SCHED_HAS_EXTERNAL_CHAIN so NO hardware MI_SEMAPHORE_WAIT is ever emitted onto rcs0.
 * gpu-kernel-core15: the arrays are carved from one block sized from the surfaces of this execbuffer (the old 2 KB
 * stack block when it fits, else one allocation before the lock), so no surface, dependency or replaced fence is
 * ever skipped: core14 kept at most 64 surfaces, 64 deps and 128 drops, and a full drops[] kept the OLDER fence of
 * a context as the dep.
 * Bounds: syncs <= n; deps <= n * SLOTS (one per visited slot); drops <= n * SLOTS (phase A: one per visited slot,
 * a signaled slot or a replaced older dep) + n (phase B).  Evicting the oldest live slot in phase B stays safe:
 * this execbuffer's fence sig was just made to wait for that slot's fence (phase A), so waiting for sig covers it.
 */
int
xg_surf_sync_exec_eb(struct drm_i915_gem_object **objs, unsigned int count,
    struct i915_request *rq, struct dma_fence *sig)
{
	void *stack[XG_SURF_SYNC_MAX_EB + XG_SURF_SYNC_MAX_DEPS + XG_SURF_SYNC_MAX_DROPS], *heap = NULL, **blk = stack;
	const size_t per = 2 + 2 * XG_SURF_SYNC_SLOTS;	/* pointers per surface: sync, SLOTS deps, SLOTS + 1 drops */
	struct xg_surf_sync **syncs;
	struct dma_fence **deps, **drops;
	unsigned int n_syncs = 0, n_deps = 0, n_drops = 0, i, j, k;
	unsigned long flags;
	int err = 0;

	if (!READ_ONCE(xg_surf_sync_on) || objs == NULL || count == 0 || rq == NULL)
		return 0;
	if (count * per > ARRAY_SIZE(stack)) {
		heap = kvmalloc_array(count, sizeof(void *) * per, I915_FENCE_GFP);
		if (heap == NULL)
			return -ENOMEM;
		blk = heap;
		atomic64_inc(&xg_surf_sync_big);
	}
	syncs = (struct xg_surf_sync **)blk;
	deps = (struct dma_fence **)(blk + count);
	drops = deps + (size_t)count * XG_SURF_SYNC_SLOTS;

	/* Step 1: resolve unique xg_surf_sync nodes under short leaf spinlock */
	spin_lock_irqsave(&xg_surfobj_ht_lock, flags);
	for (i = 0; i < count; i++) {
		struct drm_i915_gem_object *obj = objs[i];
		struct xg_surfobj *so;
		struct xg_surf_sync *sync = NULL;

		if (obj == NULL || obj->ops != &xg_surf_ops)
			continue;
		hlist_for_each_entry(so, &xg_surfobj_ht[xg_ptr_bucket(obj)], obj_hnode) {
			if (so->obj == obj) {
				sync = so->sync;
				break;
			}
		}
		if (sync != NULL)
			syncs[n_syncs++] = sync;
	}
	spin_unlock_irqrestore(&xg_surfobj_ht_lock, flags);
	/* de-duplicate outside the irq-off lock (core15: n can be hundreds); the execbuffer holds the objects, so their
	 * xg_surfobj and its sync node (refcounted per surfobj) live until it is done */
	for (i = 0, k = 0; i < n_syncs; i++) {
		for (j = 0; j < k; j++)
			if (syncs[j] == syncs[i])
				break;
		if (j == k)
			syncs[k++] = syncs[i];
	}
	n_syncs = k;
	if (n_syncs == 0) {
		kvfree(heap);
		return 0;
	}

	atomic64_add(n_syncs, &xg_surf_sync_execs);

	/* Step 2: total-order atomic snapshot of deps + publish of sig */
	mutex_lock(&xg_surf_exec_lock);
	/* Phase A: gather cross-context unsignaled fences across all touched surfaces */
	for (i = 0; i < n_syncs; i++) {
		struct xg_surf_sync *s = syncs[i];

		for (j = 0; j < XG_SURF_SYNC_SLOTS; j++) {
			struct dma_fence *f = s->slots[j].fence;

			if (f == NULL)
				continue;
			if (test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &f->flags)) {
				drops[n_drops++] = f;
				s->slots[j].fence = NULL;
				s->slots[j].ctx = 0;
				s->slots[j].stamp = 0;
				atomic64_inc(&xg_surf_sync_signaled);
				continue;
			}
			if (s->slots[j].ctx == rq->fence.context) {
				atomic64_inc(&xg_surf_sync_same);
				continue;
			}
			/* Deduplicate by context: keep only the latest fence per producer context */
			for (k = 0; k < n_deps; k++) {
				if (deps[k] == f)
					break;
				if (deps[k]->context == f->context) {
					if (dma_fence_is_later(f, deps[k])) {
						drops[n_drops++] = deps[k];
						deps[k] = dma_fence_get(f);
					}
					break;
				}
			}
			if (k == n_deps)
				deps[n_deps++] = dma_fence_get(f);
		}
	}
	/* Phase B: publish sig onto all touched surfaces */
	if (sig != NULL) {
		for (i = 0; i < n_syncs; i++) {
			struct xg_surf_sync *s = syncs[i];
			int slot = -1, empty = -1, oldest = 0;
			u64 min_stamp = ~0ull;

			for (j = 0; j < XG_SURF_SYNC_SLOTS; j++) {
				struct dma_fence *f = s->slots[j].fence;

				if (f != NULL && s->slots[j].ctx == sig->context) {
					slot = (int)j;
					break;
				}
				if (f == NULL && empty < 0)
					empty = (int)j;
				else if (f != NULL && s->slots[j].stamp < min_stamp) {
					min_stamp = s->slots[j].stamp;
					oldest = (int)j;
				}
			}
			if (slot < 0)
				slot = empty >= 0 ? empty : oldest;
			if (s->slots[slot].fence != sig) {
				if (s->slots[slot].fence != NULL)
					drops[n_drops++] = s->slots[slot].fence;
				s->slots[slot].fence = dma_fence_get(sig);
				s->slots[slot].ctx = sig->context;
				s->slots[slot].stamp = ++s->next_stamp;
			}
		}
	}
	mutex_unlock(&xg_surf_exec_lock);

	/* Step 3: drop stale/replaced fences and attach pure sw_fence waits outside all locks */
	for (i = 0; i < n_drops; i++)
		dma_fence_put(drops[i]);

	for (i = 0; i < n_deps; i++) {
		if (err == 0) {
			if (dma_fence_is_signaled(deps[i])) {
				atomic64_inc(&xg_surf_sync_signaled);
			} else {
				int r;

				rq->sched.flags |= I915_SCHED_HAS_EXTERNAL_CHAIN;
				r = i915_sw_fence_await_dma_fence(&rq->submit, deps[i],
				    msecs_to_jiffies(XG_SURF_SYNC_TIMEOUT_MS), I915_FENCE_GFP);
				if (r > 0)
					atomic64_inc(&xg_surf_sync_waits);
				else if (r == 0)
					atomic64_inc(&xg_surf_sync_signaled);
				else {
					atomic64_inc(&xg_surf_sync_errs);
					err = r;
				}
			}
		}
		dma_fence_put(deps[i]);
	}
	kvfree(heap);
	return err;
}

void
xg_i915_map_init(void)
{
	unsigned int i;

	spin_lock_init(&xg_surfobj_ht_lock);
	for (i = 0; i < XG_SURF_SYNC_BUCKETS; i++) {
		INIT_HLIST_HEAD(&xg_surf_sync_ht[i]);
		INIT_HLIST_HEAD(&xg_surfobj_ht[i]);
	}
	xg_fd_map_close = xg_map_close;
	xg_fd_map_ioctl = xg_map_ioctl;
}
