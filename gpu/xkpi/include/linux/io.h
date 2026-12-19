/*
 * §37.15 diagnostics (native-display docs/37-RENDER-COMPRESSION.md): LinuxKPI's linux/io.h, with readl and readq
 * recorded per CPU while they are in flight.  A register read the GPU never completes stalls the CPU so that it does
 * not even take the debugger's NMI (the 11-03 hangs: one CPU never answered); the irq-off watchdog (xg_kext.cpp)
 * prints every CPU's read still in flight, as an offset into i915's MMIO window.
 */
#include_next <linux/io.h>

#ifndef XG_OVERLAY_LINUX_IO_H
#define XG_OVERLAY_LINUX_IO_H

void xg_mmio_begin(const volatile void *addr);
void xg_mmio_end(void);

static inline uint32_t
xg_readl(const volatile void *addr)
{
	uint32_t v;

	xg_mmio_begin(addr);
	v = (readl)(addr);
	xg_mmio_end();
	return (v);
}

static inline uint64_t
xg_readq(const volatile void *addr)
{
	uint64_t v;

	xg_mmio_begin(addr);
	v = (readq)(addr);
	xg_mmio_end();
	return (v);
}

#undef readl
#define	readl(addr)	xg_readl(addr)
#undef readq
#define	readq(addr)	xg_readq(addr)

#endif
