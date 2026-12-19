/*
 * gpu-kernel-core18: how many pages the core17 shmem pool keeps at each tick of its thread call (fbsd/xg_vm.c,
 * xg_vm_pool_drain).  Pure (no kernel calls), so tools/poolsim.c tests the same code in userspace.
 *
 * policy 0 = core17: keep everything until the pool has seen no put or take for XG_VM_POOL_IDLE, then drop it all.
 *            On a live desktop the GPU never pauses for 1 s, so the pool stayed at its cap (126 of 128 MB) for good.
 * policy 1 = core18:
 *   - pressure: kern.memorystatus_vm_pressure_level (the level Activity Monitor shows; 1 normal, 2 warn,
 *     4 critical) at warn or above drops the whole pool and starts a cooldown of XG_VM_POOL_COOL, during which
 *     the pool keeps nothing (and xg_vm_pool_put refuses runs).
 *   - low watermark: pages that stayed in the pool for a whole tick were not needed; low is the smallest pool size
 *     since the last tick (takes lower it, puts do not raise it), so the pool gives back low pages and keeps the
 *     rest.  An idle pool (no takes) has low = npages and drains completely, which replaces core17's idle rule.
 */
#ifndef XG_VM_POOL_H
#define XG_VM_POOL_H

#define	XG_VM_POOL_IDLE	1000000000ull	/* ns: tick period, and core17's idle time */
#define	XG_VM_POOL_COOL	30000000000ull	/* ns: no pooling after memory pressure was seen */
#define	XG_VM_POOL_WARN	2		/* DISPATCH_MEMORYPRESSURE_WARN */

struct xg_vm_pool_tick {
	unsigned long		npages;		/* pool size now */
	unsigned long		low;		/* smallest pool size since the last tick */
	unsigned long long	idle;		/* ns since the last put or take */
	int			level;		/* memorystatus pressure level, <= 0 if the read failed (= normal) */
	int			pool_mb;	/* debug.xegfx_shmem_pool */
	int			policy;		/* debug.xegfx_shmem_pool_policy */
};

/* pages to keep; may set *cool_until (ns, mach_absolute_time) */
static inline unsigned long
xg_vm_pool_keep(const struct xg_vm_pool_tick *t, unsigned long long now, unsigned long long *cool_until)
{
	if (t->pool_mb <= 0)
		return (0);
	if (t->policy == 0)
		return (t->idle < XG_VM_POOL_IDLE ? t->npages : 0);
	if (t->level >= XG_VM_POOL_WARN) {
		*cool_until = now + XG_VM_POOL_COOL;
		return (0);
	}
	if (now < *cool_until)
		return (0);
	return (t->low < t->npages ? t->npages - t->low : 0);
}

/* xg_vm_pool_put: may a freed run enter the pool now (the cap is checked separately)? */
static inline int
xg_vm_pool_open(int policy, unsigned long long now, unsigned long long cool_until)
{
	return (policy == 0 || now >= cool_until);
}

#endif
