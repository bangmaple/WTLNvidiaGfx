/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include "../nvrm_off.h"
#ifdef NMX_ACCEL
// NMXAccel: this accelerator built for the AMD and Intel GPUs that NMXGPU drives (see nmx_accel_names.h)
#include "nmx_accel_names.h"
#include "xegfx_accel_names.h"
#endif
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>   // registerPrioritySleepWakeInterest (§37.13)
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#ifdef NMX_XEGFX
#include <IOKit/graphics/IOFramebuffer.h>   // the boot framebuffer's aperture and mode
#endif
#include <pexpert/pexpert.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include "IOAccelerator.h"
#include "IOGraphicsAccelerator2.h"
#include "IOAccelEventMachineFast2.h"
#include "IOAccelLegacyDisplayMachine.h"
#include "IOAccelTask.h"
#include "IOAccelMemoryMap.h"
#include "../nvrm_gpuva_abi.h"
class NVMemoryMap;
static unsigned long long nvAccelGpuVaAlloc(IOAccelMemoryMap *map,
                                           unsigned long long len, unsigned long long align);
static void               nvAccelGpuVaFree(IOAccelMemoryMap *map);
static bool               nvAccelFlipTo(IOAccelResource2 *res);
static bool               nvAccelCopyToScanout(IOAccelResource2 *res);
void                      nvAccelSwapProbe(IOAccelResource2 *a1, IOAccelResource2 *a2);
bool                      nvAccelResHasContent(IOAccelResource2 *res);
#ifdef NMX_XEGFX
bool nvAccelXeSwapCopy(IOAccelResource2 *source);
#endif
static void               nvAccelWriteStamp(int index, unsigned int value);
#ifdef NMX_ACCEL
#define NV_LOG_TAG "NMXAccel: "
#else
#define NV_LOG_TAG "NVAccel: "
#endif
#define ALOG(fmt, ...) do { kprintf(NV_LOG_TAG fmt "\n", ##__VA_ARGS__); IOLog(NV_LOG_TAG fmt "\n", ##__VA_ARGS__); } while (0)
// X8: per-resource lines (7 per new surface, ~350/s during 4K video): the first 64 of each, then every 1024th
#define ALOG_RL(fmt, ...) do { static volatile SInt32 _n; const SInt32 _k = OSIncrementAtomic(&_n); \
    if (_k < 64 || (_k & 1023) == 0) ALOG(fmt " [%d]", ##__VA_ARGS__, (int)_k + 1); } while (0)
#include <libkern/c++/OSSymbol.h>
#include "nvrm_vram_abi.h"
#include <IOKit/IODeviceMemory.h>
#include "tahoe_fwd.h"   // macOS 26: inherited slots Apple no longer exports, forwarded through its vtables
#include "nvaccel_stubs.h"
#include "nvkms-kapi.h"
#include <sys/sysctl.h>
#include <libkern/OSAtomic.h>
extern "C" {   // kern/thread_call.h and kern/clock.h clash with the family headers here, so the KPIs are declared by hand
struct thread_call *thread_call_allocate(void (*func)(void *, void *), void *param0);
int thread_call_enter_delayed(struct thread_call *call, uint64_t deadline);
void clock_interval_to_deadline(uint32_t interval, uint32_t scale_factor, uint64_t *result);
uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
void proc_selfname(char *buf, int size);
// M4a: a real kernel thread (kern/thread.h is reachable here; only thread_call.h clashes).  The boot sequence
// waits on the display stack with IOSleep, which a one-shot thread_call cannot do.
}
static volatile SInt64 gCntVmAlloc, gCntVmAllocBytes, gCntVmDealloc, gCntVmDeallocBytes, gCntVmRefused,
                       gCntResNew, gCntResFree, gCntMapCommit, gCntMapRelease, gCntMapFree;
static volatile uint32_t *gDispMmio = nullptr;   // BAR0 display registers, mapped in start() for the vblank wait
static uint64_t gDispMmioLen = 0;                 // X3f: its length (the GGTT PTEs at BAR0 + 8 MiB are read only if mapped)
// X3g (extdisp-extend, hardware 12-15 21:27): CPU writes through the KAPI scanout's kernel mapping stay in the CPU cache
// (the core requests WC; why the mapping still behaves write-back is not established), and the display reads the buffer
// through uncached GGTT PTEs without snooping.  X3f read back dst == src at every row while the DELL showed only the top
// ~34 rows (the lines that had been evicted).  Every CPU copy into an XeGfx KMS/external scanout is now written back
// with clflush + mfence.
// Boot-arg xegfxx3noflush=1 skips it (A/B).
static SInt64 gCntIopFlush, gIopFlushLastUs, gIopFlushMaxUs, gCntX3SurfWrites;
static void nvXeFlushRange(const volatile void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63;
    const uintptr_t e = (uintptr_t)p + n;
    __asm__ volatile("mfence" ::: "memory");
    for (; a < e; a += 64) __asm__ volatile("clflush (%0)" :: "r"(a) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}
// X3h: off by default -- 0.1.8 proved the flush (6.9 ms a frame) is not what blanks the DELL; boot-arg xegfxx3flush=1 turns
// it back on (xegfxx3noflush is still accepted and wins).
static bool nvXeFlushOff(void)
{
    static int v = -1;
    if (v < 0) {
        int x = 0, y = 0;
        const bool no = PE_parse_boot_argn("xegfxx3noflush", &x, sizeof x) && x;
        const bool yes = PE_parse_boot_argn("xegfxx3flush", &y, sizeof y) && y;
        v = (no || !yes) ? 1 : 0;
    }
    return v == 1;
}
// §37.15 (native-display docs/37-RENDER-COMPRESSION.md): every display register read here is recorded on the core's
// per-CPU watchdog slot while it is in flight ("xgMmioHooks"), so the core's irq-off panic report names a CPU stuck in
// one of our reads (a read the display never completes stalls the CPU even for an NMI).  Until the hooks are fetched
// (the first flip) reads go unrecorded.
typedef void (*NVXeMmioBegin)(const volatile void *addr, int who);
typedef void (*NVXeMmioEnd)(void);
static NVXeMmioBegin gXeMmioBegin;
static NVXeMmioEnd gXeMmioEnd;
static inline uint32_t nvXeRd(uint32_t off)
{
    const volatile uint32_t *a = &gDispMmio[off / 4];
    const NVXeMmioBegin b = gXeMmioBegin; const NVXeMmioEnd e = gXeMmioEnd;
    if (b && e) { b(a, 2); const uint32_t v = *a; e(); return v; }
    return *a;
}
static void nvaccelInstallSysctl(void);
#ifdef NMX_XEGFX
extern SInt64 gCntPipeInit;
static void nvXeTraceStart(void);
#endif
static int gNvAccelArmed = 0;
static SInt64 gCntIopFlipHome, gCntIopLate;
// 1 once the headless check restored the plugin name without arming (no NVIDIA display head). The Metal plugin reads it:
// a headless GPU hands frames to another GPU's WindowServer through system memory, so IOSurfaces must be copied out.
static int gNvHeadless = 0;
#ifdef NMX_ACCEL
SYSCTL_INT(_debug, OID_AUTO, nmxaccel_headless, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gNvHeadless, 0,
           "1 = AMD/Intel Metal device for apps; frames are copied to the framebuffer WindowServer draws");
#else
SYSCTL_INT(_debug, OID_AUTO, nvaccel_headless, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gNvHeadless, 0,
           "1 = no NVIDIA display: Metal device for apps only, WindowServer on the GPU that owns the display");
#endif
// 4 NVIDIA heads (nvfbheads=4) + 1 for an Intel built-in panel (NMIntelFB, IOFBDependentIndex 4): WindowServer composites
// that panel on the NVIDIA card and the display-pipe copy path below writes each frame into the Intel scan-out surface.
static const unsigned kNvMaxFB = 7;   // X3 (extdisp-extend): head 5 = XeGfxDisplay's external XeGfxExtFramebuffer; X4: head 6 = the second
static const unsigned kNvCfgMaxFB = 5; // what populateAccelConfig has always told the family (unchanged by X3)
static const unsigned kNvExtHead = 5;  // X3: the external display's head (only the XeGfx build ever fills it)
static const unsigned kNvExtHead2 = 6; // X4 (NVRAM xegfx-disp-ext=3): the second external display (IOFBDependentIndex 2, pipe C)
static inline bool nvIsExtHead(unsigned h) { return h == kNvExtHead || h == kNvExtHead2; }
static inline uint32_t nvExtSurfReg(unsigned h) { return h == kNvExtHead2 ? 0x7219cu : 0x7119cu; }   // PLANE_SURF_1_B / _C
static unsigned gNvHeadsPublished = 0, gNvHeadsRegistered = 0;
static volatile SInt32 gNvPipesMade = 0;   // §32.20: display pipes made by newDisplayPipe (ours and the family's)
static unsigned gNvHeadsPiped = 0;
// The Intel built-in panel (head 4) joins only when this is 1. Off by default while the path is proven: a write at run
// time (then debug.xegfxaccelfb=3 and a WindowServer restart) can be undone by a reboot, so a hang never needs hands
// (the first virtual-panel test froze the machine at boot and needed a power cycle).
#ifdef NMX_XEGFX
static int gNvIgpu = 1;   // over XeGfx the Intel panel (NMIntelFB, head 4) is the only display this GPU has
#else
static int gNvIgpu = 0;
#endif
SYSCTL_INT(_debug, OID_AUTO, nvaccel_igpu, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gNvIgpu, 0,
           "1 = give an Intel built-in panel (NMIntelFB, head 4) a display pipe on this accelerator");
#ifdef NMX_XEGFX
// --- M4a: boot-armed auto-configuration (docs/19-M4A-ACCEL.md) ---------------------------------------
// gBootArmState: 0 idle, 1 a sequence is running, 2 ready, 3 failed.  gBootArmSteps: 1 igpu, 2 fb=1, 4 head
// registered, 8 fb=3, 16 pipe, 32 iop, 64 flip, 128 the AGDC request was left behind.  gBootArmReason: 1 boot
// argument, 2 IOResources property, 3 provider property, 4 debug.xegfxaccel_boot=1.
static int gBootArmState = 0;
static int gBootArmSteps = 0;
static int gBootArmReason = 0;
static int gBootArmDelayMs = 3000;      // AGDC and the display machine have their own early MMIO work to finish first
static int gBootArmHeadWaitMs = 30000;  // a panel that has not published in 30 s does not come up this boot
static int gBootArmPipeWaitMs = 25000;  // the family's sweep and the first mode change can be slow at boot
static int gBootArmBudgetMs = 90000;    // hard cap for the whole sequence, whatever the individual waits say
// --- M3d: the adapter <-> accelerator present contract (docs/20-M3D-ACCEL.md) ---------------------------------
// The KMS adapter (XeGfxDisplay.kext, XeGfxFramebuffer) owns the mode and the scanout allocation, but the plane
// registers are this accelerator's: core's KAPI keeps .flip == NULL (M3c), and xg_i915_flip.c's own header says
// "The accelerator (XeGfxAccel) writes PLANE_SURF_1_A itself; this file only owns the GGTT side".  So the M3d
// interface is two directions, both through callPlatformFunction:
//   A) accelerator -> framebuffer  "xgGetScanoutInfo"  (p1 = struct XeGfxScanoutInfo *): the adapter's KAPI
//      scanout block.  askFramebufferForScanout() imports it as the display-pipe resource, so the first composited
//      frame is a zero-copy flip of the adapter's own memory (docs/12 S4 item 4).  NotReady = the adapter has no
//      scanout yet: the pipe stays without a resource instead of being pointed at the boot aperture.
//   B) framebuffer -> accelerator  "xgFlipPresent" (p1 = struct XeGfxPresent *), "xgVblankCount" (p1 = uint64_t
//      *count, p2 = uint64_t *ns), "xgVblankTime" (p1 = uint64_t *ns, p2 = uint64_t *count), "xgGetPresentInfo"
//      (p1 = struct XeGfxPresentInfo *), "xgCursorImage" (p1 = struct XeGfxCursorImage *, validate only).
//      The adapter finds this object by the XeGfxAccelPresent property it publishes (see nvXePublishPresentAPI).
// Every struct below is a fixed 64-bit layout whose first two words are version and size, and both sides check
// them, so the ABI cannot drift silently.  Nothing here writes a display register unless the adapter calls
// xgFlipPresent, and that call returns kIOReturnNotReady until the adapter has published XeGfxFbReady.
#define NVXE_ABI_VERSION 2u
#define NVXE_FORMAT_XRGB8888 0x42475241u   // the adapter's format word ('ARGB' in the FB's byte order)
struct XeGfxScanoutInfo {                  // A: 80 bytes, version 2
    unsigned int version;                  // NVXE_ABI_VERSION
    unsigned int size;                     // sizeof (80)
    unsigned long long phys;               // host physical of the KAPI scanout (< 4 GiB)
    unsigned long long kva;                // kernel mapping of the same block (0 if none)
    unsigned int pitch;                    // bytes per row, 256-byte aligned by the KAPI allocator
    unsigned int width, height;            // active raster
    unsigned int format;                   // NVXE_FORMAT_XRGB8888
    unsigned int head;                     // 4 (this accelerator's panel head)
    unsigned int flags;                    // NVXE_SCANOUT_* below
    unsigned int activeScanout;            // adapter's index (0 when it has one scanout)
    unsigned int scanoutCount;             // how many scanouts the adapter has handed out
    unsigned long long vblankCount;        // adapter's own count (informational; accel answers xgVblankCount)
    unsigned long long vblankNs;           // adapter's own timestamp, ns
    unsigned int ggtt;                     // low 32 bits of the core GGTT offset of this block (0 = unknown)
    unsigned int reserved;
};
#define NVXE_SCANOUT_READY 0x1u            // allocated backing importable; plane writes use FbReady
#define NVXE_SCANOUT_GGTT  0x2u            // the ggtt word is usable (the adapter spells this bit ZEROCOPY); the accelerator only checks bit 0
struct XeGfxPresent {                      // B: 80 bytes, version 1|2 (identical layout; the adapter sends 2 since 2026-10-28, 1 stays accepted)
    unsigned int version;                  // 1 or NVXE_ABI_VERSION (2)
    unsigned int size;                     // sizeof (80)
    unsigned long long phys;               // frame physical (< 4 GiB) unless ggtt != 0
    unsigned long long kva;                // frame CPU mapping (informational; never read here)
    unsigned int ggtt;                     // GGTT offset of the frame (preferred: no PTE write), 0 = map phys
    unsigned int pitch, width, height;     // bytes per row (>= 4*width, 4-aligned) and raster
    unsigned int format;                   // NVXE_FORMAT_XRGB8888
    unsigned int head;                     // 4 (0 is accepted as 4: adapter header says "4 (0 => 4)")
    unsigned int regionX, regionY, regionW, regionH;  // 0 width/height = the whole frame
    unsigned long long flipCount;          // the adapter's sequence number (informational)
    unsigned int flags;                    // NVXE_PRESENT_* in, NVXE_PRESENT_RESULT_* out
    unsigned int reserved;
};
#define NVXE_PRESENT_WAIT_LATCH   0x1u     // (in) wait for the panel to latch; flags==0 also waits (default)
#define NVXE_PRESENT_NO_WAIT      0x2u     // (in) write and return immediately (interrupt-safe, no IOSleep); for version-1 requests bit 0 also means no-wait (the adapter's spelling)
#define NVXE_PRESENT_DONE         0x4u     // (out) PLANE_SURF_1_A now points at this frame
#define NVXE_PRESENT_LATCHED      0x8u     // (out) the panel latched it at a vblank
#define NVXE_PRESENT_LATCH_TIMEOUT 0x10u   // (out) written but no vblank was seen: the previous frame was put back
struct XeGfxPresentInfo {                  // B: 72 bytes, version 2 (diagnostics only)
    unsigned int version;
    unsigned int size;
    unsigned long long phys;               // last frame this accelerator programmed
    unsigned long long flipCount;          // how many presents this accelerator has programmed
    unsigned long long vblankCount;
    unsigned long long vblankNs;
    unsigned int pitch, width, height, format, head;
    unsigned int flags;                    // NVXE_PRESENT_RESULT_* plus NVXE_PRESENT_INFO_* below
    unsigned int planeSurfGgtt;            // live read-back of PLANE_SURF_1_A
    unsigned int reserved;
};
#define NVXE_PRESENT_INFO_READY 0x100u     // the present gate is open (adapter FB known and ready)
#define NVXE_PRESENT_INFO_BUSY  0x200u     // the K9b deferred flip worker is queued or in flight
struct XeGfxCursorImage {                  // B: 56 bytes, version 2 (skeleton: validated, never programmed)
    unsigned int version;
    unsigned int size;
    unsigned int width, height, format, flags;
    unsigned long long phys;
    unsigned int ggtt;
    unsigned int pitch;
    unsigned int hotspotX, hotspotY;
    unsigned int reserved;
};
static int gXePresent = 1;                 // debug.xegfxaccel_present: master switch for the B direction
static bool nvXePublishPresentAPI(IOService *fb, const char *why, IOService *accel);
static IOReturn nvXeKmsScanoutInfo(IOService *fb, struct NVRMVramRequest *r);
#endif

extern "C" kern_return_t _start(kmod_info_t *ki, void *d); extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
#if defined(NMX_ACCEL) && defined(NMX_XEGFX)
// the same accelerator over XeGfx (Intel Xe, branch xe): its own bundle id, matched only after XeGfx claims the GPU
extern "C" { KMOD_EXPLICIT_DECL(org.watchthelight.XeGfxAccel, "0.1", _start, _stop) }
#elif defined(NMX_ACCEL)
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.NMXAccel, "0.1", _start, _stop) }
#else
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.NVAccel, "0.1", _start, _stop) }
#endif
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }

class NVEventMachine : public IOAccelEventMachineFast2 {
    OSDeclareDefaultStructors(NVEventMachine)
    NM_TAHOE_FWD(NVEventMachine)
public:
    void writeStamp(int s, vendevtCommandRec *r, unsigned int v) APPLE_KEXT_OVERRIDE {
        (void)r;
        nvAccelWriteStamp(s, v);
    }
    void prepareBarrier(vendevtBarrierRec *b) APPLE_KEXT_OVERRIDE { ALOG("EM prepareBarrier(%p)", b); }
    void completeBarrier(vendevtBarrierRec *b) APPLE_KEXT_OVERRIDE { ALOG("EM completeBarrier(%p)", b); }
    void writeBarrierElement(vendevtBarrierRec *b, int i, unsigned int v) APPLE_KEXT_OVERRIDE { ALOG("EM writeBarrierElement(%p, %d, %u)", b, i, v); }
    bool checkGPUProgress() APPLE_KEXT_OVERRIDE { return true; }
    bool checkChannelProgress(int ch) APPLE_KEXT_OVERRIDE { return true; }
    void *eventTimeout(int stamp) APPLE_KEXT_OVERRIDE { ALOG("EM eventTimeout(%d) — ignored, we do not use family channels", stamp); return nullptr; }
};
OSDefineMetaClassAndStructors(NVEventMachine, IOAccelEventMachineFast2)
static void (*gEnableAccel)(const char *why) = nullptr;
static int gNvScanout = 0;
static int gNvAperture = 0;
static void nvXeJoinerRefresh(const char *why);   // J1, defined with the PLANE_SURF writers
static void nvXeTile4Reread(void);                 // §32.16, the same
static void nvXeE2Hold(unsigned ms, const char *why);   // §37.13, with the E2 state
static SInt64 gCntDmWillChange = 0, gCntDmDidChange = 0, gCntDmDupSleepSkip = 0;
#ifdef NMX_XEGFX
static void nvXeExtPipeCheck(const char *why);   // X6: an external head that came online after the boot arm
#endif
class NVDisplayMachine : public IOAccelLegacyDisplayMachine {
    OSDeclareDefaultStructors(NVDisplayMachine)
    NM_TAHOE_FWD(NVDisplayMachine)
public:
    bool display_mode_will_change(unsigned int fbIndex) APPLE_KEXT_OVERRIDE;
    bool displayModeWillChange() APPLE_KEXT_OVERRIDE { ALOG("DM displayModeWillChange"); nvXeE2Hold(10000, "mode change"); return true; }
    bool displayModeDidChange() APPLE_KEXT_OVERRIDE {
        OSAddAtomic64(1, &gCntDmDidChange);
        ALOG("DM displayModeDidChange -> true");
        nvXeE2Hold(10000, "mode changed");
#ifdef NMX_XEGFX
        nvXeJoinerRefresh("displayModeDidChange");   // a mode change may have joined pipe A with pipe B, or unjoined it
        nvXeTile4Reread();                           // and its setPlane put a linear placeholder on the plane
        nvXeExtPipeCheck("displayModeDidChange");    // X6: a hot-plugged external display needs its pipe
#endif
        if (gEnableAccel) gEnableAccel("displayModeDidChange");
        return true;
    }
};
OSDefineMetaClassAndStructors(NVDisplayMachine, IOAccelLegacyDisplayMachine)
#ifdef NMX_XEGFX
static volatile SInt64 gXeFakePhys = 0x400000000000ll;   // names of system-memory "VRAM", never real addresses
static IORangeAllocator *gXeVa;                          // GPU addresses the family wants; the Intel GPU never uses them
static IOLock *gXeVaLock;
#endif
#define NV_PRIVATE_VA_BASE  0x800000000000ull
#define NV_PRIVATE_VA_SIZE  0x000010000000ull
class NVTask : public IOAccelTask {
    OSDeclareDefaultStructors(NVTask)
    NM_TAHOE_FWD(NVTask)
public:
    IORangeAllocator *fVa = nullptr;
    unsigned fAllocLogged = 0, fPrivate = 0;
    unsigned long long allocate(const IOAccelMemoryMap *map) APPLE_KEXT_OVERRIDE {
        const unsigned long long len = map ? ((IOAccelMemoryMap *)map)->getLength() : 0;
        const unsigned long long align = map ? *(const volatile unsigned long long *)((const unsigned char *)map + 0x80) : 0;
        unsigned long long got = nvAccelGpuVaAlloc((IOAccelMemoryMap *)map, len, align);
        if (!got && fAllocLogged < 12)
            ALOG("NVTask::allocate: RM refused %llu bytes (align %llu) -- no GPU address", len, align);
        return got;
    }
    void deallocate(const IOAccelMemoryMap *map, unsigned long long addr) APPLE_KEXT_OVERRIDE {
        (void)addr;
        nvAccelGpuVaFree((IOAccelMemoryMap *)map);
    }
};
OSDefineMetaClassAndStructors(NVTask, IOAccelTask)
class NVMemoryMap : public IOAccelMemoryMap {
    OSDeclareDefaultStructors(NVMemoryMap)
    NM_TAHOE_FWD(NVMemoryMap)
public:
    IOAccelMemory     *fMem       = nullptr;
    unsigned int       fHVirt     = 0;
    unsigned int       fHRmMemory = 0;
    unsigned long long fGpuVa     = 0;
    unsigned long long fVaLen     = 0;
    bool               fMapped    = false;
    unsigned int fCommits = 0;
    bool init(IOGraphicsAccelerator2 *a, IOAccelTask *t, IOAccelMemory *m,
              unsigned int o) APPLE_KEXT_OVERRIDE {
        if (!IOAccelMemoryMap::init(a, t, m, o)) return false;
        fMem = m;
        if (fMem) fMem->retain();
        return true;
    }
    void free() APPLE_KEXT_OVERRIDE {
        if (fMem) { fMem->release(); fMem = nullptr; }
        IOAccelMemoryMap::free();
    }
    bool commitIntoGPUPageTable() APPLE_KEXT_OVERRIDE;
    void releaseFromGPUPageTable() APPLE_KEXT_OVERRIDE;
    bool updateGPUPageTable() APPLE_KEXT_OVERRIDE { return fMapped; }
};
OSDefineMetaClassAndStructors(NVMemoryMap, IOAccelMemoryMap)

#define NV_CARRIERS 32
class IOAccelNVRMCarrier : public IOService {
    OSDeclareDefaultStructors(IOAccelNVRMCarrier)
};
OSDefineMetaClassAndStructors(IOAccelNVRMCarrier, IOService)

#ifdef NMX_XEGFX
static void nvSurfMark(unsigned int id, bool pending);
static unsigned int nvSurfMarkSeq(unsigned int id, bool pending, unsigned int seq);
static bool nvSurfGpuEnabled(void);
static void nvXeLockWatch(unsigned int id);
static int nvXeLockSeeds(unsigned int id, task_t task, unsigned int *lockSeed, unsigned int *unlockSeed);
static int nvXeLockCounts(unsigned int id, task_t task, unsigned int *roLocks, unsigned int *rwLocks);
static int nvXeDcTest(unsigned int id, task_t task, uint64_t *out, unsigned int n);
static int nvXePoCurrent(unsigned int id, task_t task, void *client);
static unsigned long long nvXePoServiceWait(unsigned int timeoutMs);
static void nvXePoDone(unsigned int id, unsigned int seq, bool ok);
static void nvXePoDetach(unsigned int id, void *client);
static void nvXePoDropClient(void *client);
static void nvXePoBeforeScan(unsigned int id, const char *why);
static void nvSurfLayoutSet(unsigned int id, int tile4);
static unsigned int nvXeTile4Reply(unsigned int id);
static OSObject *gXeAccelObj;   // §37.14: this accelerator (IOGraphicsAccelerator2), for its IOSurface accelerator ID
static IOReturn nvXeCcsRegister(unsigned int sid, unsigned int token, unsigned int mainPitch, unsigned int ccsOff, unsigned int ccsPitch, void *client);
static void nvXeCcsDropClient(void *client);
static IOReturn nvXeSurfTicket(unsigned int id, uint64_t *ticket, uint64_t *size);
static IOReturn nvXeCcsUnregister(unsigned int sid, unsigned int token);
// WindowServer's sandbox lets it open /dev/dri read-only but never ioctl(2) a device node; it may open IOAccel*
// user clients. libdrm sends its ioctls here with the minor of its read-only fd, XeGfx checks the caller opened it.
// Selector 1 (§32.15, native-display docs/32-FRAME-RATE.md) is the Intel path of the plugin's WindowServer surface
// marks (nvmtl_vk_surface_gpu_mark; NVIDIA sends them through NVK's surface escape): (surface ID, pending) -- pending
// at commit, ready once the GPU finished the composite -- so the deferred flip waits for this frame's own composite
// (nvSurfWaitReady) and WindowServer itself never waits.  Surface 0 is the plugin's probe.  Only WindowServer's marks
// are taken, so no other process can hold a flip.
class IOAccelXeGfxDRMClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelXeGfxDRMClient)
    IOLock *fDrmLock = nullptr;
    IOService *fRes = nullptr;
    int fDrmMinors[32];
    int fDrmOwnerPid = 0;
    bool ensureDrmInit() {
        if (!fDrmLock) {
            fDrmLock = IOLockAlloc();
            if (!fDrmLock) return false;
            for (int i = 0; i < 32; i++) fDrmMinors[i] = -1;
            fDrmOwnerPid = 0;
            fRes = nullptr;
        }
        return true;
    }
    void dropRemoteDrmMinors() {
        if (!fDrmLock) return;
        int toClose[32];
        int n = 0;
        int owner = 0;
        IOService *res = nullptr;
        IOLockLock(fDrmLock);
        owner = fDrmOwnerPid;
        res = fRes;
        if (res) res->retain();
        for (int i = 0; i < 32; i++) {
            if (fDrmMinors[i] >= 0) {
                toClose[n++] = fDrmMinors[i];
                fDrmMinors[i] = -1;
            }
        }
        IOLockUnlock(fDrmLock);
        if (!n || !res) {
            if (res) res->release();
            return;
        }
        const OSSymbol *fn = OSSymbol::withCStringNoCopy("xgDrmClose");
        for (int i = 0; i < n; i++) {
            int err = 0;
            res->callPlatformFunction(fn, false, (void *)(uintptr_t)toClose[i], (void *)(uintptr_t)owner, &err, nullptr);
        }
        if (fn) fn->release();
        res->release();
    }
public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type) APPLE_KEXT_OVERRIDE {
        if (!IOUserClient::initWithTask(owningTask, securityToken, type)) return false;
        return ensureDrmInit();
    }
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        if (!IOUserClient::start(provider)) return false;
        return ensureDrmInit();
    }
    void free() APPLE_KEXT_OVERRIDE {
        dropRemoteDrmMinors();
        if (fRes) { fRes->release(); fRes = nullptr; }
        if (fDrmLock) { IOLockFree(fDrmLock); fDrmLock = nullptr; }
        IOUserClient::free();
    }
    IOReturn clientClose() APPLE_KEXT_OVERRIDE { dropRemoteDrmMinors(); nvXePoDropClient(this); nvXeCcsDropClient(this); terminate(); return kIOReturnSuccess; }
    IOReturn externalMethod(uint32_t sel, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
                            OSObject *, void *) APPLE_KEXT_OVERRIDE {
        static IOService *res;
        if (sel == 20) {
            // App-sandbox renderD open: allocates a per-open DRM instance minor without /dev/dri access.
            if (a->scalarInputCount != 0 || a->scalarOutputCount != 2) return kIOReturnBadArgument;
            if (!fDrmLock) return kIOReturnNotReady;
            if (!res) { OSDictionary *m = IOService::serviceMatching("XeGfxResident"); if (m) res = waitForMatchingService(m, 1000ULL * 1000 * 1000); }
            if (!res) return kIOReturnNotAttached;
            int minor = -1, err = EIO;
            const OSSymbol *fn = OSSymbol::withCStringNoCopy("xgDrmOpen");
            IOReturn r = res->callPlatformFunction(fn, false, &minor, &err, nullptr, nullptr);
            if (fn) fn->release();
            if (r == kIOReturnSuccess && err == 0 && minor >= 0) {
                int slot = -1;
                IOLockLock(fDrmLock);
                if (!fRes) { fRes = res; fRes->retain(); }
                if (fDrmOwnerPid == 0) fDrmOwnerPid = proc_selfpid();
                for (int i = 0; i < 32; i++) {
                    if (fDrmMinors[i] < 0) { fDrmMinors[i] = minor; slot = i; break; }
                }
                IOLockUnlock(fDrmLock);
                if (slot < 0) {
                    int cerr = 0;
                    const OSSymbol *cfn = OSSymbol::withCStringNoCopy("xgDrmClose");
                    res->callPlatformFunction(cfn, false, (void *)(uintptr_t)minor, (void *)(uintptr_t)proc_selfpid(), &cerr, nullptr);
                    if (cfn) cfn->release();
                    err = EMFILE;
                    minor = -1;
                }
            }
            a->scalarOutput[0] = (uint64_t)err;
            a->scalarOutput[1] = (minor >= 0) ? (uint64_t)minor : ~0ULL;
            return r;
        }
        if (sel == 21) {
            if (a->scalarInputCount != 1 || a->scalarOutputCount != 1) return kIOReturnBadArgument;
            if (!fDrmLock) return kIOReturnNotReady;
            if (!res) { OSDictionary *m = IOService::serviceMatching("XeGfxResident"); if (m) res = waitForMatchingService(m, 1000ULL * 1000 * 1000); }
            if (!res) return kIOReturnNotAttached;
            int minor = (int)a->scalarInput[0];
            bool owned = false;
            int owner = proc_selfpid();
            IOLockLock(fDrmLock);
            for (int i = 0; i < 32; i++) {
                if (fDrmMinors[i] == minor) { fDrmMinors[i] = -1; owned = true; break; }
            }
            if (fDrmOwnerPid > 0) owner = fDrmOwnerPid;
            IOLockUnlock(fDrmLock);
            if (!owned) { a->scalarOutput[0] = (uint64_t)EBADF; return kIOReturnSuccess; }
            int err = EIO;
            const OSSymbol *fn = OSSymbol::withCStringNoCopy("xgDrmClose");
            IOReturn r = res->callPlatformFunction(fn, false, (void *)(uintptr_t)minor, (void *)(uintptr_t)owner, &err, nullptr);
            if (fn) fn->release();
            a->scalarOutput[0] = (uint64_t)err;
            return r;
        }
        if (sel == 1) {
            if (a->scalarInputCount != 2) return kIOReturnBadArgument;
            if (!nvSurfGpuEnabled()) return kIOReturnUnsupported;
            char nm[32] = { 0 };
            proc_selfname(nm, sizeof nm);
            if (strcmp(nm, "WindowServer")) return kIOReturnNotPermitted;
            if (a->scalarInput[0]) nvSurfMark((unsigned int)a->scalarInput[0], a->scalarInput[1] != 0);
            if (a->scalarInput[0] && a->scalarInput[1] == 1) nvXeLockWatch((unsigned int)a->scalarInput[0]);
            return kIOReturnSuccess;
        }
        // Selector 2 (§32.16): selector 1 plus the layout of what this commit draws into the surface (flags bit 0:
        // Tile4) -- the flip scans the surface with the layout of its newest content.  pending 2 records the layout
        // only (the plugin re-laid the content out; the marks stay as they are).  One output: bit 0 the surface was
        // flipped lately (a scanout surface: the plugin draws it Tile4 from now on), bit 1 Tile4 scanout is on.
        if (sel == 2) {
            if (a->scalarInputCount != 3 || a->scalarOutputCount != 1) return kIOReturnBadArgument;
            if (!nvSurfGpuEnabled()) return kIOReturnUnsupported;
            char nm[32] = { 0 };
            proc_selfname(nm, sizeof nm);
            if (strcmp(nm, "WindowServer")) return kIOReturnNotPermitted;
            const unsigned int id = (unsigned int)a->scalarInput[0];
            if (id) {
                if (a->scalarInput[1]) nvSurfLayoutSet(id, (a->scalarInput[2] & 1) != 0);
                if (a->scalarInput[1] != 2) nvSurfMark(id, a->scalarInput[1] != 0);
                if (a->scalarInput[1] == 1) nvXeLockWatch(id);
            }
            a->scalarOutput[0] = nvXeTile4Reply(id);
            return kIOReturnSuccess;
        }
        // Selector 3 (§36.9, native-display docs/36-APPLE-INTEL-DRIVER.md): the kernel IOSurface's lock and unlock seeds
        // for a surface the caller can see -- how many times it was locked for CPU access.  Read-only, any process: it
        // checks that a user-space IOSurfaceLock reaches IOSurface::lockSurface, which the lock watch counts.
        if (sel == 3) {
            if (a->scalarInputCount != 1 || a->scalarOutputCount != 2) return kIOReturnBadArgument;
            unsigned int ls = 0, us = 0;
            if (!nvXeLockSeeds((unsigned int)a->scalarInput[0], current_task(), &ls, &us)) return kIOReturnNotFound;
            a->scalarOutput[0] = ls; a->scalarOutput[1] = us;
            return kIOReturnSuccess;
        }
        // Selector 14 (screencap-garble-20261221): the CPU locks held on a surface the caller can see right now, read-only
        // and write (IOSurface::lockSurface's counts, the ones nvXePoCurrent reads).  Selector 3's seeds move only on write
        // locks; WindowServer takes a screenshot surface's lock read-only before it draws it.  Read-only, any process.
        // xesnap asks it in WindowServer: a command buffer drawing into a locked surface waits until completed, because
        // the page-off writeback of that surface ("copied out now") runs on the completion thread.
        if (sel == 14) {
            if (a->scalarInputCount != 1 || a->scalarOutputCount != 2) return kIOReturnBadArgument;
            unsigned int ro = 0, rw = 0;
            if (!nvXeLockCounts((unsigned int)a->scalarInput[0], current_task(), &ro, &rw)) return kIOReturnNotFound;
            a->scalarOutput[0] = ro; a->scalarOutput[1] = rw;
            return kIOReturnSuccess;
        }
        // Selector 4 (§36.12): experiment -- attach an observer device cache of ours to a surface the caller can see and
        // make it current (the GPU holds the newest data), so the next CPU lock calls our control function.  Outputs the
        // control calls seen so far for ops 0 (page-off), 2 (wait) and all others.  Never touches WindowServer's surfaces.
        if (sel == 4) {
            if (a->scalarInputCount != 1 || a->scalarOutputCount != 3) return kIOReturnBadArgument;
            if (!nvXeDcTest((unsigned int)a->scalarInput[0], current_task(), a->scalarOutput, 3)) return kIOReturnNotFound;
            return kIOReturnSuccess;
        }
        // Selectors 5-8 (§36.12 page-off, docs/36-APPLE-INTEL-DRIVER.md), WindowServer only.  The plugin keeps a private
        // Tile4 copy of a surface; the surface's own pages stay linear and are brought up to date only when the CPU
        // locks it or the display scans it.  5 (id): the GPU wrote the copy (a device cache of ours is made current);
        // id 0 probes.  6 (timeout ms) -> (id << 32 | seq): the plugin's page-off thread waits for a request, 0 on
        // timeout.  7 (id, seq, ok): that request is done.  8 (id): the copy is gone, our cache is released.
        if (sel >= 5 && sel <= 8) {
            char nm[32] = { 0 };
            proc_selfname(nm, sizeof nm);
            if (strcmp(nm, "WindowServer")) return kIOReturnNotPermitted;
            if (sel == 5) {
                if (a->scalarInputCount != 1) return kIOReturnBadArgument;
                if (!a->scalarInput[0]) return kIOReturnSuccess;
                return nvXePoCurrent((unsigned int)a->scalarInput[0], current_task(), this) ? kIOReturnSuccess : kIOReturnNotFound;
            }
            if (sel == 6) {
                if (a->scalarInputCount != 1 || a->scalarOutputCount != 1) return kIOReturnBadArgument;
                a->scalarOutput[0] = nvXePoServiceWait((unsigned int)a->scalarInput[0]);
                return kIOReturnSuccess;
            }
            if (sel == 7) {
                if (a->scalarInputCount != 3) return kIOReturnBadArgument;
                nvXePoDone((unsigned int)a->scalarInput[0], (unsigned int)a->scalarInput[1], a->scalarInput[2] != 0);
                return kIOReturnSuccess;
            }
            if (a->scalarInputCount != 1) return kIOReturnBadArgument;
            nvXePoDetach((unsigned int)a->scalarInput[0], this);
            return kIOReturnSuccess;
        }
        // Selectors 9 and 10 (§37.14, docs/37-RENDER-COMPRESSION.md), WindowServer only: 9 (surface ID, token, main pitch,
        // CCS offset, CCS pitch) registers the plugin's compressed image of a scanout surface -- the token is the core's
        // BO_SCANOUT ioctl's for the image's GEM object; unsupported while compressed scanout is off.  10 (surface ID,
        // token) unregisters it; busy while the display may still scan it (the plugin tries again later).
        // Selector 11 (§37.17, docs/37-RENDER-COMPRESSION.md), WindowServer only: (surface ID) -> (ticket, size).  The
        // surface is looked up in the caller's task and its IOMemoryDescriptor handed to the core ("xgSurfTicket"); the
        // plugin announces the ticket with its host-pointer import of the surface (the core's SURF_EXPECT ioctl), and
        // that import's userptr becomes a GEM object made of the surface's own memory -- an import by surface, as
        // IOAcceleratorFamily2 and NullMoth do, instead of pinning the user mapping page by page.
        // Selector 13 (§37.30, docs/37-RENDER-COMPRESSION.md), WindowServer only: selector 2 with a sequence number per
        // command buffer.  (surface ID, op, flags, seq) -> (selector 2's answer, seq).  op 1: this commit writes the
        // surface, the answer carries the new mark's number; op 0: the command buffer that got seq has finished with it
        // (seq 0: every mark of the surface, the old meaning); op 2: layout only.  The kernel keeps one mark per command
        // buffer, and a flip waits only for the marks made before its transaction -- with selector 1/2's one bit per
        // surface, released when the last overlapping command buffer finished, a flip waited for work committed after it
        // and ran into its timeout (230 ms gaps, then the unfinished surface on the panel).
        if (sel == 13) {
            if (a->scalarInputCount != 4 || a->scalarOutputCount != 2) return kIOReturnBadArgument;
            if (!nvSurfGpuEnabled()) return kIOReturnUnsupported;
            char nm[32] = { 0 };
            proc_selfname(nm, sizeof nm);
            if (strcmp(nm, "WindowServer")) return kIOReturnNotPermitted;
            const unsigned int id = (unsigned int)a->scalarInput[0], op = (unsigned int)a->scalarInput[1];
            unsigned int seq = 0;
            if (id) {
                if (op) nvSurfLayoutSet(id, (a->scalarInput[2] & 1) != 0);
                if (op == 1) { seq = nvSurfMarkSeq(id, true, 0); nvXeLockWatch(id); }
                else if (op == 0) (void)nvSurfMarkSeq(id, false, (unsigned int)a->scalarInput[3]);
            }
            a->scalarOutput[0] = nvXeTile4Reply(id);
            a->scalarOutput[1] = seq;
            return kIOReturnSuccess;
        }
        if (sel == 11) {
            // Allow any client process to obtain a task-scoped surface ticket for its own IOSurfaces
            // (nvXeSurfTicket enforces lookupSurface(id, current_task()) and binds the ticket to current_task()).
            // Avoids falling back to IOMemoryDescriptor::withAddressRange() on IOSurface mappings, which
            // leaks 100% of IOSurface backing pages into Owned physical footprint (unmapped) on macOS 26.
            if (a->scalarInputCount != 1 || a->scalarOutputCount != 2) return kIOReturnBadArgument;
            return nvXeSurfTicket((unsigned int)a->scalarInput[0], &a->scalarOutput[0], &a->scalarOutput[1]);
        }
        if (sel == 9 || sel == 10) {
            char nm[32] = { 0 };
            proc_selfname(nm, sizeof nm);
            if (strcmp(nm, "WindowServer")) return kIOReturnNotPermitted;
            if (sel == 9) {
                if (a->scalarInputCount != 5) return kIOReturnBadArgument;
                return nvXeCcsRegister((unsigned int)a->scalarInput[0], (unsigned int)a->scalarInput[1], (unsigned int)a->scalarInput[2],
                                       (unsigned int)a->scalarInput[3], (unsigned int)a->scalarInput[4], this);
            }
            if (a->scalarInputCount != 2) return kIOReturnBadArgument;
            return nvXeCcsUnregister((unsigned int)a->scalarInput[0], (unsigned int)a->scalarInput[1]);
        }
        if (sel != 0 || a->scalarInputCount != 3 || a->scalarOutputCount != 1) return kIOReturnBadArgument;
        if (!res) { OSDictionary *m = IOService::serviceMatching("XeGfxResident"); if (m) res = waitForMatchingService(m, 1000ULL * 1000 * 1000); }
        if (!res) return kIOReturnNotAttached;
        int err = EIO;
        const OSSymbol *fn = OSSymbol::withCStringNoCopy("xgDrmIoctl");
        IOReturn r = res->callPlatformFunction(fn, false, (void *)(uintptr_t)a->scalarInput[0],
                                               (void *)(uintptr_t)a->scalarInput[1],
                                               (void *)(uintptr_t)a->scalarInput[2], &err);
        if (fn) fn->release();
        a->scalarOutput[0] = (uint64_t)err;
        return r;
    }
};
OSDefineMetaClassAndStructors(IOAccelXeGfxDRMClient, IOUserClient)

// The XeGfx display stack has two IOFramebuffer classes: today's placeholder XeGfxIntelFramebuffer (XeGfxIntelFB.kext)
// and the KMS adapter XeGfxFramebuffer (XeGfxDisplay.kext, the end state).  The adapter is a direct IOFramebuffer
// subclass, so neither an IONDRVFramebuffer match nor a class-name match on the old name ever sees it.  Both are ours;
// nothing else may become a head (an IOFramebuffer whose start never ran page-faults in getAttributeExt).
static bool nvXeIsExtFB(IOService *s);
static bool xgIsXeGfxFB(IOService *s)
{
    return s && (s->metaCast("XeGfxIntelFramebuffer") || s->metaCast("XeGfxFramebuffer") || nvXeIsExtFB(s));
}
// X3 (extdisp-extend-20261215): the external display's own framebuffer (XeGfxDisplay 0.6, NVRAM xegfx-disp-extend=1).
// It is head 5: never head 4, never the primary framebuffer, never an M3d plane writer -- its frames take the CPU copy
// path into its own scanout, which the core keeps on PLANE_SURF_1_B.
static bool nvXeIsExtFB(IOService *s) { return s && s->metaCast("XeGfxExtFramebuffer"); }
// The class name for logs, so a log line says which display stack is up.
static const char *xgXeGfxFBClass(IOService *s)
{
    if (!s) return "?";
    if (nvXeIsExtFB(s)) return "XeGfxExtFramebuffer";
    if (s->metaCast("XeGfxIntelFramebuffer")) return "XeGfxIntelFramebuffer";
    if (s->metaCast("XeGfxFramebuffer")) return "XeGfxFramebuffer";
    return "not a XeGfx framebuffer";
}
// A head may only be handed to a framebuffer whose start() has returned (see fbReadyForRegistration for the panic).
// XeGfxIntelFB publishes XeGfxL0Ready after IONDRVFramebuffer::start() returned; the KMS adapter publishes
// XeGfxFbRegistered and XeGfxL0Ready after IOFramebuffer::start() returned.  Either property means "started";
// XeGfxL0Ready wins when both are present.  Returns the property that approved the head (nullptr = not ready), so
// callers and logs can name the gate.
static bool nvXePropTrue(IOService *s, const char *key);
static const char *xgXeGfxFBGate(IOService *s)
{
    if (!s) return nullptr;
    // The adapter can be visible while its scanout allocator is still running.
    // Its delayed L0 gate is published only after startS3 preparation completes;
    // FbRegistered alone must not admit an unfinished or inert adapter.
    if (s->metaCast("XeGfxFramebuffer") || nvXeIsExtFB(s))
        return nvXePropTrue(s, "XeGfxL0Ready") ? "XeGfxL0Ready" : nullptr;
    if (nvXePropTrue(s, "XeGfxL0Ready")) return "XeGfxL0Ready";
    if (nvXePropTrue(s, "XeGfxFbRegistered")) return "XeGfxFbRegistered";
    return nullptr;
}
// M3d: is this the KMS adapter class (as opposed to the old IONDRVFramebuffer placeholder)?  Everything the
// adapter path adds is behind this test, so the placeholder path runs exactly the code it always ran.
static bool nvXeIsKmsFB(IOService *s) { return s && s->metaCast("XeGfxFramebuffer"); }
// Presence counts even when the value is not an OSBoolean: core re-publishes some gate properties as a bare key
// (XeGfxArm is set to gIOServiceKey, not to a boolean), and a false property -- not a missing one -- is what a
// gate must close on.  Only a missing property means "not published yet".
static bool nvXePropTrue(IOService *s, const char *key)
{
    if (!s) return false;
    OSObject *o = s->getProperty(key);
    if (!o) return false;
    OSBoolean *b = OSDynamicCast(OSBoolean, o);
    return b ? b->isTrue() : true;
}
// L0Ready permits pipe registration; only FbReady permits adapter plane writes.
// The first-present path explicitly publishes FbReady after its checks. Neither
// an allocated scanout nor a start/controller-ready marker grants that permission.
static bool nvXeFBReady(IOService *fb)
{
    return nvXeIsKmsFB(fb) && nvXePropTrue(fb, "XeGfxFbReady");
}
#endif

#ifdef NMX_XEGFX
// ---------------------------------------------------------------------------------------------------------------------
// GS1 (gpu-sensors-20261215): GPU clock, utilization, temperature and power in this accelerator's PerformanceStatistics,
// the dictionary iStat Menus (com.bjango.istatmenus.daemon, BBRStatisticsGPU) and Activity Monitor read from every
// IOAccelerator.  iStat 7.50 reads these keys (disassembly, README): "Device Utilization % at cur p-state",
// "GPU Core Utilization" (/1e7), "Device Utilization %", "Core Clock(MHz)", "Memory Clock(MHz)", "Fan Speed(%)",
// "Fan Speed(RPM)", "Total Power(W)", "Temperature(C)"; a value of 0 is ignored.
//
// IOAccelStatistics2::init sets PerformanceStatistics on the accelerator once, as an OSSerializer that builds the
// dictionary on every read (and resets the family's per-sample counters).  GS1 replaces that property with its own
// OSSerializer which runs the family's serializer into a scratch XML OSSerialize, unserializes it, adds the keys below
// and serializes the result: no IOAccelStatistics2 vtable or layout is needed.  The family's serializer stays retained
// for the boot and is put back in stop().
//
// Sources, all read-only (no register or MSR is written):
//   clock        GT MMIO 0xc60 MTL_MIRROR_TARGET_WP1 bits 8:0 x 50/3 MHz (i915 __read_cagf for IP 12.70+; no forcewake,
//                0 while the GT is in RC6), through the BAR0 map start() already keeps (nvXeRd, watchdog-recorded)
//   utilization  GT MMIO 0x138108 GEN6_GT_GFX_RC6 residency (1.28 us units, 32 bit, no forcewake): 100 - RC6 % over the
//                interval between two reads (>= 250 ms; shorter intervals reuse the last value).  This is "GT awake",
//                what intel_gpu_top shows as 100 - RC6, not per-engine busyness.  Published only once the counter moved.
//   temperature  MCHBAR (host bridge 0:0.0 config 0x48) + 0x5980 PP1_TEMPERATURE bits 7:0 (graphics plane, deg C), used
//                only if MCHBAR + 0x5978 PKG_TEMPERATURE agrees with the package MSR within 8 C and 0x5938 equals
//                MSR 0x606's power unit; otherwise the package temperature from MSR 0x1B1 / 0x1A2 (TjMax - readout)
//   power        MSR 0x641 PP1_ENERGY_STATUS delta x MSR 0x606 energy unit (the source SMCProcessor uses for PCPG),
//                rounded to whole W (OSNumber has no fractions; a 0 W sample is not published)
// Off switches: boot-arg -xegfxaccelnosensors (the wrapper is never installed) or sysctl debug.xegfxaccel_gpu_sensors=0
// (the wrapper passes the family's dictionary through unchanged).  Diagnostics: debug.xegfxaccel_gpu_sensors_status.
// ---------------------------------------------------------------------------------------------------------------------
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSUnserialize.h>
#include <IOKit/IOLocks.h>

static uint64_t gGsMmioLen;                  // length of the BAR0 map behind gDispMmio (set in start())
static int gGsEnable = 1;                    // debug.xegfxaccel_gpu_sensors
static OSSerializer *gGsOrig;                // the family's PerformanceStatistics serializer (retained for the boot)
static OSSerializer *gGsMine;
static IOLock *gGsLock;                      // the sample state below
static volatile uint32_t *gGsMch;            // MCHBAR + 0x5000, one page, read-only uncached; null unless validated
static IOMemoryMap *gGsMchMap;
static int gGsMchState;                      // 0 not tried, 1 PP1 used, -1 no host bridge, -2 MCHBAR off, -3 map, -4 sanity
static uint32_t gGsMchPkg0, gGsMchPp10, gGsMsrPkg0, gGsMchUnit0;   // the values the sanity check saw
static uint64_t gGsT0;                       // mach_absolute_time of the last utilization/power sample
static uint32_t gGsRc60, gGsE0;              // RC6 counter and PP1 energy counter at gGsT0
static int gGsUtil = -1;                     // last utilization %, -1 = none yet
static int gGsPowerMw = -1;                  // last PP1 power, mW, -1 = none yet
static bool gGsRc6Moved;                     // the RC6 counter has advanced at least once (else RC6 is off: no %)
static SInt64 gGsReads, gGsRoundTripFail;
// GS2 (patch 12): idle clock and GPU memory for iStat Menus
static int gGsLastAct;                       // last non-zero CAGF (MHz): the clock the GT runs at when it is awake
static int gGsRpnMhz;                        // MTL_RP_STATE_CAP (0x138000) bits 24:16 x 50/3 (RPn), 0 if implausible
static int gGsShownMhz;                      // last "Core Clock(MHz)" published (status only)
static uint64_t gGsMemUsed, gGsMemBudget;    // last vramUsedBytes / budget published (status only)
// GS3 (patch 13): GT voltage candidate, GEN12_RPSTAT1 0x1381b4 bits 10:0 x 2.5 mV (Linux i915 hwmon in0_input; upstream
// says the field is only populated on discrete parts).  Read-only.  Published only after a plausibility gate passes:
// >= 20 samples in 300..1500 mV, spread >= 25 mV, and the reading at the highest seen CAGF exceeds the one at the lowest
// (by >= 200 MHz apart).  Until then nothing is published; the evidence is in debug.xegfxaccel_gpu_sensors_status.
static uint32_t gVgtRaw;                     // last raw 0x1381b4
static uint32_t gVgtN, gVgtNonZero, gVgtPlaus;
static int gVgtMin = 100000, gVgtMax, gVgtLast; // mV over plausible samples, last plausible
static int gVgtActHi, gVgtMvHi, gVgtActLo = 100000, gVgtMvLo;
static int gVgtGate;                          // 1 once the gate passed (latched for the boot)
static int gVgtPublishedMv;                   // debug.xegfxaccel_gpu_vgt_mv: 0 unless the gate passed

static inline uint64_t gsRdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static uint32_t gsTjMax(void)
{
    const uint32_t t = (uint32_t)(gsRdmsr(0x1A2) >> 16) & 0xFF;   // MSR_TEMPERATURE_TARGET
    return (t >= 70 && t <= 125) ? t : 100;
}
static int gsPkgTempMsr(void)                // IA32_PACKAGE_THERM_STATUS digital readout below TjMax
{
    const uint32_t ro = (uint32_t)(gsRdmsr(0x1B1) >> 16) & 0x7F;
    return (int)gsTjMax() - (int)ro;
}
static uint32_t gsGtRd(uint32_t off)         // a GT register in the BAR0 map, 0xFFFFFFFF if unmapped / out of range
{
    if (!gDispMmio || (uint64_t)off + 4 > gGsMmioLen) return 0xFFFFFFFFu;
    return nvXeRd(off);
}
static int gsActMhz(void)                    // -1 = unreadable (BAR in D3 reads all ones)
{
    const uint32_t v = gsGtRd(0xc60);
    if (v == 0xFFFFFFFFu) return -1;
    return (int)(((v & 0x1FF) * 50 + 1) / 3);
}
// GS2: "Core Clock(MHz)" when the sample lands in RC6 (CAGF reads 0 there and iStat drops 0): the last clock the GT
// ran at if it was awake during the interval (utilization > 0), else RPn, the floor of the GT's frequency range.
static int gsShownMhz(int act, int util)
{
    if (act > 0) { gGsLastAct = act; return act; }
    if (act < 0) return -1;
    if (util > 0 && gGsLastAct > 0) return gGsLastAct;
    if (gGsRpnMhz > 0) return gGsRpnMhz;
    return gGsLastAct;
}
static void gsVgtSample(int act)              // caller holds gGsLock
{
    const uint32_t v = gsGtRd(0x1381b4);
    if (v == 0xFFFFFFFFu) return;
    gVgtRaw = v; gVgtN++;
    const int mv = (int)((v & 0x7FF) * 25 / 10);
    if (mv) gVgtNonZero++;
    if (mv >= 300 && mv <= 1500) {
        gVgtPlaus++; gVgtLast = mv;
        if (mv < gVgtMin) gVgtMin = mv;
        if (mv > gVgtMax) gVgtMax = mv;
        if (act > 0 && act >= gVgtActHi) { gVgtActHi = act; gVgtMvHi = mv; }
        if (act > 0 && act <= gVgtActLo) { gVgtActLo = act; gVgtMvLo = mv; }
    }
    if (!gVgtGate && gVgtPlaus >= 20 && gVgtMax - gVgtMin >= 25 && gVgtActHi - gVgtActLo >= 200 && gVgtMvHi > gVgtMvLo)
        gVgtGate = 1;
    gVgtPublishedMv = gVgtGate ? gVgtLast : 0;
}
static uint64_t gsDictU64(OSDictionary *d, const char *k)
{
    OSNumber *n = d ? OSDynamicCast(OSNumber, d->getObject(k)) : nullptr;
    return n ? n->unsigned64BitValue() : 0;
}
static int gsGpuTemp(const char **src)
{
    if (gGsMch) {
        const int pp1 = (int)(gGsMch[0x980 / 4] & 0xFF);
        if (pp1 >= 15 && pp1 <= 115) { *src = "mchbar-pp1"; return pp1; }
    }
    *src = "msr-package";
    return gsPkgTempMsr();
}

// MCHBAR from the host bridge (0:0.0, config 0x48/0x4C, bit 0 = enable), the way HWPFix reaches MCHBAR + 0x59A0
static void gsMchbarSetup(IOService *gpu)
{
    gGsMchState = -1;
    IORegistryEntry *bus = gpu ? gpu->getParentEntry(gIOServicePlane) : nullptr;
    OSIterator *it = bus ? bus->getChildIterator(gIOServicePlane) : nullptr;
    IOPCIDevice *hb = nullptr;
    if (it) {
        while (OSObject *o = it->getNextObject()) {
            IOPCIDevice *d = OSDynamicCast(IOPCIDevice, o);
            if (d && d->getBusNumber() == 0 && d->getDeviceNumber() == 0 && d->getFunctionNumber() == 0
                && d->configRead16(kIOPCIConfigVendorID) == 0x8086 && (d->configRead32(0x08) >> 24) == 0x06) {
                hb = d; hb->retain(); break;
            }
        }
        it->release();
    }
    if (!hb) { ALOG("GS1: no host bridge 0:0.0 beside the GPU: temperature from the package MSR"); return; }
    const uint64_t mch = ((uint64_t)hb->configRead32(0x4C) << 32) | hb->configRead32(0x48);
    hb->release();
    if (!(mch & 1)) { gGsMchState = -2; ALOG("GS1: MCHBAR disabled (0x%llx): temperature from the package MSR", mch); return; }
    const uint64_t base = mch & 0x3FFFFFE0000ULL;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)(base + 0x5000), 0x1000, kIODirectionIn);
    IOMemoryMap *map = md ? md->map(kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
    if (md) md->release();
    if (!map) { gGsMchState = -3; ALOG("GS1: MCHBAR page 0x%llx did not map: temperature from the package MSR", base + 0x5000); return; }
    volatile uint32_t *m = (volatile uint32_t *)map->getVirtualAddress();
    gGsMchUnit0 = m[0x938 / 4];               // PACKAGE_POWER_SKU_UNIT mirror of MSR 0x606
    gGsMchPkg0 = m[0x978 / 4] & 0xFF;         // PKG_TEMPERATURE
    gGsMchPp10 = m[0x980 / 4] & 0xFF;         // PP1_TEMPERATURE
    const int msrPkg = gsPkgTempMsr();
    gGsMsrPkg0 = (uint32_t)msrPkg;
    const int d = (int)gGsMchPkg0 - msrPkg;
    const bool unitOk = (gGsMchUnit0 & 0xF) == ((uint32_t)gsRdmsr(0x606) & 0xF) && gGsMchUnit0 != 0xFFFFFFFFu;
    if (unitOk && d >= -8 && d <= 8 && gGsMchPp10 >= 15 && gGsMchPp10 <= 115) {
        gGsMchMap = map; gGsMch = m; gGsMchState = 1;
        ALOG("GS1: MCHBAR 0x%llx: PKG_TEMPERATURE %u C (MSR %d C), PP1_TEMPERATURE %u C: GPU temperature from PP1",
             base, gGsMchPkg0, msrPkg, gGsMchPp10);
    } else {
        map->release(); gGsMchState = -4;
        ALOG("GS1: MCHBAR sanity failed (unit 0x%x, PKG %u C vs MSR %d C, PP1 %u C): temperature from the package MSR",
             gGsMchUnit0, gGsMchPkg0, msrPkg, gGsMchPp10);
    }
}

// utilization and PP1 power over the interval since the last sample (interval >= 250 ms, else the last values)
static void gsSample(void)
{
    const uint64_t now = mach_absolute_time();
    const uint32_t rc6 = gsGtRd(0x138108);
    const uint32_t e = (uint32_t)gsRdmsr(0x641);
    IOLockLock(gGsLock);
    uint64_t dtNs = 0;
    if (gGsT0) absolutetime_to_nanoseconds(now - gGsT0, &dtNs);
    if (!gGsT0 || dtNs > 60ULL * 1000000000ULL) {          // first read, or stale: just take a reference point
        gGsT0 = now; gGsRc60 = rc6; gGsE0 = e;
    } else if (dtNs >= 250ULL * 1000000ULL) {
        if (rc6 != 0xFFFFFFFFu && gGsRc60 != 0xFFFFFFFFu) {
            const uint64_t rc6Ns = (uint64_t)(uint32_t)(rc6 - gGsRc60) * 1280ULL;
            if (rc6 != gGsRc60) gGsRc6Moved = true;
            if (gGsRc6Moved) {
                const uint64_t idle = rc6Ns > dtNs ? dtNs : rc6Ns;
                gGsUtil = (int)(((dtNs - idle) * 100ULL + dtNs / 2) / dtNs);
            }
        }
        const uint32_t eu = (uint32_t)(gsRdmsr(0x606) >> 8) & 0x1F;   // energy unit 1/2^eu J
        const uint64_t dE = (uint64_t)(uint32_t)(e - gGsE0);           // 32-bit counter, wraps
        // uJ = dE * 1e6 / 2^eu (< 2^63 for any 32-bit delta); mW = uJ * 1000 / dt_us
        const uint64_t uJ = (dE * 1000000ULL) >> eu, dtUs = dtNs / 1000;
        gGsPowerMw = dtUs ? (int)((uJ * 1000ULL) / dtUs) : gGsPowerMw;
        gGsT0 = now; gGsRc60 = rc6; gGsE0 = e;
    }
    IOLockUnlock(gGsLock);
}

static void gsAddKeys(OSDictionary *d)
{
    gsSample();
    const char *src = "";
    const int act = gsActMhz(), temp = gsGpuTemp(&src);
    IOLockLock(gGsLock);
    const int util = gGsUtil, pmw = gGsPowerMw;
    IOLockUnlock(gGsLock);
    auto put = [d](const char *k, int v) {
        if (OSNumber *n = OSNumber::withNumber((unsigned long long)(v < 0 ? 0 : v), 32)) { d->setObject(k, n); n->release(); }
    };
    if (util >= 0) put("Device Utilization %", util > 100 ? 100 : util);
    IOLockLock(gGsLock);
    const int shown = gsShownMhz(act, util);
    gGsShownMhz = shown;
    gsVgtSample(act);
    const int vgt = gVgtPublishedMv;
    IOLockUnlock(gGsLock);
    if (shown > 0) put("Core Clock(MHz)", shown);
    if (vgt > 0) put("GPU Voltage(mV)", vgt);   // not an iStat key; SMCHPSensors reads debug.xegfxaccel_gpu_vgt_mv for VG0C
    // GS2: GPU memory.  iStat 7.50 (BBRStatisticsGPU processDeviceMemoryUsage:stats:) takes used = gartUsedBytes, or
    // vramUsedBytes when that is 0, and divides by the device's memory size (the GPU IOPCIDevice's VRAM,totalMB).
    // This accelerator's own accounting is the family's inUseVidMemoryBytes + inUseSysMemoryBytes (resources it backs);
    // the budget is the family's gartSizeBytes.  gart* keys are left as the family wrote them.
    const uint64_t used = gsDictU64(d, "inUseVidMemoryBytes") + gsDictU64(d, "inUseSysMemoryBytes");
    const uint64_t budget = gsDictU64(d, "gartSizeBytes");
    auto put64 = [d](const char *k, uint64_t v) {
        if (OSNumber *n = OSNumber::withNumber((unsigned long long)v, 64)) { d->setObject(k, n); n->release(); }
    };
    if (used) {
        put64("vramUsedBytes", used);
        if (budget > used) put64("vramFreeBytes", budget - used);
    }
    gGsMemUsed = used; gGsMemBudget = budget;
    if (temp > 0 && temp < 125) put("Temperature(C)", temp);
    if (pmw >= 0 && pmw < 200000) put("Total Power(W)", (pmw + 500) / 1000);
}

static bool gsSerialize(void *, void *, OSSerialize *s)
{
    OSSerializer *orig = gGsOrig;
    if (!orig) return false;
    if (!gGsEnable) return orig->serialize(s);
    OSAddAtomic64(1, &gGsReads);
    OSSerialize *tmp = OSSerialize::withCapacity(8192);
    OSDictionary *d = nullptr;
    if (tmp) {
        if (orig->serialize(tmp)) {
            OSObject *o = OSUnserializeXML(tmp->text());
            d = OSDynamicCast(OSDictionary, o);
            if (!d && o) o->release();
        }
        tmp->release();
    }
    if (!d) {   // keep the family's own answer (its counters were already reset by the read above, as for any reader)
        OSAddAtomic64(1, &gGsRoundTripFail);
        d = OSDictionary::withCapacity(4);
        if (!d) return false;
    }
    gsAddKeys(d);
    const bool ok = d->serialize(s);
    d->release();
    return ok;
}

static int gsStatusText SYSCTL_HANDLER_ARGS
{
    char b[1024];
    const char *src = "";
    if (!gGsLock) {
        snprintf(b, sizeof b, "GS1 not installed (boot-arg -xegfxaccelnosensors, or the accelerator did not start)");
        return SYSCTL_OUT(req, b, strlen(b) + 1);
    }
    const int act = gsActMhz(), temp = gsGpuTemp(&src), pkg = gsPkgTempMsr();
    const uint32_t rc6 = gsGtRd(0x138108);
    IOLockLock(gGsLock);
    const int util = gGsUtil, pmw = gGsPowerMw; const bool moved = gGsRc6Moved;
    IOLockUnlock(gGsLock);
    int pkgM = -1, pp0 = -1, pp1 = -1;
    if (gGsMch) { pkgM = (int)(gGsMch[0x978 / 4] & 0xFF); pp0 = (int)(gGsMch[0x97C / 4] & 0xFF); pp1 = (int)(gGsMch[0x980 / 4] & 0xFF); }
    snprintf(b, sizeof b, "GS1 enable %d wrapped %d reads %lld roundtrip_fail %lld | clock %d MHz (0xc60) | util %d %% "
             "(rc6 0x%08x moved %d) | temp %d C from %s; msr package %d C tjmax %u | mchbar state %d (boot: unit 0x%x pkg %u "
             "msr %u pp1 %u) now pkg %d pp0 %d pp1 %d | pp1 power %d mW | GS2 clock shown %d (last awake %d, rpn %d) "
             "| mem vramUsedBytes %llu budget %llu | GS3 vgt 0x1381b4 raw 0x%08x n %u nonzero %u plausible %u min %d max %d "
             "mV, at act %d MHz %d mV, at act %d MHz %d mV, gate %d published %d mV",
             gGsEnable, gGsMine ? 1 : 0, gGsReads, gGsRoundTripFail, act, util, rc6, moved ? 1 : 0, temp, src, pkg,
             gsTjMax(), gGsMchState, gGsMchUnit0, gGsMchPkg0, gGsMsrPkg0, gGsMchPp10, pkgM, pp0, pp1, pmw,
             gGsShownMhz, gGsLastAct, gGsRpnMhz, gGsMemUsed, gGsMemBudget,
             gVgtRaw, gVgtN, gVgtNonZero, gVgtPlaus, gVgtPlaus ? gVgtMin : 0, gVgtMax, gVgtActLo == 100000 ? 0 : gVgtActLo,
             gVgtMvLo, gVgtActHi, gVgtMvHi, gVgtGate, gVgtPublishedMv);
    {   // X7: why PCODE holds the GT clock below the request (GT0_PERF_LIMIT_REASONS, MTL+; bits 15:0 now, 31:16 logged)
        const uint32_t r = gsGtRd(0x1381a8);
        static const struct { uint32_t bit; const char *n; } kLim[] = { { 0, "PROCHOT" }, { 1, "THERMAL" }, { 5, "RATL" },
            { 6, "VR_THERMALERT" }, { 7, "VR_TDC" }, { 8, "PL4" }, { 10, "PL1" }, { 11, "PL2" } };
        size_t n = strlen(b);
        n += (size_t)snprintf(b + n, sizeof b - n, " | X7 GT limit 0x1381a8 0x%08x now:", r);
        for (unsigned i = 0; i < sizeof kLim / sizeof kLim[0] && n < sizeof b; i++)
            if (r != 0xFFFFFFFFu && (r & (1u << kLim[i].bit))) n += (size_t)snprintf(b + n, sizeof b - n, " %s", kLim[i].n);
        if (n < sizeof b) n += (size_t)snprintf(b + n, sizeof b - n, " logged:");
        for (unsigned i = 0; i < sizeof kLim / sizeof kLim[0] && n < sizeof b; i++)
            if (r != 0xFFFFFFFFu && (r & (1u << (16 + kLim[i].bit)))) n += (size_t)snprintf(b + n, sizeof b - n, " %s", kLim[i].n);
    }
    return SYSCTL_OUT(req, b, strlen(b) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, xegfxaccel_gpu_sensors_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            gsStatusText, "A", "GS1: GPU clock / utilization / temperature / power added to PerformanceStatistics");
SYSCTL_INT(_debug, OID_AUTO, xegfxaccel_gpu_vgt_mv, CTLFLAG_RD | CTLFLAG_LOCKED, &gVgtPublishedMv, 0,
           "GS3: GT voltage in mV from GEN12_RPSTAT1, 0 unless the plausibility gate passed");
SYSCTL_INT(_debug, OID_AUTO, xegfxaccel_gpu_sensors, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gGsEnable, 0,
           "GS1: 1 = add GPU sensor keys to PerformanceStatistics (default), 0 = the family's dictionary unchanged");

static void gsInstall(IOService *accel, IOService *gpu)
{
    int off = 0;
    if (PE_parse_boot_argn("-xegfxaccelnosensors", &off, sizeof off)) { ALOG("XeGfxAccel GS1: off (-xegfxaccelnosensors)"); return; }
    if (gGsMine || !accel) return;
    OSSerializer *orig = OSDynamicCast(OSSerializer, accel->getProperty("PerformanceStatistics"));
    if (!orig) { ALOG("XeGfxAccel GS1: PerformanceStatistics is not an OSSerializer here: GPU sensors not added"); return; }
    gGsLock = IOLockAlloc();
    if (!gGsLock) return;
    gsMchbarSetup(gpu);
    {   // GS2: RPn from MTL_RP_STATE_CAP (render GT, no forcewake: same range as 0x138108); used only for the idle clock
        const uint32_t cap = gsGtRd(0x138000);
        const int rpn = cap == 0xFFFFFFFFu ? 0 : (int)((((cap >> 16) & 0x1FF) * 50 + 1) / 3);
        gGsRpnMhz = (rpn >= 100 && rpn <= 3000) ? rpn : 0;
        ALOG("XeGfxAccel GS2: RP_STATE_CAP 0x%08x -> RPn %d MHz (idle clock floor), GPU memory keys vramUsedBytes/vramFreeBytes",
             cap, gGsRpnMhz);
    }
    OSSerializer *mine = OSSerializer::forTarget(nullptr, &gsSerialize, nullptr);
    if (!mine) { ALOG("XeGfxAccel GS1: OSSerializer::forTarget failed"); return; }
    orig->retain(); gGsOrig = orig;              // kept for the boot: a reader may still hold our serializer
    gGsMine = mine;
    accel->setProperty("PerformanceStatistics", mine);
    sysctl_register_oid(&sysctl__debug_xegfxaccel_gpu_sensors);
    sysctl_register_oid(&sysctl__debug_xegfxaccel_gpu_sensors_status);
    sysctl_register_oid(&sysctl__debug_xegfxaccel_gpu_vgt_mv);
    ALOG("XeGfxAccel GS3: GT voltage candidate 0x1381b4 = 0x%08x (published only after the plausibility gate)", gsGtRd(0x1381b4));
    ALOG("XeGfxAccel GS1: PerformanceStatistics now adds Device Utilization %%, Core Clock(MHz), Temperature(C), "
         "Total Power(W) (BAR0 map 0x%llx, MCHBAR state %d, clock %d MHz)", gGsMmioLen, gGsMchState, gsActMhz());
}
static void gsUninstall(IOService *accel)
{
    if (!gGsMine || !gGsOrig || !accel) return;
    accel->setProperty("PerformanceStatistics", gGsOrig);   // gGsOrig / gGsMine stay alive: never released
    sysctl_unregister_oid(&sysctl__debug_xegfxaccel_gpu_sensors);
    sysctl_unregister_oid(&sysctl__debug_xegfxaccel_gpu_sensors_status);
    sysctl_unregister_oid(&sysctl__debug_xegfxaccel_gpu_vgt_mv);
}
#endif

class NVAccel : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(NVAccel)
    NM_TAHOE_FWD(NVAccel)
    IOAccelNVRMCarrier *fCarriers[NV_CARRIERS] = { nullptr };
    unsigned            fCarrierNext = 0;
    unsigned            fCarrierLogged = 0;
public:
    IOBufferMemoryDescriptor *fStamps = nullptr; IORangeAllocator *fRanges[32] = {};
    uint64_t  getStampMemory(unsigned int *p) APPLE_KEXT_OVERRIDE {
        if (!fStamps) { fStamps = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 16384, 4096); if (fStamps) { fStamps->prepare(); bzero(fStamps->getBytesNoCopy(), 16384); } }
        if (p) *p = fStamps ? 4096 : 0;
        ALOG("getStampMemory(%p) -> descriptor %p (%u stamps, 16 KB)", p, fStamps, p ? *p : 0); return (uint64_t)fStamps; }
    OSObject *newEventMachine() APPLE_KEXT_OVERRIDE { NVEventMachine *m = OSTypeAlloc(NVEventMachine); ALOG("newEventMachine -> %p (family inits it)", m); return m; }
    OSObject *newGPUTask(const char *who) {
        for (unsigned i = 0; i < 32; i++) if (!fRanges[i]) {
            fRanges[i] = IORangeAllocator::withRange(1ULL << 40, 4096);
            if (fRanges[i]) fRanges[i]->allocateRange(0, 0x100000);
        }
        NVTask *t = OSTypeAlloc(NVTask); bool ok = t && t->init(this, 1, fRanges);
        ALOG("%s -> %p init=%d", who, t, ok); if (t && !ok) { t->release(); t = nullptr; } return t; }
    OSObject *createUserGPUTask() APPLE_KEXT_OVERRIDE { return newGPUTask("createUserGPUTask"); }
    void populateAccelConfig(IOAccelConfig *c) APPLE_KEXT_OVERRIDE {
        uint8_t *p = reinterpret_cast<uint8_t *>(c);
        if (!p) { ALOG("populateAccelConfig(NULL) — nothing to do"); return; }
        if (((uintptr_t)p & 0xFFF) + 0x70 > 0x1000) {
            ALOG("populateAccelConfig(%p) — 0x70 bytes would cross out of this page; REFUSING to touch it", p);
            return;
        }
        ALOG("populateAccelConfig(%p) — what the FAMILY pre-filled, before we write a byte:", p);
        for (unsigned i = 0; i < 0x70; i += 8)
            ALOG("   cfg+0x%02x = 0x%016llx", i, *(const uint64_t *)(p + i));

        *(uint64_t *)(p + 0x00) = (uint64_t)(uintptr_t)"NVIDIAAccelerator";
        *(uint32_t *)(p + 0x08) = 0x30844300u;
        *(uint32_t *)(p + 0x0c) = 15u;
        *(uint32_t *)(p + 0x18) = 8u;
        *(uint32_t *)(p + 0x30) = 0x40004000u;
        *(uint32_t *)(p + 0x34) = 0x00008000u;
        *(uint32_t *)(p + 0x38) = 0x00008000u;
        *(uint8_t  *)(p + 0x44) = 0;
        *(uint8_t  *)(p + 0x46) = 1;
        *(uint8_t  *)(p + 0x47) = 1;
        *(uint64_t *)(p + 0x48) = 0x0000001F0000000FULL;
        *(uint64_t *)(p + 0x50) = 0x7FFFFFFF0000001FULL;
        *(uint64_t *)(p + 0x58) = 0x0000000C00000000ULL;
        *(uint32_t *)(p + 0x64) = 0x4Bu;
        *(uint32_t *)(p + 0x28) = kNvCfgMaxFB;
        ALOG("populateAccelConfig(%p) — filled: AccelCaps=15, flags=0x30844300, maxtex=16384x16384, maxfb=%u written (cfg+0x2c left %u)",
             p, kNvCfgMaxFB, *(const uint32_t *)(p + 0x2c));
    }
    bool      configureDevice(IOPCIDevice *pci) APPLE_KEXT_OVERRIDE { ALOG("configureDevice(%p) %04x:%04x — RM owns the card (NVRM.kext); nothing to do here yet", pci, pci ? pci->configRead16(0) : 0, pci ? pci->configRead16(2) : 0); return true; }
    void      teardownDevice(IOPCIDevice *pci) APPLE_KEXT_OVERRIDE { ALOG("teardownDevice(%p)", pci); }
    OSObject *createKernelGPUTask() APPLE_KEXT_OVERRIDE { return newGPUTask("createKernelGPUTask"); }
    OSObject *newDisplayPipe() APPLE_KEXT_OVERRIDE {
        NVDisplayPipe *p = OSTypeAlloc(NVDisplayPipe);
        if (!p) { ALOG("newDisplayPipe: OSTypeAlloc FAILED - the family will store this NULL unchecked"); return NULL; }
        OSIncrementAtomic(&gNvPipesMade);
        ALOG("newDisplayPipe -> %p", p); return p; }
    // §32.20: a pipe was made (the family's own framebuffer notification) but is not in the display machine's table yet
    bool familyPipeInFlight() { return fDM && (unsigned)gNvPipesMade > fDM->getFramebufferCount(); }
    OSObject *newDisplayMachine() APPLE_KEXT_OVERRIDE { NVDisplayMachine *d = OSTypeAlloc(NVDisplayMachine);
        fDM = d;
        ALOG("newDisplayMachine -> %p", d); return d; }
    OSObject *newGLContext() APPLE_KEXT_OVERRIDE { NVGLContext *c = OSTypeAlloc(NVGLContext); ALOG("newGLContext -> %p", c); return c; }
    OSObject *newCLContext() APPLE_KEXT_OVERRIDE { NVCLContext *c = OSTypeAlloc(NVCLContext); ALOG("newCLContext -> %p", c); return c; }
    OSObject *newSurface() APPLE_KEXT_OVERRIDE { NVSurface *o = OSTypeAlloc(NVSurface); ALOG("newSurface -> %p", o); return o; }
    OSObject *new2DContext() APPLE_KEXT_OVERRIDE { NV2DContext *c = OSTypeAlloc(NV2DContext); ALOG("new2DContext -> %p", c); return c; }
    OSObject *newVideoContext() APPLE_KEXT_OVERRIDE { NVVideoContext *c = OSTypeAlloc(NVVideoContext); ALOG("newVideoContext -> %p", c); return c; }
    OSObject *newSysMemory() APPLE_KEXT_OVERRIDE { NVSysMemory *m = OSTypeAlloc(NVSysMemory); ALOG_RL("newSysMemory -> %p", m); return m; }
    OSObject *newVidMemory() APPLE_KEXT_OVERRIDE { NVVidMemory *m = OSTypeAlloc(NVVidMemory); ALOG_RL("newVidMemory -> %p", m); return m; }
    OSObject *newResource() APPLE_KEXT_OVERRIDE { NVResource *r = OSTypeAlloc(NVResource); OSAddAtomic64(1, &gCntResNew); ALOG_RL("newResource -> %p", r); return r; }
    OSObject *newMemoryMap() APPLE_KEXT_OVERRIDE { NVMemoryMap *m = OSTypeAlloc(NVMemoryMap); ALOG_RL("newMemoryMap -> %p", m); return m; }

    NVDisplayMachine *fDM = nullptr;
    IOPCIDevice *fPCI = nullptr;
    IONotifier *fFBNote = nullptr;
    IONotifier *fIntelNote = nullptr;
    IONotifier *fBootNote = nullptr;   // NMX_XEGFX: Apple's boot framebuffer on the iGPU
    IONotifier *fXeNote = nullptr;     // NMX_XEGFX: XeGfxIntelFB's IONDRVFramebuffer subclass (Intel class name)
    IONotifier *fKmsNote = nullptr;    // NMX_XEGFX: XeGfxDisplay's direct IOFramebuffer subclass XeGfxFramebuffer
    IONotifier *fExtNote = nullptr;    // X3: XeGfxDisplay's XeGfxExtFramebuffer (head 5)
    static NVAccel *gAccel;
    IOService *fFB = nullptr;
    IOService *volatile fFBs[kNvMaxFB] = {};
#ifdef NMX_XEGFX
    // The KMS adapter's framebuffer and the placeholder both want head 4.  The adapter is parked here, never in
    // fFBs[]/fFB: registerPendingLocked hands head 4 to it only when it has published a start gate and the
    // placeholder has not, so an inert adapter cannot shadow the live placeholder.
    IOService *volatile fKmsFB = nullptr;
#endif
    unsigned fFBRegistered = 0;
    IOLock *fRegLock = nullptr;
    OSObject *fMetalPlugin = nullptr;
    static bool fbPublished(void *target, void *ref, IOService *newService, IONotifier *note) {
        (void)ref; (void)note;
        NVAccel *me = (NVAccel *)target;
        if (!me || !newService) return true;
        unsigned idx = 0;
        OSNumber *num = OSDynamicCast(OSNumber, newService->getProperty("IOFBDependentIndex"));
        if (num) idx = num->unsigned32BitValue();
#ifdef NMX_XEGFX
        // the Intel panel is head 4 here, the slot the NVIDIA build gives another GPU's panel (the copy path); a boot
        // framebuffer on any other device is not ours
        if (me->fPCI && newService->getProvider() != me->fPCI) {
            // The KMS adapter XeGfxFramebuffer is published under a nub (XeGfxDisplayNub), not directly on the PCI
            // device, so for that class look up the provider chain instead.  XeGfxIntelFramebuffer keeps the exact
            // one-hop check it has always had.
            bool ours = false;
            if (newService->metaCast("XeGfxFramebuffer") || nvXeIsExtFB(newService)) {
                IOService *p = newService->getProvider();
                for (int hop = 0; p && hop < 8; hop++, p = p->getProvider())
                    if (p == me->fPCI) { ours = true; break; }
            }
            if (!ours) {
                ALOG("%s is on another device -- not ours", newService->getName());
                return true;
            }
        }
        // only the XeGfx display stack's own IOFramebuffer may become the head: the generic IONDRVFramebuffer
        // notifier also matches Apple's EFI framebuffer nubs, and registering one whose start never ran is what
        // crashed IOFramebuffer::getAttributeExt (getAttributeExt on a reserved that is still null).  The class check
        // plus the XeGfxL0Ready/XeGfxFbRegistered gate keep that pipe off this machine.
        if (!xgIsXeGfxFB(newService)) {
            ALOG("%s is not an XeGfxIntelFramebuffer -- not ours (registering it would be unsafe)", newService->getName());
            return true;
        }
        // X3: the external display is head 5 -- slotted, never parked as head 4 and never the primary framebuffer
        if (nvXeIsExtFB(newService)) {
            // X3b A/B: boot-arg xegfxx3noaccel leaves the external framebuffer unaccelerated (no head 5, no pipe), so
            // WindowServer may draw it in software straight into its aperture (the pipe-B scanout)
            int noacc = 0;
            if (PE_parse_boot_argn("xegfxx3noaccel", &noacc, sizeof noacc) && noacc) {
                ALOG("%s: XeGfxExtFramebuffer NOT slotted (boot-arg xegfxx3noaccel=%d): unaccelerated display",
                     newService->getName(), noacc);
                return true;
            }
            unsigned eh = kNvExtHead;   // X4: IOFBDependentIndex 2 (pipe C) is head 6
            if (OSNumber *dn = OSDynamicCast(OSNumber, newService->getProperty("IOFBDependentIndex")))
                if (dn->unsigned32BitValue() == 2) eh = kNvExtHead2;
            newService->retain();
            if (OSCompareAndSwapPtr(nullptr, newService, (void *volatile *)&me->fFBs[eh])) {
                OSBitOrAtomic(1u << eh, &gNvHeadsPublished);
                ALOG("%s: XeGfxExtFramebuffer slotted as head %u (registered with head 4%s)", newService->getName(),
                     eh, gNvAccelArmed ? "; published AFTER the arm: debug.xegfxaccelfb=1 registers it, "
                     "WindowServer composites it after a logout" : "");
            } else {
                newService->release();
                ALOG("%s: XeGfxExtFramebuffer DUPLICATE -- the first keeps head %u", newService->getName(), eh);
            }
            return true;
        }
        ALOG("%s: %s accepted as head 4", newService->getName(), xgXeGfxFBClass(newService));
        if (newService->metaCast("XeGfxFramebuffer")) {
            // The KMS adapter never takes fFBs[4]/fFB on arrival: the two display stacks coexist during the M3d
            // transition, and whichever service the kernel enumerates first would otherwise own head 4.  Park it and
            // let registerPendingLocked choose by start gate (the placeholder wins when both are open), so an inert
            // adapter cannot stop the live placeholder from being registered.
            newService->retain();
            if (OSCompareAndSwapPtr(nullptr, newService, (void *volatile *)&me->fKmsFB)) {
                OSBitOrAtomic(1u << 4, &gNvHeadsPublished);
                ALOG("%s: %s parked as the alternative head 4 (the placeholder keeps the head while its gate is open)",
                     newService->getName(), xgXeGfxFBClass(newService));
                // M3d: make this accelerator findable by the adapter (it property-matches XeGfxAccelPresent on the
                // IOService plane and on NVAccel).  Published before head-4 registration on purpose: the adapter's
                // first xgFlipPresent must be able to reach us as soon as its own XeGfxFbReady is up.
                nvXePublishPresentAPI(newService, "adapter parked", me);
            } else {
                newService->release();
                ALOG("%s: %s DUPLICATE -- the first KMS framebuffer keeps the alternative slot",
                     newService->getName(), xgXeGfxFBClass(newService));
            }
            return true;
        }
        idx = 4;
#endif
        const char *what = "kept";
        if (idx >= kNvMaxFB) what = "OUT OF RANGE -- this head will get no pipe";
        else {
            newService->retain();
            if (OSCompareAndSwapPtr(nullptr, newService, (void *volatile *)&me->fFBs[idx])) OSBitOrAtomic(1u << idx, &gNvHeadsPublished);
            else { newService->release(); what = "DUPLICATE -- the first one keeps the slot"; }
        }
        newService->retain();
        if (idx == 0 && me->fFBs[0] == newService) {
            IOService *old;
            do { old = me->fFB; } while (!OSCompareAndSwapPtr(old, newService, (void *volatile *)&me->fFB));
            if (old == newService) newService->release();
            else if (old) {
                bool slotted = false;
                for (unsigned j = 0; j < kNvMaxFB; j++) if (me->fFBs[j] == old) slotted = true;
                ALOG("fFB: head 0 (%s) displaced %s, which published first (%s)", newService->getName(), old->getName(),
                     slotted ? "its extra reference returned" : "NOT slotted: keeping its reference rather than risk a reader");
                if (slotted) old->release();
            }
        // only head 0 may become the primary framebuffer: an Intel panel (index 4) publishing first became fFB (10-10 log:
        // "head 0 displaced NMIntelFB, which published first"), and on a laptop with nothing on the NVIDIA ports it stays
#ifdef NMX_XEGFX
        // over XeGfx there is no NVIDIA head 0: the Intel panel (head 4) is the primary framebuffer (N-243: register
        // and the copy path both stopped at "no framebuffer" with it only slotted)
        } else if (idx != 4 || !OSCompareAndSwapPtr(nullptr, newService, (void *volatile *)&me->fFB)) newService->release();
#else
        } else if (idx != 0 || !OSCompareAndSwapPtr(nullptr, newService, (void *volatile *)&me->fFB)) newService->release();
#endif
        unsigned before = me->fDM ? me->fDM->getFramebufferCount() : 0xFFFFFFFFu;
        ALOG("%s published -- display machine framebuffer count = %u (index %u %s)", newService->getName(), before, idx, what);
        if (gNvAccelArmed)
            ALOG("  index %u published AFTER the arm: it gets a pipe only when debug.xegfxaccelfb=3 is written again, "
                 "and WindowServer composites it only after a WindowServer restart", idx);
        else
            ALOG("  to register it:  sudo sysctl -w debug.xegfxaccelfb=1   (2 = re-run the family's own sweep)");
        return true;
    }
    // Headless GPU (laptops whose panel and outputs are all on the Intel or AMD GPU: issues #76, #106). NVKMS finds no
    // display, so no NVRMFB head ever publishes and the withheld MetalPluginName was never restored: Metal never offered
    // the card, although NVRM and NVK run it fine (#106: vkCreateInstance enumerates the GTX 1660 Ti). Apple's own
    // two-GPU MacBook Pros work this way: the integrated GPU drives every display and WindowServer, and the discrete GPU
    // is a second Metal device that apps choose and macOS copies their frames from. So when no head has published by the
    // deadline, the plugin name goes back on WITHOUT arming: apps get the NVIDIA device, and WindowServer (allow-listed
    // "!WindowServer" = only when armed) keeps the GPU that owns the display. Nothing here touches a display pipe or a
    // mode change. Boot-arg -nvaccelnoheadless keeps the old behaviour.
    static constexpr uint32_t kHeadlessDeadlineSec = 60;   // chosen: NVRMFB heads publish within ~20 s of start (#76 log)
    struct thread_call *fHeadlessCall = nullptr;
    void armHeadlessCheck() {
        int off = 0;
        if (PE_parse_boot_argn("-nvaccelnoheadless", &off, sizeof off)) { ALOG("headless check: off (-nvaccelnoheadless)"); return; }
        fHeadlessCall = thread_call_allocate(&NVAccel::headlessCheck, this);
        if (!fHeadlessCall) { ALOG("headless check: thread_call_allocate FAILED -- a GPU with no display stays hidden from Metal"); return; }
        uint64_t when = 0;
        clock_interval_to_deadline(kHeadlessDeadlineSec, kSecondScale, &when);
        thread_call_enter_delayed(fHeadlessCall, when);
        ALOG("headless check: armed for %u s from now", kHeadlessDeadlineSec);
    }
    static void headlessCheck(void *p0, void *) {
        NVAccel *me = (NVAccel *)p0;
        if (!me || me != gAccel) return;
        if (me->fRegLock) IOLockLock(me->fRegLock);
        const char *why = me->fFB ? "a display head published" : !me->fMetalPlugin ? "no plugin name to restore"
                        : me->getProperty("MetalPluginName") ? "the plugin name is already back" : nullptr;
        if (why) {
            ALOG("headless check: not headless (%s) -- nothing to do", why);
        } else {
            // name the GPU that owns the display, so a log says which driver WindowServer is on
            char owner[64] = "none found";
            if (OSIterator *it = getMatchingServices(serviceMatching("IOFramebuffer"))) {
                while (OSObject *o = it->getNextObject()) {
                    IOService *s = OSDynamicCast(IOService, o);
                    if (s && !s->metaCast("NVRMNVDAFramebuffer")) { strlcpy(owner, s->getMetaClass()->getClassName(), sizeof owner); break; }
                }
                it->release();
            }
            me->setProperty("MetalPluginName", me->fMetalPlugin);
            me->setProperty("NVAccelHeadless", kOSBooleanTrue);
            gNvHeadless = 1;
            ALOG("headless check: no NVIDIA display head after %u s -- MetalPluginName restored WITHOUT arming: apps get "
                 "the NVIDIA Metal device, WindowServer stays on the display's GPU (%s)", kHeadlessDeadlineSec, owner);
            // Not a good start for the boot guard: a card whose connectors carry no display clears the guard in the
            // framebuffer's own enumeration (nvrm-fb.cpp), with the connector list as evidence. Reaching this deadline
            // without that means the framebuffer never enumerated at all, which is a failure the guard must keep counting.
        }
        if (me->fRegLock) IOLockUnlock(me->fRegLock);
    }
    // A framebuffer may only be given a display pipe after its start() has returned: the family asks the
    // framebuffer object for its attributes (IOFramebuffer::getAttributeExt) while delivering the mode change,
    // and a framebuffer whose start never ran has a null "reserved" pointer -> page fault in the kernel
    // (three panics on 2026-10-27: nvaccelfb_sysctl -> registerFramebufferLocked -> deliverModeChange ->
    // display_mode_did_change -> displayModeDidChange -> IOFramebuffer::getAttributeExt, CR2=0x120).
    static bool fbReadyForRegistration(IOService *fb, const char **why) {
        if (!fb) { *why = "null"; return false; }
#ifdef NMX_XEGFX
        // Two display stacks publish their framebuffers here: the placeholder XeGfxIntelFB (XeGfxIntelFramebuffer,
        // which publishes XeGfxL0Ready after IONDRVFramebuffer::start() returned) and the KMS adapter
        // XeGfxFramebuffer (a direct IOFramebuffer subclass, which publishes XeGfxFbRegistered and XeGfxL0Ready
        // after IOFramebuffer::start() returned).  Either property means "started"; XeGfxL0Ready wins when both are
        // present.  Neither implies the object is safe to ask earlier: the family asks it for attributes while
        // delivering a mode change, and doing so before start() returned is what panicked on 2026-10-27.
        if (!xgIsXeGfxFB(fb)) { *why = "not an XeGfxIntelFramebuffer"; return false; }
        if (!xgXeGfxFBGate(fb)) {
            *why = "neither XeGfxL0Ready nor XeGfxFbRegistered has been published by the FB start";
            return false;
        }
#endif
        *why = "ready";
        return true;
    }
    bool deliverModeChangeIfPipesReady(const char *whyTag) {
        if (!fDM) return false;
        uint8_t *dm = (uint8_t *)fDM;
        const uint32_t n = *(const volatile uint32_t *)(dm + 0x108);
        if (n > 8) { ALOG("deliverModeChange(%s): implausible pipe count %u -- NOT delivering", whyTag, n); return false; }
        uint32_t skip = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint8_t *p = *(uint8_t **)(dm + 0x88 + 8 * i);
            if (!p) continue;
            IOService *pfb = *(IOService *const volatile *)(p + 0x98);
            const char *ready = nullptr;
            if (!fbReadyForRegistration(pfb, &ready)) {
#ifdef NMX_XEGFX
                // X3j (hardware 12-15 22:21, black screen): the family had already made a pipe for the external
                // framebuffer, whose XeGfxL0Ready comes 3 s after its start -- 20 ms too late for the boot sequence.
                // Refusing the WHOLE mode change then failed the boot arm (Metal never armed, iop 0), and WindowServer
                // crash-looped (copy_forward 0xe00002c7, push_surface assert).  A not-yet-ready external display only
                // skips its own pipe; it gets the mode change when the X3 step registers it a moment later.
                if (nvXeIsExtFB(pfb)) {
                    skip |= 1u << i;
                    ALOG("deliverModeChange(%s): pipe %u is the external display, not ready yet (%s) -- delivering to the "
                         "other pipe(s) now, this one when it registers", whyTag, i, ready);
                    continue;
                }
#endif
                ALOG("deliverModeChange(%s): pipe %u drives %p (%s) -- NOT delivering the mode change",
                     whyTag, i, pfb, ready);
                return false;
            }
        }
        deliverModeChange(skip);
        return true;
    }
    void deliverModeChange(uint32_t skip = 0) {
        if (!fDM) return;
        uint8_t *dm = (uint8_t *)fDM;
        ALOG("  delivering display_mode_will_change/did_change (nest %u, pipes %u)",
             *(const volatile uint32_t *)(dm + 0x10c), *(const volatile uint32_t *)(dm + 0x108));
        // X3b (extdisp-extend, hardware 12-15 18:53): the family's mode change takes a PIPE index and activates only
        // that pipe.  Delivering it for pipe 0 alone left the external display's pipe 1 inactive (GATES: pipe 1
        // active(+0x298) = 0), so WindowServer listed the display but never sent it a transaction (pipe_perform ==
        // head-4 flips, iop_ok_h5 0) and the monitor stayed black.  Deliver it to every pipe; with one pipe (no X3)
        // this is exactly the old (0, 0) pair.
        uint32_t n = *(const volatile uint32_t *)(dm + 0x108);
        if (n == 0 || n > 8) n = 1;
        for (uint32_t i = 0; i < n; i++) {
            if (skip & (1u << i)) continue;   // X3j: a pipe whose framebuffer is not ready yet
            fDM->display_mode_will_change(i);
            fDM->display_mode_did_change(i);
        }
        reportPipeGates("after deliverModeChange");
    }
    void reportPipeGates(const char *when) {
        uint8_t accelFlags = *(const volatile uint8_t *)((const uint8_t *)this + 0xc78);
        ALOG("  GATES %s: accel+0xc78 = 0x%02x (enabled bit 0x2 %s)",
             when, accelFlags, (accelFlags & 0x2) ? "SET" : "CLEAR <- kIOReturnNotReady");
        if (!fDM) return;
        uint8_t *dm = (uint8_t *)fDM;
        uint32_t n = *(const volatile uint32_t *)(dm + 0x108);
        if (n > 8) { ALOG("  GATES %s: implausible pipe count %u -- not walking it", when, n); return; }
        for (uint32_t i = 0; i < n; i++) {
            uint8_t *p = *(uint8_t **)(dm + 0x88 + 8 * i);
            if (!p) { ALOG("  GATES %s: pipe %u is NULL", when, i); continue; }
            ALOG("  GATES %s: pipe %u active(+0x298) = %u, wsaaDefer(+0x282) = %u",
                 when, i, *(const volatile uint8_t *)(p + 0x298), *(const volatile uint8_t *)(p + 0x282));
        }
    }
    unsigned registerPendingLocked(const char *why) {
        unsigned added = 0;
        for (unsigned i = 0; i < kNvMaxFB; i++) {
            IOService *fb = fFBs[i];
#ifdef NMX_XEGFX
            // Head 4 has two candidates: the placeholder (fFBs[4]) and the KMS adapter (fKmsFB).  Use the adapter only
            // when its start gate is open and the placeholder's is not; otherwise the placeholder path is exactly the
            // one that ran before M3d.  Selection happens here, at registration time, because the gate properties are
            // published after start() returned -- later than the first-publish notification that filled the slots.
            if (i == 4 && fKmsFB && fKmsFB != fb) {
                const char *kmsGate = xgXeGfxFBGate(fKmsFB);
                const char *curGate = fb ? xgXeGfxFBGate(fb) : nullptr;
                if (kmsGate && !curGate) {
                    ALOG("  %s: head 4 -> %s (gate %s open; placeholder %s)", why, xgXeGfxFBClass(fKmsFB), kmsGate,
                         fb ? "not ready" : "absent");
                    fb = fKmsFB;
                }
            }
#endif
            if (!fb) {
                // The Intel panel (index 4, NMIntelFB) does not wait for NVIDIA heads that never publish: a machine with one
                // monitor publishes only head 0, and the walk stopped there, so the Intel head got no pipe (measured 10-10,
                // published 0x11 registered 0x1). Pipes are found by their framebuffer pointer, not their number.
                if (gNvIgpu && i < 4 && ((gNvHeadsPublished >> 4) & 1)) { i = 3; continue; }
                if (gNvHeadsPublished >> i)
                    ALOG("  %s: index %u has not published (published 0x%x): stopping, so no head above it gets a pipe "
                         "this walk", why, i, gNvHeadsPublished);
                break;
            }
            if (fFBRegistered & (1u << i)) continue;
            if (i == 4 && !gNvIgpu) break;   // the Intel panel waits for debug.xegfxaccel_igpu=1
            const char *ready = nullptr;
            if (!fbReadyForRegistration(fb, &ready)) {
                ALOG("  %s: index %u (%s) is not registrable yet (%s) -- stopping this walk", why, i,
                     fb->getName() ? fb->getName() : "?", ready);
                break;
            }
            unsigned b = fDM->getFramebufferCount();
            uint8_t *dm = (uint8_t *)fDM;
            // The family also discovers framebuffers itself. Its notification
            // can win the race with this walk; identify the existing pipe by
            // its actual framebuffer, never by a count increment or head ID.
            auto findPipe = [&](unsigned count, void **out, unsigned *slot) {
                if (count > 8) return false;
                unsigned matches = 0;
                for (unsigned j = 0; j < count; ++j) {
                    void *p = *(void *const volatile *)(dm + 0x88 + 8 * j);
                    if (!p) return false;
                    if (*(IOService *const volatile *)((const uint8_t *)p + 0x98) == fb) {
                        *out = p; *slot = j; ++matches;
                    }
                }
                return matches == 1;
            };
            if (b > 8) {
                ALOG("  %s: implausible pipe count %u -- refusing registration", why, b);
                break;
            }
#ifdef NMX_XEGFX
            // KMS owns real framebuffer resources. The family's initial pipe
            // setup can request their CPU mappings before found_framebuffer
            // returns, so both gates must precede it and Metal publication.
            // The CPU-only placeholder continues to use its existing path.
            if (nvXeIsKmsFB(fb)) {
                gNvScanout = 1;
                gNvAperture = 1;
                setProperty("XeGfxAccelKmsMemoryEnabled", kOSBooleanTrue);
                ALOG("  %s: KMS scanout and resource aperture enabled before pipe registration", why);
            }
            ALOG("  %s: %s at index %u passed the start gate %s -- registering it", why,
                 xgXeGfxFBClass(fb), i, xgXeGfxFBGate(fb));
#endif
            void *pipe = nullptr;
            unsigned pipeSlot = 0;
            bool adopted = findPipe(b, &pipe, &pipeSlot);
            if (!adopted) {
                ALOG("  %s: calling found_framebuffer(%s index %u) -- count before %u", why, fb->getName(), i, b);
                fDM->found_framebuffer((IOFramebuffer *)fb);
            }
            unsigned c = fDM->getFramebufferCount();
            // Re-scan as well: the family may have added the matching pipe
            // between our first scan and found_framebuffer (which deduplicates).
            if (!findPipe(c, &pipe, &pipeSlot)) {
                if (c == b + 1 && b < 8 &&
                    !*(void *const volatile *)(dm + 0x88 + 8 * b)) {
                    *(volatile uint32_t *)(dm + 0x108) = b;
                    ALOG("  %s: NULL pipe in new slot %u -- restored count to %u", why, b, b);
                }
                ALOG("  %s: index %u has no unique matching pipe (count %u -> %u); not registered", why, i, b, c);
                break;
            }
#ifdef NMX_XEGFX
            if (fb == fKmsFB && !fFB && OSCompareAndSwapPtr(nullptr, fb, (void *volatile *)&fFB))
                ALOG("  %s: head 4 -> %s is now the primary framebuffer", why, xgXeGfxFBClass(fb));
#endif
            ALOG("  %s: index %u -> pipe %u (%p), count %u (%s)", why, i, pipeSlot, pipe, c,
                 adopted ? "adopted existing family pipe" : "matched after registration");
            fFBRegistered |= 1u << i;
            gNvHeadsRegistered = fFBRegistered;
            gNvHeadsPiped |= 1u << i;
#ifdef NMX_XEGFX
            // M3d: the head-4 pipe is the display pipe now.  This is the first moment the adapter is genuinely driving
            // the panel through us, so (re)publish the present API: from here the adapter may call xgFlipPresent.
            if (fb == fKmsFB) nvXePublishPresentAPI(fb, "head 4 piped", this);
#endif
            added++;
        }
        return added;
    }
    void publishArmLocked() {
#ifdef NMX_XEGFX
        if (nvXeIsKmsFB(fFB) && (!gNvScanout || !gNvAperture)) {
            ALOG("KMS memory gates incomplete -- Metal arm remains closed");
            return;
        }
#endif
        gNvAccelArmed = 1;
        if (fMetalPlugin && !getProperty("MetalPluginName")) {
            setProperty("MetalPluginName", fMetalPlugin);
            ALOG("  MetalPluginName restored -- a NEW process that asks Metal for this accelerator "
                 "can now load the plugin (already-running ones will not)");
        }
        if (!getProperty("IOGLBundleName")) {
            setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
            ALOG("  IOGLBundleName=AppleMetalOpenGLRenderer -- NEW GL processes get a hardware renderer over Metal");
        }
        ALOG("  debug.xegfxaccelfb now reads 1 -- armed-only Metal clients may have a device THIS BOOT ONLY "
             "(heads published 0x%x, registered 0x%x, piped 0x%x)", gNvHeadsPublished, gNvHeadsRegistered, gNvHeadsPiped);
    }
    void onCountGrewLocked() {
        if (deliverModeChangeIfPipesReady("count grew")) publishArmLocked();
        else ALOG("mode change rejected -- Metal arm remains closed");
    }
    void registerFramebuffer(int how) {
        if (fRegLock) IOLockLock(fRegLock);
        registerFramebufferLocked(how);
        if (fRegLock) IOLockUnlock(fRegLock);
    }
    bool registerFramebufferLocked(int how) {
        if (!fDM) { ALOG("registerFramebuffer(%d): no display machine", how); return false; }
        IOService *candidate = fFB;
#ifdef NMX_XEGFX
        // The claim adapter is parked until registerPendingLocked selects it.
        // With no IntelFB placeholder, fFB is intentionally null until that
        // registration. Test the same candidate here instead of returning
        // before the selection can run. Closed start gates still defer.
        if (fKmsFB && xgXeGfxFBGate(fKmsFB) && !xgXeGfxFBGate(candidate))
            candidate = fKmsFB;
#endif
        if (!candidate) { ALOG("registerFramebuffer(%d): no framebuffer has published yet", how); return false; }
        const char *ready = nullptr;
        if (!fbReadyForRegistration(candidate, &ready)) {
            ALOG("registerFramebuffer(%d): %s is not registrable yet (%s) -- deferring, no display pipe",
                 how, candidate->getName(), ready);
            return false;
        }
        unsigned before = fDM->getFramebufferCount();
        unsigned reconciled = 0;
        ALOG("registerFramebuffer(%d): framebuffer count before = %u", how, before);
        if (how == 2) {
            if (before != 0) ALOG("  already %u -- refusing to re-run the family's sweep", before);
            else { ALOG("  re-running IOAccelDisplayMachine::start(pci) -- the family's own sweep"); fDM->start(fPCI); }
        } else {
            reconciled = registerPendingLocked("sysctl");
        }
        unsigned after = fDM->getFramebufferCount();
        ALOG("  framebuffer count after = %u", after);
        if (reconciled || (how == 2 && after > before)) { onCountGrewLocked(); return true; }
        return false;
    }
#ifdef NMX_XEGFX
    // --- M4a: boot-armed auto-configuration, defined out of line below (it needs the iop/flip globals) -----------
    // The same five actions userspace drives by hand, run by a kernel thread inside this kext so they happen before
    // loginwindow/WindowServer asks for a Metal device.  The manual debug.xegfxaccelfb path is untouched.
    int fBootArmed = 0;                       // 0 idle, 1 a sequence is running, 2 it finished (see gBootArmState)
    bool bootArmRequested(const char **why, int *source);
    void bootArmStart(const char *why, int source);
    bool bootHeadReady(const char **cls, const char **gate);
    void bootArmRun(void);
    void bootArmFinish(int ok, const char *msg);
    static void bootArmThread(void *p0, int resume);
#endif
    const OSSymbol *fSymAlloc = nullptr, *fSymFree = nullptr;
    IOReturn askFramebufferForVram(struct NVRMVramRequest *r, bool alloc) {
#ifdef NMX_XEGFX
        // the Intel GPU has no VRAM: "vidmem" is wired system memory with a CPU mapping. phys is a made-up, never
        // reused address that only names the allocation (the family wants one); nothing maps it, see the aperture
        if (alloc) {
            IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
                kIODirectionInOut | kIOMemoryKernelUserShared, r->size, 4096);
            if (!b) return kIOReturnNoMemory;
            if (b->prepare() != kIOReturnSuccess) { b->release(); return kIOReturnNoMemory; }
            r->handle = b; r->kva = b->getBytesNoCopy(); r->actualSize = b->getLength();
            r->phys = OSAddAtomic64((SInt64)((r->actualSize + 0x1fffff) & ~0x1fffffull), &gXeFakePhys);
            return kIOReturnSuccess;
        }
        if (IOBufferMemoryDescriptor *b = OSDynamicCast(IOBufferMemoryDescriptor, (OSObject *)r->handle)) {
            b->complete(); b->release();
        }
        return kIOReturnSuccess;
#endif
        if (!fFB) return kIOReturnNotAttached;
        if (!fSymAlloc) fSymAlloc = OSSymbol::withCStringNoCopy(NVRM_VRAM_FN_ALLOC);
        if (!fSymFree)  fSymFree  = OSSymbol::withCStringNoCopy(NVRM_VRAM_FN_FREE);
        const OSSymbol *fn = alloc ? fSymAlloc : fSymFree;
        if (!fn) return kIOReturnNoMemory;
        return fFB->callPlatformFunction(fn, false, r, nullptr, nullptr, nullptr);
    }
    IOReturn askFramebufferForScanout(struct NVRMVramRequest *r, IOService *fb = nullptr) {
        if (!fb) fb = fFB;
        if (!fb) return kIOReturnNotAttached;
#ifdef NMX_XEGFX
        // M3d: the KMS adapter answers with its own 80-byte v2 descriptor, not with the old 5x u32 VRAM answer, and a
        // NotReady from it means "no scanout yet" -- deliberately NOT described from the boot aperture: that fallback
        // exists for the placeholder path only, whose behaviour must stay byte-identical.  An adapter that has not
        // allocated its scanout leaves the pipe without a resource instead of pointing it at stale boot memory.
        if (nvXeIsKmsFB(fb) || nvXeIsExtFB(fb)) return nvXeKmsScanoutInfo(fb, r);   // X3: the ext FB answers the same v2
#endif
        if (!fSymScanout) fSymScanout = OSSymbol::withCStringNoCopy(NVRM_VRAM_FN_SCANOUT);
        IOReturn ret = fb->callPlatformFunction(fSymScanout, false, r, nullptr, nullptr, nullptr);
#ifdef NMX_XEGFX
        // Apple's boot framebuffer on our iGPU does not speak the VRAM ABI: describe its scan-out from its own aperture
        // and current mode, a CPU mapping only, so frames take the copy path (NMIntelFB at boot left the panel on text)
        if (ret != kIOReturnSuccess)
            if (IOFramebuffer *ifb = OSDynamicCast(IOFramebuffer, fb)) ret = describeBootFramebuffer(ifb, r);
#endif
        return ret;
    }
#ifdef NMX_XEGFX
    IOMemoryMap *fBootFBMap = nullptr;
    IOPhysicalAddress fBootFBPhys = 0;
    // asked on every copied frame: filled once, then served from here. Each ask used to call into IONDRV outside its
    // gate ("_doStatus not gated"); the desktop ran two hours on the Intel GPU and then one CPU stopped answering
    // right after such a call (N-258, panic 00:17). The boot mode never changes under us.
    struct NVRMVramRequest fBootDesc = {};
    bool fBootDescOK = false;
    IOReturn describeBootFramebuffer(IOFramebuffer *ifb, struct NVRMVramRequest *r) {
        if (fBootDescOK) {
            r->kva = fBootDesc.kva; r->phys = fBootDesc.phys; r->width = fBootDesc.width; r->height = fBootDesc.height;
            r->pitch = fBootDesc.pitch; r->actualSize = fBootDesc.actualSize; r->size = fBootDesc.size;
            return kIOReturnSuccess;
        }
        IODisplayModeID mode = 0; IOIndex depth = 0; IOPixelInformation pi = {};
        if (ifb->getCurrentDisplayMode(&mode, &depth) != kIOReturnSuccess ||
            ifb->getPixelInformation(mode, depth, kIOFBSystemAperture, &pi) != kIOReturnSuccess) {
            ALOG("boot framebuffer %s: no current mode / pixel information", ifb->getName());
            return kIOReturnNotReady;
        }
        if (!fBootFBMap) {
            IODeviceMemory *mem = ifb->getApertureRange(kIOFBSystemAperture);
            if (!mem) { ALOG("boot framebuffer %s: no system aperture", ifb->getName()); return kIOReturnNoMemory; }
            fBootFBPhys = mem->getPhysicalAddress();
            fBootFBMap = mem->map(kIOMapWriteCombineCache);
            mem->release();
            if (!fBootFBMap) { ALOG("boot framebuffer %s: aperture map failed", ifb->getName()); return kIOReturnNoMemory; }
        }
        r->kva = (void *)fBootFBMap->getVirtualAddress();
        // the aperture's real address: the family wants a scanout resource on the pipe before it marks it active and
        // sends transactions (N-253: phys 0 = CPU-only, no resource, pipe never active, no frames)
        r->phys = fBootFBPhys;
        r->width = pi.activeWidth; r->height = pi.activeHeight; r->pitch = pi.bytesPerRow;
        r->actualSize = fBootFBMap->getLength(); r->size = r->actualSize;
        ALOG("boot framebuffer %s: %u x %u pitch %u, %llu bytes at %p (CPU copy target)", ifb->getName(), r->width,
             r->height, r->pitch, (unsigned long long)r->actualSize, r->kva);
        fBootDesc.kva = r->kva; fBootDesc.phys = r->phys; fBootDesc.width = r->width; fBootDesc.height = r->height;
        fBootDesc.pitch = r->pitch; fBootDesc.actualSize = r->actualSize; fBootDesc.size = r->size;
        fBootDescOK = r->kva && r->pitch && r->height;
        return kIOReturnSuccess;
    }
#endif
    const OSSymbol *fSymScanout = nullptr;
    IOService *pipeFramebuffer(const void *pipe, unsigned *idx) {
        if (!pipe) return nullptr;
        IOService *fb = *(IOService *const volatile *)((const uint8_t *)pipe + 0x98);
        if (!fb) return nullptr;
        for (unsigned i = 0; i < kNvMaxFB; i++)
            if (fFBs[i] == fb) { if (idx) *idx = i; return fb; }
#ifdef NMX_XEGFX
        // The claim adapter stays in the alternative slot. Pipe init can ask
        // for scanout before found_framebuffer returns and sets fFB primary.
        if (fb == fKmsFB && xgXeGfxFBGate(fb)) {
            if (idx) *idx = 4;
            return fb;
        }
#endif
        return nullptr;
    }
    IOService *fNVRM = nullptr;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE {
#ifdef NMX_XEGFX
        if (type == 0x58474452u) {   // 'XGDR'
            IOService *carrier = nullptr;
            for (unsigned i = 0; i < NV_CARRIERS && !carrier; i++)
                carrier = fCarriers[(fCarrierNext + i) % NV_CARRIERS];
            fCarrierNext++;
            IOAccelXeGfxDRMClient *uc = OSTypeAlloc(IOAccelXeGfxDRMClient);
            if (!uc || !carrier || !uc->initWithTask(owningTask, securityID, type)) { if (uc) uc->release(); return kIOReturnNoResources; }
            if (!uc->attach(carrier)) { uc->release(); return kIOReturnInternalError; }
            if (!uc->start(carrier)) { uc->detach(carrier); uc->release(); return kIOReturnInternalError; }
            if (fUcLogged < 40) { fUcLogged++; ALOG("newUserClient('XGDR') -> DRM ioctl client for pid %d", proc_selfpid()); }
            *handler = uc;
            return kIOReturnSuccess;
        }
#endif
        if ((type & 0xFFFF0000u) != 0x4E560000u) {
            IOReturn fr = IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, handler);
            if (fUcLogged < 40) { fUcLogged++;
                ALOG("newUserClient(type %u / 0x%x) -> family returned 0x%x, client %s",
                     (unsigned)type, (unsigned)type, (unsigned)fr,
                     (handler && *handler) ? (*handler)->getMetaClass()->getClassName() : "(none)"); }
            return fr;
        }
#ifdef NMX_ACCEL
        // NVIDIA RM clients are NVK's; RADV and ANV talk to NMXGPU's DRM device nodes instead
        ALOG("newUserClient(0x%x): an NVIDIA RM client type on an AMD/Intel accelerator -- refused", type);
        return kIOReturnUnsupported;
#endif

        if (!fNVRM) {
            OSDictionary *m = serviceMatching("NVRM");
            if (m) fNVRM = waitForMatchingService(m, 100ULL * 1000 * 1000);
        }
        if (!fNVRM) { ALOG("newUserClient(0x%x): no NVRM service", type); return kIOReturnNotAttached; }

        const OSSymbol *fnSym = OSSymbol::withCStringNoCopy("nvNewAccelClient");
        if (!fnSym) return kIOReturnNoMemory;
        IOUserClient *uc = nullptr;
        IOReturn r = fNVRM->callPlatformFunction(fnSym, false, (void *)owningTask,
                                                 (void *)(uintptr_t)(type & 0xFFFFu), &uc, nullptr);
        fnSym->release();
        if (r != kIOReturnSuccess || !uc) { ALOG("newUserClient(0x%x): NVRM refused (0x%x)", type, r); return r ? r : kIOReturnNoResources; }

        IOService *carrier = nullptr;
        for (unsigned i = 0; i < NV_CARRIERS && !carrier; i++)
            carrier = fCarriers[(fCarrierNext + i) % NV_CARRIERS];
        fCarrierNext++;
        if (!carrier) {
            ALOG("newUserClient(0x%x): NO CARRIER available -- refusing rather than attaching to the "
                 "accelerator, which sleeps at ~1019 children", type);
            uc->release(); return kIOReturnNoResources;
        }
        if (!uc->attach(carrier))  { ALOG("newUserClient(0x%x): attach failed", type); uc->release(); return kIOReturnInternalError; }
        if (!uc->start(carrier))   { ALOG("newUserClient(0x%x): start failed", type); uc->detach(carrier); uc->release(); return kIOReturnInternalError; }
        ALOG("newUserClient(0x%x) -> %s on the ACCELERATOR (rm type %u)", type, uc->getMetaClass()->getClassName(), type & 0xFFFFu);
        *handler = uc;
        return kIOReturnSuccess;
    }
    static void triggerFromSysctl(int how) {
        if (!gAccel) { ALOG("sysctl debug.xegfxaccelfb=%d but no NVAccel is running", how); return; }
        if (how >= 4) gNvAperture = 1;
        if (how >= 3) {
            gNvScanout = 1;
            ALOG("  level %d: registering any published head that has no pipe yet", how);
            if (gAccel->fRegLock) IOLockLock(gAccel->fRegLock);
            if (gAccel->registerFramebufferLocked(1))
                ALOG("sysctl debug.xegfxaccelfb=%d: scanout-backed display pipe ENABLED; the registration just delivered the mode "
                     "change -- not delivering it twice", how);
            else {
                ALOG("sysctl debug.xegfxaccelfb=%d: scanout-backed display pipe ENABLED, re-delivering the mode change", how);
                if (gAccel->deliverModeChangeIfPipesReady("sysctl"))
                    gAccel->publishArmLocked();
            }
            if (gAccel->fRegLock) IOLockUnlock(gAccel->fRegLock);
            return;
        }
        gAccel->registerFramebuffer(how);
    }
    static void enableFromHook(const char *why) {
        if (!gAccel) return;
        gAccel->enableAccelerator();
        gAccel->fEnableCount++;
        ALOG("enableAccelerator() from %s (call #%u)", why, gAccel->fEnableCount);
        gAccel->setProperty("NVAccelEnabledFrom", why);
        gAccel->setProperty("NVAccelEnableCount", gAccel->fEnableCount, 32);
    }
    unsigned fEnableCount = 0;
    unsigned fUcLogged = 0;
    virtual IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE {
        ALOG("probe(%s) score %d", provider ? provider->getName() : "?", score ? (int)*score : 0);
        if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider)) {
            const unsigned cls = pci->configRead8(0x0B), sub = pci->configRead8(0x0A);
            const unsigned ven = pci->configRead16(0x00), dev = pci->configRead16(0x02);
#ifdef NMX_ACCEL
            static const char *const kind = "AMD/Intel";
            if (cls != 0x03 || (ven != 0x1002 && ven != 0x8086)) {
#else
            static const char *const kind = "NVIDIA";
            if (cls != 0x03 || (sub != 0x00 && sub != 0x02) || ven != 0x10de || dev < 0x0020) {
#endif
                ALOG("%04x:%04x class %02x.%02x is not an %s display device we support - not claiming",
                     ven, dev, cls, sub, kind);
                return NULL;
            }
            ALOG("%s display device %04x:%04x class %02x.%02x - claiming", kind, ven, dev, cls, sub);
        }
        return IOGraphicsAccelerator2::probe(provider, score);
    }
    virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
#ifdef NMX_ACCEL
        // <wtl> native-display §32.19: only -nvoff / nullmoth-remove turn this accelerator off, not NVRM's start counter.
        // That counter is the NVIDIA card's: NVRMFB clears it when that card's display path is up, and a panic before the
        // clear reaches NVRAM leaves it behind.  At 2 the Intel display came up with no accelerator, WindowServer could
        // not open the framebuffer and aborted (black screen, then IntelFB).  The Intel display has its own guard.
        { char a[8]; if (PE_parse_boot_argn("-nvoff", a, sizeof a)) return false;
          if (IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane)) {
              OSObject *f = o->copyProperty("nullmoth-remove"); o->release();
              if (f) { f->release(); ALOG("nullmoth-remove is set - not starting"); return false; } } }
#else
        { if (nvrm_driver_off()) return false; }
#endif
#ifdef NMX_ACCEL
        // NMXGPU decides which AMD/Intel GPUs are driven (nmxamd=1 / nmxintel=1 / nullmoth-gpu); this accelerator only
        // starts on a device it has claimed, so a GPU macOS drives itself never gets a second accelerator
        // No waiting here: NMXGPU attaches from a thread once the disks with its firmware are mounted, and mounting waits
        // for matching to settle - a start() that blocked matching for the claim would hold the boot at the logo. NMXGPU
        // re-runs matching on the device (registerService) after it sets nmxgpu-claimed, which offers it here again.
        if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider)) {
            if (pci->getProperty("nmxgpu-claimed") != kOSBooleanTrue) {
                ALOG("NMXGPU has not claimed %04x:%04x yet - not starting now; offered again when it does",
                     pci->configRead16(0x00), pci->configRead16(0x02));
                return false;
            }
            ALOG("NMXGPU drives %04x:%04x - starting", pci->configRead16(0x00), pci->configRead16(0x02));
        }
#else
        uint32_t gate = 0;
        if (!PE_parse_boot_argn("nvaccel", &gate, sizeof gate) || !gate) { ALOG("boot-arg nvaccel=1 absent: NOT starting (boot-loop guard)"); return false; }
        if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider)) {
            unsigned waited = 0;
            while (pci->getProperty("nvrm-claimed") != kOSBooleanTrue && waited < 300) { IOSleep(100); waited++; }
            if (pci->getProperty("nvrm-claimed") != kOSBooleanTrue) {
                ALOG("NVRM never claimed %04x:%04x in 30 s - NOT starting the accelerator on a GPU with no RM",
                     pci->configRead16(0x00), pci->configRead16(0x02));
                return false;
            }
            ALOG("NVRM owns %04x:%04x (waited %u ms) - starting", pci->configRead16(0x00), pci->configRead16(0x02), waited * 100);
        }
#endif
        ALOG("start(%s): calling IOGraphicsAccelerator2::start — the family's own bring-up", provider ? provider->getName() : "?");
        bool r = IOGraphicsAccelerator2::start(provider);
        ALOG("IOGraphicsAccelerator2::start -> %d", r);
        if (r) {
            // Tells the Metal plugin that NVResource::pageoff waits for a surface WindowServer's GPU is still writing
            // (nvSurfWaitReady). Only then does the plugin mark WindowServer's surfaces newest in VRAM at commit; with an
            // accelerator that does not wait, that mark would let a CPU lock or a copied present read a surface before
            // its pixels landed, so the plugin keeps marking them after the GPU finishes.
            setProperty("NVAccelSurfaceWait", 1ULL, 32);
            registerService(); ALOG("registerService() called — Metal can now find MetalPluginName=%s", "NVMTLDriver");
            gAccel = this; gEnableAccel = &NVAccel::enableFromHook; gXeAccelObj = this;
            for (unsigned i = 0; i < NV_CARRIERS; i++) {
                IOAccelNVRMCarrier *c = OSTypeAlloc(IOAccelNVRMCarrier);
                if (!c) break;
                if (!c->init()) { c->release(); break; }
                if (!c->attach(this)) { c->release(); break; }
                if (!c->start(this)) { c->detach(this); c->release(); break; }
                fCarriers[i] = c;
            }
            { unsigned n = 0; for (unsigned i = 0; i < NV_CARRIERS; i++) if (fCarriers[i]) n++;
              ALOG("user-client carriers: %u of %u ready (each holds ~1019 clients before "
                   "IOService::attach starts sleeping)", n, (unsigned)NV_CARRIERS); }
            enableFromHook("start");
            fPCI = OSDynamicCast(IOPCIDevice, provider);
#ifdef NMX_XEGFX
            // vblank sync: the display pipe's frame counter lives in BAR0 (display 14 register offsets, the same
            // snapshot AGDC reads).  A read-only uncached map is enough and stays mapped for the boot.
            if (fPCI) {
                IOMemoryDescriptor *bar = fPCI->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
                IOMemoryMap *map = bar ? bar->map(kIOMapInhibitCache) : nullptr;
                if (map && map->getLength() >= 0x71000) {
                    gDispMmio = (volatile uint32_t *)map->getVirtualAddress();
                    gDispMmioLen = map->getLength();
                    gGsMmioLen = map->getLength();   // GS1: GT registers 0xc60 / 0x138108 live in the same BAR
                    ALOG("display MMIO %p: frames are copied right after the panel's vblank", gDispMmio);
                } else {
                    if (map) map->release();
                    ALOG("display MMIO unavailable: frames are copied as soon as WindowServer sends them");
                }
            }
#endif
            ALOG("display machine framebuffer count after the family sweep = %u", fDM ? fDM->getFramebufferCount() : 0xFFFFFFFFu);
            fRegLock = IOLockAlloc();
            ALOG("multi-head: up to %u heads, registration lock %p%s", kNvMaxFB, fRegLock,
                 fRegLock ? "" : " -- NULL: two sysctl writers could interleave a registration");
#if defined(NMX_XEGFX)
            // over XeGfx the Intel GPU owns the built-in panel: NMIntelFB publishes it as head 4 and WindowServer
            // composites here once debug.xegfxaccelfb=1 registered it; frames reach the panel through the CPU copy path
            nvaccelInstallSysctl();
            gNvHeadless = 0;
            gsInstall(this, fPCI);   // GS1: GPU sensors in PerformanceStatistics (iStat Menus, Activity Monitor)
            ALOG("Intel accelerator over XeGfx: watching for NMIntelFB / XeGfxFramebuffer (head 4); register with sysctl debug.xegfxaccelfb=1");
            if (OSDictionary *im = serviceMatching("NMIntelFB")) {
                fIntelNote = addMatchingNotification(gIOFirstPublishNotification, im, &NVAccel::fbPublished, this, nullptr, 0);
                im->release();
            }
            // without NMIntelFB the panel stays on Apple's boot framebuffer (IONDRVFramebuffer) on this same iGPU
            if (OSDictionary *bm = serviceMatching("IONDRVFramebuffer")) {
                fBootNote = addMatchingNotification(gIOFirstPublishNotification, bm, &NVAccel::fbPublished, this, nullptr, 0);
                bm->release();
            }
            // and XeGfxIntelFB publishes the panel under an Intel class name (CoreDisplay's vendor check, I-108)
            if (OSDictionary *xm = serviceMatching("XeGfxIntelFramebuffer")) {
                fXeNote = addMatchingNotification(gIOFirstPublishNotification, xm, &NVAccel::fbPublished, this, nullptr, 0);
                xm->release();
            }
            // the KMS adapter XeGfxFramebuffer is a direct IOFramebuffer subclass, so neither of the two notifiers above
            // ever sees it: give it its own (fbPublished rejects the wrong device and the wrong class)
            if (OSDictionary *km = serviceMatching("XeGfxFramebuffer")) {
                fKmsNote = addMatchingNotification(gIOFirstPublishNotification, km, &NVAccel::fbPublished, this, nullptr, 0);
                km->release();
            }
            // X3: XeGfxDisplay's external-display framebuffer (its own class, head 5)
            if (OSDictionary *xm2 = serviceMatching("XeGfxExtFramebuffer")) {
                fExtNote = addMatchingNotification(gIOFirstPublishNotification, xm2, &NVAccel::fbPublished, this, nullptr, 0);
                xm2->release();
            }
            // M4a: arm the accelerated desktop from the kernel when THIS boot asked for it (boot argument or the
            // XeGfxBootArm property).  Without a trigger nothing changes: the manual sysctls stay the only way.
            {
                const char *armWhy = nullptr; int armSource = 0;
                if (bootArmRequested(&armWhy, &armSource)) bootArmStart(armWhy, armSource);
            }
            OSDictionary *fbm = nullptr;
#elif defined(NMX_ACCEL)
            // AMD/Intel: the Metal device is for apps; WindowServer draws into NMXGPU's framebuffer, and the plugin copies
            // finished frames into the IOSurfaces it reads (the headless path NVIDIA laptops use)
            nvaccelInstallSysctl();
            gNvHeadless = 1;
            setProperty("NMXAccelHeadless", kOSBooleanTrue);
            ALOG("AMD/Intel accelerator up: Metal device for apps, frames copied to the framebuffer WindowServer draws");
            OSDictionary *fbm = nullptr;
#else
            OSDictionary *fbm = serviceMatching("NVRMNVDAFramebuffer");
#endif
            if (fbm) {
                fFBNote = addMatchingNotification(gIOFirstPublishNotification, fbm, &NVAccel::fbPublished, this, nullptr, 0);
                fbm->release();
                ALOG("watching for NVRMFramebuffer to publish -> notifier %p", fFBNote);
                // a laptop whose built-in panel is on the Intel GPU: NMIntelFB publishes as head 4 of this accelerator
                if (OSDictionary *im = serviceMatching("NMIntelFB")) {
                    fIntelNote = addMatchingNotification(gIOFirstPublishNotification, im, &NVAccel::fbPublished, this, nullptr, 0);
                    im->release();
                    ALOG("watching for an Intel built-in panel (NMIntelFB) -> notifier %p", fIntelNote);
                }
                nvaccelInstallSysctl();
                if (getProperty("MetalPluginName")) {
                    OSObject *mp = getProperty("MetalPluginName"); if (mp) mp->retain();
                    fMetalPlugin = mp;
                    removeProperty("MetalPluginName");
                    ALOG("MetalPluginName withheld -- nothing will load the Metal plugin until "
                         "`sysctl -w debug.xegfxaccelfb=1` puts it back, and a reboot takes it away again");
                    armHeadlessCheck();
                }
            } else ALOG("serviceMatching(NVRMFramebuffer) returned NULL -- cannot watch for the framebuffer");
        }
        return r;
    }
    virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE {
        ALOG("stop");
#ifdef NMX_XEGFX
        gsUninstall(this);
#endif
        IOGraphicsAccelerator2::stop(provider);
    }
    virtual IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NVAccel, IOGraphicsAccelerator2)
NVAccel *NVAccel::gAccel = nullptr;

bool NVDisplayMachine::display_mode_will_change(unsigned int fbIndex)
{
    OSAddAtomic64(1, &gCntDmWillChange);
#ifdef NMX_XEGFX
    const uint8_t *self = reinterpret_cast<const uint8_t *>(this);
    void *const dmAccel = *reinterpret_cast<void *const volatile *>(self + 0x128);
    const uint32_t mc = *reinterpret_cast<const volatile uint32_t *>(self + 0x10c);
    if (dmAccel && dmAccel == static_cast<void *>(NVAccel::gAccel)) {
        const uint32_t aflags = *reinterpret_cast<const volatile uint32_t *>(
            reinterpret_cast<const uint8_t *>(dmAccel) + 0xc78);
        if ((aflags & 0x1u) != 0u && mc > 0u) {
            const SInt64 n = OSAddAtomic64(1, &gCntDmDupSleepSkip);
            ALOG("DM display_mode_will_change(%u): already asleep (flags=0x%x, mc=%u) -- skipping duplicate WillSleep (#%lld)",
                 fbIndex, aflags, mc, (long long)n);
            return true;
        }
    }
#endif
    return IOAccelLegacyDisplayMachine::display_mode_will_change(fbIndex);
}

#ifdef NMX_XEGFX
bool NVResource::init(IOGraphicsAccelerator2 *accel, IOAccelShared2 *shared, unsigned int flags)
{
    const bool trace = !shared && (flags & 0x40u);
    if (trace) ALOG_RL("resource init BEGIN flags=0x%x shared=%p", flags, shared);
    bool ok = IOAccelResource2::init(accel, shared, flags);
    if (trace) ALOG_RL("resource init END ok=%d", ok);
    return ok;
}

bool NVDisplayPipe::init(IOGraphicsAccelerator2 *accel, IOAccelDisplayMachine *machine,
                         IOFramebuffer *fb, unsigned int index)
{
    ALOG("pipe init BEGIN index=%u controller=%s", index,
         fb && fb->getWorkLoop() ? "READY" : "MISSING");
    bool ok = IOAccelLegacyDisplayPipe::init(accel, machine, fb, index);
    ALOG("pipe init END index=%u ok=%d", index, ok);
    return ok;
}
#endif

IOAccelMemory *NVDisplayPipe::initFramebufferResource(unsigned int index, IOAccelResource2 *res)
{
#ifdef NMX_XEGFX
    OSIncrementAtomic64(&gCntPipeInit);
#endif
    if (!gNvScanout) {
        ALOG("NVDisplayPipe::initFramebufferResource(index %u): scanout gate CLOSED -- returning NULL, "
             "which is the family's own default (sysctl debug.xegfxaccelfb=3 opens it)", index);
        return nullptr;
    }
    NVAccel *a = NVAccel::gAccel;
    if (!a || !res) { ALOG("NVDisplayPipe::initFramebufferResource: no accelerator or no resource"); return nullptr; }
    unsigned head = 0;
    IOService *fb = a->pipeFramebuffer(this, &head);
    if (!fb) {
        ALOG("NVDisplayPipe::initFramebufferResource(index %u): pipe %p drives framebuffer %p, which is none of ours -- "
             "refusing (never head 0's pages: that IS the bug)", index, this,
             *(void *const volatile *)((const uint8_t *)this + 0x98));
        return nullptr;
    }

    struct NVRMVramRequest r;
    for (unsigned i = 0; i < sizeof r; i++) ((volatile unsigned char *)&r)[i] = 0;
    r.version = NVRM_VRAM_ABI_VERSION;
    IOReturn ret = a->askFramebufferForScanout(&r, fb);
#ifdef NMX_XEGFX
    // X3c (hardware 12-15 18:53 and 20:03): a pipe whose framebuffer resource is NULL never becomes active.  With the
    // mode change delivered to pipe 1 (X3b), initFramebufferResource(head 5) ran and returned NULL (the CPU-only branch
    // below), and GATES still read "pipe 1 active(+0x298) = 0", while pipe 0 -- given a vidmem over its scanout -- is
    // active.  WindowServer then lists the display but never sends pipe 1 a transaction (pipe_perform == head-4 flips,
    // iop_ok_h5 0).  So head 5 now gets the same kind of resource as head 4: a vidmem over the external display's own
    // scanout (phys/kva from XeGfxExtFramebuffer's xgGetScanoutInfo).  Frames still reach it only by the copy path
    // below (head 5 never flips, never writes PLANE_SURF_1_A).  Boot-arg xegfxx3cpuonly=1 restores the X3/X3b NULL.
    if (nvIsExtHead(head) && ret == kIOReturnSuccess) {
        int cpuonly = 0;
        if (PE_parse_boot_argn("xegfxx3cpuonly", &cpuonly, sizeof cpuonly) && cpuonly) r.phys = 0;
    }
#endif
    if (ret == kIOReturnSuccess && r.kva && !r.phys) {
        // Another GPU's panel (NMIntelFB on a laptop without a MUX): its scanout is Intel memory with a CPU mapping and
        // no NVIDIA VRAM address. No vidmem may stand for it (addToAperture/getApertureMemoryDescriptor would hand
        // BAR1 offset 0 to the GPU), and none may be allocated in its place (fresh VRAM mapped here is the 10-10
        // os_map_kernel_space hang shape). NULL is the family's own default: frames reach this panel only through
        // performTransaction's copy into kva (debug.xegfxaccel_iop_ok_h4 counts them).
        ALOG("NVDisplayPipe::initFramebufferResource(head %u, index %u): CPU-only scanout %u x %u pitch %u (another GPU's "
             "panel) -- no framebuffer resource, frames are copied", head, index, r.width, r.height, r.pitch);
        return nullptr;
    }
    if (ret != kIOReturnSuccess || !r.phys || !r.actualSize) {
        ALOG("NVDisplayPipe::initFramebufferResource: framebuffer would not describe its scanout (0x%x)", (unsigned)ret);
        return nullptr;
    }

    OSObject *o = a->createVidMemory(nullptr, res, r.actualSize, nullptr);
    NVVidMemory *m = OSDynamicCast(NVVidMemory, o);
    if (!m) {
        ALOG("NVDisplayPipe::initFramebufferResource: createVidMemory gave %p, not an NVVidMemory", o);
        if (o) o->release();
        return nullptr;
    }
    m->fScanout = true;
    m->fPhys    = r.phys;
    m->fBytes   = r.actualSize;
#ifdef NMX_XEGFX
    m->fKva     = r.kva;
#endif
    *(volatile unsigned long long *)((unsigned char *)m + 0xc8) = r.phys;
    ALOG("NVDisplayPipe::initFramebufferResource(head %u, index %u, res %p) -> vidmem %p over the LIVE SCANOUT "
         "phys 0x%llx %u x %u pitch %u (%llu bytes)",
         head, index, res, m, (unsigned long long)r.phys, r.width, r.height, r.pitch,
         (unsigned long long)r.actualSize);
    return (IOAccelMemory *)m;
}

static NVVidMemory *nvres_vidmem(IOAccelResource2 *r)
{
    if (!r) return nullptr;
    OSObject *o = *(OSObject **)((unsigned char *)r + 0x88);
    return OSDynamicCast(NVVidMemory, o);
}

bool NVResource::addToAperture()
{
    NVVidMemory *m = nvres_vidmem(this);
    if (fApLogged < 4) { fApLogged++;
        ALOG("NVResource::addToAperture -> true (vidmem %p phys 0x%llx %llu bytes, already in BAR1)",
             m, m ? m->fPhys : 0ull, m ? m->fBytes : 0ull); }
    return m && m->fPhys && m->fBytes;
}

void NVResource::removeFromAperture() { }

void *NVResource::getApertureMemoryDescriptor(unsigned long long *a0)
{
    if (a0) *a0 = 0;
    if (!gNvAperture) {
        if (fApLogged < 4) { fApLogged++;
            ALOG("NVResource::getApertureMemoryDescriptor: aperture gate CLOSED -- returning nullptr "
                 "(sysctl debug.xegfxaccelfb=4 opens it)"); }
        return nullptr;
    }
    if (fApDesc) return fApDesc;
    NVVidMemory *m = nvres_vidmem(this);
    if (!m || !m->fPhys || !m->fBytes) {
        if (fApLogged < 8) { fApLogged++;
            ALOG("NVResource::getApertureMemoryDescriptor: no BAR1-backed vidmem at +0x88 (mem %p)", m); }
        return nullptr;
    }
#ifdef NMX_XEGFX
    // system memory: the buffer itself, never a device range over the made-up phys; the scanout is the real aperture
    if (m->fScanout) {
        IODeviceMemory *sd = IODeviceMemory::withRange((IOPhysicalAddress)m->fPhys, (IOPhysicalLength)m->fBytes);
        if (sd) fApDesc = sd;
        return fApDesc;
    }
    if (IOBufferMemoryDescriptor *b = OSDynamicCast(IOBufferMemoryDescriptor, (OSObject *)m->fRmHandle)) {
        b->retain(); fApDesc = b; return fApDesc;
    }
    return nullptr;
#endif
    IODeviceMemory *d = IODeviceMemory::withRange((IOPhysicalAddress)m->fPhys, (IOPhysicalLength)m->fBytes);
    if (!d) { ALOG("NVResource::getApertureMemoryDescriptor: IODeviceMemory::withRange(0x%llx, %llu) FAILED",
                   m->fPhys, m->fBytes); return nullptr; }
    fApDesc = d;
    if (fApLogged < 8) { fApLogged++;
        ALOG("NVResource::getApertureMemoryDescriptor -> %p over BAR1 phys 0x%llx (%llu bytes), offset 0",
             d, m->fPhys, m->fBytes); }
    return fApDesc;
}

static void nvSVForgetResource(NVResource *resource);

void NVResource::free()
{
    nvSVForgetResource(this);
    if (fApDesc) { fApDesc->release(); fApDesc = nullptr; }
    OSAddAtomic64(1, &gCntResFree);
    IOAccelResource2::free();
}

// accelwarn-20261220: IOAccelLegacySurface::set_id_mode() rejects any mode bit in 0xff8073c0 ("Surface mode contains bad bits",
// kIOReturnBadArgument, nothing applied).  Only the mode is logged here (first calls, with the bits that trip the check); the
// call is forwarded unchanged, so behaviour is the stock one.
IOReturn NVSurface::set_id_mode(unsigned int id, unsigned int mode)
{
    static volatile SInt32 said = 0;
    const unsigned int bad = mode & 0xff8073c0u;
    if (bad && OSIncrementAtomic(&said) < 8)
        ALOG("accelwarn-20261220: NVSurface::set_id_mode(id 0x%x, mode 0x%x) -- bits 0x%x are illegal for the legacy surface (current mode 0x%x)",
             id, mode, bad, *(const volatile uint32_t *)((const uint8_t *)this + 0x11B0));
    return IOAccelLegacySurface::set_id_mode(id, mode);
}

// 1 = a surface keeps its VRAM across the family's deallocPhysical/allocPhysical (see deallocPhysical).
static int gVmSticky = 1;
static SInt64 gCntVmParked, gCntVmUnparked, gCntVmParkReleased;

bool NVVidMemory::allocPhysical()
{
    if (fScanout) {
        if (!fPhys || !fBytes) { ALOG("NVVidMemory::allocPhysical(%p): scanout with no address", this); return false; }
        *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = fPhys;
        ALOG("NVVidMemory::allocPhysical(%p): SCANOUT phys 0x%llx (%llu bytes) -- already backed, nothing allocated",
             this, fPhys, fBytes);
        return true;
    }
    if (fRmHandle) {
        ALOG("NVVidMemory::allocPhysical(%p): already backed by 0x%llx (%llu bytes) -- false, as AMD's does",
             this, fPhys, fBytes);
        return false;
    }
    const unsigned long long want = *(const volatile unsigned long long *)((const unsigned char *)this + 0x40);
    if (!want) { ALOG("NVVidMemory::allocPhysical(%p): length at +0x40 is 0 -- nothing to back", this); return false; }
    if (!NVAccel::gAccel) { ALOG("NVVidMemory::allocPhysical(%p): no accelerator", this); return false; }
    if (fParkHandle) {
        if (fParkBytes >= want) {
            fRmHandle = fParkHandle; fKva = fParkKva; fPhys = fParkPhys; fBytes = fParkBytes; fAllocationCookie = fParkCookie;
            fParkHandle = nullptr; fParkKva = nullptr; fParkPhys = fParkBytes = fParkCookie = 0;
            *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = fPhys;
            OSAddAtomic64(1, &gCntVmUnparked);
            return true;
        }
        releaseParked();   // the resource grew: its old VRAM cannot hold it
    }

    struct NVRMVramRequest r;
    for (unsigned i = 0; i < sizeof r; i++) ((volatile unsigned char *)&r)[i] = 0;
    r.version = NVRM_VRAM_ABI_VERSION;
    r.size    = want;
    IOReturn ret = NVAccel::gAccel->askFramebufferForVram(&r, true);
    if (ret != kIOReturnSuccess || !r.handle || !r.phys) {
        OSAddAtomic64(1, &gCntVmRefused);
        ALOG("NVVidMemory::allocPhysical(%p): %llu bytes REFUSED by the framebuffer (0x%x)",
             this, want, (unsigned)ret);
        // once per boot: how much of the window this side holds as sticky parks (kept across the family's dealloc)
        static volatile SInt32 said = 0;
        if (OSCompareAndSwap(0, 1, &said))
            ALOG("VRAM refused: %lld allocs (%lld bytes), %lld deallocs (%lld bytes), %lld parked now",
                 (long long)gCntVmAlloc, (long long)gCntVmAllocBytes, (long long)gCntVmDealloc, (long long)gCntVmDeallocBytes,
                 (long long)(gCntVmParked - gCntVmUnparked - gCntVmParkReleased));
        return false;
    }
    fRmHandle = r.handle; fKva = r.kva; fPhys = r.phys; fBytes = r.actualSize; fAllocationCookie = r.allocationCookie;
    OSAddAtomic64(1, &gCntVmAlloc); OSAddAtomic64((SInt64)fBytes, &gCntVmAllocBytes);
    *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = fPhys;
    ALOG_RL("NVVidMemory::allocPhysical(%p): %llu bytes of REAL VRAM -- phys 0x%llx kva %p [BAR1 %llu]",
         this, fBytes, fPhys, fKva, r.mappedTotal);
    return true;
}

void NVVidMemory::deallocPhysical()
{
    if (fScanout) {
        ALOG("NVVidMemory::deallocPhysical(%p): SCANOUT -- FB owns backing; keeping import identity", this);
        // The FB owns the backing for the entire boot. Keep the import
        // identity across unwire/rewire; clearing fScanout would make the
        // next allocPhysical allocate unrelated surface memory instead.
        *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = 0;
        return;
    }
    if (!fRmHandle) return;
    OSAddAtomic64(1, &gCntVmDealloc); OSAddAtomic64((SInt64)fBytes, &gCntVmDeallocBytes);
    // The family frees a surface's VRAM after copying it back for the CPU, and backs the surface with new VRAM when the
    // GPU needs it again. The Metal plugin imported the old VRAM once and keeps drawing into it, so from then on the
    // display and every copy-back read new, never-written VRAM: black frames, and windows black until a drag made
    // WindowServer import the surface again. Parked instead, this VRAM is what the next allocPhysical hands back, so the
    // surface keeps the memory the plugin draws into. It is released when the resource goes away or outgrows it.
    if (gVmSticky) {
        releaseParked();
        fParkHandle = fRmHandle; fParkKva = fKva; fParkPhys = fPhys; fParkBytes = fBytes; fParkCookie = fAllocationCookie;
        OSAddAtomic64(1, &gCntVmParked);
    } else {
        releaseVram(fRmHandle, fKva, fBytes, fAllocationCookie);
    }
    fRmHandle = nullptr; fKva = nullptr; fPhys = 0; fBytes = 0; fAllocationCookie = 0;
    *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = 0;
}

void NVVidMemory::releaseVram(void *handle, void *kva, unsigned long long bytes, unsigned long long cookie)
{
    struct NVRMVramRequest r;
    for (unsigned i = 0; i < sizeof r; i++) ((volatile unsigned char *)&r)[i] = 0;
    r.version = NVRM_VRAM_ABI_VERSION;
    r.handle = handle; r.kva = kva; r.actualSize = bytes; r.allocationCookie = cookie;
    if (NVAccel::gAccel) NVAccel::gAccel->askFramebufferForVram(&r, false);
}

void NVVidMemory::releaseParked()
{
    if (!fParkHandle) return;
    releaseVram(fParkHandle, fParkKva, fParkBytes, fParkCookie);
    fParkHandle = nullptr; fParkKva = nullptr; fParkPhys = fParkBytes = fParkCookie = 0;
    OSAddAtomic64(1, &gCntVmParkReleased);
}

void NVVidMemory::free()
{
    if (fRmHandle && !fScanout) {
        releaseVram(fRmHandle, fKva, fBytes, fAllocationCookie);
        fRmHandle = nullptr; fKva = nullptr; fPhys = 0; fBytes = 0; fAllocationCookie = 0;
    }
    releaseParked();
    IOAccelVidMemory::free();
}

class IOSurface {
public:
    IOMemoryDescriptor *getMemoryDescriptor() const;
    unsigned long long  getWidth() const;
    unsigned long long  getHeight() const;
    unsigned long long  getBytesPerRow() const;
    unsigned int        getPixelFormat() const;
    unsigned int        getSurfaceID() const;
    unsigned int        get_use_count() const;   // X8: IOSurface use count (IOSurfaceIsInUse); exported by IOSurface.kext
    void                increment_use_count();   // X10: exported by IOSurface.kext (T in BootKernelExtensions.kc, 26.7.3)
    void                decrement_use_count();
};
// ---- X8 (extdisp-extend, 12-16 04:0x: WindowServer allocates a new 4K display surface per LG frame) ------------------
// Per head, one summary line per second: frames, how many of them came on a surface ID not seen among the last 16
// (a pool that reuses its surfaces shows ~0), and the IOSurface use count / retain count at submit and when our worker
// drops the frame (heads 5/6).  CoreDisplay's pool reuses a surface only when it is no longer "in use".
// Boot-arg xegfxx8diag=0 turns it off.
struct NVX8Head {
    unsigned ring[16]; unsigned ringPos;
    SInt64 frames, newIds; unsigned useSubMin, useSubMax, useRelMin, useRelMax, retMax, rel;
    uint64_t winStart;
};
static NVX8Head gX8[7];
static IOLock *gX8Lock;
static bool nvX8On(void)
{
    static int v = -1;
    if (v < 0) { int x = 1; v = (PE_parse_boot_argn("xegfxx8diag", &x, sizeof x) && !x) ? 0 : 1; }
    return v == 1;
}
static void nvX8Flush(unsigned head, NVX8Head *h, uint64_t now)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now - h->winStart, &ns);
    if (ns < 1000000000ull) return;
    if (h->frames || h->rel)
        ALOG("X8: head %u: %lld frame(s)/%llu ms, %lld on a new surface ID; use count at submit %u..%u, after our release "
             "%d..%d (%u released); max retain %u", head, (long long)h->frames, (unsigned long long)(ns / 1000000ull),
             (long long)h->newIds, h->useSubMin == ~0u ? 0 : h->useSubMin, h->useSubMax,
             h->useRelMin == ~0u ? -1 : (int)h->useRelMin, h->rel ? (int)h->useRelMax : -1, h->rel, h->retMax);
    const unsigned keepPos = h->ringPos; unsigned ring[16]; memcpy(ring, h->ring, sizeof ring);
    bzero(h, sizeof *h);
    memcpy(h->ring, ring, sizeof ring); h->ringPos = keepPos;
    h->winStart = now; h->useSubMin = h->useRelMin = ~0u;
}
// stage 0 = performTransaction (submit), 1 = our worker releases its reference (after completion)
static void nvX8Note(unsigned head, IOSurface *s, int stage)
{
    if (!s || head >= 7 || !nvX8On()) return;
    if (!gX8Lock) { IOLock *l = IOLockAlloc(); if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gX8Lock)) IOLockFree(l); }
    if (!gX8Lock) return;
    const unsigned id = s->getSurfaceID(), use = s->get_use_count(), ret = (unsigned)((OSObject *)s)->getRetainCount();
    const uint64_t now = mach_absolute_time();
    IOLockLock(gX8Lock);
    NVX8Head *h = &gX8[head];
    if (!h->winStart) { h->winStart = now; h->useSubMin = h->useRelMin = ~0u; }
    if (stage == 0) {
        bool seen = false;
        for (unsigned i = 0; i < 16; i++) if (h->ring[i] == id) { seen = true; break; }
        if (!seen) { h->newIds++; h->ring[h->ringPos++ & 15] = id; }
        h->frames++;
        if (use < h->useSubMin) h->useSubMin = use;
        if (use > h->useSubMax) h->useSubMax = use;
        if (ret > h->retMax) h->retMax = ret;
    } else {
        h->rel++;
        if (use < h->useRelMin) h->useRelMin = use;
        if (use > h->useRelMax) h->useRelMax = use;
    }
    nvX8Flush(head, h, now);
    IOLockUnlock(gX8Lock);
}
// §37.28: the colour state WindowServer attaches to a transaction (IOAcceleratorFamily2; Apple's Intel driver hands it to
// its framebuffer's PerformGammaTransaction / PerformCscTransaction / PerformPQTransaction).  Table entries are floats.
class IOAccelDisplayPipeGammaTable2 {
public:
    unsigned int getTableCount() const;
    void getTableEntry(unsigned int, float *, float *, float *) const;
};
class IOAccelDisplayPipePostCSCGammaVID {
public:
    unsigned int getType() const;
    unsigned int getFormat() const;
    unsigned int getSize() const;
    unsigned int getConfigurationID() const;
    const void *getData() const;
};
class IOAccelDisplayPipePreCSCLinearizationVID {
public:
    unsigned int getType() const;
    unsigned int getFormat() const;
    unsigned int getSize() const;
    unsigned int getConfigurationID() const;
    const void *getData() const;
};
struct NVIopColorMatrix { uint32_t v[12]; };		// 48 bytes, returned by value (getPipeColorMatrix)
struct NVIopColorMatrixArgs { uint32_t v[6]; };		// 24 bytes
class IOAccelDisplayPipeTransaction2 {
public:
    IOSurface *getPlaneIOSurface(unsigned int, unsigned int) const;
    OSObject  *getPlaneResource(unsigned int, unsigned int) const;
    IOAccelDisplayPipeGammaTable2 *getPipePreGammaTable() const;
    IOAccelDisplayPipeGammaTable2 *getPipePostGammaTable() const;
    IOAccelDisplayPipeGammaTable2 *getPlaneGammaTable(unsigned int) const;
    IOAccelDisplayPipePostCSCGammaVID *getPipePostCSCGammaVID() const;
    IOAccelDisplayPipePreCSCLinearizationVID *getPipePreCSCLinearizationVID() const;
    NVIopColorMatrix getPipeColorMatrix() const;
    NVIopColorMatrixArgs getPipeColorMatrixArgs() const;
    unsigned long long getTransactionDirtyBits() const;
};
static void nvIopColourApply(void);	// §37.28, called by the flip worker before it arms a frame

static int    gNvIop = 0;
static SInt64 gCntIopOk, gCntIopFail, gCntIopEmpty, gCntIopSrcRes, gCntIopSrcSurf, gCntIopBlank;
static SInt64 gCntIopOkHead[kNvMaxFB];
static SInt64 gCntIopSurfRepeat, gCntIopSameRefresh, gCntIopCopyOverrun;
static unsigned int gIopLastSurf;          /* last surface id presented */
static unsigned int gIopLastFrameAtCopy;   /* display frame counter when the last copy started */
static SInt64 gCntIopCopyCross, gCntIopSrcChanged;
static SInt64 gIopMapLastUs, gIopMapMaxUs, gIopMapSumUs;

// the display-pipe copy path's per-frame cost: the copy itself, the whole transaction, and the gap between
// transactions, all in us.  The transaction runs on WindowServer's display thread, so txn is WindowServer's frame time.
static SInt64 gIopCopyLastUs, gIopCopyMaxUs, gIopCopySumUs;
static SInt64 gIopTxnLastUs, gIopTxnMaxUs, gIopTxnSumUs;
static SInt64 gIopGapLastUs, gIopGapMaxUs, gIopGapSumUs;
static uint64_t gIopLastTxnEnd;
static int gIopMemcpy = 1;

// vblank sync: the copy goes straight into the panel's framebuffer, so a copy that starts in the middle of a
// scan shows its top half from this frame and its bottom half from the previous one (tearing).  The panel's
// frame counter (BAR0 0x70040) goes up at every vblank; waiting for it makes the copy start right after the
// panel begins scanning from the top, and the copy (2-4 ms against a 16.1 ms frame) stays ahead of the scan.
static int gIopVblank = 1;
static SInt64 gCntIopVblankWaits, gCntIopVblankSkips, gIopVblankLastUs, gIopVblankMaxUs;
#define NV_DISP_FRAME_COUNTER 0x70040u

// --- Intel zero-copy flip: the compositor's frame is already in system memory.  Instead of copying it into the
// boot framebuffer, reserved GGTT slots (XeGfx owns the PTEs via xgFlipInit/xgFlipMap) are pointed at the frame's
// own physical pages and PLANE_SURF_1_A is written once.  The plane latches the new offset at the next vblank, and
// the front before last stays pinned until a later flip proves its slot is no longer scanned.
static int gIopXeFlip = 0;
static IOService *gXeFlipSvc;
static unsigned long long gXeFlipGgtt[8];
static unsigned int gXeFlipSlots, gXeFlipNext;
static unsigned long long gXeFlipBytes;
static unsigned int gXeFlipLive = ~0u;
static IOMemoryDescriptor *gXeFlipFrontMd, *gXeFlipPrevMd;
static IOSurface *gXeFlipFront, *gXeFlipPrev;
static IOSurface *gXeFlipUncertain; // pinned after a latch timeout until home is confirmed
static SInt64 gCntXeFlip, gCntXeFlipMiss, gCntXeFlipFail;
// A1: frames whose row pitch is not the plane's programmed stride (i915 sets it for the desktop size); refused, so the
// plane never scans a skewed frame -- the frame goes through the copy path instead.
static SInt64 gCntXeFlipStride;
#define NV_PLANE_STRIDE_A 0x70188u
// A1: the largest scaled desktop the adapter offers (the 1920x1200 HiDPI backing); the slots are sized for it up front,
// so a mode change to a bigger desktop does not leave every frame larger than the slots.
#define NV_XE_FLIP_MAX_DESKTOP_BYTES (3840ull * 4ull * 2400ull)
// §37.14 A2: a compressed frame is the plugin's whole GEM object -- the pixels, the CCS after them (1/256) and ANV's
// alignment -- so every slot gets 4 MiB on top of the largest desktop.
#define NV_XE_FLIP_SLOT_BYTES (NV_XE_FLIP_MAX_DESKTOP_BYTES + 4ull * 1024 * 1024)
#define NV_PLANE_SURF_A 0x7019cu
#define NV_XE_FLIP_MAX_PAGES 10240	/* A1: a 3840x2400 desktop is 9000 pages; A2: a slot is 10024 */

// --- K9: deferred Intel zero-copy flip (plan 2, kernel-level ordering).  The no-wait compositor hands WindowServer's
// frame to the display pipe as soon as its GPU work is submitted, so arming the plane here would scan out a frame that
// is still being written: the symptoms are half-presented frames, tearing, the cursor jumping back and the input-
// method box drawn wrong.  Instead the display thread only queues the frame, and a thread_call worker waits
// until the GPU has finished everything it was given ("xgFlipQuery": every engine idle) before it maps the frame's
// pages into a reserved GGTT slot and writes PLANE_SURF_1_A.  WindowServer itself never waits.  Frames are kept in a
// small FIFO and every submitted frame is armed and its display transaction signalled in order, so WindowServer always
// gets exactly one completion per frame it submitted.  While a frame is queued or in flight isTransactionComplete
// reports the pipe busy, so WindowServer cannot recycle the frame's surface before it is on the panel.
static int gIopXeDefer = 0;		// debug.xegfxaccel_iop_xe_defer: 1 = defer the plane write to the idle worker
static int gIopXeWaitIdle = 1;		// debug.xegfxaccel_iop_xe_wait_idle: 0 = arm without waiting for GT idle
// 120, not 40: HiDPI@240 composites take up to ~44 ms on a first fast scroll (new tiles and pipelines), and a frame armed
// before the GPU finished it is a visible tear or a stale cursor (2026-10-30, 1153 such arms at 40 ms).  Still well under
// the 250 ms stuck-transaction limit, so WindowServer is never left waiting.
static int gIopXeIdleMs = 120;		// debug.xegfxaccel_iop_xe_idle_ms: longest GT-idle wait, then arm anyway
static int gIopXeReportBusy = 1;	// debug.xegfxaccel_iop_xe_report_busy: 0 = always report the transaction complete
static SInt64 gCntXeDeferQueued, gCntXeDeferArmed, gCntXeDeferCoalesced, gCntXeDeferDropped;
static SInt64 gCntXeDeferSignals, gCntXeDeferForced;
static SInt64 gCntXeDeferIdleWait, gCntXeDeferIdleForced;
static SInt64 gXeDeferIdleLastUs, gXeDeferIdleMaxUs, gXeDeferArmLastUs, gXeDeferArmMaxUs;
static SInt64 gXeDeferQMaxDepth;
/* The queue holds one entry per display transaction WindowServer handed over, so every transaction the worker
   takes is also signalled - a transaction must never be left without a completion.  (The 2026-10-26 freeze was a
   transaction whose arm had finished but whose busy flag stayed set across the signal: WindowServer woke on the
   interrupt, asked isTransactionComplete before the worker cleared the flag, got "busy", and waited forever for a
   second wakeup that never came - the display then went "not ready" and the watchdog killed WindowServer.)  The
   busy flag is cleared *before* the signal now, and every queued frame gets its own signal.  An overflow (never
   expected with a serialised display link) completes that transaction immediately instead of leaving it hanging. */
#define NV_XE_FLIP_QUEUE 4
struct NVXeFlipPend { void *pipe; IOSurface *s; unsigned w, h, pitch; void *snap; uint64_t tq; unsigned seq; };	// seq: §37.30	// snap: §32.14 fence snapshot; tq: queued (abs)
// §37.9 per-frame timeline of the deferred flip: when the display transaction was queued, when the worker took it, when
// its composite finished (mark), the arming write, the latch, and the transaction signal.  The last 256 frames, read with
// debug.nvaccel_iop_xe_tl (us, relative): does WindowServer queue the next frame only after this one was signalled?
struct NVXeTl { uint64_t q, pop, mark, arm, latch, sig; uint32_t sid; uint8_t early, ok; };
static NVXeTl gXeTl[256];
static volatile uint32_t gXeTlN;	// records published
static NVXeTl *volatile gXeTlCur;	// the one the worker is filling
static inline void nvXeTlNote(uint64_t NVXeTl::*f) { NVXeTl *r = gXeTlCur; if (r && !(r->*f)) r->*f = mach_absolute_time(); }
static NVXeFlipPend gXeFlipQ[NV_XE_FLIP_QUEUE];	// [head, tail) queue owns references in s and pipe
static unsigned int gXeFlipQHead, gXeFlipQTail;
static volatile SInt32 gXeFlipBusy;	// 1 while the worker is queued/running for at least one frame
static SInt64 gXeFlipBusySince;		// mach_absolute_time() when busy went 0 -> 1 (stuck-worker escape hatch)
static SInt64 gXeFlipGen;		// bumped when the display pipe goes away, so a stale worker does not arm
static IOLock *gXeFlipLock;
static struct thread_call *gXeFlipCall;
static const OSSymbol *gXeFlipQuerySym;
static int gXeFlipArmRun;		// consecutive deferred frames that did not reach the panel
/* E2 (native-display docs/32-FRAME-RATE.md): two frames in flight.  The worker used to signal a transaction only after
   the panel latched its frame, so WindowServer could not start the next composite during the latch wait (2-4 ms at
   240 Hz).  The hazard of signalling at the arming write instead is WindowServer drawing into the surface the panel is
   still scanning until that latch -- the front.  It does so only if it recycles surfaces two apart; with three or more
   in rotation the one it draws into next stopped being scanned when the front latched, before this frame was armed.
   So the early signal is used only after NV_XE_EARLY_RUN frames in a row came in on a surface that was neither the
   front nor the one before it, and a frame that arrives on the surface that was the front during an early-signalled
   arm counts a hazard and ends the run.  Transactions are counted separately from the worker: gXeFlipUnsignaled is what
   isTransactionComplete reports, gXeFlipBusy only says the worker is queued or running. */
// Off by default: WindowServer alternates two surfaces here, so the early signal hardly ever applied and the frames it
// did apply to counted hazards (§32.7/§32.11).
static int gIopXeEarly = 0;		// debug.xegfxaccel_iop_xe_early: 1 = signal at the arming write when it is safe
#define NV_XE_EARLY_RUN 4	// §37.13: three surfaces in rotation now (was 32)
static volatile SInt32 gXeFlipUnsignaled;	// queued transactions not yet signalled (changed under gXeFlipLock)
static SInt64 gXeFlipUnsignaledSince;	// mach_absolute_time() when gXeFlipUnsignaled went 0 -> 1
static unsigned int gXeFlipRingRun;	// consecutive frames on a surface other than the front and the one before
/* §37.13: E2 is kept out of every display reconfiguration.  Both E2 failures (2026-11-02 23:40 at shutdown, 11-03 00:25
   right after WindowServer came up with E2 on from boot) hung two CPUs with interrupts off while the display was being set
   up or torn down; ten seconds of steady compositing with E2 on were fine.  So: no early signal for 60 s after the first
   compositor transaction, 10 s around a mode change, 2 s around an adapter present, 1 s after the compositor paused for
   more than 0.5 s, and never again once the system starts to shut down or restart. */
static uint64_t gXeE2HoldUntil;		// mach_absolute_time() before which E2 does not signal early
static volatile int gXeE2Halt;		// system shutdown / restart under way
// HP sleep-audit S1: system sleep under way (kIOMessageSystemWillSleep .. WillPowerOn).  The X3i head-5 worker writes
// PLANE_SURF_1_B through the accelerator's own BAR0 mapping, outside XeGfx's xg_pm gate; it must not run while the
// core suspends the GPU (display power wells off, then D3hot).
static volatile SInt32 gXeSysSleep;
static SInt64 gCntX3SleepSkip, gCntX3SleepWaitUs;
static bool nvX3AsyncBusy(void);
static uint64_t gXeE2LastQueue;		// when the last compositor transaction was queued
// X10 (accel 0.1.22): the same display-reconfiguration holds as E2 (first compositor transaction, mode change, adapter
// present), but not the 1 s after every compositor pause: that one would leave the first second of every animation that
// starts from an idle desktop (Mission Control, a scroll, a window drag) on the latch-signalled path.
static uint64_t gX10HoldUntil;
static void nvXeE2Hold(unsigned ms, const char *why)
{
    uint64_t now = mach_absolute_time(), d = 0;
    nanoseconds_to_absolutetime((uint64_t)ms * 1000000ull, &d);
    if (now + d > gXeE2HoldUntil) gXeE2HoldUntil = now + d;
    if (now + d > gX10HoldUntil) gX10HoldUntil = now + d;
    gXeFlipRingRun = 0;
    static SInt32 said;
    if (gIopXeEarly && OSIncrementAtomic(&said) < 24) ALOG("iop: E2 held for %u ms (%s)", ms, why);
}
static IOReturn nvXeE2PowerNote(void *, void *, UInt32 msg, IOService *, void *, vm_size_t)
{
    if (msg == kIOMessageSystemWillSleep) {
        // S1: close the head-5 gate, then let a copy already running finish (bounded: 500 ms) before the GPU goes down
        __atomic_store_n(&gXeSysSleep, 1, __ATOMIC_RELEASE);
        const uint64_t t0 = mach_absolute_time();
        for (unsigned w = 0; nvX3AsyncBusy() && w < 500; w++) IOSleep(1);
        { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns); gCntX3SleepWaitUs = (SInt64)(ns / 1000); }
        ALOG("iop: system sleep -- head-5 worker gated (waited %lld us%s)", (long long)gCntX3SleepWaitUs,
             nvX3AsyncBusy() ? ", STILL BUSY" : "");
    } else if (msg == kIOMessageSystemWillPowerOn || msg == kIOMessageSystemHasPoweredOn) {
        if (__atomic_exchange_n(&gXeSysSleep, 0, __ATOMIC_ACQ_REL)) ALOG("iop: system wake -- head-5 worker open");
    }
    if (msg == kIOMessageSystemWillPowerOff || msg == kIOMessageSystemWillRestart) {
        gXeE2Halt = 1; gXeFlipRingRun = 0;
        ALOG("iop: system %s -- E2 off for the rest of this boot", msg == kIOMessageSystemWillRestart ? "restart" : "power-off");
    }
    return kIOReturnSuccess;
}
static bool gXeFlipLastEarly;		// the last armed frame was signalled before its latch
static SInt64 gCntXeEarlySignals, gCntXeEarlyHazards;
/* §32.14 (native-display docs/32-FRAME-RATE.md): per-frame ordering.  When the compositor's transaction is queued the
   core snapshots the last request of every active GPU timeline ("xgFlipSnapshot"), and the worker waits for exactly those
   fences ("xgFlipSnapWait") instead of polling for the whole GPU to go idle: work queued after the frame no longer
   delays it, a GPU that never idles no longer runs into the timeout (which showed the frame unfinished), and the fence
   wait carries i915's waitboost.  An older core, a failed snapshot or an overflowed one falls back to the idle poll. */
static int gIopXeSnap = 1;		// debug.xegfxaccel_iop_xe_snap: 0 = the old whole-GPU idle poll
static SInt64 gCntXeSnapWaits, gCntXeSnapTimeouts, gCntXeSnapFallback, gXeSnapFencesLast;
static SInt64 gXeMarkWaitLastUs, gXeMarkWaitMaxUs;	// §32.15: deferred flips waiting for their surface mark
/* §32.16: while WindowServer's marks are live (one within the last second) the frame's own mark is the whole wait.  Each
   composite is marked pending at commit, before its swap reaches here, and released when the GPU finished it, so a
   surface with no pending mark is done.  The snapshot holds the last request of EVERY active timeline, any app's long
   batch included: under app GPU load each flip waited for that app up to idle_ms (76 snapshot timeouts in 37 s). */
static int gIopXeMarkOnly = 1;		// debug.xegfxaccel_iop_xe_markonly: 0 = the §32.14 snapshot wait after the mark too
static SInt64 gCntXeMarkOnly, gCntXeMarkTimeouts;
static volatile uint64_t gSurfMarkLastAbs;	// mach_absolute_time of the newest WindowServer mark
static bool nvSurfWaitReady(unsigned int id);
static bool nvSurfWaitReadyEx(unsigned int id, unsigned int timeoutUs, bool final, unsigned int maxSeq = ~0u);
static unsigned int nvSurfMarkSeq(unsigned int id, bool pending, unsigned int seq);
static volatile unsigned int gSurfPendSeqNow;	// §37.30: the newest pending mark's sequence number
static unsigned int gXeArmSeq;			// §37.30: the flip being armed waits only for marks up to this one (0: all)
/* §37.29 (native-display docs/37-RENDER-COMPRESSION.md): a deferred flip whose composite is not finished boost_us after
   it was taken (it will miss its vblank) raises the GPU clock floor to the maximum through the core (SLPC min frequency);
   the floor goes back hold_ms after the last late frame.  Linux's display does the same for a flip whose fence misses the
   vblank (intel_display_rps_boost_after_vblank); i915's own waitboost never fires here, the flip waits for the plugin's
   mark, not for an i915 fence, and the composite has always started by then.  SLPC otherwise sits at RPn (550 MHz) for
   long stretches (§37.26).  The flip also waits up to mark_ms (was a fixed 100 ms) before it scans an unfinished
   surface, which still holds the frame WindowServer drew into it two or three frames ago: the "animation plays again
   from the middle" the user saw. */
static int gIopXeBoostUs = 3000;	// debug.xegfxaccel_iop_xe_boost_us: 0 = no boost
static int gIopXeBoostHoldMs = 150;	// debug.xegfxaccel_iop_xe_boost_hold_ms
static int gIopXeBoostMhz = 0;		// debug.xegfxaccel_iop_xe_boost_mhz: 0 = the maximum
static int gIopXeMarkMs = 200;		// debug.xegfxaccel_iop_xe_mark_ms: longest wait for the composite before arming anyway
/* X13 (accel 0.1.25, ac-unplug-20261217): never scan out an unfinished composite.  At the AC unplug of 12-17 00:57:53 the
   GPU stalled for more than 200 ms: mark_ms ran out and three frames were armed while their composite was still running
   ("GPU not idle after 0 us -- arming anyway", then "composite finished 201692 us after the flip stopped waiting"), so
   the panel showed partly drawn surfaces: the distortion.  With X13 the flip keeps waiting for its own composite up to
   x13_ms: the last finished frame stays on the panel and WindowServer waits for this transaction as for a slow vblank.
   Only after x13_ms is the frame armed anyway, as before.  Under X11 (the panel scans our shadow) a frame still unfinished
   at x13_ms is dropped instead: its transaction completes without arming, nothing of WindowServer's is scanned.  The
   stuck-worker escape hatch waits x13_ms + 250 ms, so it never completes a transaction that X13 is still holding.
   8 expiries in a row (a mark that never clears) switch X13 off for this boot.  While X13 is on, each signal restarts
   the hatch clock for the frames still queued, so two slow frames in a row are not taken for a stuck worker.
   Kill switches: boot-arg xegfxx13=0, or sysctl debug.xegfxaccel_x13_ms=0 at any time.  xegfxx13=<250..2000> sets the bound. */
static int gIopXeX13Ms = -1;		// debug.xegfxaccel_x13_ms; -1 = boot-arg not read yet
static SInt64 gCntX13Saved, gCntX13Expired, gCntX13Dropped, gX13WaitMaxUs;
static unsigned int gX13ExpiredRun;
static const char *gX13OffWhy = "-";
static int nvX13Ms(void)
{
    if (gIopXeX13Ms < 0) {
        int x = 1000;
        if (PE_parse_boot_argn("xegfxx13", &x, sizeof x)) x = x <= 0 ? 0 : x < 250 ? 250 : x > 2000 ? 2000 : x; else x = 1000;
        gIopXeX13Ms = x;
        ALOG("X13: unfinished composites are %s", x ? "never scanned out (wait up to xegfxx13 ms)" : "armed after mark_ms (xegfxx13=0)");
    }
    return gIopXeX13Ms > 2000 ? 2000 : gIopXeX13Ms;
}
// the whole wait for a frame's own composite before it is armed: mark_ms, or X13's longer bound
static SInt64 nvXeMarkCapUs(void)
{
    const int m = gIopXeMarkMs > 0 ? gIopXeMarkMs : 100, x = nvX13Ms();
    return (SInt64)(x > m ? x : m) * 1000;
}
// after the composite wait: count what X13 changed.  true = the caller may drop the frame (X13 on, still unfinished)
static bool nvX13Note(bool marked, SInt64 waitedUs)
{
    const int x = nvX13Ms();
    if (x <= 0) return false;
    if (waitedUs > gX13WaitMaxUs) gX13WaitMaxUs = waitedUs;
    if (marked) {
        gX13ExpiredRun = 0;
        if (waitedUs > (SInt64)(gIopXeMarkMs > 0 ? gIopXeMarkMs : 100) * 1000) {
            const SInt64 n = OSAddAtomic64(1, &gCntX13Saved);
            if (n < 16 || (n & 0xff) == 0)
                ALOG("X13: composite finished after %lld us -- armed complete, not unfinished (%lld so far)", (long long)waitedUs, (long long)n + 1);
        }
        return false;
    }
    OSAddAtomic64(1, &gCntX13Expired);
    if (++gX13ExpiredRun >= 8) {
        gIopXeX13Ms = 0; gX13OffWhy = "8 expiries in a row";
        ALOG("X13: 8 frames in a row unfinished after %d ms -- X13 off for this boot", x);
    }
    return true;
}
static SInt64 gCntXeBoosts, gCntXeLate, gCntXeLateCleared;
static int gXeBoostFloor;		// MHz the floor was raised to, 0 when it is not raised
static int gXeBoostSaved;		// the floor before
static uint64_t gXeBoostUntil;
static IOLock *gXeBoostLock;
static thread_call_t gXeBoostCall;
static volatile unsigned int gSurfLateId;	// the surface a flip last gave up waiting for, until its mark clears
static volatile uint64_t gSurfLateAbs;
static const OSSymbol *gXeSnapSym, *gXeSnapWaitSym, *gXeSnapFreeSym;

#ifdef NMX_XEGFX
// --- M3d: adapter-initiated present (the XeGfxFramebuffer asks for the plane directly, see the ABI block at the top of
// this file).  The adapter owns the mode and the scanout memory; this accelerator still owns PLANE_SURF_1_A.  One
// present at a time (gXePresentLock), and gXePresentActive keeps the K9 defer worker from arming a compositor frame at
// the same time: whichever side gets there first wins, the other one coalesces (defer) or returns kIOReturnBusy.
static IOLock *gXePresentLock;
static volatile SInt32 gXePresentActive;	// 1 while nvXePresent() is programming the plane
static IOService *gXePresentFB;			// retained adapter framebuffer that armed the API
static int gXePresentPublished;
struct NVXePresentLast {
    unsigned long long phys, flipCount;
    unsigned int ggtt, pitch, width, height, format;
};
static NVXePresentLast gXePresentLast;
static SInt64 gCntPresentOk, gCntPresentFail, gCntPresentBusy, gCntPresentNotReady, gCntPresentBadArg;
static SInt64 gCntPresentGgttWrites, gCntPresentPhysWrites, gCntPresentLatchTimeouts;
static SInt64 gXePresentLastUs, gXePresentMaxUs;
static SInt64 gCntVblankReads, gCntVblankWraps;
static SInt64 gCntKmsScanoutOk, gCntKmsScanoutNotReady;
static SInt64 gCntCursorRequests;
static unsigned long long gXeVblankState;	// (generation << 32) | low 32 bits of BAR0 0x70040
static unsigned long long gXeVblankNs;		// mach time (ns) of the last observed frame-counter change
#endif

extern "C" {
void _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(void *pipe, void *arg);
struct thread_call *thread_call_allocate(void (*func)(void *, void *), void *param0);
int thread_call_enter(struct thread_call *call);
}

extern "C" void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
static inline SInt64 nvIopUsBetween(uint64_t t0, uint64_t t1)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(t1 - t0, &ns);
    return (SInt64)(ns / 1000);
}
static inline void nvIopStat(SInt64 *last, SInt64 *max, SInt64 *sum, SInt64 v)
{
    *last = v;
    if (v > *max) *max = v;
    *sum += v;
}

// Waits for the panel's next vblank, then returns so the caller can copy while the scan is at the top of the
// frame.  Bounded at ~1.5 frames: a display that is off or asleep must not hold the transaction.
static void nvAccelIopWaitVblank(void)
{
    if (!gIopVblank || !gDispMmio) { OSAddAtomic64(1, &gCntIopVblankSkips); return; }
    const uint32_t before = nvXeRd(NV_DISP_FRAME_COUNTER);
    const uint64_t t0 = mach_absolute_time();
    for (;;) {
        IOSleep(1);
        if (nvXeRd(NV_DISP_FRAME_COUNTER) != before) break;
        if (nvIopUsBetween(t0, mach_absolute_time()) > 25000) { OSAddAtomic64(1, &gCntIopVblankSkips); return; }
    }
    const SInt64 us = nvIopUsBetween(t0, mach_absolute_time());
    OSAddAtomic64(1, &gCntIopVblankWaits);
    gIopVblankLastUs = us;
    if (us > gIopVblankMaxUs) gIopVblankMaxUs = us;
}
static IOService *nvAccelResident(void)
{
    if (!gXeFlipSvc) {
        OSDictionary *m = IOService::serviceMatching("XeGfxResident");
        if (m) { gXeFlipSvc = IOService::waitForMatchingService(m, 1000ULL * 1000 * 1000); m->release(); }
    }
    return (gXeFlipSvc);
}
static IOReturn nvAccelResidentCall(const char *fn, void *p1, void *p2, void *p3, void *p4)
{
    IOService *svc = nvAccelResident();
    if (!svc) return (kIOReturnNotAttached);
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(fn);
    if (!sym) return (kIOReturnNoMemory);
    IOReturn r = svc->callPlatformFunction(sym, false, p1, p2, p3, p4);
    sym->release();
    return (r);
}

// J1 (core docs/03-PLAN §30.24): when i915 joins pipe A with pipe B (300 Hz, or a HiDPI desktop at 240 Hz), each pipe
// scans half of the frame and pipe B's plane points delta bytes past pipe A's.  Every PLANE_SURF_1_A write then needs
// PLANE_SURF_1_B = the same frame + delta, or the right half keeps showing whatever it had (the placeholder).  The
// core reports the state after each commit; it changes only inside setDisplayMode, so displayModeDidChange refreshes it.
#define NV_PLANE_SURF_B 0x7119cu
static unsigned int gXeJoined, gXeJoinerDelta, gXeJoinerGen;
static void nvXeJoinerRefresh(const char *why)
{
    unsigned int active = 0, delta = 0, gen = 0;
    if (nvAccelResidentCall("xgJoinerInfo", &active, &delta, &gen, nullptr) != kIOReturnSuccess) return;
    if (gen != gXeJoinerGen || active != gXeJoined || delta != gXeJoinerDelta)
        ALOG("J1: joiner %s, pipe B PLANE_SURF delta 0x%x (gen %u, %s)", active ? "ON" : "off", delta, gen, why);
    gXeJoinerDelta = delta;
    gXeJoinerGen = gen;
    __atomic_store_n(&gXeJoined, active, __ATOMIC_RELEASE);
}
static inline void nvXeSurfWrite(uint32_t ggtt)
{
    if (__atomic_load_n(&gXeJoined, __ATOMIC_ACQUIRE))
        gDispMmio[NV_PLANE_SURF_B / 4] = ggtt + gXeJoinerDelta;
    gDispMmio[NV_PLANE_SURF_A / 4] = ggtt;
}
// §32.16 Tile4 scanout.  WindowServer's scanout surfaces are drawn Tile4 into their own pages (a linear render target
// costs 8-13x the GPU time); the plane must then scan Tile4.  The core re-commits the placeholder with that modifier
// ("xgPlaneLayout", plane-only: i915 programs PLANE_CTL, the stride in tile units and pipe B's offset) and the joiner
// delta is re-read; the accel still writes only PLANE_SURF.  A frame is scanned with the layout of its surface's newest
// content (the plugin's selector-2 marks); copied frames and the boot scanout are linear.  debug.xegfxaccel_iop_xe_tile4
// 0 tells the plugin to draw linear again (it re-lays its surfaces out) and keeps the plane linear.  §37.10: on by
// default (a day of use with page-off, 2026-10-31); boot argument xegfxtile4=0 starts with it off, and the sysctl still
// switches it at run time.
static int gIopXeTile4 = 1;
static int gXePlaneTile4 = -1;		// the plane's layout: -1 not read yet, 0 linear, 1 Tile4, 2 Tile4 + RC CCS (§37.14)
static SInt64 gCntXeTile4Frames, gCntXeTile4Switches, gCntXeTile4Fail;
static uint64_t gXeTile4WindowAbs; static int gXeTile4WindowSwitches;

// --- §37.14 phase 2: compressed scanout (native-display docs/37-RENDER-COMPRESSION.md).  The plugin draws a scanout
// surface into a private MTL_RC_CCS image of its own (a GEM object in WindowServer's DRM file, pinned by the core's
// BO_SCANOUT ioctl, which gives it a token) and registers it here with selector 9: (surface ID, token, main pitch, CCS
// offset, CCS pitch).  A flip of that surface then maps the object's pages -- pixels and CCS -- into the GGTT slot and
// scans it with layout 2 (i915 programs PLANE_AUX_DIST from the placeholder, which has the same CCS offset and pitch);
// the surface's own pages are left alone (no page-off before the scan; the CPU still gets the newest content through
// page-off).  Selector 10 (surface ID, token) unregisters, refused (busy) while the display may still scan the object.
// debug.xegfxaccel_iop_xe_ccs: 1 on (the default since 11-03, §37.17: stable with the per-client entries), 0 off; boot argument
// xegfxccs=0 starts with it off.  The plugin makes compressed images only when WindowServer started with its switch.
static int gIopXeCcs = 1;
static SInt64 gCntXeCcsFrames, gCntXeCcsRegs, gCntXeCcsFail;
static unsigned int gXeCcsPlaneOff, gXeCcsPlanePitch;	// the CCS offset and pitch the plane was committed with
struct NVXeCcsImg {
    unsigned int sid, token, mainPitch, ccsOff, ccsPitch, npages, busy;
    unsigned int retired;	// a newer image of the surface was registered: kept only until it is unregistered
    void *client;	// the DRM client that registered it: its images go when it closes (§37.17)
    unsigned long long bytes;
    unsigned long long *phys;	// IOMalloc'd, npages entries
};
#define NV_XE_CCS_MAX 8
static NVXeCcsImg gXeCcs[NV_XE_CCS_MAX];
static IOLock *gXeCcsLock;
static unsigned int gXeCcsFrontTok, gXeCcsPrevTok, gXeCcsUncertainTok;	// tokens the display may still scan
static IOLock *nvXeCcsLock(void)
{
    if (!gXeCcsLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void * volatile *)&gXeCcsLock)) IOLockFree(l);
    }
    return gXeCcsLock;
}
static int nvXePlaneLayoutEnsure(int want, unsigned int ccsOff = 0, unsigned int ccsPitch = 0)
{
    if (gXePlaneTile4 < 0) {
        int cur = 0;
        if (nvAccelResidentCall("xgPlaneLayout", (void *)(intptr_t)-1, &cur, nullptr, nullptr) != kIOReturnSuccess) return 0;
        gXePlaneTile4 = cur;
    }
    if (want == gXePlaneTile4 && (want != 2 || (ccsOff == gXeCcsPlaneOff && ccsPitch == gXeCcsPlanePitch))) return gXePlaneTile4;
    int cur = gXePlaneTile4;
    const uint64_t t0 = mach_absolute_time();
    const IOReturn rc = want == 2 ?
        nvAccelResidentCall("xgPlaneLayout2", (void *)(intptr_t)want, &cur, (void *)(uintptr_t)ccsOff, (void *)(uintptr_t)ccsPitch) :
        nvAccelResidentCall("xgPlaneLayout", (void *)(intptr_t)want, &cur, nullptr, nullptr);
    const SInt64 us = nvIopUsBetween(t0, mach_absolute_time());
    if (rc != kIOReturnSuccess) {
        OSAddAtomic64(1, &gCntXeTile4Fail);
        if (want == 2) { gIopXeCcs = 0; ALOG("iop: CCS: plane layout 2 (CCS at %u, pitch %u) refused (0x%x) -- compressed scanout off", ccsOff, ccsPitch, rc); }
        else { if (want) gIopXeTile4 = 0;	// the plugin draws linear again; the plane stays as it is
               ALOG("iop: Tile4: plane layout %d refused (0x%x) -- Tile4 scanout off", want, rc); }
        return gXePlaneTile4;
    }
    gXePlaneTile4 = cur;
    if (cur == 2) { gXeCcsPlaneOff = ccsOff; gXeCcsPlanePitch = ccsPitch; }
    nvXeJoinerRefresh("Tile4 layout");
    const SInt64 n = OSAddAtomic64(1, &gCntXeTile4Switches);
    // A layout that flips back and forth (copied frames between Tile4 ones) costs a plane commit each time: more than 20
    // switches within 10 s turn Tile4 off rather than commit on every frame.
    uint64_t winNs = 0; absolutetime_to_nanoseconds(t0 - gXeTile4WindowAbs, &winNs);
    if (!gXeTile4WindowAbs || winNs > 10000000000ull) { gXeTile4WindowAbs = t0; gXeTile4WindowSwitches = 0; }
    if (++gXeTile4WindowSwitches > 20 && (gIopXeTile4 || gIopXeCcs)) {
        if (gIopXeCcs) { gIopXeCcs = 0; ALOG("iop: CCS: %d layout switches in 10 s -- compressed scanout off", gXeTile4WindowSwitches); }
        else { gIopXeTile4 = 0; ALOG("iop: Tile4: %d layout switches in 10 s -- Tile4 scanout off", gXeTile4WindowSwitches); }
        gXeTile4WindowSwitches = 0;
    }
    if (n < 16 || (n & 0xff) == 0)
        ALOG("iop: Tile4: plane now %s (%lld us, switch %lld)", cur == 2 ? "Tile4 + CCS" : cur ? "Tile4" : "linear", (long long)us, (long long)n + 1);
    return gXePlaneTile4;
}
// A registered compressed image of this surface, marked busy for the caller's arm: 0 none (or switched off)
static int nvXeCcsTake(unsigned int sid, NVXeCcsImg *out)
{
    if (!gIopXeCcs || !gIopXeTile4 || !sid) return 0;
    IOLock *l = nvXeCcsLock(); if (!l) return 0;
    int found = 0;
    IOLockLock(l);
    for (unsigned i = 0; i < NV_XE_CCS_MAX; i++)
        if (gXeCcs[i].sid == sid && gXeCcs[i].phys && !gXeCcs[i].retired) { gXeCcs[i].busy++; *out = gXeCcs[i]; found = 1; break; }
    IOLockUnlock(l);
    return found;
}
static void nvXeCcsFreeLocked(NVXeCcsImg *e);
static void nvXeCcsGive(unsigned int token)
{
    IOLock *l = nvXeCcsLock(); if (!l) return;
    IOLockLock(l);
    for (unsigned i = 0; i < NV_XE_CCS_MAX; i++) if (gXeCcs[i].token == token && gXeCcs[i].busy) {
        gXeCcs[i].busy--;
        if (!gXeCcs[i].busy && gXeCcs[i].retired && !gXeCcs[i].client) nvXeCcsFreeLocked(&gXeCcs[i]);   // its client is gone (§37.17)
        break;
    }
    IOLockUnlock(l);
}
static void nvXeCcsFreeLocked(NVXeCcsImg *e)
{
    if (e->phys) IOFree(e->phys, (vm_size_t)e->npages * sizeof(unsigned long long));
    memset(e, 0, sizeof *e);
}
// selector 9: the object's pages from the core; one image per surface (a new one replaces an idle old one)
static IOReturn nvXeCcsRegister(unsigned int sid, unsigned int token, unsigned int mainPitch, unsigned int ccsOff, unsigned int ccsPitch, void *client)
{
    if (!gIopXeCcs || !gIopXeTile4) return kIOReturnUnsupported;
    if (!sid || !token || !mainPitch || (ccsOff & 0xfffu) || ccsPitch != ((mainPitch + 511u) / 512u) * 64u) return kIOReturnBadArgument;
    const unsigned int cap = NV_XE_FLIP_MAX_PAGES;
    unsigned long long *phys = (unsigned long long *)IOMalloc(cap * sizeof(unsigned long long));
    if (!phys) return kIOReturnNoMemory;
    unsigned long long out[2] = { 0, 0 };
    IOReturn rc = nvAccelResidentCall("xgScanoutPhys", (void *)(uintptr_t)token, phys, (void *)(uintptr_t)cap, out);
    const unsigned int npages = (unsigned int)out[0];
    const unsigned long long bytes = out[1];
    if (rc == kIOReturnSuccess && (npages == 0 || bytes > (unsigned long long)npages * 4096ull || (unsigned long long)ccsOff >= bytes))
        rc = kIOReturnBadArgument;
    if (rc != kIOReturnSuccess) {
        IOFree(phys, cap * sizeof(unsigned long long));
        OSAddAtomic64(1, &gCntXeCcsFail);
        ALOG("iop: CCS: surface %u token %u: no pages (0x%x, %u pages, %llu bytes)", sid, token, rc, npages, bytes);
        return rc;
    }
    unsigned long long *exact = (unsigned long long *)IOMalloc(npages * sizeof(unsigned long long));
    if (!exact) { IOFree(phys, cap * sizeof(unsigned long long)); return kIOReturnNoMemory; }
    memcpy(exact, phys, npages * sizeof(unsigned long long));
    IOFree(phys, cap * sizeof(unsigned long long));
    IOLock *l = nvXeCcsLock(); if (!l) { IOFree(exact, npages * sizeof(unsigned long long)); return kIOReturnNoMemory; }
    IOLockLock(l);
    int slot = -1;
    for (unsigned i = 0; i < NV_XE_CCS_MAX && slot < 0; i++)
        if (gXeCcs[i].sid == sid && gXeCcs[i].client == client && !gXeCcs[i].busy && gXeCcs[i].token != gXeCcsFrontTok && gXeCcs[i].token != gXeCcsPrevTok &&
            gXeCcs[i].token != gXeCcsUncertainTok) { nvXeCcsFreeLocked(&gXeCcs[i]); slot = (int)i; }
    for (unsigned i = 0; i < NV_XE_CCS_MAX && slot < 0; i++) if (!gXeCcs[i].sid) slot = (int)i;
    if (slot >= 0) for (unsigned i = 0; i < NV_XE_CCS_MAX; i++) if (gXeCcs[i].sid == sid) gXeCcs[i].retired = 1;
    if (slot >= 0) {
        NVXeCcsImg *e = &gXeCcs[slot];
        e->sid = sid; e->token = token; e->mainPitch = mainPitch; e->ccsOff = ccsOff; e->ccsPitch = ccsPitch;
        e->npages = npages; e->bytes = bytes; e->phys = exact; e->busy = 0; e->client = client;
    }
    IOLockUnlock(l);
    if (slot < 0) { IOFree(exact, npages * sizeof(unsigned long long)); OSAddAtomic64(1, &gCntXeCcsFail); return kIOReturnNoResources; }
    const SInt64 n = OSAddAtomic64(1, &gCntXeCcsRegs);
    if (n < 32 || (n & 0xff) == 0)
        ALOG("iop: CCS: surface %u token %u registered: %llu bytes (%u pages), pitch %u, CCS at %u pitch %u", sid, token, bytes,
             npages, mainPitch, ccsOff, ccsPitch);
    return kIOReturnSuccess;
}
// §37.17: a closing DRM client (WindowServer exits or restarts) takes its images along.  They were left behind before:
// eight restarts filled the table, and worse, IOSurface IDs are reused -- the next WindowServer's scanout surface could
// match a dead one's entry, and its flips mapped pages the core had already unpinned (11-03 18:2x: the top of the screen
// white until compressed scanout was switched off).  An entry being mapped right now (busy) is only marked retired.
static void nvXeCcsDropClient(void *client)
{
    IOLock *l = nvXeCcsLock(); if (!l || !client) return;
    unsigned dropped = 0, kept = 0;
    IOLockLock(l);
    for (unsigned i = 0; i < NV_XE_CCS_MAX; i++) {
        NVXeCcsImg *e = &gXeCcs[i];
        if (!e->sid || e->client != client) continue;
        if (e->busy) { e->retired = 1; e->client = nullptr; kept++; continue; }
        nvXeCcsFreeLocked(e); dropped++;
    }
    IOLockUnlock(l);
    if (dropped || kept) ALOG("iop: CCS: client closed, %u compressed image(s) dropped%s", dropped, kept ? " (some still being mapped: retired)" : "");
}
// selector 10: busy while the display may still scan it or a flip is mapping it; the plugin tries again later
static IOReturn nvXeCcsUnregister(unsigned int sid, unsigned int token)
{
    IOLock *l = nvXeCcsLock(); if (!l) return kIOReturnNoMemory;
    IOReturn rc = kIOReturnNotFound;
    IOLockLock(l);
    for (unsigned i = 0; i < NV_XE_CCS_MAX; i++) {
        NVXeCcsImg *e = &gXeCcs[i];
        if (e->sid != sid || e->token != token) continue;
        if (e->busy || token == gXeCcsFrontTok || token == gXeCcsPrevTok || token == gXeCcsUncertainTok) { rc = kIOReturnBusy; break; }
        nvXeCcsFreeLocked(e); rc = kIOReturnSuccess; break;
    }
    // a token no longer registered may still be on the panel (a newer image replaced it in the table)
    if (rc == kIOReturnNotFound && (token == gXeCcsFrontTok || token == gXeCcsPrevTok || token == gXeCcsUncertainTok)) rc = kIOReturnBusy;
    IOLockUnlock(l);
    return rc;
}
// The surfaces flipped lately: the plugin draws these Tile4.
static unsigned int gXeScanoutIds[8], gXeScanoutNext;
static void nvXeScanoutNote(unsigned int id)
{
    for (unsigned i = 0; i < 8; i++) if (gXeScanoutIds[i] == id) return;
    gXeScanoutIds[gXeScanoutNext++ & 7] = id;
}
static unsigned int nvXeTile4Reply(unsigned int id)
{
    unsigned int r = gIopXeTile4 ? 2u : 0u;
    if (gIopXeTile4 && gIopXeCcs) r |= 4u;	// §37.14: compressed scanout is on (selector 9 takes images)
    if (id) for (unsigned i = 0; i < 8; i++) if (gXeScanoutIds[i] == id) { r |= 1u; break; }
    return r;
}
static int nvSurfLayoutGet(unsigned int id);
// a mode change's setPlane put a linear placeholder on the plane: read the layout again before the next flip
static void nvXeTile4Reread(void) { gXePlaneTile4 = -1; }
static void nvAccelXeFlipDrop(IOSurface **s)
{
    /* getMemoryDescriptor() returns an unretained descriptor: never release it.
       Only the IOSurface is retained (it keeps the frame memory alive while the
       display engine may still be scanning it). */
    if (*s) { ((OSObject *)*s)->release(); *s = nullptr; }
}
// 1 when the GPU finished everything it was given (the K9 ordering point), 0 on a timeout or with no i915 device.
// Polls core's "xgFlipQuery" in 1 ms steps; *waitUs gets the time it took.  Thread context, sleeps.
static int nvAccelXeFlipWaitIdle(SInt64 *waitUs)
{
    const uint64_t t0 = mach_absolute_time();
    int idle = -1;
    *waitUs = 0;
    if (!gIopXeWaitIdle) return (1);		// A/B switch: arm without ordering
    IOService *svc = nvAccelResident();
    if (!svc) return (0);
    if (!gXeFlipQuerySym) gXeFlipQuerySym = OSSymbol::withCStringNoCopy("xgFlipQuery");
    if (!gXeFlipQuerySym) return (0);
    for (;;) {
        idle = -1;
        svc->callPlatformFunction(gXeFlipQuerySym, false, &idle, nullptr, nullptr, nullptr);
        if (idle == 1 || idle < 0) break;
        if (nvIopUsBetween(t0, mach_absolute_time()) >= (SInt64)gIopXeIdleMs * 1000) break;
        IODelay(250);	// E2: blocks (not a spin) above the delay spin threshold; 1 ms steps cost ~0.5 ms a frame
    }
    *waitUs = nvIopUsBetween(t0, mach_absolute_time());
    if (idle == 1) OSAddAtomic64(1, &gCntXeDeferIdleWait);
    return (idle == 1);
}
// core19c / accel 0.1.30: PSR1 frontbuffer notification.  PLANE_SURF flips and cursor writes are register writes, which the
// display hardware tracks (they exit PSR).  The CPU-copy path writes the scanout memory and, while PLANE_SURF already points at
// it, never touches a display register, so PSR would keep replaying the old frame.  Tell core's PSR code (intel_psr_flush,
// ORIGIN_DIRTYFB: CURSURFLIVE manual exit + re-arm).  A no-op in core while PSR is off (the default); a core without the
// "xgPsrFlush" platform function answers kIOReturnUnsupported once and the notification switches itself off.
static SInt64 gCntPsrFlush, gCntPsrFlushFail;
static volatile SInt32 gPsrFlushOff;
static void nvXePsrFlush(unsigned pipe)
{
    static const OSSymbol *sym;
    if (gPsrFlushOff) return;
    IOService *svc = nvAccelResident();
    if (!svc) return;
    if (!sym) sym = OSSymbol::withCStringNoCopy("xgPsrFlush");
    if (!sym) return;
    const IOReturn rc = svc->callPlatformFunction(sym, false, (void *)(uintptr_t)pipe, nullptr, nullptr, nullptr);
    if (rc == kIOReturnUnsupported) { OSCompareAndSwap(0, 1, &gPsrFlushOff); return; }
    if (rc == kIOReturnSuccess) OSAddAtomic64(1, &gCntPsrFlush); else OSAddAtomic64(1, &gCntPsrFlushFail);
}
// §32.14: the fence snapshot for a frame being queued; nullptr when switched off or the core cannot take one
static void *nvAccelXeSnapTake(void)
{
    if (!gIopXeSnap || !gIopXeWaitIdle) return nullptr;
    IOService *svc = nvAccelResident();
    if (!svc) return nullptr;
    if (!gXeSnapSym) gXeSnapSym = OSSymbol::withCStringNoCopy("xgFlipSnapshot");
    void *snap = nullptr;
    if (!gXeSnapSym || svc->callPlatformFunction(gXeSnapSym, false, &snap, nullptr, nullptr, nullptr) != kIOReturnSuccess)
        return nullptr;
    return snap;
}
static void nvAccelXeSnapFree(void *snap)
{
    if (!snap) return;
    IOService *svc = nvAccelResident();
    if (!gXeSnapFreeSym) gXeSnapFreeSym = OSSymbol::withCStringNoCopy("xgFlipSnapFree");
    if (svc && gXeSnapFreeSym) svc->callPlatformFunction(gXeSnapFreeSym, false, snap, nullptr, nullptr, nullptr);
}
// 1 the frame's GPU work is done, 0 timeout (idle_ms), -1 no usable snapshot: the caller polls for idle instead.  Sleeps.
static int nvAccelXeSnapWait(void *snap, SInt64 *waitUs)
{
    const uint64_t t0 = mach_absolute_time();
    IOService *svc = nvAccelResident();
    if (!snap || !svc) return -1;
    if (!gXeSnapWaitSym) gXeSnapWaitSym = OSSymbol::withCStringNoCopy("xgFlipSnapWait");
    int result = -1; unsigned int fences = 0;
    if (!gXeSnapWaitSym || svc->callPlatformFunction(gXeSnapWaitSym, false, snap, (void *)(uintptr_t)(unsigned)gIopXeIdleMs,
                                                     &result, &fences) != kIOReturnSuccess)
        return -1;
    *waitUs = nvIopUsBetween(t0, mach_absolute_time());
    gXeSnapFencesLast = fences;
    if (result == 1) OSAddAtomic64(1, &gCntXeSnapWaits);
    else if (result == 0) OSAddAtomic64(1, &gCntXeSnapTimeouts);
    else OSAddAtomic64(1, &gCntXeSnapFallback);
    return result;
}
// Arm one frame: point a free GGTT slot at the frame's pages, wait for GT idle when asked to (the K9 order), write
// PLANE_SURF_1_A, and wait for the panel to latch it at a vblank (the frame before keeps scanning until then).  On
// success the frame is on the panel and takes over the front/previous references; on failure the caller still owns it.
// armed (E2) runs right after the arming write, before the latch wait.
static IOReturn nvAccelResidentCall(const char *fn, void *p1, void *p2, void *p3, void *p4);
static void nvXeBoostExpire(void *, void *)
{
    if (!gXeBoostLock) return;
    IOLockLock(gXeBoostLock);
    if (gXeBoostFloor && mach_absolute_time() < gXeBoostUntil) {
        thread_call_enter_delayed(gXeBoostCall, gXeBoostUntil);
        IOLockUnlock(gXeBoostLock);
        return;
    }
    if (gXeBoostFloor) {
        int now = 0;
        (void)nvAccelResidentCall("xgGtMin", (void *)(intptr_t)gXeBoostSaved, &now, nullptr, nullptr);
        gXeBoostFloor = 0;
    }
    IOLockUnlock(gXeBoostLock);
}
// flip worker only (one at a time); sleeps for the SLPC request the first time in a run of late frames
static void nvXeBoostLate(void)
{
    if (gIopXeBoostUs <= 0) return;
    if (!gXeBoostLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gXeBoostLock)) IOLockFree(l);
        if (!gXeBoostLock) return;
    }
    if (!gXeBoostCall) gXeBoostCall = thread_call_allocate(nvXeBoostExpire, nullptr);
    if (!gXeBoostCall) return;
    uint64_t hold = 0;
    nanoseconds_to_absolutetime((uint64_t)(gIopXeBoostHoldMs > 0 ? gIopXeBoostHoldMs : 150) * 1000000ull, &hold);
    IOLockLock(gXeBoostLock);
    gXeBoostUntil = mach_absolute_time() + hold;
    if (!gXeBoostFloor) {
        int cur = 0, mx = 0;
        if (nvAccelResidentCall("xgGtMin", nullptr, &cur, &mx, nullptr) == kIOReturnSuccess && cur > 0 && mx > 0) {
            const int want = gIopXeBoostMhz > 0 && gIopXeBoostMhz < mx ? gIopXeBoostMhz : mx;
            int now = 0;
            if (want > cur && nvAccelResidentCall("xgGtMin", (void *)(intptr_t)want, &now, nullptr, nullptr) == kIOReturnSuccess) {
                gXeBoostSaved = cur; gXeBoostFloor = want;
                const SInt64 n = OSAddAtomic64(1, &gCntXeBoosts);
                if (n < 4) ALOG("iop: late frame -- GPU clock floor %d -> %d MHz for %d ms after the last late frame", cur, want,
                                gIopXeBoostHoldMs);
                thread_call_enter_delayed(gXeBoostCall, gXeBoostUntil);
            }
        }
    }
    IOLockUnlock(gXeBoostLock);
}
static bool nvAccelXeFlipArm(IOSurface *s, unsigned w, unsigned h, unsigned pitch, bool waitIdle,
                             void (*armed)(void *) = nullptr, void *armedArg = nullptr, void *snap = nullptr)
{
    if (gXeFlipUncertain) return false;
    if (!gDispMmio || !s) return (false);
    { static int tries; if (!gXeMmioBegin && tries < 4) { tries++;   // §37.15
        void *b = nullptr, *e = nullptr;
        if (nvAccelResidentCall("xgMmioHooks", &b, &e, nullptr, nullptr) == kIOReturnSuccess && b && e) {
            gXeMmioEnd = (NVXeMmioEnd)e; gXeMmioBegin = (NVXeMmioBegin)b;
            ALOG("iop: display register reads are recorded on the core's watchdog slots");
        } } }
    nvIopColourApply();   // §37.28: a colour commit may rewrite the plane; this frame's arming write follows
    // §37.14: a surface the plugin draws into a registered compressed image is scanned from that image's pages
    NVXeCcsImg ccs = {};
    bool useCcs = nvXeCcsTake(s->getSurfaceID(), &ccs) != 0;
    if (useCcs && (ccs.mainPitch != pitch || (gXeFlipSlots && ccs.bytes > gXeFlipBytes) || ccs.bytes > NV_XE_FLIP_SLOT_BYTES)) {
        nvXeCcsGive(ccs.token); useCcs = false; OSAddAtomic64(1, &gCntXeCcsFail);
    }
    int tile4 = -1;
    if (useCcs) {
        tile4 = nvXePlaneLayoutEnsure(2, ccs.ccsOff, ccs.ccsPitch);
        if (tile4 != 2) { nvXeCcsGive(ccs.token); useCcs = false; OSAddAtomic64(1, &gCntXeCcsFail); }
    }
    const unsigned long long bytes = useCcs ? ccs.bytes : (unsigned long long)pitch * (unsigned long long)h;
    if (bytes == 0 || bytes > 64ull * 1024 * 1024) { if (useCcs) nvXeCcsGive(ccs.token); return (false); }
    // The reserved GGTT slots are a fixed window each (xg_flip_init sized them); mapping a larger surface into one
    // would write the PTE range of the next slot.  The adapter can reserve them first with its own size, so check.
    if (gXeFlipSlots && bytes > gXeFlipBytes) { if (useCcs) nvXeCcsGive(ccs.token); OSAddAtomic64(1, &gCntXeFlipFail); return (false); }
    // §32.16: scan this frame with the layout its surface's newest content was drawn in
    if (!useCcs) tile4 = nvXePlaneLayoutEnsure(gIopXeTile4 && nvSurfLayoutGet(s->getSurfaceID()) ? 1 : 0);
    // from here every return releases the compressed image's busy mark (the scope guard below)
    struct CcsGuard { unsigned int tok; ~CcsGuard() { if (tok) nvXeCcsGive(tok); } } ccsGuard = { useCcs ? ccs.token : 0u };
    {
        // PLANE_STRIDE_1_A: 64-byte units when linear, 128-byte Tile4 rows when tiled.  The accel writes only PLANE_SURF;
        // the stride is whatever the plane's owner (the firmware, or i915 since K2) programmed for the desktop size.
        const unsigned int strideBytes = (nvXeRd(NV_PLANE_STRIDE_A) & 0x3fffu) * (tile4 > 0 ? 128u : 64u);
        if (strideBytes && strideBytes != pitch) {
            const SInt64 n = OSAddAtomic64(1, &gCntXeFlipStride);
            if (n < 8 || (n & 0xfff) == 0)
                ALOG("iop: zero-copy flip refused: frame %ux%u pitch %u, plane stride %u (%lld so far)", w, h, pitch,
                     strideBytes, (long long)n + 1);
            return (false);
        }
    }
    if (!gXeFlipSlots) {
        unsigned int n = 0;
        const unsigned long long slotBytes = bytes > NV_XE_FLIP_SLOT_BYTES ? bytes : NV_XE_FLIP_SLOT_BYTES;
        if (nvAccelResidentCall("xgFlipInit", (void *)(uintptr_t)slotBytes, (void *)(uintptr_t)3,
                gXeFlipGgtt, &n) != kIOReturnSuccess || n == 0) {
            OSAddAtomic64(1, &gCntXeFlipFail);
            return (false);
        }
        gXeFlipSlots = n > 3 ? 3 : n; gXeFlipBytes = slotBytes; gXeFlipNext = 0;   /* X5: slots 3.. are the external heads' */
        ALOG("iop: zero-copy flip: %u GGTT slots x %llu bytes (first 0x%llx)", n, slotBytes, gXeFlipGgtt[0]);
    }
    unsigned int slot = gXeFlipNext % gXeFlipSlots;
    for (unsigned int i = 0; i < gXeFlipSlots; i++) {
        slot = (gXeFlipNext + i) % gXeFlipSlots;
        if (slot != gXeFlipLive) break;
    }
    if (slot == gXeFlipLive) { OSAddAtomic64(1, &gCntXeFlipMiss); return (false); }
    if (useCcs) {
        // §37.14: the object stays pinned by its token until the plugin unregisters it (refused while it is scanned)
        const IOReturn ccsRc = nvAccelResidentCall("xgFlipMap", (void *)(uintptr_t)slot, ccs.phys, (void *)(uintptr_t)ccs.npages,
                                                   (void *)(uintptr_t)bytes);
        if (ccsRc != kIOReturnSuccess) { OSAddAtomic64(1, &gCntXeCcsFail); OSAddAtomic64(1, &gCntXeFlipFail); return (false); }
    } else {
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    if (!md || md->getLength() < bytes) { OSAddAtomic64(1, &gCntXeFlipFail); return (false); }
    if (md->prepare(kIODirectionNone) != kIOReturnSuccess) { OSAddAtomic64(1, &gCntXeFlipFail); return (false); }
    static unsigned long long phys[NV_XE_FLIP_MAX_PAGES];
    const unsigned int need = (unsigned int)((bytes + 4095ull) >> 12);
    unsigned int npages = 0;
    IOByteCount off = 0;
    while (off < (IOByteCount)bytes && npages < need) {
        IOByteCount segLen = 0;
        addr64_t pa = md->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen) break;
        IOByteCount remain = (IOByteCount)bytes - off;
        for (IOByteCount q = 0; q < segLen && npages < need && q < remain; q += 4096)
            phys[npages++] = ((unsigned long long)pa + q) & ~0xfffull;
        off += segLen;
    }
    const IOReturn mapRc = (npages < need) ? kIOReturnNoSpace :
        nvAccelResidentCall("xgFlipMap", (void *)(uintptr_t)slot, phys, (void *)(uintptr_t)npages,
            (void *)(uintptr_t)bytes);
    md->complete(kIODirectionNone);	/* pages are in the GGTT now; do not keep the descriptor */
    md = nullptr;
    if (mapRc != kIOReturnSuccess) {
        OSAddAtomic64(1, &gCntXeFlipFail);
        return (false);
    }
    }
    if (waitIdle) {
        SInt64 idleUs = 0;
        // A GPU that stays busy past idle_ms (another client, or WindowServer redrawing everything at 3840x2400
        // right after a joiner modeset) arms the frame anyway.  Refusing it instead counted the frame as one that
        // did not reach the panel, and six in a row switched deferral off for good -- onto the synchronous flip,
        // which never waits for the GPU at all: on two alternating surfaces the panel then showed the previous
        // frame again until the composite finished (2026-10-30 16:48, after the first HiDPI@240 switch).
        // §32.15: first this frame's own composite, when WindowServer marked its surface (the plugin's marks, selector 1
        // of the DRM client): pending from commit until the GPU finished it.  Then §32.14: the fences submitted before the
        // transaction when a snapshot was taken (already done for the composite itself), the whole-GPU idle poll otherwise.
        const uint64_t tm = mach_absolute_time();
        const unsigned int msid = s->getSurfaceID();
        bool marked = false;   // §37.29: a late composite raises the GPU clock floor, then the wait goes on to mark_ms
        if (gIopXeBoostUs > 0) {
            marked = nvSurfWaitReadyEx(msid, (unsigned int)gIopXeBoostUs, false, gXeArmSeq ? gXeArmSeq : ~0u);
            if (!marked) { OSAddAtomic64(1, &gCntXeLate); nvXeBoostLate(); }
        }
        if (!marked) {
            const SInt64 spent = nvIopUsBetween(tm, mach_absolute_time());
            const SInt64 total = nvXeMarkCapUs();	// X13: up to x13_ms
            marked = nvSurfWaitReadyEx(msid, (unsigned int)(total > spent ? total - spent : 1), true, gXeArmSeq ? gXeArmSeq : ~0u);
        }
        nvXeTlNote(&NVXeTl::mark);	// §37.9
        const SInt64 markUs = nvIopUsBetween(tm, mach_absolute_time());
        gXeMarkWaitLastUs = markUs; if (markUs > gXeMarkWaitMaxUs) gXeMarkWaitMaxUs = markUs;
        if (!marked) OSAddAtomic64(1, &gCntXeMarkTimeouts);
        (void)nvX13Note(marked, markUs);	// X13: a WindowServer surface is scanned here, so an expired frame is still armed
        const uint64_t nowAbs = mach_absolute_time(), lastMark = gSurfMarkLastAbs;
        uint64_t liveNs = 0; if (lastMark && lastMark < nowAbs) absolutetime_to_nanoseconds(nowAbs - lastMark, &liveNs);
        const bool markOnly = gIopXeMarkOnly && lastMark && liveNs < 1000000000ull;
        if (markOnly) OSAddAtomic64(1, &gCntXeMarkOnly);
        const int sr = markOnly ? (marked ? 1 : 0) : snap ? nvAccelXeSnapWait(snap, &idleUs) : -1;
        const bool done = sr == 1 || (sr < 0 && nvAccelXeFlipWaitIdle(&idleUs));
        if (sr == 1) OSAddAtomic64(1, &gCntXeDeferIdleWait);
        if (!done) {
            const SInt64 n = OSAddAtomic64(1, &gCntXeDeferIdleForced);
            if (n < 8 || (n & 0xff) == 0)
                ALOG("iop: GPU not idle after %lld us -- arming anyway (%lld so far)", (long long)idleUs, (long long)n + 1);
        }
        gXeDeferIdleLastUs = idleUs; if (idleUs > gXeDeferIdleMaxUs) gXeDeferIdleMaxUs = idleUs;
    }
#ifdef NMX_XEGFX
    // §36.12: the pages must hold the newest frame before they are scanned.  X14: after the composite wait above (it was
    // before it, and its 100 ms wait dropped the mark that wait needed), as the X11 path does
    if (!useCcs) nvXePoBeforeScan(s->getSurfaceID(), "flip");
#endif
    const uint32_t f0 = nvXeRd(NV_DISP_FRAME_COUNTER);
    const uint32_t previousSurf = nvXeRd(NV_PLANE_SURF_A);
    nvXeSurfWrite((uint32_t)gXeFlipGgtt[slot]);	/* the arming write (both halves when joined) */
    const uint64_t t0 = mach_absolute_time();
    nvXeTlNote(&NVXeTl::arm);	// §37.9
    if (armed) armed(armedArg);
    bool latched = false;
    while (nvIopUsBetween(t0, mach_absolute_time()) < 25000) {
        if (nvXeRd(NV_DISP_FRAME_COUNTER) != f0) { latched = true; nvXeTlNote(&NVXeTl::latch); break; }
        IODelay(250);
    }
    if (!latched) {
        // The display may still be scanning the previous front. Preserve its
        // reference chain and restore the arming register before returning.
        nvXeSurfWrite(previousSurf);
        (void)nvXeRd(NV_PLANE_SURF_A);
        gXeFlipUncertain = s; ((OSObject *)s)->retain();
        gXeCcsUncertainTok = useCcs ? ccs.token : 0;	// §37.14: its object stays registered until home is confirmed
        gIopXeFlip = 0; gIopXeDefer = 0;
        OSAddAtomic64(1, &gCntXeFlipFail);
        return false;
    }
    nvAccelXeFlipDrop(&gXeFlipPrev);
    gXeFlipPrev = gXeFlipFront;
    gXeFlipFront = s; ((OSObject *)s)->retain();
    gXeCcsPrevTok = gXeCcsFrontTok; gXeCcsFrontTok = useCcs ? ccs.token : 0;	// §37.14
    gXeFlipLive = slot; gXeFlipNext = slot + 1;
    nvXeScanoutNote(s->getSurfaceID());
    if (tile4 > 0) OSAddAtomic64(1, &gCntXeTile4Frames);
    if (useCcs) OSAddAtomic64(1, &gCntXeCcsFrames);
    const SInt64 armUs = nvIopUsBetween(t0, mach_absolute_time());
    gXeDeferArmLastUs = armUs; if (armUs > gXeDeferArmMaxUs) gXeDeferArmMaxUs = armUs;
    if (latched) OSAddAtomic64(1, &gCntXeFlip); else OSAddAtomic64(1, &gCntXeFlipFail);
    return (latched);
}
// K8 (synchronous): the old zero-copy flip, no idle wait - kept for A/B against the deferred path (defer=0).
static bool nvAccelXeFlip(IOService *fb, unsigned head, IOSurface *s, unsigned w, unsigned h, unsigned pitch)
{
#ifdef NMX_XEGFX
    // M3d: two writers of PLANE_SURF_1_A must never arm at the same time - the adapter presents into the same plane
    // on its own thread.  The deferred worker coalesces (a present makes it drop the queued frame), this is the A/B
    // synchronous path only.  False just routes the frame through the CPU copy path below.
    if (__atomic_load_n(&gXePresentActive, __ATOMIC_ACQUIRE) != 0) return (false);
#endif
    if (!gIopXeFlip || !gDispMmio || !s || head != 4) return (false);
#ifdef NMX_XEGFX
    if (nvXeIsKmsFB(fb)) {
        if (!gXePresentLock) return false;
        IOLockLock(gXePresentLock);
        if (gXeFlipLock) IOLockLock(gXeFlipLock);
        const bool busy = gXeFlipQHead != gXeFlipQTail ||
            __atomic_load_n(&gXeFlipBusy, __ATOMIC_ACQUIRE) != 0;
        if (!busy) { __atomic_store_n(&gXePresentActive, 1, __ATOMIC_RELEASE); nvXeE2Hold(2000, "adapter present"); }
        if (gXeFlipLock) IOLockUnlock(gXeFlipLock);
        bool ok = !busy && nvAccelXeFlipArm(s, w, h, pitch, false);
        if (!busy) __atomic_store_n(&gXePresentActive, 0, __ATOMIC_RELEASE);
        IOLockUnlock(gXePresentLock);
        return ok;
    }
#endif
    return (nvAccelXeFlipArm(s, w, h, pitch, false));
}
// True while a deferred frame is queued or in flight: WindowServer must not recycle the frame's surface yet.
// If the worker stops making progress the display link must not hang on it (that is what got WindowServer killed by
// the watchdog on 2026-10-26): after 250 ms the busy state is dropped, defer is switched off and the transaction is
// reported complete, so the desktop stays alive and the next frames go through the synchronous path.
static bool nvAccelXeFlipBusy(void)
{
    if (!gIopXeDefer || !gIopXeReportBusy) return (false);
    if (__atomic_load_n(&gXeFlipUnsignaled, __ATOMIC_ACQUIRE) == 0) return (false);
    const SInt64 since = __atomic_load_n(&gXeFlipUnsignaledSince, __ATOMIC_ACQUIRE);
    if (since) {
        const SInt64 age = nvIopUsBetween((uint64_t)since, mach_absolute_time());
        const int x13 = nvX13Ms();	// X13: never while a flip is still allowed to wait for its composite
        if (age > (x13 > 0 ? (SInt64)(x13 + 250) * 1000 : 250000)) {
            // The transaction is reported complete so WindowServer is never left waiting, but the deferred flip stays
            // on: switching to the synchronous flip (the old answer) scans frames the GPU has not finished, the
            // "previous frames come back" bug, and it stayed that way until the next boot.  The 2026-10-30 17:48 case
            // was a WindowServer restart, every frame armed and signalled (queued 0, armed == signals): only the count
            // was left over.  A worker that really is stuck keeps its references and exclusion until it exits, and
            // further frames overflow the queue and complete at once.
            OSAddAtomic64(1, &gCntXeDeferForced);
            if (gXeFlipLock) IOLockLock(gXeFlipLock);
            __atomic_store_n(&gXeFlipUnsignaled, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&gXeFlipUnsignaledSince, 0, __ATOMIC_RELEASE);
            if (gXeFlipLock) IOLockUnlock(gXeFlipLock);
            ALOG("iop: deferred flip transaction pending for %lld us (queued %u armed %lld signals %lld) -- reported complete, defer stays on",
                (long long)age, (unsigned)(gXeFlipQTail - gXeFlipQHead),
                (long long)gCntXeDeferArmed, (long long)gCntXeDeferSignals);
            return (false);
        }
    }
    return (true);
}
// E2: completes one queued transaction, once.  It is counted out of gXeFlipUnsignaled *before* the interrupt: WindowServer
// wakes on it and calls isTransactionComplete again, and it must already see the transaction complete (the 2026-10-26
// freeze).  A frame whose pipe went away meanwhile is not signalled (free() already zeroed the count).
struct NVXeFlipSignal { void *pipe; SInt64 gen; bool done; };
static void nvAccelXeFlipSignal(void *arg)
{
    NVXeFlipSignal *sg = (NVXeFlipSignal *)arg;
    if (sg->done) return;
    sg->done = true;
    IOLockLock(gXeFlipLock);
    const bool live = sg->gen == __atomic_load_n(&gXeFlipGen, __ATOMIC_ACQUIRE);
    if (live && gXeFlipUnsignaled > 0) {
        __atomic_store_n(&gXeFlipUnsignaled, gXeFlipUnsignaled - 1, __ATOMIC_RELEASE);
        if (gXeFlipUnsignaled == 0) __atomic_store_n(&gXeFlipUnsignaledSince, 0, __ATOMIC_RELEASE);
        else if (gIopXeX13Ms > 0) __atomic_store_n(&gXeFlipUnsignaledSince, (SInt64)mach_absolute_time(), __ATOMIC_RELEASE);	// X13: progress
    }
    IOLockUnlock(gXeFlipLock);
    if (!live) return;
    nvXeTlNote(&NVXeTl::sig);	// §37.9
    OSAddAtomic64(1, &gCntXeDeferSignals);
    _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(sg->pipe, nullptr);
}
/* X10 (accel 0.1.22, HP ui-smooth-20261216): two frames in flight on the built-in panel (head 4).
   Measured 12-16 16:45 with 0.1.21 (debug.nvaccel_iop_xe_tl, 200 frames): composite 0.8 ms median, then the worker waits
   10.8 ms median (p90 15 ms) for the latch before it signals the transaction, so WindowServer cannot start the next frame
   for most of each refresh; frame gaps median 19 ms, p90 32 ms (60 -> 30 fps drops) while the GPU is mostly idle.
   X10 signals the transaction right after the arming write (like E2), and makes that safe without E2's three-surface
   condition: the surface the panel scans (the front) and the one armed but not yet latched are held "in use" with the
   IOSurface use count (IOSurfaceIsInUse) until a later frame replaced them on the panel.  CoreDisplay's surface pool does
   not hand out a surface that is in use, so WindowServer draws the next frame into a third surface instead of the one
   still being scanned (triple buffering), and the worker still arms one frame at a time, after the previous latch.
   Gate: boot-arg xegfxx10=1 or sysctl debug.xegfxaccel_x10_on=1 (default 0 = 0.1.21 behaviour).  Auto-off: 8 frames that
   arrive on the surface scanned during their predecessor's early-signalled arm (WindowServer ignored the use count). */
static int gIopXeX10 = -1;			// -1: boot-arg not read yet
static IOSurface *gX10Front, *gX10Pend, *gX10Stale;	// use-count holds (worker only): scanned, armed-not-latched, armed-not-confirmed
static SInt64 gCntX10Early, gCntX10Holds, gCntX10Releases, gCntX10Hazards, gCntX10Frames;
static const char *gX10OffWhy = "-";
static bool nvX10On(void)
{
    if (gIopXeX10 < 0) { int x = 0; gIopXeX10 = (PE_parse_boot_argn("xegfxx10", &x, sizeof x) && x == 1) ? 1 : 0;
        ALOG("X10: two frames in flight on head 4 %s at start", gIopXeX10 ? "ON (boot-arg xegfxx10=1)" : "off (xegfxx10=1 or debug.xegfxaccel_x10_on=1 enables)"); }
    return gIopXeX10 == 1;
}
static void nvX10Use(IOSurface **slot, IOSurface *s)
{
    if (!s) return;
    ((OSObject *)s)->retain(); s->increment_use_count(); *slot = s;
    OSAddAtomic64(1, &gCntX10Holds);
}
static void nvX10Unuse(IOSurface **slot)
{
    IOSurface *s = *slot;
    if (!s) return;
    *slot = nullptr;
    s->decrement_use_count(); ((OSObject *)s)->release();
    OSAddAtomic64(1, &gCntX10Releases);
}
static void nvX10ReleaseAll(void) { nvX10Unuse(&gX10Stale); nvX10Unuse(&gX10Pend); nvX10Unuse(&gX10Front); }
struct NVX10Arm { NVXeFlipSignal *sg; IOSurface *s; bool held; };
// armed callback (flip worker, right after the arming write, no lock held): hold the scanned front and the armed frame,
// then complete the transaction
static void nvX10Armed(void *arg)
{
    NVX10Arm *x = (NVX10Arm *)arg;
    if (gX10Front != gXeFlipFront) {	// first X10 frame, or the front changed behind X10 (adapter present, synchronous flip)
        nvX10Unuse(&gX10Front);
        nvX10Use(&gX10Front, gXeFlipFront);
    }
    nvX10Unuse(&gX10Pend);
    nvX10Use(&gX10Pend, x->s);
    x->held = true;
    nvAccelXeFlipSignal(x->sg);
}
static int nvX10StatText(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char b[512];
    snprintf(b, sizeof b, "X10 %s: frames %lld, early signals %lld, use holds %lld released %lld (held now %d%d%d), hazards %lld, "
             "queue max depth %lld, last off reason %s", gIopXeX10 == 1 ? "on" : "off", (long long)gCntX10Frames,
             (long long)gCntX10Early, (long long)gCntX10Holds, (long long)gCntX10Releases, gX10Front ? 1 : 0, gX10Pend ? 1 : 0,
             gX10Stale ? 1 : 0, (long long)gCntX10Hazards, (long long)gXeDeferQMaxDepth, gX10OffWhy);
    return SYSCTL_OUT(req, b, strlen(b) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, xegfxaccel_x10, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, nvX10StatText, "A",
            "X10: head-4 transactions signalled at the arming write, scanned surfaces held in use");
static int nvX10OnSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    (void)nvX10On();
    int v = gIopXeX10 == 1 ? 1 : 0;
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v != 0 && v != 1) return EINVAL;
    gIopXeX10 = v;	// holds are released by the worker at its next frame when off
    if (!v) gX10OffWhy = "sysctl";
    ALOG("X10: %s by sysctl", v ? "ON" : "off");
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, xegfxaccel_x10_on, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, nvX10OnSysctl, "I",
            "X10: 1 = two frames in flight on the built-in panel, 0 = signal after the latch (0.1.21)");
/* X11 (accel 0.1.23, HP ui-smooth-20261216): driver-owned shadow scanout for the built-in panel (head 4).
   X10 (0.1.22) showed on hardware that WindowServer alternates TWO display surfaces and draws into the one still scanned
   when the transaction completes before its successor latched -- the IOSurface use count does not stop it (8 hazards in
   23 frames, 12-16 17:20).  So a surface WindowServer owns may only be released after the panel stopped scanning it.
   X11 therefore stops scanning WindowServer's surfaces while frames come continuously: the worker waits for the frame's
   composite, copies it with non-temporal stores (movnti: no cache lines left behind, no clflush, no FPU state) into one of
   two buffers of its own, and flips the plane to that buffer.  Once the panel scans a shadow, WindowServer's surface is not
   needed after the copy, so the transaction completes right after the copy (about 1 ms) instead of at the next latch: two
   frames in flight with no dependence on how WindowServer picks its surfaces.  The first shadow frame (the panel still on a
   WindowServer surface) is signalled after its latch as before.  Adaptive (xegfxx11=1): only after 3 frames in a row
   queued < 34 ms apart (an animation, scrolling, video); back to zero-copy after a gap > 100 ms, so an idle desktop costs
   nothing.  xegfxx11=2: every frame (test).  Linear, uncompressed frames only; anything else takes the normal path.
   Kill switch: default 0, sysctl debug.xegfxaccel_x11_on=0 at any time; a latch timeout switches X11 off for the boot.
   The shadows (2 x frame size, wired) are allocated on first use in the worker (no lock held) and never freed. */
static int gIopXeX11 = -1;
struct NVX11Buf { IOBufferMemoryDescriptor *bmd; void *kva; unsigned long long *phys; unsigned int npages; unsigned long long bytes; };
static NVX11Buf gX11Buf[3];		// X12: a third shadow, so the next frame is copied while the last one waits for its latch
// X12 (accel 0.1.24): the shadow armed last and not yet seen latched.  The worker no longer waits for the latch right after
// an early-signalled arm: the next frame is copied (and its transaction completed) first, and only its arm waits for this
// latch (nvX11Finalize).  -1 = nothing pending.
static int gX11PendBuf = -1, gIopXeX12 = -1;
static unsigned int gX11PendSlot;
static uint32_t gX11PendF0, gX11PendPrevSurf;
static uint64_t gX11PendT0;
static NVXeTl *gX11PendTl;
static SInt64 gCntX12Ahead, gX12LatchWaitLastUs, gX12LatchWaitMaxUs;
static int gX11LiveBuf = -1;			// the shadow the panel scans, -1 = none (a WindowServer surface or the adapter's buffer)
static unsigned int gX11Run;			// consecutive frames queued < 34 ms apart
static uint64_t gX11LastTq;
static SInt64 gCntX11Frames, gCntX11Early, gCntX11Fallback[8], gCntX11LatchFail, gX11CopyLastUs, gX11CopyMaxUs, gX11CopySumUs;
static const char *gX11OffWhy = "-";
static bool gX11Engaged;
static bool nvX11On(void)
{
    if (gIopXeX11 < 0) { int x = 0; gIopXeX11 = (PE_parse_boot_argn("xegfxx11", &x, sizeof x) && (x == 1 || x == 2)) ? x : 0;
        ALOG("X11: shadow scanout on head 4 %s at start", gIopXeX11 == 2 ? "ALWAYS (xegfxx11=2)" : gIopXeX11 ? "adaptive (xegfxx11=1)" : "off (xegfxx11=1 or debug.xegfxaccel_x11_on=1 enables)"); }
    return gIopXeX11 > 0;
}
static int nvX11Fallback(int why) { OSAddAtomic64(1, &gCntX11Fallback[why & 7]); return -1; }
// 64 bytes per step through general registers; dst/src 8-byte aligned, n a multiple of 64
static void nvX11CopyNT(void *dst, const void *src, size_t n)
{
    uint64_t *d = (uint64_t *)dst; const volatile uint64_t *sp = (const volatile uint64_t *)src;
    for (size_t i = 0; i < n / 8; i += 8) {
        const uint64_t a0 = sp[i], a1 = sp[i + 1], a2 = sp[i + 2], a3 = sp[i + 3], a4 = sp[i + 4], a5 = sp[i + 5], a6 = sp[i + 6], a7 = sp[i + 7];
        __asm__ volatile("movnti %1, %0" : "=m"(d[i])     : "r"(a0));
        __asm__ volatile("movnti %1, %0" : "=m"(d[i + 1]) : "r"(a1));
        __asm__ volatile("movnti %1, %0" : "=m"(d[i + 2]) : "r"(a2));
        __asm__ volatile("movnti %1, %0" : "=m"(d[i + 3]) : "r"(a3));
        __asm__ volatile("movnti %1, %0" : "=m"(d[i + 4]) : "r"(a4));
        __asm__ volatile("movnti %1, %0" : "=m"(d[i + 5]) : "r"(a5));
        __asm__ volatile("movnti %1, %0" : "=m"(d[i + 6]) : "r"(a6));
        __asm__ volatile("movnti %1, %0" : "=m"(d[i + 7]) : "r"(a7));
    }
    __asm__ volatile("sfence" ::: "memory");	// the stores are in memory before the plane can be pointed at them
}
// worker only; false when the buffers cannot hold bytes (allocated once, at the first size, never freed)
static bool nvX11Ensure(unsigned long long bytes)
{
    for (unsigned b = 0; b < 3; b++) {
        NVX11Buf *x = &gX11Buf[b];
        if (x->bmd) { if (x->bytes < bytes) return false; continue; }
        const unsigned long long sz = (bytes + 4095ull) & ~4095ull;
        IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, (vm_size_t)sz, 4096);
        if (!m) return false;
        const unsigned int np = (unsigned int)(sz >> 12);
        unsigned long long *ph = (unsigned long long *)IOMalloc((vm_size_t)np * sizeof(unsigned long long));
        if (!ph) { m->release(); return false; }
        unsigned int n = 0; IOByteCount off = 0;
        while (off < (IOByteCount)sz && n < np) {
            IOByteCount len = 0;
            const addr64_t pa = m->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
            if (!pa || !len) break;
            for (IOByteCount q = 0; q < len && n < np && off + q < (IOByteCount)sz; q += 4096) ph[n++] = ((unsigned long long)pa + q) & ~0xfffull;
            off += len;
        }
        if (n != np || !m->getBytesNoCopy()) { IOFree(ph, (vm_size_t)np * sizeof(unsigned long long)); m->release(); return false; }
        x->bmd = m; x->kva = m->getBytesNoCopy(); x->phys = ph; x->npages = np; x->bytes = sz;
        ALOG("X11: shadow %u: %llu bytes, %u pages", b, sz, np);
    }
    return true;
}
static bool nvX12On(void)
{
    if (gIopXeX12 < 0) { int x = 1; gIopXeX12 = (PE_parse_boot_argn("xegfxx12", &x, sizeof x) && x == 0) ? 0 : 1; }
    return gIopXeX12 == 1;
}
// Worker only, no lock held: wait (bounded: 25 ms from its arm) until the pending shadow is latched, then make it the front.
// false: it never latched -- the previous buffer is put back and X11 is off for this boot.
static bool nvX11Finalize(void)
{
    if (gX11PendBuf < 0) return true;
    const uint64_t w0 = mach_absolute_time();
    bool latched = false;
    for (;;) {
        if (nvXeRd(NV_DISP_FRAME_COUNTER) != gX11PendF0) { latched = true; break; }
        if (nvIopUsBetween(gX11PendT0, mach_absolute_time()) >= 25000) break;
        IODelay(250);
    }
    { const SInt64 wu = nvIopUsBetween(w0, mach_absolute_time()); gX12LatchWaitLastUs = wu; if (wu > gX12LatchWaitMaxUs) gX12LatchWaitMaxUs = wu; }
    if (!latched) {
        nvXeSurfWrite(gX11PendPrevSurf); (void)nvXeRd(NV_PLANE_SURF_A);
        OSAddAtomic64(1, &gCntX11LatchFail); gIopXeX11 = 0; gX11OffWhy = "latch timeout (pending)";
        ALOG("X12: pending shadow not latched in 25 ms -- previous buffer restored, X11 off for this boot");
        gX11PendBuf = -1; gX11PendTl = nullptr;
        return false;
    }
    if (gX11PendTl && !gX11PendTl->latch) gX11PendTl->latch = mach_absolute_time();	// approximate (poll), for the timeline
    nvAccelXeFlipDrop(&gXeFlipPrev);
    gXeFlipPrev = gXeFlipFront; gXeFlipFront = nullptr;
    gXeCcsPrevTok = gXeCcsFrontTok; gXeCcsFrontTok = 0;
    gXeFlipLive = gX11PendSlot; gXeFlipNext = gX11PendSlot + 1; gX11LiveBuf = gX11PendBuf;
    gX11PendBuf = -1; gX11PendTl = nullptr;
    return true;
}
// 1 armed (latched, or pending under X12), 0 armed but not latched (X11 off), -1 not handled (the caller arms it the
// normal way after nvX11Finalize).  Worker only.
static int nvX11Try(NVXeFlipPend *p, NVXeFlipSignal *sg)
{
    const uint64_t tq = p->tq, last = gX11LastTq;
    gX11LastTq = tq;
    if (!nvX11On()) { gX11Run = 0; gX11Engaged = false; return -1; }
    uint64_t gapNs = 0; if (last && tq > last) absolutetime_to_nanoseconds(tq - last, &gapNs);
    if (!last || gapNs > 100000000ull) gX11Run = 0; else if (gapNs < 34000000ull) gX11Run++;
    const bool want = gIopXeX11 == 2 || gX11Run >= 3;
    if (want != gX11Engaged) { gX11Engaged = want; static SInt32 said; if (OSIncrementAtomic(&said) < 16) ALOG("X11: %s", want ? "engaged (frames in a row)" : "released (pause)"); }
    if (!want) return -1;
    if (gXeE2Halt || gXeFlipUncertain || !gDispMmio || !gXeFlipSlots || mach_absolute_time() < gX10HoldUntil ||
        __atomic_load_n(&gXePresentActive, __ATOMIC_ACQUIRE) != 0) return nvX11Fallback(0);
    IOSurface *const s = p->s;
    const unsigned int sid = s->getSurfaceID();
    const unsigned long long bytes = (unsigned long long)p->pitch * p->h;
    if (!bytes || bytes > gXeFlipBytes || (bytes & 63) || (p->pitch & 63)) return nvX11Fallback(1);
    if (gIopXeTile4 && nvSurfLayoutGet(sid)) return nvX11Fallback(2);	// a Tile4 frame: zero-copy keeps its layout handling
    { NVXeCcsImg c = {}; if (nvXeCcsTake(sid, &c)) { nvXeCcsGive(c.token); return nvX11Fallback(2); } }
    if ((nvXeRd(NV_PLANE_STRIDE_A) & 0x3fffu) * 64u != p->pitch) return nvX11Fallback(3);
    if (!nvX11Ensure(bytes)) return nvX11Fallback(4);
    // the composite first (as nvAccelXeFlipArm), then the surface's newest pages
    const uint64_t tm = mach_absolute_time();
    const bool marked = nvSurfWaitReadyEx(sid, (unsigned int)nvXeMarkCapUs(), true, gXeArmSeq ? gXeArmSeq : ~0u);	// X13: up to x13_ms
    nvXeTlNote(&NVXeTl::mark);
    const SInt64 mu = nvIopUsBetween(tm, mach_absolute_time()); gXeMarkWaitLastUs = mu; if (mu > gXeMarkWaitMaxUs) gXeMarkWaitMaxUs = mu;
    if (!marked) OSAddAtomic64(1, &gCntXeMarkTimeouts);
    // X13: still unfinished and the panel scans only our shadows: drop the frame (the last finished one stays), complete it
    if (nvX13Note(marked, mu) && gXeFlipFront == nullptr && (gX11LiveBuf >= 0 || gX11PendBuf >= 0)) {
        nvAccelXeFlipSignal(sg);
        const SInt64 n = OSAddAtomic64(1, &gCntX13Dropped);
        if (n < 16 || (n & 0xff) == 0) ALOG("X13: surface %u still unfinished after %lld us -- dropped, the shadow on the panel stays (%lld so far)", sid, (long long)mu, (long long)n + 1);
        return 1;
    }
    nvXePoBeforeScan(sid, "flip");
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    const void *src = md ? ((NVDisplayPipe *)p->pipe)->iopMapSurface(sid, md, bytes) : nullptr;
    if (!src || ((uintptr_t)src & 7)) return nvX11Fallback(5);
    unsigned b = 0;
    while (b < 3 && ((int)b == gX11LiveBuf || (int)b == gX11PendBuf)) b++;
    if (b >= 3) return nvX11Fallback(7);
    const uint64_t c0 = mach_absolute_time();
    nvX11CopyNT(gX11Buf[b].kva, src, (size_t)bytes);
    { const SInt64 cu = nvIopUsBetween(c0, mach_absolute_time()); gX11CopyLastUs = cu; gX11CopySumUs += cu; if (cu > gX11CopyMaxUs) gX11CopyMaxUs = cu; }
    nvIopColourApply();	// §37.28, as before an arming write
    if (nvXePlaneLayoutEnsure(0) != 0) return nvX11Fallback(6);
    const unsigned int pendSlot = gX11PendBuf >= 0 ? gX11PendSlot : ~0u;
    unsigned int slot = gXeFlipNext % gXeFlipSlots;
    for (unsigned int i = 0; i < gXeFlipSlots; i++) { slot = (gXeFlipNext + i) % gXeFlipSlots; if (slot != gXeFlipLive && slot != pendSlot) break; }
    if (slot == gXeFlipLive || slot == pendSlot) return nvX11Fallback(7);
    if (nvAccelResidentCall("xgFlipMap", (void *)(uintptr_t)slot, gX11Buf[b].phys, (void *)(uintptr_t)gX11Buf[b].npages,
                            (void *)(uintptr_t)bytes) != kIOReturnSuccess) return nvX11Fallback(7);
    // WindowServer's surface is no longer read; if the panel scans (or is about to scan) only shadows, nothing of
    // WindowServer's is scanned, and the transaction completes now -- before the pending shadow's latch (X12) and this arm
    const bool early = gXeFlipFront == nullptr && (gX11LiveBuf >= 0 || gX11PendBuf >= 0);
    if (early) { nvAccelXeFlipSignal(sg); OSAddAtomic64(1, &gCntX11Early); if (gX11PendBuf >= 0) OSAddAtomic64(1, &gCntX12Ahead); }
    if (!nvX11Finalize()) return 0;	// X12: the previous shadow must be on the panel before this one is armed
    const uint32_t f0 = nvXeRd(NV_DISP_FRAME_COUNTER), previousSurf = nvXeRd(NV_PLANE_SURF_A);
    nvXeSurfWrite((uint32_t)gXeFlipGgtt[slot]);
    const uint64_t t0 = mach_absolute_time();
    nvXeTlNote(&NVXeTl::arm);
    if (early && nvX12On()) {	// X12: do not wait for this latch here; the next frame's arm (or the idle worker) does
        gX11PendBuf = (int)b; gX11PendSlot = slot; gX11PendF0 = f0; gX11PendPrevSurf = previousSurf; gX11PendT0 = t0;
        gX11PendTl = gXeTlCur;
        OSAddAtomic64(1, &gCntXeFlip); OSAddAtomic64(1, &gCntX11Frames);
        return 1;
    }
    bool latched = false;
    while (nvIopUsBetween(t0, mach_absolute_time()) < 25000) {
        if (nvXeRd(NV_DISP_FRAME_COUNTER) != f0) { latched = true; nvXeTlNote(&NVXeTl::latch); break; }
        IODelay(250);
    }
    if (!latched) {	// the previous buffer stays (a shadow, or WindowServer's still-referenced front); X11 off for this boot
        nvXeSurfWrite(previousSurf); (void)nvXeRd(NV_PLANE_SURF_A);
        OSAddAtomic64(1, &gCntX11LatchFail); gIopXeX11 = 0; gX11OffWhy = "latch timeout";
        ALOG("X11: no latch in 25 ms -- previous buffer restored, X11 off for this boot");
        return 0;
    }
    // latched: the panel scans shadow b; WindowServer's former front keeps one more frame of reference, as in the zero-copy arm
    nvAccelXeFlipDrop(&gXeFlipPrev);
    gXeFlipPrev = gXeFlipFront; gXeFlipFront = nullptr;
    gXeCcsPrevTok = gXeCcsFrontTok; gXeCcsFrontTok = 0;
    gXeFlipLive = slot; gXeFlipNext = slot + 1; gX11LiveBuf = (int)b;
    { const SInt64 au = nvIopUsBetween(t0, mach_absolute_time()); gXeDeferArmLastUs = au; if (au > gXeDeferArmMaxUs) gXeDeferArmMaxUs = au; }
    OSAddAtomic64(1, &gCntXeFlip); OSAddAtomic64(1, &gCntX11Frames);
    return 1;
}
static int nvX11StatText(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char b[900];
    snprintf(b, sizeof b, "X11 %s%s: shadow frames %lld, early signals %lld, copy last %lld us max %lld us avg %lld us, latch fails %lld, "
             "fallbacks hold %lld size %lld tiled/ccs %lld stride %lld alloc %lld map %lld layout %lld slot %lld, live shadow %d, "
             "shadow bytes %llu, last off reason %s; X12 %s: copied ahead %lld, latch wait last %lld us max %lld us, pending %d", gIopXeX11 == 2 ? "always" : gIopXeX11 == 1 ? "adaptive" : "off",
             gX11Engaged ? " (engaged)" : "", (long long)gCntX11Frames, (long long)gCntX11Early, (long long)gX11CopyLastUs,
             (long long)gX11CopyMaxUs, gCntX11Frames ? (long long)(gX11CopySumUs / gCntX11Frames) : 0ll, (long long)gCntX11LatchFail,
             (long long)gCntX11Fallback[0], (long long)gCntX11Fallback[1], (long long)gCntX11Fallback[2], (long long)gCntX11Fallback[3],
             (long long)gCntX11Fallback[4], (long long)gCntX11Fallback[5], (long long)gCntX11Fallback[6], (long long)gCntX11Fallback[7],
             gX11LiveBuf, gX11Buf[0].bytes + gX11Buf[1].bytes + gX11Buf[2].bytes, gX11OffWhy, nvX12On() ? "on" : "off (xegfxx12=0)",
             (long long)gCntX12Ahead, (long long)gX12LatchWaitLastUs, (long long)gX12LatchWaitMaxUs, gX11PendBuf);
    return SYSCTL_OUT(req, b, strlen(b) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, xegfxaccel_x11, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, nvX11StatText, "A",
            "X11: head-4 shadow scanout (copy, then signal before the latch)");
static int nvX11OnSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    (void)nvX11On();
    int v = gIopXeX11 > 0 ? gIopXeX11 : 0;
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v < 0 || v > 2) return EINVAL;
    gIopXeX11 = v; if (!v) gX11OffWhy = "sysctl";
    ALOG("X11: %s by sysctl", v == 2 ? "ALWAYS" : v ? "adaptive" : "off");
    return 0;
}
SYSCTL_INT(_debug, OID_AUTO, xegfxaccel_x12_on, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeX12, 0,
           "X12 (with X11): 1 = copy the next frame while the last shadow waits for its latch (default), 0 = wait after each arm (0.1.23); -1 = not read yet");
static int nvX13StatText(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char b[400];
    const int x = nvX13Ms();
    snprintf(b, sizeof b, "X13 %s: bound %d ms (mark_ms %d), finished after mark_ms and armed complete %lld, expired (armed anyway) %lld, "
             "dropped under X11 %lld, longest wait %lld us, last off reason %s", x > 0 ? "on" : "off", x, gIopXeMarkMs,
             (long long)gCntX13Saved, (long long)gCntX13Expired, (long long)gCntX13Dropped, (long long)gX13WaitMaxUs, gX13OffWhy);
    return SYSCTL_OUT(req, b, strlen(b) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, xegfxaccel_x13, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, nvX13StatText, "A",
            "X13: never scan out an unfinished composite (status)");
SYSCTL_INT(_debug, OID_AUTO, xegfxaccel_x13_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeX13Ms, 0,
           "X13: longest wait for a frame's own composite before it is armed anyway, ms (0 = off: arm after mark_ms; max 2000)");
SYSCTL_PROC(_debug, OID_AUTO, xegfxaccel_x11_on, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, nvX11OnSysctl, "I",
            "X11: 0 = off (0.1.21 behaviour), 1 = adaptive shadow scanout during continuous frames, 2 = every frame");
// Deferred flip worker: pops one queued frame at a time, maps its pages and waits for GT idle in this thread (not
// WindowServer's), arms the plane and signals the display-pipe transaction interrupt -- after the latch, or (E2) right
// after the arming write once WindowServer is seen rotating at least three surfaces.  One signal per frame WindowServer
// handed over.  The worker keeps going until the queue is empty, so the next frame is armed only after this one latched.
static void nvAccelXeFlipDeferRun(void *, void *)
{
    for (;;) {
        if (!gXeFlipLock) return;
        NVXeFlipPend p; p.pipe = nullptr; p.s = nullptr; p.w = p.h = p.pitch = 0; p.snap = nullptr; p.tq = 0; p.seq = 0;
        IOLockLock(gXeFlipLock);
        if (gXeFlipQHead == gXeFlipQTail && gX11PendBuf >= 0) {	// X12: the last shadow latches before the worker idles
            IOLockUnlock(gXeFlipLock);
            // wait for that latch, but take a frame that comes in meanwhile at once: it is copied while this one is pending
            for (;;) {
                if (nvXeRd(NV_DISP_FRAME_COUNTER) != gX11PendF0 || nvIopUsBetween(gX11PendT0, mach_absolute_time()) >= 25000) {
                    (void)nvX11Finalize(); break; }
                if (__atomic_load_n(&gXeFlipQTail, __ATOMIC_ACQUIRE) != __atomic_load_n(&gXeFlipQHead, __ATOMIC_ACQUIRE)) break;
                IODelay(250);
            }
            continue;
        }
        if (gXeFlipQHead == gXeFlipQTail) {	// nothing queued: idle out and let the display thread start us again
            __atomic_store_n(&gXeFlipBusy, 0, __ATOMIC_RELEASE);
            gXeFlipBusySince = 0;
            IOLockWakeup(gXeFlipLock, (event_t)&gXeFlipBusy, false);
            IOLockUnlock(gXeFlipLock);
            return;
        }
        p = gXeFlipQ[gXeFlipQHead % NV_XE_FLIP_QUEUE];
        gXeFlipQ[gXeFlipQHead % NV_XE_FLIP_QUEUE].s = nullptr;
        gXeFlipQ[gXeFlipQHead % NV_XE_FLIP_QUEUE].snap = nullptr;
        gXeFlipQHead++;
        const SInt64 gen = gXeFlipGen;
        IOLockUnlock(gXeFlipLock);

        if (gen != __atomic_load_n(&gXeFlipGen, __ATOMIC_ACQUIRE)) {	// the pipe went away while this frame was queued
            OSAddAtomic64(1, &gCntXeDeferDropped);
            nvAccelXeSnapFree(p.snap);
            ((OSObject *)p.s)->release();
            ((OSObject *)p.pipe)->release();
            continue;
        }
        // E2: is WindowServer recycling surfaces far enough apart to be told before the latch?
        if (gXeFlipLastEarly && p.s == gXeFlipPrev) {
            const SInt64 n = OSAddAtomic64(1, &gCntXeEarlyHazards);
            if (n < 8 || (n & 0xff) == 0)
                ALOG("iop: E2 frame on the surface that was scanned during the last early-signalled arm (%lld so far) -- latch signal again",
                     (long long)n + 1);
        }
        const bool x10 = nvX10On() && !gXeE2Halt && mach_absolute_time() >= gX10HoldUntil &&
                         __atomic_load_n(&gXePresentActive, __ATOMIC_ACQUIRE) == 0;
        if (!x10 && (gX10Front || gX10Pend || gX10Stale)) nvX10ReleaseAll();	// X10 off or held: nothing of ours stays in use
        gXeFlipRingRun = (p.s == gXeFlipFront || p.s == gXeFlipPrev) ? 0 : gXeFlipRingRun + 1;
        const bool early = x10 || (gIopXeEarly && !gXeE2Halt && gXeFlipRingRun >= NV_XE_EARLY_RUN &&
                           mach_absolute_time() >= gXeE2HoldUntil &&
                           __atomic_load_n(&gXePresentActive, __ATOMIC_ACQUIRE) == 0);	// §37.13
        NVXeFlipSignal sg = { p.pipe, gen, false };
        NVX10Arm xa = { &sg, p.s, false };
        NVXeTl *tl = &gXeTl[gXeTlN % 256];	// §37.9
        bzero(tl, sizeof *tl); tl->q = p.tq; tl->pop = mach_absolute_time(); tl->sid = p.s->getSurfaceID(); tl->early = early;
        gXeTlCur = tl;
        gXeArmSeq = p.seq;	// §37.30
        int x11 = nvX11Try(&p, &sg);	// X11: the frame copied into a shadow and armed (1/0), or -1
        if (x11 < 0 && !nvX11Finalize()) x11 = 0;	// X12: a pending shadow latches before any other arm (0: X11 now off)
        if (x11 >= 0) tl->early = sg.done ? 1 : 0;
        const bool ok = x11 >= 0 ? x11 == 1
                      : x10 ? nvAccelXeFlipArm(p.s, p.w, p.h, p.pitch, true, nvX10Armed, &xa, p.snap)
                            : nvAccelXeFlipArm(p.s, p.w, p.h, p.pitch, true, early ? nvAccelXeFlipSignal : nullptr, &sg, p.snap);
        if (x11 < 0 && ok) gX11LiveBuf = -1;	// a WindowServer surface is scanned again
        gXeArmSeq = 0;
        tl->ok = ok;
        if (x10 && x11 < 0) {
            OSAddAtomic64(1, &gCntX10Frames);
            if (sg.done) OSAddAtomic64(1, &gCntX10Early);
            if (ok && xa.held) {	// latched: the old front is no longer scanned; the frame just armed is the front now
                nvX10Unuse(&gX10Front); nvX10Unuse(&gX10Stale);
                gX10Front = gX10Pend; gX10Pend = nullptr;
            } else if (xa.held) {	// armed but not confirmed live (the plane went back to the old front): keep it held until the next latch
                nvX10Unuse(&gX10Stale);
                gX10Stale = gX10Pend; gX10Pend = nullptr;
            }
            if (!gIopXeDefer) nvX10ReleaseAll();	// the arm failed for good (latch timeout): no more deferred frames to release them
        }
        nvAccelXeSnapFree(p.snap);
        gXeFlipLastEarly = ok && sg.done;
        if (gXeFlipLastEarly) OSAddAtomic64(1, &gCntXeEarlySignals);
        ((OSObject *)p.s)->release(); // Drop queue ref on both outcomes.
        if (ok) {
            OSAddAtomic64(1, &gCntXeDeferArmed);
            gXeFlipArmRun = 0;
        } else {
            OSAddAtomic64(1, &gCntXeDeferDropped);
            if (++gXeFlipArmRun >= 6 && gIopXeDefer) {
                gIopXeDefer = 0;
                ALOG("iop: 6 deferred frames in a row did not reach the panel -- debug.xegfxaccel_iop_xe_defer=0 (synchronous flip)");
            }
        }
        // Not signalled yet (latch mode, or the arm failed before its write): now.  A pipe that went away is skipped
        // there, and only its queued reference is dropped.  gXeFlipBusy stays set until the loop finds the queue empty.
        nvAccelXeFlipSignal(&sg);
        gXeTlCur = nullptr; __atomic_store_n(&gXeTlN, gXeTlN + 1, __ATOMIC_RELEASE);	// §37.9
        ((OSObject *)p.pipe)->release();
    }
}
// Display thread: hand the frame to the worker.  One queue entry per display transaction, so the worker signals each
// one; the caller keeps its own reference, this takes one more.  An overflow completes that transaction right away
// (with a device-side partial frame as the price) instead of leaving WindowServer waiting for a wakeup forever.
static void nvAccelXeFlipDeferQueue(void *pipe, IOSurface *s, unsigned w, unsigned h, unsigned pitch)
{
    if (!gXeFlipLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gXeFlipLock)) IOLockFree(l);
    }
    if (!gXeFlipCall) gXeFlipCall = thread_call_allocate(nvAccelXeFlipDeferRun, nullptr);
    if (!gXeFlipLock || !gXeFlipCall) { OSAddAtomic64(1, &gCntXeDeferDropped); return; }
    {   // §37.13
        const uint64_t now = mach_absolute_time(), last = gXeE2LastQueue;
        uint64_t gapNs = 0; if (last && now > last) absolutetime_to_nanoseconds(now - last, &gapNs);
        if (!last) nvXeE2Hold(60000, "first compositor transaction");
        else if (gapNs > 500000000ull) { const uint64_t x10 = gX10HoldUntil; nvXeE2Hold(1000, "compositor paused"); gX10HoldUntil = x10; }   // X10: not this hold
        gXeE2LastQueue = now;
    }
    // X10 hazard: WindowServer hands over the surface the panel still scans (the old front, held in use, while the next
    // frame waits for its latch) -- it drew into a surface marked in use.  8 of them switch X10 off for this boot.
    // Pointer compares only (the worker owns the holds); a stale read can only miss or add one count.
    if (gIopXeX10 == 1) {
        IOSurface *const f = __atomic_load_n(&gX10Front, __ATOMIC_ACQUIRE), *const pd = __atomic_load_n(&gX10Pend, __ATOMIC_ACQUIRE);
        if (pd && f && s == f && s != pd) {
            const SInt64 n = OSAddAtomic64(1, &gCntX10Hazards);
            if (n < 8) ALOG("X10: frame on surface %u still scanned and held in use (%lld so far)", (unsigned)s->getSurfaceID(), (long long)n + 1);
            if (n + 1 >= 8) { gIopXeX10 = 0; gX10OffWhy = "8 hazards"; ALOG("X10: 8 frames on a surface held in use -- X10 off for this boot"); }
        }
    }
    ((OSObject *)s)->retain();
    ((OSObject *)pipe)->retain();
    void *snap = nvAccelXeSnapTake();	// §32.14: everything submitted up to this transaction, the composite included
    bool start = false, overflow = false;
    IOLockLock(gXeFlipLock);
#ifdef NMX_XEGFX
    if (__atomic_load_n(&gXePresentActive, __ATOMIC_ACQUIRE) != 0) {
        // M3d: the adapter is programming the plane itself right now.  Do not queue a compositor frame that would arm
        // the same plane behind its back -- complete this transaction immediately instead (same price as an overflow:
        // the panel may show a device-side partial frame, but WindowServer is never left waiting for a wakeup).
        overflow = true;
    } else
#endif
    if (gXeFlipQTail - gXeFlipQHead >= NV_XE_FLIP_QUEUE) {
        overflow = true;
    } else {
        NVXeFlipPend *q = &gXeFlipQ[gXeFlipQTail % NV_XE_FLIP_QUEUE];
        q->pipe = pipe; q->s = s; q->w = w; q->h = h; q->pitch = pitch; q->snap = snap; snap = nullptr; q->tq = mach_absolute_time();
        q->seq = __atomic_load_n(&gSurfPendSeqNow, __ATOMIC_ACQUIRE);	// §37.30: the marks made before this transaction
        gXeFlipQTail++;
        if (gXeFlipUnsignaled == 0) __atomic_store_n(&gXeFlipUnsignaledSince, (SInt64)mach_absolute_time(), __ATOMIC_RELEASE);
        __atomic_store_n(&gXeFlipUnsignaled, gXeFlipUnsignaled + 1, __ATOMIC_RELEASE);
        OSAddAtomic64(1, &gCntXeDeferQueued);
        const SInt64 depth = (SInt64)(gXeFlipQTail - gXeFlipQHead);
        if (depth > gXeDeferQMaxDepth) gXeDeferQMaxDepth = depth;
        if (__atomic_load_n(&gXeFlipBusy, __ATOMIC_ACQUIRE) == 0) {
            __atomic_store_n(&gXeFlipBusy, 1, __ATOMIC_RELEASE);
            gXeFlipBusySince = (SInt64)mach_absolute_time();
            start = true;
        }
    }
    IOLockUnlock(gXeFlipLock);
    nvAccelXeSnapFree(snap);	// not queued (overflow, or the adapter owns the plane)
    if (overflow) {
        OSAddAtomic64(1, &gCntXeDeferDropped);
        ((OSObject *)s)->release();
        OSAddAtomic64(1, &gCntXeDeferSignals);
        _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(pipe, nullptr);
        ((OSObject *)pipe)->release();
        return;
    }
    if (start) thread_call_enter(gXeFlipCall);
}
#ifdef NMX_XEGFX
// --- M3d implementation: the adapter <-> accelerator present contract (structs/ABI at the top of the file) ---------

// 64-bit extension of the display frame counter (BAR0 0x70040).  The register is 32 bits (it wraps after ~2 years at
// 60 Hz; a polled read can also miss changes), so the state word keeps (generation, last low word) in ONE 64-bit
// atomic: a reader can never observe a torn pair.  The timestamp is the mach time (ns) of the change that produced the
// current generation.  Lock free and safe in any context (the adapter polls this from a timer).
static unsigned long long nvXeVblankNow(uint64_t *nsOut)
{
    if (nsOut) *nsOut = 0;
    if (!gDispMmio) return 0;
    const unsigned int raw = nvXeRd(NV_DISP_FRAME_COUNTER);
    for (int attempt = 0; attempt < 8; attempt++) {
        const unsigned long long st = __atomic_load_n(&gXeVblankState, __ATOMIC_ACQUIRE);
        const unsigned int last = (unsigned int)st;
        const unsigned int gen = (unsigned int)(st >> 32);
        if (raw == last) {
            if (nsOut) *nsOut = __atomic_load_n(&gXeVblankNs, __ATOMIC_ACQUIRE);
            return ((unsigned long long)gen << 32) | raw;
        }
        const unsigned int newGen = gen + (raw < last ? 1u : 0u);
        const unsigned long long nst = ((unsigned long long)newGen << 32) | raw;
        const uint64_t now = mach_absolute_time();
        uint64_t absNs = 0;
        absolutetime_to_nanoseconds(now, &absNs);
        if (__sync_bool_compare_and_swap(&gXeVblankState, st, nst)) {
            OSAddAtomic64(1, &gCntVblankReads);
            if (raw < last) OSAddAtomic64(1, &gCntVblankWraps);
            __atomic_store_n(&gXeVblankNs, (unsigned long long)absNs, __ATOMIC_RELEASE);
            if (nsOut) *nsOut = absNs;
            return nst;
        }
    }
    if (nsOut) *nsOut = __atomic_load_n(&gXeVblankNs, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&gXeVblankState, __ATOMIC_ACQUIRE);
}

// "May this accelerator write PLANE_SURF_1_A for the adapter right now?"  Deliberately strict: the adapter's own
// XeGfxFbReady is the contract point (docs/20-M3D-ACCEL.md).  A present before it is not a failure to log loudly --
// it is simply too early: the adapter retries for ~2 s after enableController.
static bool nvXePresentReady(IOService **fbOut, const char **why)
{
    if (!gXePresent) { if (why) *why = "disabled (debug.xegfxaccel_present=0)"; return false; }
    IOService *fb = gXePresentFB;
    if (!fb) { if (why) *why = "no XeGfxFramebuffer has published itself yet"; return false; }
    if (!gDispMmio) { if (why) *why = "BAR0 display window is not mapped"; return false; }
    if (!nvXeFBReady(fb)) { if (why) *why = "the adapter FB has not published XeGfxFbReady yet"; return false; }
    if (fbOut) *fbOut = fb;
    return true;
}

// B: xgFlipPresent.  Point PLANE_SURF_1_A at the adapter's frame: direct when the adapter knows the GGTT offset of its
// scanout (no PTE writes at all), otherwise map the frame's physical pages into one of the reserved zero-copy GGTT slots
// and point the plane at that slot (exactly like the compositor flip path, except the pages come from a phys address
// instead of an IOSurface).  The frame is never copied.  Returns:
//   kIOReturnSuccess       the plane was programmed (with flags bit DONE; LATCHED when a vblank was seen)
//   kIOReturnNotReady      the adapter FB is not ready / API not armed: no register was touched
//   kIOReturnBusy          the K9b deferred flip worker owns the plane: no register write, retry
//   kIOReturnBadArgument   the frame does not fit the contract
//   kIOReturnTimeout       written but no vblank inside 25 ms: the previous frame was put back
//   kIOReturnNoDevice      the read-back did not match: the previous frame was put back
static IOReturn nvXePresent(struct XeGfxPresent *p)
{
    if (!p) { OSAddAtomic64(1, &gCntPresentBadArg); return kIOReturnBadArgument; }
    // The adapter header ships this struct as "version 1" (XEGFX_M3D_PRESENT_VERSION 1u) while its layout is
    // byte-for-byte the version-2 ABI, so both spellings are accepted: 1 = the adapter's legacy spelling, 2 = the
    // contract spelling now sent by the adapter (verified 2026-10-28 against XeGfxDisplay.h:241-259 + static_asserts;
    // the adapter's own m3dPresent() accepts 1|2 the same way).  Size is the real layout check; version is 1 or 2.
    if ((p->version != NVXE_ABI_VERSION && p->version != 1u) ||
        p->size != (unsigned int)sizeof(struct XeGfxPresent)) {
        OSAddAtomic64(1, &gCntPresentBadArg);
        if (gCntPresentBadArg <= 8)
            ALOG("present: ABI mismatch (v%u size %u, expected v%u|1 size %u) -- ignored", p->version, p->size,
                 NVXE_ABI_VERSION, (unsigned int)sizeof(struct XeGfxPresent));
        return kIOReturnBadArgument;
    }
    IOService *fb = nullptr;
    const char *why = "?";
    if (!nvXePresentReady(&fb, &why)) {
        OSAddAtomic64(1, &gCntPresentNotReady);
        if (gCntPresentNotReady <= 8)
            ALOG("present: not ready (%s), flip %llu -- previous frame kept; the adapter retries", why,
                 (unsigned long long)p->flipCount);
        return kIOReturnNotReady;
    }
    // K4 (§32.20): the core may boot joined (the saved mode is HiDPI at 240 Hz); no mode change tells us then
    if (!gXeJoinerGen) nvXeJoinerRefresh("first present");
    const unsigned int w = p->width, h = p->height, pitch = p->pitch;
    const unsigned long long bytes = (unsigned long long)pitch * (unsigned long long)h;
    const bool fullRegion = (p->regionW == 0) ||
        (p->regionX == 0 && p->regionY == 0 && p->regionW == w && p->regionH == h);
    // head==0 is also accepted as head 4: the adapter header documents "4 (0 => 4)".
    if ((p->head != 4 && p->head != 0) || w == 0 || h == 0 || w > 16384 || h > 16384 || pitch < 4ull * w || (pitch & 3u) ||
        bytes == 0 || bytes > 64ull * 1024 * 1024 || !fullRegion ||
        (p->format != 0 && p->format != NVXE_FORMAT_XRGB8888) || (!p->ggtt && !p->phys)) {
        OSAddAtomic64(1, &gCntPresentBadArg);
        if (gCntPresentBadArg <= 8)
            ALOG("present: bad frame (head %u %ux%u pitch %u fmt 0x%x phys 0x%llx ggtt 0x%x region %u,%u %ux%u)"
                 " -- ignored, previous frame kept", p->head, w, h, pitch, p->format, p->phys, p->ggtt,
                 p->regionX, p->regionY, p->regionW, p->regionH);
        return kIOReturnBadArgument;
    }
    // NO_WAIT spelling: v2 callers use bit 1; the adapter's v1 header defines NO_WAIT as bit 0 (XEGFX_M3D_PRESENT_NO_WAIT
    // 1u) while bit 0 means WAIT_LATCH in the v2 spelling, so bit 0 is honoured as NO_WAIT only for version-1 requests.
    const bool noWait = ((p->flags & NVXE_PRESENT_NO_WAIT) != 0) ||
                        (p->version == 1u && (p->flags & NVXE_PRESENT_WAIT_LATCH) != 0);
    if (!gXePresentLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gXePresentLock)) IOLockFree(l);
    }
    if (!gXePresentLock) { OSAddAtomic64(1, &gCntPresentFail); return kIOReturnNoMemory; }
    IOLockLock(gXePresentLock);
    if (gXeFlipLock) IOLockLock(gXeFlipLock);
    const bool deferBusy = (gXeFlipQHead != gXeFlipQTail) ||
                           (__atomic_load_n(&gXeFlipBusy, __ATOMIC_ACQUIRE) != 0);
    if (!deferBusy) { __atomic_store_n(&gXePresentActive, 1, __ATOMIC_RELEASE); nvXeE2Hold(2000, "adapter present"); }
    if (gXeFlipLock) IOLockUnlock(gXeFlipLock);
    if (deferBusy) {
        IOLockUnlock(gXePresentLock);
        OSAddAtomic64(1, &gCntPresentBusy);
        if (gCntPresentBusy <= 8)
            ALOG("present: the K9b deferred flip worker owns the plane -- kIOReturnBusy, retry");
        return kIOReturnBusy;
    }
    IOReturn rc = kIOReturnSuccess;
    (void)nvXePlaneLayoutEnsure(0);	// §32.16: a copied frame and the boot scanout are linear
    const uint64_t tStart = mach_absolute_time();
    const uint32_t prevSurf = nvXeRd(NV_PLANE_SURF_A);
    const uint32_t f0 = nvXeRd(NV_DISP_FRAME_COUNTER);
    unsigned int wroteGgtt = 0;
    unsigned int presentSlot = ~0u;	/* the reserved slot this present mapped, if any */
    bool latched = false;
    static unsigned long long pages[NV_XE_FLIP_MAX_PAGES];
    do {
        if (p->ggtt) {
            if (p->ggtt & 0xffu) { rc = kIOReturnBadArgument; break; }
            wroteGgtt = p->ggtt;
            nvXeSurfWrite(wroteGgtt);
            OSAddAtomic64(1, &gCntPresentGgttWrites);
        } else if (p->phys) {
            if (p->phys >= 0x100000000ull || (p->phys & 0xfffull)) { rc = kIOReturnBadArgument; break; }
            if (!gXeFlipSlots) {
                unsigned int n = 0;
                // A2: the compositor's frames use these slots later -- size them for the largest of those, not this one
                const unsigned long long slotBytes = bytes > NV_XE_FLIP_SLOT_BYTES ? bytes : NV_XE_FLIP_SLOT_BYTES;
                if (nvAccelResidentCall("xgFlipInit", (void *)(uintptr_t)slotBytes, (void *)(uintptr_t)3,
                        gXeFlipGgtt, &n) != kIOReturnSuccess || n == 0) {
                    rc = kIOReturnNotReady;
                    break;
                }
                gXeFlipSlots = n > 3 ? 3 : n; gXeFlipBytes = slotBytes; gXeFlipNext = 0;   /* X5: slots 3.. are the external heads' */
                ALOG("present: reserved %u zero-copy GGTT slots x %llu bytes for adapter frames", n, bytes);
            } else if (bytes > gXeFlipBytes) {
                rc = kIOReturnBadArgument;
                break;
            }
            unsigned int slot = gXeFlipNext % gXeFlipSlots;
            for (unsigned int i = 0; i < gXeFlipSlots; i++) {
                slot = (gXeFlipNext + i) % gXeFlipSlots;
                if (slot != gXeFlipLive) break;
            }
            if (slot == gXeFlipLive) { rc = kIOReturnBusy; break; }
            const unsigned int npages = (unsigned int)((bytes + 4095ull) >> 12);
            if (npages == 0 || npages > NV_XE_FLIP_MAX_PAGES) { rc = kIOReturnBadArgument; break; }
            const unsigned long long base = p->phys & ~0xfffull;
            for (unsigned int i = 0; i < npages; i++) pages[i] = base + ((unsigned long long)i << 12);
            const IOReturn mapRc = nvAccelResidentCall("xgFlipMap", (void *)(uintptr_t)slot, pages,
                                                       (void *)(uintptr_t)npages, (void *)(uintptr_t)bytes);
            if (mapRc != kIOReturnSuccess) { rc = mapRc; break; }
            wroteGgtt = (unsigned int)gXeFlipGgtt[slot];
            nvXeSurfWrite(wroteGgtt);
            presentSlot = slot;
            OSAddAtomic64(1, &gCntPresentPhysWrites);
        } else {
            rc = kIOReturnBadArgument;
            break;
        }
        if (nvXeRd(NV_PLANE_SURF_A) != wroteGgtt) {
            const uint32_t got = nvXeRd(NV_PLANE_SURF_A);
            if (prevSurf) nvXeSurfWrite(prevSurf);
            rc = kIOReturnNoDevice;
            ALOG("present: PLANE_SURF_1_A read back 0x%x, expected 0x%x -- previous frame put back", got, wroteGgtt);
            break;
        }
        if (!noWait) {
            while (nvIopUsBetween((uint64_t)tStart, mach_absolute_time()) < 25000) {
                if (nvXeRd(NV_DISP_FRAME_COUNTER) != f0) { latched = true; break; }
                IOSleep(1);
            }
            if (!latched) {
                if (prevSurf) nvXeSurfWrite(prevSurf);
                OSAddAtomic64(1, &gCntPresentLatchTimeouts);
                rc = kIOReturnTimeout;
                if (gCntPresentLatchTimeouts <= 8)
                    ALOG("present: no vblank inside 25 ms (flip %llu) -- previous frame put back",
                         (unsigned long long)p->flipCount);
                break;
            }
        }
        // Only now does the plane really scan out this frame: the reserved slot becomes the live one, so the
        // compositor flip path will pick a different slot.  Before this point a failure restored the previous frame.
        if (presentSlot != ~0u) { gXeFlipLive = presentSlot; gXeFlipNext = presentSlot + 1; }
        p->flags |= NVXE_PRESENT_DONE;
        if (latched) p->flags |= NVXE_PRESENT_LATCHED;
        gXePresentLast.phys = p->phys;
        gXePresentLast.ggtt = wroteGgtt;
        gXePresentLast.pitch = pitch;
        gXePresentLast.width = w;
        gXePresentLast.height = h;
        gXePresentLast.format = p->format;
        gXePresentLast.flipCount = p->flipCount;
        OSAddAtomic64(1, &gCntPresentOk);
        const SInt64 us = nvIopUsBetween((uint64_t)tStart, mach_absolute_time());
        gXePresentLastUs = us;
        if (us > gXePresentMaxUs) gXePresentMaxUs = us;
        if (gCntPresentOk == 1)
            ALOG("present: first adapter frame on head 4: %ux%u pitch %u -> ggtt 0x%x (flip %llu, %lld us, latched %d)",
                 w, h, pitch, wroteGgtt, (unsigned long long)p->flipCount, (long long)us, latched ? 1 : 0);
    } while (0);
    if (gXeFlipLock) IOLockLock(gXeFlipLock);
    __atomic_store_n(&gXePresentActive, 0, __ATOMIC_RELEASE);
    if (gXeFlipLock) IOLockUnlock(gXeFlipLock);
    IOLockUnlock(gXePresentLock);
    if (rc != kIOReturnSuccess) {
        OSAddAtomic64(1, &gCntPresentFail);
        if (gCntPresentFail <= 8)
            ALOG("present: failed rc 0x%x (flip %llu phys 0x%llx ggtt 0x%x) -- previous frame still on the plane",
                 rc, (unsigned long long)p->flipCount, p->phys, p->ggtt);
    }
    return rc;
}

// The adapter's vblank source.  Both calls read the same pair; only the argument order differs (ABI block at the top):
// xgVblankCount(p1 = uint64 *count, p2 = uint64 *ns), xgVblankTime(p1 = uint64 *ns, p2 = uint64 *count).
static IOReturn nvXeVblankCount(void *p1, void *p2)
{
    uint64_t ns = 0;
    const unsigned long long count = nvXeVblankNow(&ns);
    if (p1) *(unsigned long long *)p1 = count;
    if (p2) *(unsigned long long *)p2 = ns;
    return kIOReturnSuccess;
}
static IOReturn nvXeVblankTime(void *p1, void *p2)
{
    uint64_t ns = 0;
    const unsigned long long count = nvXeVblankNow(&ns);
    if (p1) *(unsigned long long *)p1 = ns;
    if (p2) *(unsigned long long *)p2 = count;
    return kIOReturnSuccess;
}

// B: xgGetPresentInfo (diagnostics: last programmed frame, live PLANE_SURF_1_A, gates).
static IOReturn nvXeGetPresentInfo(struct XeGfxPresentInfo *pi)
{
    if (!pi) return kIOReturnBadArgument;
    bzero(pi, sizeof(struct XeGfxPresentInfo));
    pi->version = NVXE_ABI_VERSION;
    pi->size = (unsigned int)sizeof(struct XeGfxPresentInfo);
    pi->head = 4;
    if (gXePresentLock) IOLockLock(gXePresentLock);
    pi->phys = gXePresentLast.phys;
    pi->flipCount = gXePresentLast.flipCount;
    pi->pitch = gXePresentLast.pitch;
    pi->width = gXePresentLast.width;
    pi->height = gXePresentLast.height;
    pi->format = gXePresentLast.format;
    if (gXePresentLock) IOLockUnlock(gXePresentLock);
    uint64_t ns = 0;
    pi->vblankCount = nvXeVblankNow(&ns);
    pi->vblankNs = ns;
    IOService *fb = nullptr;
    const char *why = "?";
    if (nvXePresentReady(&fb, &why)) pi->flags |= NVXE_PRESENT_INFO_READY;
    if (gXeFlipQHead != gXeFlipQTail || __atomic_load_n(&gXeFlipBusy, __ATOMIC_ACQUIRE) != 0)
        pi->flags |= NVXE_PRESENT_INFO_BUSY;
    pi->planeSurfGgtt = gDispMmio ? nvXeRd(NV_PLANE_SURF_A) : 0;
    return kIOReturnSuccess;
}

// B: xgCursorImage skeleton (M4 fills it in).  Validate so the adapter side can integrate against the real ABI, log
// the first few requests and touch no register: a cursor plane programmed before the adapter's mode is up is exactly
// the kind of early register write M3d must not do.
static IOReturn nvXeCursor(struct XeGfxCursorImage *ci)
{
    OSAddAtomic64(1, &gCntCursorRequests);
    if (!ci) return kIOReturnBadArgument;
    if (ci->version != NVXE_ABI_VERSION || ci->size != (unsigned int)sizeof(struct XeGfxCursorImage) ||
        ci->width == 0 || ci->height == 0 || ci->width > 256 || ci->height > 256 || !(ci->ggtt || ci->phys))
        return kIOReturnBadArgument;
    if (gCntCursorRequests <= 8)
        ALOG("cursor: %ux%u fmt 0x%x phys 0x%llx ggtt 0x%x hotspot %u,%u -- validated, not programmed (M4)",
             ci->width, ci->height, ci->format, ci->phys, ci->ggtt, ci->hotspotX, ci->hotspotY);
    return kIOReturnUnsupported;
}

// A: xgGetScanoutInfo on the adapter FB (80-byte v2).  Called from askFramebufferForScanout() for the display-pipe
// resource: the frame becomes the pipe's vidmem under the SAME physical address, and the zero-copy flip path then arms
// PLANE_SURF at it.  NotReady means the adapter has not allocated/presented its scanout yet; the pipe must then get no
// resource at all (NOT the boot aperture -- that fallback belongs to the placeholder path only, docs/20).
static IOReturn nvXeKmsScanoutInfo(IOService *fb, struct NVRMVramRequest *r)
{
    if (!fb || !r) return kIOReturnBadArgument;
    struct XeGfxScanoutInfo si;
    bzero(&si, sizeof(si));
    si.version = NVXE_ABI_VERSION;
    si.size = (unsigned int)sizeof(si);
    const OSSymbol *sym = OSSymbol::withCStringNoCopy("xgGetScanoutInfo");
    if (!sym) return kIOReturnNoMemory;
    const IOReturn rc = fb->callPlatformFunction(sym, false, &si, nullptr, nullptr, nullptr);
    sym->release();
    if (rc != kIOReturnSuccess) {
        OSAddAtomic64(1, &gCntKmsScanoutNotReady);
        if (gCntKmsScanoutNotReady <= 8)
            ALOG("scanout: %s not ready (rc 0x%x) -- no display-pipe resource yet", fb->getName(), rc);
        return rc;
    }
    if (si.version != NVXE_ABI_VERSION || si.size != (unsigned int)sizeof(si) ||
        !(si.flags & NVXE_SCANOUT_READY) || si.phys == 0 || si.pitch == 0 || si.width == 0 || si.height == 0 ||
        si.pitch < 4ull * si.width) {
        OSAddAtomic64(1, &gCntKmsScanoutNotReady);
        if (gCntKmsScanoutNotReady <= 8)
            ALOG("scanout: %s descriptor not ready (v%u size %u flags 0x%x phys 0x%llx %ux%u pitch %u)",
                 fb->getName(), si.version, si.size, si.flags, si.phys, si.width, si.height, si.pitch);
        return kIOReturnNotReady;
    }
    bzero(r, sizeof(*r));
    r->version = NVRM_VRAM_ABI_VERSION;
    r->phys = si.phys;
    r->kva = (void *)si.kva;
    r->width = si.width;
    r->height = si.height;
    r->pitch = si.pitch;
    r->size = (unsigned long long)si.pitch * si.height;
    r->actualSize = r->size;
    OSAddAtomic64(1, &gCntKmsScanoutOk);
    if (gCntKmsScanoutOk == 1)
        ALOG("scanout: display-pipe resource over the adapter scanout: %ux%u pitch %u at 0x%llx (%s)",
             si.width, si.height, si.pitch, si.phys, (si.flags & NVXE_SCANOUT_GGTT) ? "ggtt" : "phys");
    return kIOReturnSuccess;
}

// A completed CPU copy must become the displayed buffer again if an earlier
// zero-copy frame moved the plane away. Reuse the adapter present lock/latch
// and rollback path; a busy worker leaves the previous frame on screen.
static IOReturn nvXeRestoreCopyTarget(IOService *fb)
{
    if (!nvXeIsKmsFB(fb)) return kIOReturnSuccess;
    XeGfxScanoutInfo si = {};
    si.version = NVXE_ABI_VERSION; si.size = sizeof(si);
    const OSSymbol *sym = OSSymbol::withCStringNoCopy("xgGetScanoutInfo");
    if (!sym) return kIOReturnNoMemory;
    const IOReturn rc = fb->callPlatformFunction(sym, false, &si, nullptr, nullptr, nullptr);
    sym->release();
    if (rc != kIOReturnSuccess) return rc;
    if (si.version != NVXE_ABI_VERSION || si.size != sizeof(si) ||
        !(si.flags & NVXE_SCANOUT_READY) || !si.phys || !si.kva || !si.ggtt ||
        !si.width || !si.height || si.pitch < 4ull * si.width) return kIOReturnNotReady;
    if (!gXeFlipUncertain && gDispMmio && nvXeRd(NV_PLANE_SURF_A) == si.ggtt) return kIOReturnSuccess;
    XeGfxPresent frame = {};
    frame.version = NVXE_ABI_VERSION; frame.size = sizeof(frame);
    frame.phys = si.phys; frame.kva = si.kva; frame.ggtt = si.ggtt;
    frame.width = si.width; frame.height = si.height; frame.pitch = si.pitch;
    frame.regionW = si.width; frame.regionH = si.height;
    frame.format = si.format; frame.head = 4;
    // Zero flags select the bounded latch wait; NO_WAIT is deliberately clear.
    const IOReturn presentRc = nvXePresent(&frame);
    if (presentRc == kIOReturnSuccess) {
        OSAddAtomic64(1, &gCntIopFlipHome);
        // The adapter buffer is now latched: retired compositor pages can
        // safely leave the display's front/previous/uncertain reference set.
        nvAccelXeFlipDrop(&gXeFlipUncertain);
        nvAccelXeFlipDrop(&gXeFlipPrev);
        nvAccelXeFlipDrop(&gXeFlipFront);
        gXeCcsUncertainTok = gXeCcsPrevTok = gXeCcsFrontTok = 0;	// §37.14: the adapter's buffer is on the panel
        gXeFlipLive = ~0u;
    }
    return presentRc;
}

// B discovery: the adapter property-matches XeGfxAccelPresent on the IOService plane (and the nub).  Published as soon
// as the adapter FB is parked or its head-4 pipe binds -- before XeGfxFbReady on purpose, so the adapter's very first
// xgFlipPresent can reach us; the register-write gate itself is XeGfxFbReady inside nvXePresent().
static bool nvXePublishPresentAPI(IOService *fb, const char *why, IOService *accel)
{
    if (!fb) return false;
    if (gXePresentFB != fb) {
        if (gXePresentFB) ((OSObject *)gXePresentFB)->release();
        gXePresentFB = fb;
        ((OSObject *)fb)->retain();
        gXePresentPublished = 0;
    }
    OSNumber *head = OSNumber::withNumber((unsigned long long)4, 32);
    IOService *targets[2];
    targets[0] = accel;
    targets[1] = fb->getProvider();
    for (int i = 0; i < 2; i++) {
        IOService *s = targets[i];
        if (!s) continue;
        s->setProperty("XeGfxAccelPresent", kOSBooleanTrue);
        if (head) s->setProperty("XeGfxAccelPresentHead", head);
    }
    if (head) head->release();
    if (!gXePresentPublished) {
        gXePresentPublished = 1;
        ALOG("present: API armed on %s (%s) -- the adapter may now call xgFlipPresent", fb->getName(), why);
    }
    return true;
}

// PerformTransaction gate: the placeholder path keeps exactly the code it always ran; the adapter FB may only have the
// plane armed for it when it is the framebuffer that published the API and its ready property is up.  A compositor
// frame must never be armed onto a plane the adapter has not claimed.
static bool nvXePlaneWriteAllowed(IOService *fb)
{
    if (!nvXeIsKmsFB(fb)) return true;
    if (!gXePresentFB || fb != gXePresentFB) return false;
    return nvXeFBReady(fb);
}
#else	/* !NMX_XEGFX */
// M3d exists only in the XeGfx build: the other products keep the display-pipe gate exactly as it was.
static bool nvXePlaneWriteAllowed(IOService *fb) { (void)fb; return (true); }
#endif
#define NVIOP_LOG_MAX 40
static unsigned gIopLogs = 0;
#define NVIOPLOG(fmt, ...) do { if (gIopLogs < NVIOP_LOG_MAX) { gIopLogs++; ALOG("iop: " fmt, ##__VA_ARGS__); } } while (0)
#define NVIOP_FAIL(rc, fmt, ...) do { OSAddAtomic64(1, &gCntIopFail); NVIOPLOG(fmt, ##__VA_ARGS__); return (rc); } while (0)

void NVDisplayPipe::iopDropSources()
{
    for (unsigned i = 0; i < kIopSrcSlots; i++) {
        NVIopSrc *e = &fIopSrc[i];
        if (e->map) { e->map->release(); e->map = nullptr; }
        if (e->md)  { e->md->complete(); e->md->release(); e->md = nullptr; }
        e->id = 0;
    }
}

void NVDisplayPipe::free()
{
    iopDropSources();
    NVXeFlipPend retired[NV_XE_FLIP_QUEUE] = {};
    unsigned retiredCount = 0;
    if (gXeFlipLock) {
        IOLockLock(gXeFlipLock);
        __atomic_add_fetch(&gXeFlipGen, 1, __ATOMIC_ACQ_REL);
        while (gXeFlipQHead != gXeFlipQTail && retiredCount < NV_XE_FLIP_QUEUE) {
            NVXeFlipPend *q = &gXeFlipQ[gXeFlipQHead % NV_XE_FLIP_QUEUE];
            retired[retiredCount++] = *q;
            q->s = nullptr; q->pipe = nullptr; q->snap = nullptr;
            gXeFlipQHead++;
        }
        gXeFlipQHead = gXeFlipQTail = 0;
        // E2: no transaction of this pipe is signalled after the generation bump, the in-flight one included
        __atomic_store_n(&gXeFlipUnsignaled, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gXeFlipUnsignaledSince, 0, __ATOMIC_RELEASE);
        IOLockUnlock(gXeFlipLock);
        // Releasing another pipe can enter its free(); never do it under
        // the shared queue lock. An in-flight worker owns its own references.
        for (unsigned i = 0; i < retiredCount; ++i) {
            if (retired[i].s) ((OSObject *)retired[i].s)->release();
            if (retired[i].pipe) ((OSObject *)retired[i].pipe)->release();
            nvAccelXeSnapFree(retired[i].snap);
        }
    }
    if (__atomic_load_n(&gXeFlipBusy, __ATOMIC_ACQUIRE) == 0 && !gXeFlipUncertain) {
        nvAccelXeFlipDrop(&gXeFlipPrev);
        nvAccelXeFlipDrop(&gXeFlipFront);
    } else {
        ALOG("iop: live worker retains the front chain during pipe teardown");
    }
    IOAccelLegacyDisplayPipe::free();
}

const void *NVDisplayPipe::iopMapSurface(unsigned id, IOMemoryDescriptor *md, unsigned long long need)
{
    for (unsigned i = 0; i < kIopSrcSlots; i++)
        if (fIopSrc[i].md == md && fIopSrc[i].id == id && fIopSrc[i].map)
            return (fIopSrc[i].map->getLength() >= need) ? (const void *)fIopSrc[i].map->getVirtualAddress() : nullptr;
    if (md->getLength() < need) return nullptr;
    NVIopSrc *e = &fIopSrc[fIopNext % kIopSrcSlots]; fIopNext++;
    if (e->map) { e->map->release(); e->map = nullptr; }
    if (e->md)  { e->md->complete(); e->md->release(); e->md = nullptr; }
    e->id = 0;
    if (md->prepare() != kIOReturnSuccess) return nullptr;
    IOMemoryMap *m = md->map(kIOMapReadOnly);
    if (!m) { md->complete(); return nullptr; }
    md->retain(); e->md = md; e->map = m; e->id = id;
    NVIOPLOG("mapped source surface 0x%x (%llu bytes) into slot %u", id, (unsigned long long)m->getLength(), (fIopNext - 1) % kIopSrcSlots);
    return (const void *)m->getVirtualAddress();
}

#ifdef NMX_XEGFX
extern SInt64 gCntPipeInit, gCntPipeValidate, gCntPipeComplete, gCntPipePerform;
#define NVPIPE_CNT(v) OSIncrementAtomic64(&(v))
#else
#define NVPIPE_CNT(v) do { } while (0)
#endif
IOReturn NVDisplayPipe::validateTransaction(IOAccelDisplayPipeTransaction2 *)
{
    NVPIPE_CNT(gCntPipeValidate);
    return kIOReturnSuccess;
}

static bool nvAccelIopAsyncBusy(const void *pipe);
static bool nvAccelXeFlipBusy(void);
#ifdef NMX_XEGFX
static bool nvX3AsyncOn(void);
static bool nvX3AsyncBusy(void);
static bool nvX3AsyncBusyH(unsigned head);
static bool nvX3AsyncQueue(NVDisplayPipe *pipe, IOSurface *s, unsigned head, void *txn);
static bool nvX3InLatchH(unsigned head);
static bool nvX8TxnIsDone(unsigned head, const void *txn);
#endif
bool NVDisplayPipe::isTransactionComplete(IOAccelDisplayPipeTransaction2 *txnAsked)
{
    NVPIPE_CNT(gCntPipeComplete);
#ifdef NMX_XEGFX
    // X3i: the external display's pipe completes on its own worker, never behind head 4's flip worker
    if (nvX3AsyncOn()) {
        unsigned h = 0;
        NVAccel *a = NVAccel::gAccel;
        if (a && a->pipeFramebuffer(this, &h) && nvIsExtHead(h)) {
            // X8b: answer for THE transaction asked about.  A frame we already completed (signalled) is done even while
            // the worker is busy with a newer one; otherwise the family kept it -- and its surface "in use" -- until a
            // later signal, and WindowServer's surface pool allocated a new display surface for the next frame.
            if (nvX8TxnIsDone(h, txnAsked)) return gNvIop != 0;
            return gNvIop != 0 && (!nvX3AsyncBusyH(h) || nvX3InLatchH(h));   // X7: a frame only waiting for its latch is complete
        }
    }
#endif
    return gNvIop != 0 && !nvAccelIopAsyncBusy(this) && !nvAccelXeFlipBusy();
}

static void nvAccelSurfScanoutSync(IOSurface *s);
static bool nvAccelSurfCopyReady(IOSurface *s, unsigned head);
static bool nvAccelIopFlip(IOService *fb, unsigned head, IOSurface *s, void *pipe);
static bool nvSurfWaitReady(unsigned int id);
static void nvAccelIopHome(IOService *fb, unsigned head);
// --- §37.28 hardware colour (native-display docs/37-RENDER-COMPRESSION.md).  Since the AGDC answers the pipe's colour
// stages (0030) CoreDisplay no longer applies Night Shift and colour profiles in its GPUPass: it attaches the pipe's
// linearization (pre-gamma table), colour matrix and encoding (post-gamma table) to its transactions.  The newest state
// is kept here; the flip worker hands it to the core ("xgPipeColour"), which commits it to i915's degamma LUT, CSC and
// gamma LUT.  A getter that returns nothing keeps the previous state (Apple's driver acts on the transaction's dirty
// bits).  debug.xegfxaccel_iop_colour: 0 = only note and log it (default), 1 = apply.
#define NV_COLOUR_MAX 4096
struct NVXgPipeColour {		// = struct xg_pipe_colour (core xg_display_hook.h), version 1
    uint32_t version, flags, npre, npost, matrix_mode, matrix[12];
    uint32_t pre[3 * NV_COLOUR_MAX], post[3 * NV_COLOUR_MAX];
};
static int gIopColour = 1, gIopColourMtx = 0, gIopColourMs = 0;	// §37.29: on by default, every change (boot-arg xegfxcolour=0: off)
static SInt64 gCntColourTx, gCntColourChanges, gCntColourApplied, gCntColourFail, gColourLastUs, gColourMaxUs, gCntColourSame;
static IOLock *gColourLock;
static NVXgPipeColour gColourNote, gColourPend, gColourApplyBuf;	// note: WindowServer's thread; apply: the flip worker
static volatile uint32_t gColourGen, gColourAppliedGen;
static uint64_t gColourLastApplyAbs;
static const void *gColourPrePtr, *gColourPostPtr;
static uint32_t gColourMatrixLast[12];

static unsigned nvColourReadTable(IOAccelDisplayPipeGammaTable2 *t, uint32_t *out)
{
    const unsigned n = t->getTableCount();
    if (n < 2 || n > NV_COLOUR_MAX) return 0;
    for (unsigned i = 0; i < n; i++)
        t->getTableEntry(i, (float *)&out[3 * i], (float *)&out[3 * i + 1], (float *)&out[3 * i + 2]);
    return n;
}

static void nvIopColourNote(IOAccelDisplayPipeTransaction2 *txn)
{
    IOAccelDisplayPipeGammaTable2 *pre = txn->getPipePreGammaTable(), *post = txn->getPipePostGammaTable();
    IOAccelDisplayPipePostCSCGammaVID *cv = txn->getPipePostCSCGammaVID();
    IOAccelDisplayPipePreCSCLinearizationVID *lv = txn->getPipePreCSCLinearizationVID();
    IOAccelDisplayPipeGammaTable2 *pl = txn->getPlaneGammaTable(0);
    const NVIopColorMatrix m = txn->getPipeColorMatrix();
    bool mset = false;
    for (unsigned i = 0; i < 12; i++) if (m.v[i]) mset = true;
    if (!pre && !post && !mset && !cv && !lv && !pl) return;
    OSAddAtomic64(1, &gCntColourTx);
    bool changed = false;
    if (pre && pre != gColourPrePtr) changed = true;
    if (post && post != gColourPostPtr) changed = true;
    if (mset && memcmp(m.v, gColourMatrixLast, sizeof m.v)) changed = true;
    if (!changed) return;
    if (pre && pre != gColourPrePtr) {
        gColourNote.npre = nvColourReadTable(pre, gColourNote.pre);
        if (gColourNote.npre) gColourNote.flags |= 1u; else gColourNote.flags &= ~1u;
        gColourPrePtr = pre;
    }
    if (post && post != gColourPostPtr) {
        gColourNote.npost = nvColourReadTable(post, gColourNote.post);
        if (gColourNote.npost) gColourNote.flags |= 2u; else gColourNote.flags &= ~2u;
        gColourPostPtr = post;
    }
    if (mset) { memcpy(gColourNote.matrix, m.v, sizeof m.v); memcpy(gColourMatrixLast, m.v, sizeof m.v); gColourNote.flags |= 4u; }
    gColourNote.version = 1;
    const SInt64 n = OSAddAtomic64(1, &gCntColourChanges);
    if (gColourLock) {
        IOLockLock(gColourLock);
        memcpy(&gColourPend, &gColourNote, sizeof gColourPend);
        gColourGen++;
        IOLockUnlock(gColourLock);
    }
    if (n < 32 || (n & 63) == 0) {
        const NVIopColorMatrixArgs ma = txn->getPipeColorMatrixArgs();
        ALOG("iop colour #%lld: dirty 0x%llx pre %u post %u plane0 %u matrix %s args %08x %08x %08x %08x %08x %08x",
             (long long)n, txn->getTransactionDirtyBits(), pre ? gColourNote.npre : 0u, post ? gColourNote.npost : 0u,
             pl ? pl->getTableCount() : 0u, mset ? "set" : "none", ma.v[0], ma.v[1], ma.v[2], ma.v[3], ma.v[4], ma.v[5]);
        if (mset)
            ALOG("iop colour #%lld: matrix %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x", (long long)n,
                 m.v[0], m.v[1], m.v[2], m.v[3], m.v[4], m.v[5], m.v[6], m.v[7], m.v[8], m.v[9], m.v[10], m.v[11]);
        for (unsigned w = 0; w < 2; w++) {
            const uint32_t *t = w ? gColourNote.post : gColourNote.pre; const unsigned c = w ? gColourNote.npost : gColourNote.npre;
            if (!c || (w ? !post : !pre)) continue;
            const unsigned at[4] = { 0, c / 4, c / 2, c - 1 };
            ALOG("iop colour #%lld: %s[%u]: [0] %08x %08x %08x [%u] %08x %08x %08x [%u] %08x %08x %08x [%u] %08x %08x %08x",
                 (long long)n, w ? "post" : "pre", c, t[0], t[1], t[2], at[1], t[3 * at[1]], t[3 * at[1] + 1], t[3 * at[1] + 2],
                 at[2], t[3 * at[2]], t[3 * at[2] + 1], t[3 * at[2] + 2], at[3], t[3 * at[3]], t[3 * at[3] + 1], t[3 * at[3] + 2]);
        }
        if (cv || lv) {
            const uint32_t *cd = cv && cv->getData() && cv->getSize() >= 16 ? (const uint32_t *)cv->getData() : nullptr;
            const uint32_t *ld = lv && lv->getData() && lv->getSize() >= 16 ? (const uint32_t *)lv->getData() : nullptr;
            ALOG("iop colour #%lld: postcsc-gamma vid type %u fmt %u size %u cfg %u data %08x %08x %08x %08x | precsc-lin vid "
                 "type %u fmt %u size %u cfg %u data %08x %08x %08x %08x", (long long)n,
                 cv ? cv->getType() : 0u, cv ? cv->getFormat() : 0u, cv ? cv->getSize() : 0u, cv ? cv->getConfigurationID() : 0u,
                 cd ? cd[0] : 0u, cd ? cd[1] : 0u, cd ? cd[2] : 0u, cd ? cd[3] : 0u,
                 lv ? lv->getType() : 0u, lv ? lv->getFormat() : 0u, lv ? lv->getSize() : 0u, lv ? lv->getConfigurationID() : 0u,
                 ld ? ld[0] : 0u, ld ? ld[1] : 0u, ld ? ld[2] : 0u, ld ? ld[3] : 0u);
        }
    }
}

static void nvIopColourApply(void)
{
    if (!gIopColour || !gColourLock || gColourGen == gColourAppliedGen) return;
    const uint64_t now = mach_absolute_time();
    uint64_t ns = 0;
    if (gColourLastApplyAbs) absolutetime_to_nanoseconds(now - gColourLastApplyAbs, &ns);
    if (gColourLastApplyAbs && ns < (uint64_t)(gIopColourMs > 0 ? gIopColourMs : 0) * 1000000ull) return;
    IOLockLock(gColourLock);
    memcpy(&gColourApplyBuf, &gColourPend, sizeof gColourApplyBuf);
    const uint32_t gen = gColourGen;
    IOLockUnlock(gColourLock);
    gColourApplyBuf.matrix_mode = (uint32_t)gIopColourMtx;
    // §37.29: CoreDisplay hands the same tables over again about once a second as new objects; an unchanged state is
    // not committed again (each commit is ~5 ms in the flip worker, a missed vblank)
    static NVXgPipeColour last; static bool haveLast;
    if (haveLast && !memcmp(&last, &gColourApplyBuf, sizeof last)) {
        gColourAppliedGen = gen; OSAddAtomic64(1, &gCntColourSame);
        return;
    }
    unsigned int us = 0; int res = -1;
    const IOReturn r = nvAccelResidentCall("xgPipeColour", &gColourApplyBuf, &us, &res, nullptr);
    gColourLastApplyAbs = mach_absolute_time();
    gColourAppliedGen = gen;
    gColourLastUs = us; if ((SInt64)us > gColourMaxUs) gColourMaxUs = us;
    if (r == kIOReturnSuccess && res == 0) { OSAddAtomic64(1, &gCntColourApplied); memcpy(&last, &gColourApplyBuf, sizeof last); haveLast = true; }
    else {
        const SInt64 f = OSAddAtomic64(1, &gCntColourFail);
        if (f < 8) ALOG("iop colour: the core refused the colour state (call 0x%x, result %d)", r, res);
    }
}

IOReturn NVDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *txn)
{
    NVPIPE_CNT(gCntPipePerform);
    const uint64_t txnStart = mach_absolute_time();
    if (gIopLastTxnEnd) nvIopStat(&gIopGapLastUs, &gIopGapMaxUs, &gIopGapSumUs, nvIopUsBetween(gIopLastTxnEnd, txnStart));
    if (!gNvIop) return (IOReturn)0xe00002c7;
    if (!txn) NVIOP_FAIL(kIOReturnBadArgument, "performTransaction(NULL)");
    NVAccel *a = NVAccel::gAccel;
    unsigned head = 0;
    IOService *fb = a ? a->pipeFramebuffer(this, &head) : nullptr;
    // §37.28: the colour state goes to pipe A's LUTs; X3: the external display's (head 5) never does
    if (!nvIsExtHead(head) || !fb) nvIopColourNote(txn);
    if (!fb) NVIOP_FAIL(kIOReturnNotAttached, "no accelerator, or pipe %p drives a framebuffer that is none of ours", this);

    IOSurface *s  = txn->getPlaneIOSurface(0, 0);
    OSObject  *ro = txn->getPlaneResource(0, 0);
    if (!s && !ro) { OSAddAtomic64(1, &gCntIopEmpty); return kIOReturnSuccess; }
    nvX8Note(head, s, 0);   // X8
#ifdef NMX_XEGFX
    // X3i: head 5's GPU wait, page-off and 8 MB copy run on a worker; WindowServer's display thread returns at once and
    // the transaction completes (signalTransactionInterrupt) when the frame is on the external scanout.
    if (nvIsExtHead(head) && s && nvX3AsyncOn() && nvX3AsyncQueue(this, s, head, txn)) {
        nvIopStat(&gIopTxnLastUs, &gIopTxnMaxUs, &gIopTxnSumUs, nvIopUsBetween(txnStart, mach_absolute_time()));
        gIopLastTxnEnd = mach_absolute_time();
        return kIOReturnSuccess;
    }
#endif

    // K9: with the no-wait compositor this frame may still be under the GPU.  Hand it to the flip worker instead of
    // waiting here: WindowServer's display thread stays free, and the worker writes PLANE_SURF only after the GPU
    // reports idle.  The frame's geometry has to be the scanout's, as in the synchronous flip below.
    if (gIopXeDefer && gIopXeFlip && s && head == 4 && nvXePlaneWriteAllowed(fb)) {
        const unsigned W = (unsigned)s->getWidth(), H = (unsigned)s->getHeight(), P = (unsigned)s->getBytesPerRow();
        if (W && H && W <= 16384 && H <= 16384 && P >= 4 * W && !(P & 3) && (unsigned long long)P * H <= 64ull * 1024 * 1024) {
            struct NVRMVramRequest q;
            for (unsigned i = 0; i < sizeof q; i++) ((volatile unsigned char *)&q)[i] = 0;
            q.version = NVRM_VRAM_ABI_VERSION;
            const IOReturn qr = a->askFramebufferForScanout(&q, fb);
            if (qr == kIOReturnSuccess && q.kva && q.pitch == P && q.height &&
                W == q.width && H == q.height && s->getPixelFormat() == 0x42475241u) {
                nvAccelXeFlipDeferQueue(this, s, W, H, P);
                nvIopStat(&gIopTxnLastUs, &gIopTxnMaxUs, &gIopTxnSumUs, nvIopUsBetween(txnStart, mach_absolute_time()));
                gIopLastTxnEnd = mach_absolute_time();
                return kIOReturnSuccess;
            }
        }
    }

#ifdef NMX_XEGFX
    if (s) nvXePoBeforeScan(s->getSurfaceID(), "flip");   // §36.12: the copy below reads the surface's pages
#endif
    const volatile unsigned int *src = nullptr; unsigned w = 0, h = 0, pitch = 0; bool fromRes = false;
    NVResource *res = OSDynamicCast(NVResource, ro);
    NVVidMemory *vm = res ? nvres_vidmem(res) : nullptr;
    static SInt32 gIopK6Logs;
    if (gIopK6Logs < 6) {
        OSIncrementAtomic(&gIopK6Logs);
        const unsigned char *kr = (const unsigned char *)res;
        ALOG("iop: K6 plane 0: surface %s id 0x%x %ux%u row %u fmt 0x%08x | resource %s w %u h %u +0xb8 %u +0xc0 %u vidmem %llu bytes kva %d scanout %d",
             s ? "yes" : "NO", s ? (unsigned)s->getSurfaceID() : 0u, s ? (unsigned)s->getWidth() : 0u, s ? (unsigned)s->getHeight() : 0u,
             s ? (unsigned)s->getBytesPerRow() : 0u, s ? (unsigned)s->getPixelFormat() : 0u,
             ro ? ro->getMetaClass()->getClassName() : "(none)",
             res ? (unsigned)*(const volatile unsigned short *)(kr + 0xb0) : 0u, res ? (unsigned)*(const volatile unsigned short *)(kr + 0xb2) : 0u,
             res ? *(const volatile unsigned int *)(kr + 0xb8) : 0u, res ? *(const volatile unsigned int *)(kr + 0xc0) : 0u,
             vm ? (unsigned long long)vm->fBytes : 0ull, (vm && vm->fKva) ? 1 : 0, vm ? (int)vm->fScanout : -1);
    }
    if (!s && vm && vm->fKva) {
        const unsigned char *rr = (const unsigned char *)res;
        w     = *(const volatile unsigned short *)(rr + 0xb0);
        h     = *(const volatile unsigned short *)(rr + 0xb2);
        pitch = *(const volatile unsigned int   *)(rr + 0xb8);
        if ((unsigned long long)pitch < 4ull * w) NVIOP_FAIL(kIOReturnBadArgument, "resource %ux%u: +0xb8 reads %u, which is not a row pitch (need >= %u) — not a surface buffer", w, h, pitch, 4u * w);
        if ((unsigned long long)h * pitch > vm->fBytes) NVIOP_FAIL(kIOReturnOverrun, "resource %ux%u pitch %u exceeds its %llu bytes", w, h, pitch, (unsigned long long)vm->fBytes);
        src = (const volatile unsigned int *)vm->fKva; fromRes = true;
    } else if (s && nvAccelIopFlip(fb, head, s, this)) {
        OSAddAtomic64(1, &gCntIopSrcSurf); OSAddAtomic64(1, &gCntIopOk); OSAddAtomic64(1, &gCntIopOkHead[head]);
        return kIOReturnSuccess;
    } else if (s) {
        // A copied frame must come from the surface's newest pixels. Copying while they were still only in VRAM put a
        // stale, one-colour buffer on the panel every other frame: full-screen flicker, 5 of 40 flicker recordings
        // (1.13-1.14.1), nvaccel_iop_blank about half of every copied frame, never on machines whose frames all flip.
        // Such a frame now keeps the previous picture on the panel instead.
        if (!nvSurfWaitReady(s->getSurfaceID())) {
            OSAddAtomic64(1, &gCntIopLate);
            return kIOReturnSuccess; // Keep prior pixels; timeout is not GPU completion.
        }
        if (!nvAccelSurfCopyReady(s, head)) return kIOReturnSuccess;
        const unsigned fmt = s->getPixelFormat();
        if (fmt != 0x42475241u) NVIOP_FAIL(kIOReturnUnsupported, "surface 0x%x format 0x%08x is not BGRA", s->getSurfaceID(), fmt);
        const unsigned long long W = s->getWidth(), H = s->getHeight(), P = s->getBytesPerRow();
        if (!W || !H || P < 4 || W > 16384 || H > 16384 || P > 16384ull * 8) NVIOP_FAIL(kIOReturnBadArgument, "surface geometry %llux%llu pitch %llu", W, H, P);
        if (P < 4 * W || (P & 3)) NVIOP_FAIL(kIOReturnBadArgument, "surface %llux%llu: row pitch %llu is under 4*W or not word-aligned", W, H, P);
        IOMemoryDescriptor *md = s->getMemoryDescriptor();
        if (!md) NVIOP_FAIL(kIOReturnNoMemory, "surface 0x%x has no memory descriptor", s->getSurfaceID());
        const uint64_t mapStart = mach_absolute_time();
        src = (const volatile unsigned int *)iopMapSurface(s->getSurfaceID(), md, H * P);
        nvIopStat(&gIopMapLastUs, &gIopMapMaxUs, &gIopMapSumUs, nvIopUsBetween(mapStart, mach_absolute_time()));
        if (!src) NVIOP_FAIL(kIOReturnVMError, "surface 0x%x would not prepare/map %llu bytes", s->getSurfaceID(), H * P);
        w = (unsigned)W; h = (unsigned)H; pitch = (unsigned)P;
    } else {
        NVIOP_FAIL(kIOReturnUnsupported, "plane resource %p is not an NVResource with a CPU mapping, and there is no IOSurface", ro);
    }
    if (!w || !h || pitch < 4) NVIOP_FAIL(kIOReturnBadArgument, "source geometry %ux%u pitch %u", w, h, pitch);

    struct NVRMVramRequest q;
    for (unsigned i = 0; i < sizeof q; i++) ((volatile unsigned char *)&q)[i] = 0;
    q.version = NVRM_VRAM_ABI_VERSION;
    IOReturn ret = a->askFramebufferForScanout(&q, fb);
    if (ret != kIOReturnSuccess || !q.kva || q.pitch < 4 || !q.height) NVIOP_FAIL(kIOReturnNotReady, "framebuffer would not describe its scanout (0x%x kva %p pitch %u)", (unsigned)ret, q.kva, q.pitch);
    if (w != q.width || h != q.height) NVIOP_FAIL(kIOReturnBadArgument, "source %ux%u is not the scanout's %ux%u", w, h, q.width, q.height);

    if (!gIopXeDefer && gIopXeFlip && s && head == 4 && pitch == q.pitch && nvXePlaneWriteAllowed(fb) &&
        nvAccelXeFlip(fb, head, s, w, h, pitch)) {   // X3: only head 4 owns PLANE_SURF_1_A
        nvAccelIopHome(fb, head);
        nvIopStat(&gIopTxnLastUs, &gIopTxnMaxUs, &gIopTxnSumUs, nvIopUsBetween(txnStart, mach_absolute_time()));
        gIopLastTxnEnd = mach_absolute_time();
        return kIOReturnSuccess;
    }

    nvAccelIopHome(fb, head);
    if (!nvIsExtHead(head)) nvAccelIopWaitVblank();   // X3: that is pipe A's frame counter; head 5 copies at once
    const unsigned int surfID = s ? (unsigned)s->getSurfaceID() : 0u;
    const unsigned int frameNow = gDispMmio ? nvXeRd(NV_DISP_FRAME_COUNTER) : 0u;
    if (gIopLastSurf && surfID == gIopLastSurf) OSAddAtomic64(1, &gCntIopSurfRepeat);
    if (gIopLastFrameAtCopy && frameNow == gIopLastFrameAtCopy) OSAddAtomic64(1, &gCntIopSameRefresh);
    gIopLastSurf = surfID;
    gIopLastFrameAtCopy = frameNow;
    const unsigned words = (((pitch < q.pitch) ? pitch : q.pitch) & ~3u) / 4;
    const unsigned spr = pitch / 4, dpr = q.pitch / 4;
    unsigned preSample[4] = {};
    if (src) {
        preSample[0] = src[0];
        preSample[1] = src[(unsigned long)(h / 2) * spr + (spr / 2)];
        preSample[2] = src[(unsigned long)(h - 1) * spr + (spr - 1)];
        preSample[3] = src[(unsigned long)(h / 4) * spr];
    }
    const uint64_t copyStart = mach_absolute_time();
    if (gIopMemcpy) {
        if (q.pitch == pitch) {
            memcpy((void *)q.kva, (const void *)src, (size_t)h * (size_t)pitch);
        } else {
            for (unsigned y = 0; y < h; y++)
                memcpy((char *)q.kva + (unsigned long)y * q.pitch,
                       (const char *)src + (unsigned long)y * pitch, (size_t)words * 4);
        }
    } else {
        volatile unsigned int *d = (volatile unsigned int *)q.kva;
        for (unsigned y = 0; y < h; y++) {
            const volatile unsigned int *sp = src + (unsigned long)y * spr;
            volatile unsigned int *dp = d + (unsigned long)y * dpr;
            for (unsigned x = 0; x < words; x++) dp[x] = sp[x];
        }
    }
#ifdef NMX_XEGFX
    if ((nvXeIsKmsFB(fb) || nvXeIsExtFB(fb)) && !nvXeFlushOff()) {   // X3g: out of the CPU cache before the display reads it
        const uint64_t f0 = mach_absolute_time();
        nvXeFlushRange(q.kva, (size_t)h * (size_t)q.pitch);
        gIopFlushLastUs = (SInt64)nvIopUsBetween(f0, mach_absolute_time());
        if (gIopFlushLastUs > gIopFlushMaxUs) gIopFlushMaxUs = gIopFlushLastUs;
        OSAddAtomic64(1, &gCntIopFlush);
    }
    // X3h: a CPU copy into the external display's scanout is a front-buffer write the display never hears about.  Pipe B
    // shows only the first ~34 rows with copies that verifiably reached memory, while the X1 mirror -- whose PLANE_SURF_1_B
    // the accel rewrote with every frame -- showed full frames on the same pipe and monitor.  Display 14 has an FBC
    // instance per pipe (xe_lpdp fbc_mask A..D, enable_fbc default on, linear allowed), and FBC keeps scanning its
    // compressed copy until a flip nukes it.  So every head-5 copy ends with a flip to the same surface: PLANE_SURF_1_B
    // rewritten with its own value (arms an update at the next vblank).  Boot-arg xegfxx3nosurfwrite=1 skips it.
    if (nvIsExtHead(head) && gDispMmio) {
        static int noSurf = -1;
        if (noSurf < 0) { int x = 0; noSurf = (PE_parse_boot_argn("xegfxx3nosurfwrite", &x, sizeof x) && x) ? 1 : 0; }
        if (!noSurf) {
            const uint32_t reg = nvExtSurfReg(head), cur = nvXeRd(reg);   // X4: pipe B or pipe C
            if (cur & ~0xfffu) { gDispMmio[reg / 4] = cur; OSAddAtomic64(1, &gCntX3SurfWrites); }
        }
    }
    if (nvXeIsKmsFB(fb) && !nvIsExtHead(head)) nvXePsrFlush(0);   // core19c: pipe A memory write, see nvXePsrFlush
    if (nvXeIsKmsFB(fb) && nvXeRestoreCopyTarget(fb) != kIOReturnSuccess) {
        OSAddAtomic64(1, &gCntIopLate);
        return kIOReturnSuccess; // Keep the prior frame, without claiming a displayed copy.
    }
#endif
    nvIopStat(&gIopCopyLastUs, &gIopCopyMaxUs, &gIopCopySumUs, nvIopUsBetween(copyStart, mach_absolute_time()));
    if (gIopCopyLastUs > 12000) OSAddAtomic64(1, &gCntIopCopyOverrun);
    {
        const unsigned int frameEnd = gDispMmio ? nvXeRd(NV_DISP_FRAME_COUNTER) : 0u;
        if (frameNow && frameEnd && frameEnd != frameNow) OSAddAtomic64(1, &gCntIopCopyCross);
        if (src) {
            unsigned d = 0;
            if (src[0] != preSample[0]) d++;
            if (src[(unsigned long)(h / 2) * spr + (spr / 2)] != preSample[1]) d++;
            if (src[(unsigned long)(h - 1) * spr + (spr - 1)] != preSample[2]) d++;
            if (src[(unsigned long)(h / 4) * spr] != preSample[3]) d++;
            if (d) OSAddAtomic64(1, &gCntIopSrcChanged);
        }
    }

    { static SInt32 traceN; if ((traceN++ & 0x7f) == 0)
        ALOG("iop: trace surf 0x%x frame %u copy %lld vblank %lld txn %lld",
             surfID, frameNow, (long long)gIopCopyLastUs, (long long)gIopVblankLastUs, (long long)gIopTxnLastUs); }
    OSAddAtomic64(1, fromRes ? &gCntIopSrcRes : &gCntIopSrcSurf);
    const SInt64 n = OSAddAtomic64(1, &gCntIopOk);
    const SInt64 nh = OSAddAtomic64(1, &gCntIopOkHead[head]);
    unsigned nz = 0, varied = 0; const unsigned first = src[0] & 0xffffffu;
    for (unsigned i = 0; i < 8; i++) for (unsigned j = 0; j < 8; j++) {
        unsigned sx = (w * (2 * j + 1)) / 16; if (sx >= spr) sx = spr - 1;
        const unsigned v = src[(unsigned long)((h * (2 * i + 1)) / 16) * spr + sx] & 0xffffffu;
        if (v) nz++;
        if (v != first) varied++;
    }
    if (!varied) OSAddAtomic64(1, &gCntIopBlank);
    if ((n <= 3 || n == 600 || nh == 0) && gIopK6Logs < 12) {
        OSIncrementAtomic(&gIopK6Logs);
        ALOG("iop: K6 transaction #%lld (head %u #%lld) on the panel: %ux%u pitch %u from %s — 64 samples: nonzero %u varied %u", (long long)n, head, (long long)nh, w, h, pitch,
             fromRes ? "our VRAM resource" : "the IOSurface's memory", nz, varied);
    }
#ifdef NMX_XEGFX
    // X3f (12-15 20:28: the DELL shows only the top ~34 rows -- ~256 KiB -- of a frame whose screenshot is complete):
    // read-only evidence for head 5, on its first 3 copies and every 600th: source vs destination pixels after the copy
    // at rows 0..1079 (destination read back through the copy's own kernel mapping), pipe B's plane registers, pipe B's
    // underrun bit, and the GGTT PTEs of the scanout around the 256 KiB mark compared with its physical address.
    if (nvIsExtHead(head) && gDispMmio && (nh <= 3 || (nh % 3600) == 0)) {
        static const unsigned rows[8] = { 0, 16, 33, 34, 40, 100, 540, 1079 };
        const volatile unsigned int *dst = (const volatile unsigned int *)q.kva;
        const unsigned dpr2 = q.pitch / 4;
        char ln[400]; int o = 0;
        for (unsigned k = 0; k < 8 && o < (int)sizeof ln - 40; k++) {
            const unsigned y = rows[k] < h ? rows[k] : h - 1, x = w / 2;
            o += snprintf(ln + o, sizeof ln - (size_t)o, " y%u %06x/%06x", y, src[(unsigned long)y * spr + x] & 0xffffffu,
                          dst[(unsigned long)y * dpr2 + x] & 0xffffffu);
        }
        ALOG("X3f: head 5 copy #%lld src/dst at x=%u:%s; X3g flush %s, last %lld us max %lld us (%lld flushes)", (long long)nh,
             w / 2, ln, nvXeFlushOff() ? "OFF (xegfxx3noflush)" : "on", (long long)gIopFlushLastUs, (long long)gIopFlushMaxUs,
             (long long)gCntIopFlush);
        ALOG("X3f: plane 1 B: CTL %08x STRIDE %08x POS %08x SIZE %08x SURF %08x OFFSET %08x BUF_CFG %08x; PIPESRC_B %08x; "
             "DE_PIPE_IIR(B) %08x (bit31 underrun)", nvXeRd(0x71180), nvXeRd(0x71188), nvXeRd(0x7118c), nvXeRd(0x71190),
             nvXeRd(nvExtSurfReg(head)), nvXeRd(0x711a4), nvXeRd(0x7127c), nvXeRd(0x6101c), nvXeRd(0x44418));
        // X3h (read-only): DBUF/watermarks, interrupt masks, live surface, frame counters, transcoder B
        ALOG("X3h: BUF_CFG A p1..5 %08x %08x %08x %08x %08x cur %08x | B p1..5 %08x %08x %08x %08x %08x cur %08x",
             nvXeRd(0x7027c), nvXeRd(0x7037c), nvXeRd(0x7047c), nvXeRd(0x7057c), nvXeRd(0x7067c), nvXeRd(0x7017c),
             nvXeRd(0x7127c), nvXeRd(0x7137c), nvXeRd(0x7147c), nvXeRd(0x7157c), nvXeRd(0x7167c), nvXeRd(0x7117c));
        ALOG("X3h: PLANE_WM_1_B L0..7 %08x %08x %08x %08x %08x %08x %08x %08x TRANS %08x | PLANE_WM_1_A L0 %08x TRANS %08x | "
             "CUR_WM_B L0 %08x", nvXeRd(0x71240), nvXeRd(0x71244), nvXeRd(0x71248), nvXeRd(0x7124c), nvXeRd(0x71250),
             nvXeRd(0x71254), nvXeRd(0x71258), nvXeRd(0x7125c), nvXeRd(0x71268), nvXeRd(0x70240), nvXeRd(0x70268),
             nvXeRd(0x71140));
        ALOG("X3h: DBUF_CTL S0 %08x S1 %08x S2 %08x S3 %08x MBUS_CTL %08x PIPE_MBUS_DBOX_CTL A %08x B %08x",
             nvXeRd(0x45008), nvXeRd(0x44fe8), nvXeRd(0x44300), nvXeRd(0x44304), nvXeRd(0x4438c), nvXeRd(0x7003c),
             nvXeRd(0x7103c));
        ALOG("X3h: DE_PIPE B ISR %08x IMR %08x IIR %08x IER %08x | FRMCNT A %08x B %08x | SURFLIVE A %08x B %08x | "
             "TRANS_CONF B %08x TRANS_DDI_FUNC_CTL B %08x", nvXeRd(0x44410), nvXeRd(0x44414), nvXeRd(0x44418),
             nvXeRd(0x4441c), nvXeRd(0x70040), nvXeRd(0x71040), nvXeRd(0x701ac), nvXeRd(0x711ac), nvXeRd(0x71008),
             nvXeRd(0x61400));
        ALOG("X3h: FBC A DPFC_CONTROL %08x STATUS %08x | FBC B DPFC_CONTROL %08x STATUS %08x (bit31 = enabled) | head-5 surf "
             "rewrites %lld", nvXeRd(0x43208), nvXeRd(0x43210), nvXeRd(0x43248), nvXeRd(0x43250), (long long)gCntX3SurfWrites);
        struct XeGfxScanoutInfo si; bzero(&si, sizeof si); si.version = NVXE_ABI_VERSION; si.size = sizeof si;
        const OSSymbol *sym = OSSymbol::withCStringNoCopy("xgGetScanoutInfo");
        IOReturn sr = sym ? fb->callPlatformFunction(sym, false, &si, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
        if (sym) sym->release();
        if (sr == kIOReturnSuccess && si.ggtt && gDispMmioLen >= 0x1000000ull) {
            static const unsigned pg[6] = { 0, 1, 63, 64, 65, 2024 };
            char pl[400]; int po = 0;
            for (unsigned k = 0; k < 6 && po < (int)sizeof pl - 60; k++) {
                const uint64_t off = 0x800000ull + (((uint64_t)si.ggtt >> 12) + pg[k]) * 8ull;
                if (off + 8 > gDispMmioLen) break;
                const uint32_t lo = nvXeRd((uint32_t)off), hi = nvXeRd((uint32_t)off + 4);
                const uint64_t pte = ((uint64_t)hi << 32) | lo;
                po += snprintf(pl + po, sizeof pl - (size_t)po, " p%u %llx(%s)", pg[k], (unsigned long long)pte,
                               (pte & ~0xfffull & 0xffffffffffull) == ((si.phys + (uint64_t)pg[k] * 4096ull) & 0xffffffffffull) ? "ok" : "MISMATCH");
            }
            ALOG("X3f: scanout ggtt %#x phys %#llx kva %p: PTEs%s", si.ggtt, (unsigned long long)si.phys, (void *)si.kva, pl);
        } else
            ALOG("X3f: scanout info 0x%x ggtt %#x, BAR map %llu bytes -- PTEs not read", sr, si.ggtt, (unsigned long long)gDispMmioLen);
    }
#endif
    nvIopStat(&gIopTxnLastUs, &gIopTxnMaxUs, &gIopTxnSumUs, nvIopUsBetween(txnStart, mach_absolute_time()));
    gIopLastTxnEnd = mach_absolute_time();
    return kIOReturnSuccess;
}

// The body of debug.xegfxaccel_iop, shared with the boot-armed sequence so both take exactly the same actions.
static void nvaccelSetIop(int v)
{
    NVAccel *a = NVAccel::gAccel;
    if (!a) return;
    if (v) {
        OSDictionary *caps = OSDictionary::withCapacity(2);
        if (!caps) { ALOG("iop: OSDictionary::withCapacity failed -- capabilities NOT published"); return; }
        caps->setObject("DisplayPipeSupported", kOSBooleanTrue);
        caps->setObject("TransactionsSupported", kOSBooleanTrue);
        a->setProperty("IOAccelDisplayPipeCapabilities", caps);
        caps->release();
        gNvIop = 1;
        ALOG("iop: debug.xegfxaccel_iop=1 -- capabilities published, transaction hooks OPEN");
    } else {
        gNvIop = 0;
        a->removeProperty("IOAccelDisplayPipeCapabilities");
        ALOG("iop: debug.xegfxaccel_iop=0 -- capabilities removed, transaction hooks answer as the base class");
    }
}
static int nvacceliop_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gNvIop;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || req->newptr == 0) return err;
    if (!NVAccel::gAccel) return ENXIO;
    nvaccelSetIop(v);
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nvaccel_iop, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            NULL, 0, nvacceliop_sysctl, "I",
            "K3: 1 = publish IOAccelDisplayPipeCapabilities and perform display-pipe transactions, 0 = behave as the base class (default)");

static int nvaccelfb_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gNvAccelArmed;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || req->newptr == 0) return err;
    NVAccel::triggerFromSysctl(v);
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nvaccelfb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            NULL, 0, nvaccelfb_sysctl, "I",
            "register the NVIDIA framebuffer with the accelerator display machine (1 = found_framebuffer, 2 = family sweep)");
#define NVACCEL_CNT(nm, var, desc) SYSCTL_QUAD(_debug, OID_AUTO, nm, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&var, desc)
NVACCEL_CNT(nvaccel_vm_alloc,         gCntVmAlloc,        "NVVidMemory::allocPhysical successes");
NVACCEL_CNT(nvaccel_vm_alloc_bytes,   gCntVmAllocBytes,   "bytes of VRAM granted to NVVidMemory");
NVACCEL_CNT(nvaccel_vm_dealloc,       gCntVmDealloc,      "NVVidMemory::deallocPhysical calls with a handle");
NVACCEL_CNT(nvaccel_vm_dealloc_bytes, gCntVmDeallocBytes, "bytes of VRAM given back by NVVidMemory");
NVACCEL_CNT(nvaccel_vm_refused,       gCntVmRefused,      "allocPhysical refused by the framebuffer");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_vm_sticky, CTLFLAG_RW | CTLFLAG_LOCKED, &gVmSticky, 0, "1 = a surface keeps its VRAM across the family's dealloc/alloc (the memory the plugin draws into)");
NVACCEL_CNT(nvaccel_vm_parked,        gCntVmParked,       "VRAM kept when the family freed a surface's VRAM");
NVACCEL_CNT(nvaccel_vm_unparked,      gCntVmUnparked,     "allocations answered with the surface's kept VRAM");
NVACCEL_CNT(nvaccel_vm_park_released, gCntVmParkReleased, "kept VRAM released (resource freed or grown)");
NVACCEL_CNT(nvaccel_res_new,          gCntResNew,         "NVResource objects created");
NVACCEL_CNT(nvaccel_res_free,         gCntResFree,        "NVResource objects freed");
NVACCEL_CNT(nvaccel_map_commit,       gCntMapCommit,      "GPU page-table commits (MAP_MEMORY_DMA ok)");
NVACCEL_CNT(nvaccel_map_release,      gCntMapRelease,     "GPU page-table releases (UNMAP_ONLY)");
NVACCEL_CNT(nvaccel_map_free,         gCntMapFree,        "GPU VA ranges freed (nvAccelGpuVaFree)");
NVACCEL_CNT(nvaccel_iop_ok,           gCntIopOk,          "K3: display-pipe transactions copied to the panel");
NVACCEL_CNT(nvaccel_iop_ok_h0,        gCntIopOkHead[0],   "frames copied to head 0's panel");
NVACCEL_CNT(nvaccel_iop_ok_h1,        gCntIopOkHead[1],   "frames copied to head 1's panel");
NVACCEL_CNT(nvaccel_iop_ok_h2,        gCntIopOkHead[2],   "frames copied to head 2's panel");
NVACCEL_CNT(nvaccel_iop_ok_h3,        gCntIopOkHead[3],   "frames copied to head 3's panel");
NVACCEL_CNT(nvaccel_iop_ok_h4,        gCntIopOkHead[4],   "frames copied to head 4 (an Intel built-in panel, NMIntelFB)");
SYSCTL_UINT(_debug, OID_AUTO, nvaccel_heads_published, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gNvHeadsPublished, 0,
            "bit i = head i's framebuffer has published to the accelerator");
SYSCTL_UINT(_debug, OID_AUTO, nvaccel_heads_registered, CTLFLAG_RD | CTLFLAG_LOCKED, &gNvHeadsRegistered, 0,
            "bit i = head i's framebuffer was handed to the display machine (found_framebuffer)");
SYSCTL_UINT(_debug, OID_AUTO, nvaccel_heads_piped, CTLFLAG_RD | CTLFLAG_LOCKED, &gNvHeadsPiped, 0,
            "bit i = head i has a display pipe that drives ITS OWN framebuffer (pipe+0x98 read back)");
NVACCEL_CNT(nvaccel_iop_ok_h5,        gCntIopOkHead[5],   "X3: frames copied to head 5 (the external display, XeGfxExtFramebuffer)");
NVACCEL_CNT(nvaccel_iop_ok_h6,        gCntIopOkHead[6],   "X4: frames copied to head 6 (the second external display, pipe C)");
static_assert(kNvMaxFB == 7, "kNvMaxFB changed: add debug.xegfxaccel_iop_ok_h<i> for every new head");
NVACCEL_CNT(nvaccel_iop_fail,         gCntIopFail,        "K3: transactions refused (see the capped iop: log lines)");
NVACCEL_CNT(nvaccel_iop_empty,        gCntIopEmpty,       "K3: transactions with no plane (gamma/options only)");
NVACCEL_CNT(nvaccel_iop_src_res,      gCntIopSrcRes,      "K3: frames sourced from our VRAM resource");
NVACCEL_CNT(nvaccel_iop_src_surf,     gCntIopSrcSurf,     "K3: frames sourced from the IOSurface memory");
NVACCEL_CNT(nvaccel_iop_blank,        gCntIopBlank,       "K6: frames copied whose 64 samples were all ONE colour (a blank frame)");
static SInt64 gCntIopCopySkip;
NVACCEL_CNT(nvaccel_iop_copy_skip,    gCntIopCopySkip,    "frames kept on the panel because the surface's newest pixels were not yet in system memory");
NVACCEL_CNT(nvaccel_iop_surf_repeat,  gCntIopSurfRepeat,  "K7: frames whose surface id repeats the previous frame (stale frame candidate)");
NVACCEL_CNT(nvaccel_iop_same_refresh, gCntIopSameRefresh, "K7: frames whose copy started in the same display refresh as the previous frame");
NVACCEL_CNT(nvaccel_iop_copy_overrun, gCntIopCopyOverrun, "K7: frame copies that took longer than 12 ms (tearing risk)");
NVACCEL_CNT(nvaccel_iop_copy_cross,   gCntIopCopyCross,   "K7: copies that crossed a display refresh (tearing candidate)");
NVACCEL_CNT(nvaccel_iop_src_changed,  gCntIopSrcChanged,  "K7: copies whose source pixels changed during the copy (concurrent render)");
NVACCEL_CNT(nvaccel_iop_map_last_us,  gIopMapLastUs,      "K7: last source surface map time (us)");
NVACCEL_CNT(nvaccel_iop_map_max_us,   gIopMapMaxUs,       "K7: worst source surface map time (us)");
NVACCEL_CNT(nvaccel_iop_xe_flips,     gCntXeFlip,         "K8: frames flipped through reserved GGTT slots (zero copy, Intel panel)");
NVACCEL_CNT(nvaccel_iop_xe_flip_miss, gCntXeFlipMiss,     "K8: flips skipped because the only free slot was the live one");
NVACCEL_CNT(nvaccel_iop_xe_flip_fail, gCntXeFlipFail,     "K8: zero-copy flips that fell back to the CPU copy");
NVACCEL_CNT(nvaccel_iop_xe_flip_stride, gCntXeFlipStride, "A1: zero-copy flips refused because the frame pitch is not the plane stride");
static int    gIopFlip = 0;
static SInt64 gCntIopFlip, gCntIopFlipNo[8];
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_flip, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gIopFlip, 0, "1 = scan the composited IOSurface out of its own VRAM (no copy)");
NVACCEL_CNT(nvaccel_iop_flips,        gCntIopFlip,        "frames scanned out of the surface's own VRAM (zero copy)");
NVACCEL_CNT(nvaccel_iop_flip_home,    gCntIopFlipHome,    "flips back to the boot scanout before a copied frame");
NVACCEL_CNT(nvaccel_iop_flip_lock,    gCntIopFlipNo[3],   "copied because the accelerator lock was busy");
NVACCEL_CNT(nvaccel_iop_flip_novram,  gCntIopFlipNo[4],   "copied because the surface has no RM VRAM");
NVACCEL_CNT(nvaccel_iop_flip_stale,   gCntIopFlipNo[5],   "copied because system memory holds the newest copy");
NVACCEL_CNT(nvaccel_iop_flip_refused, gCntIopFlipNo[7],   "copied because the framebuffer refused the flip");
static SInt64 gCntIopUnwritten, gCntIopCopyUnwritten;
NVACCEL_CNT(nvaccel_iop_flip_unwritten, gCntIopUnwritten,     "copied because the family marked VRAM newest on a copy the plugin never wrote");
NVACCEL_CNT(nvaccel_iop_copy_unwritten, gCntIopCopyUnwritten, "copied frames that skipped the page-off because the plugin never wrote the VRAM copy");
// The two decisions the display pipe makes from the family's validity bits, kept as pure functions so they can be
// exercised outside the kernel (tools/test_iop_flip_gate.py). vramNewest is the family's bit (valid[6] & plane);
// sysmemCurrent is valid[0] & plane; pluginWrote is nvAccelPluginWrote(): the resource's recorded write cookie equals the
// allocation cookie of the VRAM it holds now.
// A zero-copy flip scans VRAM out directly, so it needs a VRAM copy that holds a frame: the family's bit alone is not
// enough, the plugin must have written it (its dirty escape sets both).
static inline bool nvAccelIopVramFlippable(bool vramNewest, bool pluginWrote) { return vramNewest && pluginWrote; }
// A copied frame is read from system memory. When the family says that copy is stale, the resource is paged off VRAM
// first; a VRAM copy the plugin never wrote holds nothing worth paging, and paging it would overwrite the pixels the
// plugin copied out. Such a surface is read as it is.
static inline bool nvAccelIopCopyNeedsPageoff(bool sysmemCurrent, bool pluginWrote) { return !sysmemCurrent && pluginWrote; }
static inline bool nvAccelPluginWrote(unsigned long long wroteCookie, unsigned long long allocCookie) { return wroteCookie != 0 && wroteCookie == allocCookie; }
static bool nvAccelResPluginWrote(NVResource *res) { NVVidMemory *vm = res ? nvres_vidmem(res) : nullptr; return vm && nvAccelPluginWrote(res->fPluginWroteCookie, vm->fAllocationCookie); }
static SInt64 gCntIopFlipHit, gCntIopFlipMiss;
NVACCEL_CNT(nvaccel_iop_flip_hit,     gCntIopFlipHit,     "swaps resolved from the cache (no accelerator lock)");
NVACCEL_CNT(nvaccel_iop_flip_miss,    gCntIopFlipMiss,    "swaps that resolved under the accelerator lock");
static int    gIopAsync = 1;

/*
 * Frame completion off WindowServer's thread. NVIDIA's display path never makes the compositor wait for the GPU: a flip
 * completes on the display engine's flip event, and a flip ordered behind a fence waits for it in a worker
 * (nvidia-drm-modeset.c:636/692). Here WindowServer waited for every composite to finish on the GPU before swapping
 * (issue #196: ~1.3 ms of each 6.9 ms frame at 144 Hz, ~95-105 presents/s). Now the plugin marks the surfaces a
 * WindowServer command buffer renders as pending when it commits and ready when the GPU has finished them, and the swap
 * waits for that here: on the async flip thread for a zero-copy flip, before reading for a copied frame. A mark answers
 * 0 while this is on; the plugin keeps WindowServer's own wait when it answers anything else.
 */
static int gSurfGpuOn = 1;
#ifdef NMX_XEGFX
static bool nvSurfGpuEnabled(void) { return gSurfGpuOn != 0; }
#endif
static SInt64 gCntSurfMarks, gCntSurfWaits, gCntSurfTimeouts;
static int gSurfWaitMaxUs;
static const unsigned kSurfGpuWaitMs = 100;   // a GPU that has not finished a composite in 100 ms is hung; flip anyway
struct NVSurfPending { unsigned int id; unsigned int seq; };
#define NV_SURF_PEND 64	// §37.30: one entry per command buffer and surface (was one per surface, 32)
static NVSurfPending gSurfPend[NV_SURF_PEND];
static unsigned int gSurfPendSeq;
static IOLock *gSurfPendLock;
static IOLock *nvSurfLock()
{
    if (!gSurfPendLock) { IOLock *l = IOLockAlloc(); if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gSurfPendLock)) IOLockFree(l); }
    return gSurfPendLock;
}
// §32.16: the layout of each WindowServer surface's newest content (selector-2 marks), 32 entries, oldest replaced
struct NVSurfLayout { unsigned int id, seq; int tile4; };
static NVSurfLayout gSurfLayout[32];
static unsigned int gSurfLayoutSeq;
static void nvSurfLayoutSet(unsigned int id, int tile4)
{
    IOLock *l = nvSurfLock();
    if (!l || !id) return;
    IOLockLock(l);
    unsigned slot = 32, oldest = 0;
    for (unsigned i = 0; i < 32; i++) {
        if (gSurfLayout[i].id == id) { slot = i; break; }
        if (slot == 32 && !gSurfLayout[i].id) slot = i;
        if (gSurfLayout[i].seq < gSurfLayout[oldest].seq) oldest = i;
    }
    if (slot == 32) slot = oldest;
    gSurfLayout[slot].id = id; gSurfLayout[slot].tile4 = tile4; gSurfLayout[slot].seq = ++gSurfLayoutSeq;
    IOLockUnlock(l);
}
static int nvSurfLayoutGet(unsigned int id)
{
    IOLock *l = gSurfPendLock;
    int t = 0;
    if (!l || !id) return 0;
    IOLockLock(l);
    for (unsigned i = 0; i < 32; i++) if (gSurfLayout[i].id == id) { t = gSurfLayout[i].tile4; break; }
    IOLockUnlock(l);
    return t;
}
// pending: a new mark, its number returned.  Ready with seq: that mark only; ready with seq 0: every mark of the surface.
static unsigned int nvSurfMarkSeq(unsigned int id, bool pending, unsigned int seq)
{
    IOLock *l = nvSurfLock();
    if (!l || !id) return 0;
    unsigned int got = 0;
    bool woke = false;
    IOLockLock(l);
#ifdef NMX_XEGFX
    gSurfMarkLastAbs = mach_absolute_time();
#endif
    if (pending) {
        unsigned slot = NV_SURF_PEND, oldest = 0;
        for (unsigned i = 0; i < NV_SURF_PEND; i++) {
            if (slot == NV_SURF_PEND && !gSurfPend[i].id) slot = i;
            if (gSurfPend[i].seq < gSurfPend[oldest].seq) oldest = i;
        }
        if (slot == NV_SURF_PEND) { slot = oldest; woke = true; }   // a full table drops its oldest mark
        got = ++gSurfPendSeq;
        if (!got) got = ++gSurfPendSeq;
        gSurfPend[slot].id = id; gSurfPend[slot].seq = got;
        __atomic_store_n(&gSurfPendSeqNow, got, __ATOMIC_RELEASE);
    } else {
        for (unsigned i = 0; i < NV_SURF_PEND; i++)
            if (gSurfPend[i].id == id && (!seq || gSurfPend[i].seq == seq)) { gSurfPend[i].id = 0; woke = true; }
    }
    if (woke) IOLockWakeup(l, gSurfPend, false);
    uint64_t lateAbs = 0;
#ifdef NMX_XEGFX
    if (!pending && id == gSurfLateId) { lateAbs = gSurfLateAbs; gSurfLateId = 0; }   // §37.29
#endif
    IOLockUnlock(l);
    OSAddAtomic64(1, &gCntSurfMarks);
#ifdef NMX_XEGFX
    if (lateAbs) {
        const SInt64 n = OSAddAtomic64(1, &gCntXeLateCleared);
        if (n < 64 || (n & 63) == 0)
            ALOG("iop: surface %u: its composite finished %lld us after the flip stopped waiting for it (%lld so far)", id,
                 (long long)nvIopUsBetween(lateAbs, mach_absolute_time()), (long long)n + 1);
    }
#endif
    return got;
}
// selectors 1/2 and the NVK escape: one mark per surface, released as a whole.  A surface that already has one keeps it
// (and its older number, so a flip limited to that number still waits for it).
static void nvSurfMark(unsigned int id, bool pending)
{
    if (pending) {
        IOLock *l = nvSurfLock();
        if (!l || !id) return;
        bool have = false;
        IOLockLock(l);
        for (unsigned i = 0; i < NV_SURF_PEND && !have; i++) have = gSurfPend[i].id == id;
        IOLockUnlock(l);
        if (have) { OSAddAtomic64(1, &gCntSurfMarks); return; }
    }
    (void)nvSurfMarkSeq(id, pending, 0);
}
// final: on timeout the pending mark is dropped (and, §37.29, remembered so its late release is logged); otherwise the
// caller waits again
static bool nvSurfWaitReadyEx(unsigned int id, unsigned int timeoutUs, bool final, unsigned int maxSeq)
{
    IOLock *l = gSurfPendLock;
    if (!l || !id || !gSurfGpuOn) return true;   // switched off: marks left from before never hold a swap
    uint64_t start = mach_absolute_time(), deadline = 0;
    clock_interval_to_deadline(timeoutUs ? timeoutUs : 1, kMicrosecondScale, &deadline);
    bool waited = false, ready = true;
    IOLockLock(l);
    for (;;) {
        unsigned i = 0;
        while (i < NV_SURF_PEND && !(gSurfPend[i].id == id && gSurfPend[i].seq <= maxSeq)) i++;
        if (i == NV_SURF_PEND) break;
        if (mach_absolute_time() >= deadline) {
            if (final) {
                for (unsigned j = 0; j < NV_SURF_PEND; j++)
                    if (gSurfPend[j].id == id && gSurfPend[j].seq <= maxSeq) gSurfPend[j].id = 0;
#ifdef NMX_XEGFX
                gSurfLateId = id; gSurfLateAbs = mach_absolute_time();
#endif
            }
            ready = false; break;
        }
        waited = true;
        IOLockSleepDeadline(l, gSurfPend, deadline, THREAD_UNINT);
    }
    IOLockUnlock(l);
    if (!final && !ready) return false;
    if (waited) {
        uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
        if ((int)(ns / 1000) > gSurfWaitMaxUs) gSurfWaitMaxUs = (int)(ns / 1000);
        OSAddAtomic64(1, ready ? &gCntSurfWaits : &gCntSurfTimeouts);
    }
    return ready;
}
/* X14 (accel 0.1.26, ac-unplug-distort-20261220): a 100 ms wait that gives up keeps the mark.  At the AC unplug of
   12-20 01:28:02 every composite took 200-330 ms for 3.5 s; the 100 ms waits (a CPU lock's page-off, the flip's own
   page-off, the copy paths) timed out and, being "final", erased the frame's pending mark: the flip that came next found
   no mark and armed at once, X13 never saw the frame, and the page-off copied a half-drawn GPU copy into the pages --
   which then stayed (the cache was no longer current) until the surface was drawn again.  Seen as "composite finished
   281695 us after the flip stopped waiting" with no "arming anyway" (surfaces 284, 286).  Now only the flip's own wait
   and nvSurfWaitComplete (bounded as X13) may drop a mark. */
static bool nvSurfWaitReady(unsigned int id) { return nvSurfWaitReadyEx(id, kSurfGpuWaitMs * 1000u, false); }
// X14: before pages are copied for a CPU lock or a scan-out the composite must be complete: wait as long as the flip may
static bool nvSurfWaitComplete(unsigned int id) { return nvSurfWaitReadyEx(id, (unsigned int)nvXeMarkCapUs(), true); }
SYSCTL_INT(_debug, OID_AUTO, nvaccel_surface_gpu, CTLFLAG_RD | CTLFLAG_LOCKED, &gSurfGpuOn, 0, "1 = WindowServer swaps wait for GPU completion here (same value as nvaccel_surface_gpu_on)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_surface_gpu_on, CTLFLAG_RW | CTLFLAG_LOCKED, &gSurfGpuOn, 0, "0 = WindowServer waits for its own composites again (the plugin re-asks every second)");
NVACCEL_CNT(nvaccel_surface_gpu_marks,    gCntSurfMarks,    "pending/ready marks from WindowServer");
NVACCEL_CNT(nvaccel_surface_gpu_waits,    gCntSurfWaits,    "swaps that waited here for their composite to finish");
NVACCEL_CNT(nvaccel_surface_gpu_timeouts, gCntSurfTimeouts, "swaps whose composite did not finish within 100 ms");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_surface_gpu_wait_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gSurfWaitMaxUs, 0, "longest swap wait for a composite, us");
static SInt64 gCntIopAsync, gCntIopAsyncRefused, gCntIopAsyncDrop;
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_async, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopAsync, 0, "1 = the swap runs on a thread call and completes through signalTransactionInterrupt (Apple's shape); 0 = the earlier synchronous flip");
NVACCEL_CNT(nvaccel_iop_async_flips,   gCntIopAsync,        "swaps completed asynchronously");
NVACCEL_CNT(nvaccel_iop_async_refused, gCntIopAsyncRefused, "async swaps NVKMS refused (that frame stayed off the panel)");
NVACCEL_CNT(nvaccel_iop_async_drop,    gCntIopAsyncDrop,    "frames dropped because a flip was still in flight past a refresh period");
NVACCEL_CNT(nvaccel_iop_late,          gCntIopLate,         "frames kept on the panel because the previous flip had not reached it yet (framebuffer answered busy)");
NVACCEL_CNT(nvaccel_psr_flush,         gCntPsrFlush,        "core19c: pipe A CPU-copy frames reported to the core PSR code (xgPsrFlush)");
NVACCEL_CNT(nvaccel_psr_flush_fail,    gCntPsrFlushFail,    "core19c: xgPsrFlush calls the core answered with an error");
static int gCrcHead = 0;
SYSCTL_INT(_debug, OID_AUTO, nvaccel_crc_head, CTLFLAG_RW | CTLFLAG_LOCKED, &gCrcHead, 0, "b85k-crc: which head debug.xegfxaccel_crc reads");
static int nvaccel_crc_sysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, nvaccel_crc, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, nvaccel_crc_sysctl, "I",
            "b85k-crc: display CRC32 of what head nvaccel_crc_head is showing (0 = unavailable)");
#ifdef NMX_XEGFX
// ---- M4a: boot-armed auto-configuration (docs/19-M4A-ACCEL.md) -----------------------------------------------
// A boot that asks for it -- xegfxaccelboot=1 in the boot arguments, or "XeGfxBootArm" published on IOResources or
// on this accelerator's provider -- gets the accelerated desktop armed by this kext itself: the same actions
// userspace drives by hand (igpu=1, fb=1, fb=3, iop=1, flip=1) run in a kernel thread, before loginwindow and
// WindowServer ask for a Metal device, so no manual sysctl and no WindowServer restart is needed.  Every wait is
// bounded and a failure is logged and published, never a panic: the display then stays on whichever framebuffer
// owns the panel (IntelFB / the placeholder / the KMS adapter) and the manual path is still there.
static uint64_t nvBootMsSince(uint64_t t0)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    return ns / 1000000ULL;
}
static bool nvBootTruthy(OSObject *o)
{
    if (!o || o == kOSBooleanFalse) return false;
    if (OSNumber *n = OSDynamicCast(OSNumber, o)) return n->unsigned32BitValue() != 0;
    return true;   // a plain published marker counts as on (publishResource("XeGfxArm") publishes "IOService")
}
bool NVAccel::bootArmRequested(const char **why, int *source)
{
    int v = 0;
    if (PE_parse_boot_argn("xegfxaccelboot", &v, sizeof v) && v) {
        *why = "boot argument xegfxaccelboot=1"; *source = 1; return true;
    }
    char flag = 0;
    if (PE_parse_boot_argn("-xegfxaccelboot", &flag, sizeof flag)) {
        *why = "boot argument -xegfxaccelboot"; *source = 1; return true;
    }
    if (IOService *res = IOService::getResourceService()) {
        if (nvBootTruthy(res->getProperty("XeGfxBootArm"))) {
            *why = "IOResources XeGfxBootArm"; *source = 2; return true;
        }
    }
    if (IOService *prov = getProvider()) {
        if (nvBootTruthy(prov->getProperty("XeGfxBootArm"))) {
            *why = "provider XeGfxBootArm"; *source = 3; return true;
        }
    }
    return false;
}
bool NVAccel::bootHeadReady(const char **cls, const char **gate)
{
    IOService *cand = nullptr;
    if (fFBs[4] && xgXeGfxFBGate(fFBs[4])) cand = fFBs[4];        // the placeholder and the adapter both want head 4
    else if (fKmsFB && xgXeGfxFBGate(fKmsFB)) cand = fKmsFB;       // the adapter parked by fbPublished
    else if (fFB && xgXeGfxFBGate(fFB)) cand = fFB;                // whichever became primary
    if (!cand) return false;
    if (cls) *cls = xgXeGfxFBClass(cand);
    if (gate) *gate = xgXeGfxFBGate(cand);
    return true;
}
void NVAccel::bootArmStart(const char *why, int source)
{
    if (fBootArmed == 1) { ALOG("boot-armed: already running -- ignoring %s", why); return; }
    if (gBootArmState == 2) { ALOG("boot-armed: already READY -- ignoring %s", why); return; }
    fBootArmed = 1; gBootArmState = 1; gBootArmReason = source; gBootArmSteps = 0;
    setProperty("XeGfxAccelBootArm", why);
    setProperty("XeGfxAccelBootReady", kOSBooleanFalse);
    setProperty("XeGfxAccelBootAgdc", kOSBooleanFalse);
    if (fPCI) fPCI->setProperty("XeGfxAccelBootArm", kOSBooleanTrue);
    retain();   // the thread outlives this call and releases this reference at its end
    thread_t th = nullptr;
    if (kernel_thread_start(&NVAccel::bootArmThread, this, &th) != KERN_SUCCESS || !th) {
        fBootArmed = 2; gBootArmState = 3; release();
        setProperty("XeGfxAccelBootFailure", "kernel_thread_start failed");
        if (fPCI) fPCI->setProperty("XeGfxAccelBootReady", kOSBooleanFalse);
        ALOG("boot-armed: kernel_thread_start FAILED -- this boot stays on the manual path "
             "(debug.xegfxaccelfb=1, then debug.xegfxaccelfb=3, then debug.xegfxaccel_iop=1)");
        return;
    }
    thread_deallocate(th);
    ALOG("boot-armed: ARMED by %s (source %d) -- kernel thread %p; sequence in %d ms, head wait %d ms, budget %d s",
         why, source, th, gBootArmDelayMs, gBootArmHeadWaitMs, gBootArmBudgetMs / 1000);
}
void NVAccel::bootArmThread(void *p0, int resume)
{
    (void)resume;
    NVAccel *me = (NVAccel *)p0;
    if (me && me == gAccel)
        me->bootArmRun();
    else if (me) {
        gBootArmState = 3;
        me->setProperty("XeGfxAccelBootReady", kOSBooleanFalse);
        me->setProperty("XeGfxAccelBootFailure", "the accelerator stopped before the boot sequence ran");
        ALOG("boot-armed: this accelerator is no longer the live one -- sequence skipped");
    }
    if (me) me->release();
}
void NVAccel::bootArmFinish(int ok, const char *msg)
{
    fBootArmed = 2;
    gBootArmState = ok ? 2 : 3;
    setProperty("XeGfxAccelBootSteps", gBootArmSteps, 32);
    setProperty("XeGfxAccelBootReady", ok ? kOSBooleanTrue : kOSBooleanFalse);
    if (fPCI) fPCI->setProperty("XeGfxAccelBootReady", ok ? kOSBooleanTrue : kOSBooleanFalse);
    if (ok) return;
    setProperty("XeGfxAccelBootFailure", msg ? msg : "unspecified");
    ALOG("boot-armed: FAILED -- %s (steps 0x%x, published 0x%x, registered 0x%x, piped 0x%x, igpu %d, fb %d, iop %d, "
         "flip %d/defer %d). Nothing was torn down and the accelerator stays inert, so WindowServer keeps whichever "
         "framebuffer owns the panel: IntelFB, the placeholder or XeGfxFramebuffer is still the safe display. Retry by "
         "hand: debug.xegfxaccelfb=1, debug.xegfxaccelfb=3, debug.xegfxaccel_iop=1",
         msg ? msg : "unspecified", (unsigned)gBootArmSteps, gNvHeadsPublished, gNvHeadsRegistered, gNvHeadsPiped,
         gNvIgpu, gNvAccelArmed, gNvIop, gIopXeFlip, gIopXeDefer);
}
void NVAccel::bootArmRun(void)
{
    char msg[224];
    const uint64_t t0 = mach_absolute_time();
    const int budget = gBootArmBudgetMs;
    ALOG("boot-armed: sequence starts (delay %d ms, budget %d s); the manual sysctls keep working", gBootArmDelayMs,
         budget / 1000);
    IOSleep(gBootArmDelayMs);   // AGDC and the display machine finish their own early MMIO work first
    if (!fRegLock || !fDM) { bootArmFinish(0, "no registration lock or no display machine"); return; }

    // 1/6: a head must be published AND through its start gate.  Registering one earlier is what crashed
    // IOFramebuffer::getAttributeExt, so this wait is the price of the whole path.
    const char *cls = nullptr, *gate = nullptr;
    unsigned waited = 0;
    while (!bootHeadReady(&cls, &gate)) {
        if (waited >= (unsigned)gBootArmHeadWaitMs || nvBootMsSince(t0) >= (uint64_t)budget) {
            snprintf(msg, sizeof msg, "no XeGfx framebuffer with an open start gate after %u ms (published 0x%x): the "
                     "display stack never came up this boot", waited, gNvHeadsPublished);
            bootArmFinish(0, msg); return;
        }
        IOSleep(250); waited += 250;
    }
    ALOG("boot-armed: 1/6 head gate open after %u ms (%s, %s); published 0x%x registered 0x%x piped 0x%x", waited, cls,
         gate, gNvHeadsPublished, gNvHeadsRegistered, gNvHeadsPiped);

    // 2/6: igpu=1 -- head 4 is the Intel panel (already the XeGfx default; kept explicit so the log says so)
    gNvIgpu = 1; gBootArmSteps |= 0x01;
    ALOG("boot-armed: 2/6 debug.xegfxaccel_igpu=1 (head 4 = the Intel panel)");

    // 3/6: fb=1 -- register the published head that has no pipe yet
    if (!gAccel) { bootArmFinish(0, "the accelerator went away before registration"); return; }
    // §32.20: when the framebuffer registered before this accelerator started, the family's own notification is making
    // a pipe for it right now (newDisplayPipe called, not in the table yet).  found_framebuffer would then add a second
    // pipe for the same framebuffer, neither unique, and head 4 never registers (2026-10-31 12:08: a black screen).
    // Let the family's pipe land first; the registration below adopts it.
    {
        unsigned w = 0;
        while (gAccel && gAccel->familyPipeInFlight() && w < 15000) { IOSleep(100); w += 100; }
        if (w) ALOG("boot-armed: waited %u ms for the family's own pipe (made %d, in the table %u)", w, (int)gNvPipesMade,
                    gAccel && gAccel->fDM ? gAccel->fDM->getFramebufferCount() : 0u);
    }
    if (!gAccel) { bootArmFinish(0, "the accelerator went away before registration"); return; }
    gAccel->triggerFromSysctl(1);
    waited = 0;
    while (!(gNvHeadsRegistered & 0x10u) && waited < (unsigned)gBootArmHeadWaitMs && nvBootMsSince(t0) < (uint64_t)budget) {
        IOSleep(200); waited += 200;
    }
    if (!(gNvHeadsRegistered & 0x10u)) {
        snprintf(msg, sizeof msg, "fb=1 did not register head 4 within %u ms (published 0x%x registered 0x%x)",
                 gBootArmHeadWaitMs, gNvHeadsPublished, gNvHeadsRegistered);
        bootArmFinish(0, msg); return;
    }
    gBootArmSteps |= 0x02;
    ALOG("boot-armed: 3/6 debug.xegfxaccelfb=1 -> head 4 registered (0x%x) after %u ms", gNvHeadsRegistered, waited);

    // 4/6: fb=3 -- scan-out backed pipe, plus the family's mode-change delivery
    gAccel->triggerFromSysctl(3);
    waited = 0;
    while (!(gNvHeadsPiped & 0x10u) && waited < (unsigned)gBootArmPipeWaitMs && nvBootMsSince(t0) < (uint64_t)budget) {
        IOSleep(250); waited += 250;
    }
    if (!(gNvHeadsPiped & 0x10u)) {
        snprintf(msg, sizeof msg, "fb=3 gave head 4 no display pipe within %u ms (registered 0x%x piped 0x%x)",
                 gBootArmPipeWaitMs, gNvHeadsRegistered, gNvHeadsPiped);
        bootArmFinish(0, msg); return;
    }
    if (!gNvAccelArmed) {
        bootArmFinish(0, "head registered but mode-change delivery did not arm Metal"); return;
    }
    gBootArmSteps |= 0x08;
    ALOG("boot-armed: 4/6 debug.xegfxaccelfb=3 -> head 4 has a display pipe (piped 0x%x) after %u ms", gNvHeadsPiped, waited);

    // X3 (extdisp-extend-20261215): with the core running an extended pipe B this boot (XeGfxResident
    // XeGfxExtendLevel), the external display's framebuffer becomes head 5 here, after head 4 and before WindowServer
    // may use any pipe.  A head 5 that is not ready in 15 s is left out: the panel boots exactly as without X3.
    if (IOService *res = nvAccelResident(); res && res->getProperty("XeGfxExtendLevel")) {
        unsigned w5 = 0;
        while (gAccel && !(gAccel->fFBs[kNvExtHead] && xgXeGfxFBGate(gAccel->fFBs[kNvExtHead])) && w5 < 15000 &&
               nvBootMsSince(t0) < (uint64_t)budget) {
            IOSleep(250); w5 += 250;
        }
        if (gAccel && gAccel->fFBs[kNvExtHead] && xgXeGfxFBGate(gAccel->fFBs[kNvExtHead])) {
            unsigned wf = 0;   // §32.20, as for head 4: let a pipe the family is making for it land first (adopted)
            while (gAccel && gAccel->familyPipeInFlight() && wf < 5000) { IOSleep(100); wf += 100; }
            if (!gAccel) { bootArmFinish(0, "the accelerator went away before head 5 registration"); return; }
            gAccel->triggerFromSysctl(3);
            unsigned wp = 0;
            while (!(gNvHeadsPiped & (1u << kNvExtHead)) && wp < 5000) { IOSleep(250); wp += 250; }
            ALOG("boot-armed: X3 head %u (external display) %s after %u + %u ms (registered 0x%x piped 0x%x)",
                 kNvExtHead, (gNvHeadsPiped & (1u << kNvExtHead)) ? "registered and piped" : "NOT piped", w5, wp,
                 gNvHeadsRegistered, gNvHeadsPiped);
        } else
            ALOG("boot-armed: X3 armed but head %u (XeGfxExtFramebuffer) not ready after %u ms (published 0x%x) -- "
                 "left out; the internal panel is unaffected", kNvExtHead, w5, gNvHeadsPublished);
        // X4 (NVRAM xegfx-disp-ext=3): the second external display is head 6 (pipe C), registered the same way.  Its
        // framebuffer may be offline (no second monitor at boot); it still becomes ready and gets its pipe here.
        OSNumber *lv = OSDynamicCast(OSNumber, res->getProperty("XeGfxExtLevel"));
        if (lv && lv->unsigned32BitValue() >= 3) {
            unsigned w6 = 0;
            while (gAccel && !(gAccel->fFBs[kNvExtHead2] && xgXeGfxFBGate(gAccel->fFBs[kNvExtHead2])) && w6 < 15000 &&
                   nvBootMsSince(t0) < (uint64_t)budget) {
                IOSleep(250); w6 += 250;
            }
            if (gAccel && gAccel->fFBs[kNvExtHead2] && xgXeGfxFBGate(gAccel->fFBs[kNvExtHead2])) {
                unsigned wf = 0;
                while (gAccel && gAccel->familyPipeInFlight() && wf < 5000) { IOSleep(100); wf += 100; }
                if (!gAccel) { bootArmFinish(0, "the accelerator went away before head 6 registration"); return; }
                if (!(gNvHeadsPiped & (1u << kNvExtHead2))) gAccel->triggerFromSysctl(3);
                unsigned wp = 0;
                while (!(gNvHeadsPiped & (1u << kNvExtHead2)) && wp < 5000) { IOSleep(250); wp += 250; }
                ALOG("boot-armed: X4 head %u (second external display) %s after %u + %u ms (registered 0x%x piped 0x%x)",
                     kNvExtHead2, (gNvHeadsPiped & (1u << kNvExtHead2)) ? "registered and piped" : "NOT piped", w6, wp,
                     gNvHeadsRegistered, gNvHeadsPiped);
            } else
                ALOG("boot-armed: X4 armed but head %u not ready after %u ms (published 0x%x) -- left out",
                     kNvExtHead2, w6, gNvHeadsPublished);
        }
    }

    // 5/6: iop=1 -- publish IOAccelDisplayPipeCapabilities so WindowServer may use the pipe
    nvaccelSetIop(1);
    if (!gNvIop) { bootArmFinish(0, "debug.xegfxaccel_iop=1 did not take"); return; }
    gBootArmSteps |= 0x10;
    ALOG("boot-armed: 5/6 debug.xegfxaccel_iop=1 -> display-pipe capabilities published, transaction hooks OPEN");

    // 6/6: the K9b deferred zero-copy flip (what the working manual config arms: flip + defer + idle wait)
    // idle_ms keeps its default (120, §32.12): forcing 40 here undid it at every boot
    gIopXeFlip = 1; gIopXeDefer = 1; gIopXeWaitIdle = 1; gIopXeReportBusy = 1;
    gBootArmSteps |= 0x20;
    ALOG("boot-armed: 6/6 debug.xegfxaccel_iop_xe_flip=1 + debug.xegfxaccel_iop_xe_defer=1 (wait_idle 1, idle_ms %d, "
         "report_busy 1)", gIopXeIdleMs);

    // AGDC (debug.xegfx_agdc=1 + debug.xegfx_agdc_k5=1) belongs to org.watchthelight.XeGfxAGDC: a kext cannot write
    // another kext's sysctls, so the request is published on the GPU node instead and the fact is recorded as its own
    // property rather than as a failure.  M4b should make the AGDC kext read this request in its start().
    if (fPCI) fPCI->setProperty("XeGfxAccelAgdcRequest", kOSBooleanTrue);
    setProperty("XeGfxAccelBootNote", "AGDC arming (debug.xegfx_agdc=1, debug.xegfx_agdc_k5=1) belongs to "
                "org.watchthelight.XeGfxAGDC and cannot be written from this kext; XeGfxAccelAgdcRequest marks it");
    gBootArmSteps |= 0x40;
    ALOG("boot-armed: AGDC request left on the GPU node (XeGfxAccelAgdcRequest=1); debug.xegfx_agdc/_k5 still need "
         "org.watchthelight.XeGfxAGDC or a boot helper");

    setProperty("XeGfxAccelBootTookMs", (int)nvBootMsSince(t0), 32);
    bootArmFinish(1, nullptr);
    ALOG("boot-armed: READY in %llu ms -- head 4 registered and piped, scanout %d aperture %d, iop/flip/defer armed; "
         "awaiting WindowServer desktop validation", (unsigned long long)nvBootMsSince(t0), gNvScanout, gNvAperture);
}
static int nvaccelboot_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gBootArmState;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || req->newptr == 0) return err;
    if (v != 1) return EINVAL;
    if (!NVAccel::gAccel) return ENXIO;
    NVAccel::gAccel->bootArmStart("debug.xegfxaccel_boot=1", 4);
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nvaccel_boot, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            NULL, 0, nvaccelboot_sysctl, "I",
            "1 = run the boot-armed sequence now (the actions the boot helper does by hand); reads 0 idle, 1 running, "
            "2 ready, 3 failed");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_boot_steps, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gBootArmSteps, 0,
           "boot-armed progress: 1 igpu, 2 fb=1, 4 head registered, 8 fb=3, 16 pipe, 32 iop, 64 flip, 128 AGDC request");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_boot_delay_ms, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gBootArmDelayMs, 0,
           "boot-armed: how long the sequence waits before step 1 so AGDC and the display machine come up first");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_boot_head_wait_ms, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gBootArmHeadWaitMs, 0,
           "boot-armed: how long step 1 waits for a XeGfx framebuffer with an open start gate");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_boot_pipe_wait_ms, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gBootArmPipeWaitMs, 0,
           "boot-armed: how long step 4 waits for the display pipe after fb=3");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_boot_budget_ms, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gBootArmBudgetMs, 0,
           "boot-armed: hard budget for the whole sequence (default 90000)");
#endif
static bool gSysctlInstalled = false;
static void nvaccelInstallSysctl(void)
{
    if (gSysctlInstalled) return;
#if defined(NMX_ACCEL) && !defined(NMX_XEGFX)
    // only this one: the NVIDIA accelerator may be loaded too, and owns the debug.xegfxaccel* names
    sysctl_register_oid(&sysctl__debug_nmxaccel_headless);
    gSysctlInstalled = true;
#else
#ifdef NMX_XEGFX
    // over XeGfx (BIOS Hybrid): the NVIDIA GPU is off the bus, so NVAccel never starts and the names are free
    sysctl_register_oid(&sysctl__debug_nmxaccel_headless);
#endif
    sysctl_register_oid(&sysctl__debug_nvaccelfb);
#ifndef NMX_ACCEL
    sysctl_register_oid(&sysctl__debug_nvaccel_headless);
#endif
    sysctl_register_oid(&sysctl__debug_nvaccel_vm_alloc);       sysctl_register_oid(&sysctl__debug_nvaccel_vm_alloc_bytes);
    sysctl_register_oid(&sysctl__debug_nvaccel_vm_dealloc);     sysctl_register_oid(&sysctl__debug_nvaccel_vm_dealloc_bytes);
    sysctl_register_oid(&sysctl__debug_nvaccel_vm_refused);
    sysctl_register_oid(&sysctl__debug_nvaccel_vm_sticky);
    sysctl_register_oid(&sysctl__debug_nvaccel_vm_parked);      sysctl_register_oid(&sysctl__debug_nvaccel_vm_unparked);
    sysctl_register_oid(&sysctl__debug_nvaccel_vm_park_released);
    sysctl_register_oid(&sysctl__debug_nvaccel_res_new);        sysctl_register_oid(&sysctl__debug_nvaccel_res_free);
    sysctl_register_oid(&sysctl__debug_nvaccel_map_commit);     sysctl_register_oid(&sysctl__debug_nvaccel_map_release);
    sysctl_register_oid(&sysctl__debug_nvaccel_map_free);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_ok);         sysctl_register_oid(&sysctl__debug_nvaccel_iop_fail);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_empty);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_src_res);    sysctl_register_oid(&sysctl__debug_nvaccel_iop_src_surf);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_blank);      sysctl_register_oid(&sysctl__debug_nvaccel_iop_copy_skip);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_flip);       sysctl_register_oid(&sysctl__debug_nvaccel_iop_flips);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_flip_home);  sysctl_register_oid(&sysctl__debug_nvaccel_iop_flip_lock);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_flip_novram); sysctl_register_oid(&sysctl__debug_nvaccel_iop_flip_stale);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_flip_unwritten); sysctl_register_oid(&sysctl__debug_nvaccel_iop_copy_unwritten);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_flip_refused);
    sysctl_register_oid(&sysctl__debug_nvaccel_crc_head);       sysctl_register_oid(&sysctl__debug_nvaccel_crc);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_flip_hit);   sysctl_register_oid(&sysctl__debug_nvaccel_iop_flip_miss);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_async);      sysctl_register_oid(&sysctl__debug_nvaccel_iop_async_flips);
    { extern struct sysctl_oid sysctl__debug_nvaccel_svdiag; sysctl_register_oid(&sysctl__debug_nvaccel_svdiag); }
    sysctl_register_oid(&sysctl__debug_nvaccel_surface_gpu);    sysctl_register_oid(&sysctl__debug_nvaccel_surface_gpu_on);
    sysctl_register_oid(&sysctl__debug_nvaccel_surface_gpu_marks); sysctl_register_oid(&sysctl__debug_nvaccel_surface_gpu_waits);
    sysctl_register_oid(&sysctl__debug_nvaccel_surface_gpu_timeouts); sysctl_register_oid(&sysctl__debug_nvaccel_surface_gpu_wait_max_us);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_async_refused); sysctl_register_oid(&sysctl__debug_nvaccel_iop_async_drop);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_late);
    sysctl_register_oid(&sysctl__debug_nvaccel_psr_flush); sysctl_register_oid(&sysctl__debug_nvaccel_psr_flush_fail);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_ok_h0);      sysctl_register_oid(&sysctl__debug_nvaccel_iop_ok_h1);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_ok_h2);      sysctl_register_oid(&sysctl__debug_nvaccel_iop_ok_h3);
    sysctl_register_oid(&sysctl__debug_nvaccel_iop_ok_h4);      sysctl_register_oid(&sysctl__debug_nvaccel_iop_ok_h5);      sysctl_register_oid(&sysctl__debug_nvaccel_iop_ok_h6);      sysctl_register_oid(&sysctl__debug_nvaccel_igpu);
#ifdef NMX_XEGFX
    { extern struct sysctl_oid sysctl__debug_nvaccel_scanout_copies; sysctl_register_oid(&sysctl__debug_nvaccel_scanout_copies); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_scanout_last_us, sysctl__debug_nvaccel_scanout_max_us,
          sysctl__debug_nvaccel_scanout_sum_us, sysctl__debug_nvaccel_scanout_self;
      sysctl_register_oid(&sysctl__debug_nvaccel_scanout_last_us); sysctl_register_oid(&sysctl__debug_nvaccel_scanout_max_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_scanout_sum_us);  sysctl_register_oid(&sysctl__debug_nvaccel_scanout_self); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_pipe_init, sysctl__debug_nvaccel_pipe_validate,
          sysctl__debug_nvaccel_pipe_complete, sysctl__debug_nvaccel_pipe_perform;
      sysctl_register_oid(&sysctl__debug_nvaccel_pipe_init);     sysctl_register_oid(&sysctl__debug_nvaccel_pipe_validate);
      sysctl_register_oid(&sysctl__debug_nvaccel_pipe_complete); sysctl_register_oid(&sysctl__debug_nvaccel_pipe_perform); }
    { extern struct sysctl_oid sysctl__debug_xegfxaccel_dm_dup_sleep_skip, sysctl__debug_xegfxaccel_dm_state;
      sysctl_register_oid(&sysctl__debug_xegfxaccel_dm_dup_sleep_skip);
      sysctl_register_oid(&sysctl__debug_xegfxaccel_dm_state); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_iop_copy_last_us, sysctl__debug_nvaccel_iop_copy_max_us,
          sysctl__debug_nvaccel_iop_copy_sum_us, sysctl__debug_nvaccel_iop_txn_last_us, sysctl__debug_nvaccel_iop_txn_max_us,
          sysctl__debug_nvaccel_iop_txn_sum_us, sysctl__debug_nvaccel_iop_gap_last_us, sysctl__debug_nvaccel_iop_gap_max_us,
          sysctl__debug_nvaccel_iop_gap_sum_us, sysctl__debug_nvaccel_iop_memcpy;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_copy_last_us);  sysctl_register_oid(&sysctl__debug_nvaccel_iop_copy_max_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_copy_sum_us);   sysctl_register_oid(&sysctl__debug_nvaccel_iop_txn_last_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_txn_max_us);    sysctl_register_oid(&sysctl__debug_nvaccel_iop_txn_sum_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_gap_last_us);   sysctl_register_oid(&sysctl__debug_nvaccel_iop_gap_max_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_gap_sum_us);    sysctl_register_oid(&sysctl__debug_nvaccel_iop_memcpy); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_iop_vblank, sysctl__debug_nvaccel_iop_vblank_waits,
          sysctl__debug_nvaccel_iop_vblank_skips, sysctl__debug_nvaccel_iop_vblank_last_us,
          sysctl__debug_nvaccel_iop_vblank_max_us;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_vblank);          sysctl_register_oid(&sysctl__debug_nvaccel_iop_vblank_waits);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_vblank_skips);    sysctl_register_oid(&sysctl__debug_nvaccel_iop_vblank_last_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_vblank_max_us); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_flip, sysctl__debug_nvaccel_iop_xe_flips, sysctl__debug_nvaccel_iop_xe_flip_miss,
          sysctl__debug_nvaccel_iop_xe_flip_fail;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_flips);   // Intel successes; generic iop_flips counts NVIDIA flips
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_flip);      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_flip_miss);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_flip_fail);
      extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_flip_stride;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_flip_stride); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_defer, sysctl__debug_nvaccel_iop_xe_wait_idle,
          sysctl__debug_nvaccel_iop_xe_idle_ms, sysctl__debug_nvaccel_iop_xe_report_busy;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_defer);       sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_wait_idle);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_idle_ms);     sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_report_busy); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_defer_queued, sysctl__debug_nvaccel_iop_xe_defer_armed,
          sysctl__debug_nvaccel_iop_xe_defer_coalesced, sysctl__debug_nvaccel_iop_xe_defer_dropped,
          sysctl__debug_nvaccel_iop_xe_defer_signals, sysctl__debug_nvaccel_iop_xe_defer_forced,
          sysctl__debug_nvaccel_iop_xe_defer_max_depth,
          sysctl__debug_nvaccel_iop_xe_idle_waits, sysctl__debug_nvaccel_iop_xe_idle_forced,
          sysctl__debug_nvaccel_iop_xe_idle_last_us, sysctl__debug_nvaccel_iop_xe_idle_max_us,
          sysctl__debug_nvaccel_iop_xe_arm_last_us, sysctl__debug_nvaccel_iop_xe_arm_max_us;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_defer_queued);    sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_defer_armed);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_defer_coalesced); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_defer_dropped);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_defer_signals);   sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_defer_forced);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_defer_max_depth);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_idle_waits);      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_idle_forced);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_idle_last_us);    sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_idle_max_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_arm_last_us);     sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_arm_max_us); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_early, sysctl__debug_nvaccel_iop_xe_early_signals,
          sysctl__debug_nvaccel_iop_xe_early_hazards;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_early);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_early_signals);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_early_hazards); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_snap, sysctl__debug_nvaccel_iop_xe_snap_waits,
          sysctl__debug_nvaccel_iop_xe_snap_timeouts, sysctl__debug_nvaccel_iop_xe_snap_fallback,
          sysctl__debug_nvaccel_iop_xe_snap_fences;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_snap);          sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_snap_waits);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_snap_timeouts); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_snap_fallback);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_snap_fences);
      extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_mark_last_us, sysctl__debug_nvaccel_iop_xe_mark_max_us;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_mark_last_us); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_mark_max_us);
      extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_markonly, sysctl__debug_nvaccel_iop_xe_markonly_flips,
          sysctl__debug_nvaccel_iop_xe_mark_timeouts;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_markonly); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_markonly_flips);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_mark_timeouts);
      extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_mark_ms, sysctl__debug_nvaccel_iop_xe_boost_us,
          sysctl__debug_nvaccel_iop_xe_boost_hold_ms, sysctl__debug_nvaccel_iop_xe_boost_mhz, sysctl__debug_nvaccel_iop_xe_boost_floor,
          sysctl__debug_nvaccel_iop_xe_boosts, sysctl__debug_nvaccel_iop_xe_late, sysctl__debug_nvaccel_iop_xe_late_cleared;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_mark_ms); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_boost_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_boost_hold_ms); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_boost_mhz);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_boost_floor); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_boosts);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_late); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_late_cleared);
      extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_tile4, sysctl__debug_nvaccel_iop_xe_tile4_plane,
          sysctl__debug_nvaccel_iop_xe_tile4_frames, sysctl__debug_nvaccel_iop_xe_tile4_switches, sysctl__debug_nvaccel_iop_xe_tile4_fail;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_tile4); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_tile4_plane);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_tile4_frames); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_tile4_switches);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_tile4_fail);
      { int t4 = 1; if (PE_parse_boot_argn("xegfxtile4", &t4, sizeof t4)) gIopXeTile4 = t4 ? 1 : 0;   // §37.10
        ALOG("iop: Tile4 scanout %s at start%s", gIopXeTile4 ? "on" : "off", gIopXeTile4 ? "" : " (boot argument xegfxtile4=0)"); }
      extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_ccs, sysctl__debug_nvaccel_iop_xe_ccs_frames,
          sysctl__debug_nvaccel_iop_xe_ccs_regs, sysctl__debug_nvaccel_iop_xe_ccs_fail;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_ccs); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_ccs_frames);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_ccs_regs); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_ccs_fail);
      extern struct sysctl_oid sysctl__debug_nvaccel_iop_colour, sysctl__debug_nvaccel_iop_colour_mtx,
          sysctl__debug_nvaccel_iop_colour_ms, sysctl__debug_nvaccel_iop_colour_tx, sysctl__debug_nvaccel_iop_colour_changes,
          sysctl__debug_nvaccel_iop_colour_applied, sysctl__debug_nvaccel_iop_colour_fail,
          sysctl__debug_nvaccel_iop_colour_last_us, sysctl__debug_nvaccel_iop_colour_max_us;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour); sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour_mtx);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour_ms); sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour_tx);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour_changes); sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour_applied);
      { extern struct sysctl_oid sysctl__debug_nvaccel_iop_colour_same; sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour_same); }
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour_fail); sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour_last_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_colour_max_us);
      if (!gColourLock) gColourLock = IOLockAlloc();   // §37.28
      { int c = 0; if (PE_parse_boot_argn("xegfxcolour", &c, sizeof c)) gIopColour = c ? 1 : 0;   // §37.28
        ALOG("iop: hardware colour %s at start", gIopColour ? "applied" : "noted only"); }
      { int c = 1; if (PE_parse_boot_argn("xegfxccs", &c, sizeof c)) gIopXeCcs = c ? 1 : 0;   // §37.14, §37.17
        ALOG("iop: compressed scanout %s at start%s", gIopXeCcs ? "on" : "off", gIopXeCcs ? "" : " (boot argument xegfxccs=0)"); }
      // §37.13: E2 stops at system power-off / restart.  Registered here, at the accelerator's start, not from the
      // compositor's transaction path: registering from WindowServer's display thread during its bring-up (accel
      // 61fe51bc1751) left the desktop frozen with only the cursor moving.
      { static IONotifier *pn; if (!pn) pn = registerPrioritySleepWakeInterest(nvXeE2PowerNote, nullptr, nullptr);
        ALOG("iop: E2 power-off watch %s", pn ? "registered" : "NOT registered"); }
      extern struct sysctl_oid sysctl__debug_nvaccel_iop_xe_locks, sysctl__debug_nvaccel_iop_xe_po, sysctl__debug_nvaccel_iop_xe_tl;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_locks); sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_po);
      { extern struct sysctl_oid sysctl__debug_xegfxaccel_x3, sysctl__debug_xegfxaccel_x3scale; sysctl_register_oid(&sysctl__debug_xegfxaccel_x3); sysctl_register_oid(&sysctl__debug_xegfxaccel_x3scale); }
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_xe_tl);
      { extern struct sysctl_oid sysctl__debug_xegfxaccel_x10, sysctl__debug_xegfxaccel_x10_on;   // X10
        sysctl_register_oid(&sysctl__debug_xegfxaccel_x10); sysctl_register_oid(&sysctl__debug_xegfxaccel_x10_on); (void)nvX10On(); }
      { extern struct sysctl_oid sysctl__debug_xegfxaccel_x11, sysctl__debug_xegfxaccel_x11_on;   // X11
        sysctl_register_oid(&sysctl__debug_xegfxaccel_x11); sysctl_register_oid(&sysctl__debug_xegfxaccel_x11_on); (void)nvX11On();
        { extern struct sysctl_oid sysctl__debug_xegfxaccel_x12_on; sysctl_register_oid(&sysctl__debug_xegfxaccel_x12_on); (void)nvX12On(); }
        { extern struct sysctl_oid sysctl__debug_xegfxaccel_x13, sysctl__debug_xegfxaccel_x13_ms;   // X13
          sysctl_register_oid(&sysctl__debug_xegfxaccel_x13); sysctl_register_oid(&sysctl__debug_xegfxaccel_x13_ms); (void)nvX13Ms(); } } }
    { extern struct sysctl_oid sysctl__debug_nvaccel_iop_surf_repeat, sysctl__debug_nvaccel_iop_same_refresh,
          sysctl__debug_nvaccel_iop_copy_overrun, sysctl__debug_nvaccel_iop_copy_cross,
          sysctl__debug_nvaccel_iop_src_changed, sysctl__debug_nvaccel_iop_map_last_us,
          sysctl__debug_nvaccel_iop_map_max_us;
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_surf_repeat);  sysctl_register_oid(&sysctl__debug_nvaccel_iop_same_refresh);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_copy_overrun); sysctl_register_oid(&sysctl__debug_nvaccel_iop_copy_cross);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_src_changed);  sysctl_register_oid(&sysctl__debug_nvaccel_iop_map_last_us);
      sysctl_register_oid(&sysctl__debug_nvaccel_iop_map_max_us); }
    nvXeTraceStart();
#endif
    sysctl_register_oid(&sysctl__debug_nvaccel_heads_published); sysctl_register_oid(&sysctl__debug_nvaccel_heads_registered);
    sysctl_register_oid(&sysctl__debug_nvaccel_heads_piped);
#ifdef NMX_XEGFX
    // M4a: the boot-armed sequence (docs/19-M4A-ACCEL.md)
    sysctl_register_oid(&sysctl__debug_nvaccel_boot);
    sysctl_register_oid(&sysctl__debug_nvaccel_boot_steps);
    sysctl_register_oid(&sysctl__debug_nvaccel_boot_delay_ms);    sysctl_register_oid(&sysctl__debug_nvaccel_boot_head_wait_ms);
    sysctl_register_oid(&sysctl__debug_nvaccel_boot_pipe_wait_ms); sysctl_register_oid(&sysctl__debug_nvaccel_boot_budget_ms);
    // M3d: the adapter present path (docs/20-M3D-ACCEL.md)
    { extern struct sysctl_oid sysctl__debug_nvaccel_present;
      sysctl_register_oid(&sysctl__debug_nvaccel_present); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_present_ok, sysctl__debug_nvaccel_present_fail,
          sysctl__debug_nvaccel_present_busy, sysctl__debug_nvaccel_present_not_ready,
          sysctl__debug_nvaccel_present_badarg, sysctl__debug_nvaccel_present_latch_timeouts,
          sysctl__debug_nvaccel_present_ggtt_writes, sysctl__debug_nvaccel_present_phys_writes,
          sysctl__debug_nvaccel_present_last_us, sysctl__debug_nvaccel_present_max_us;
      sysctl_register_oid(&sysctl__debug_nvaccel_present_ok);           sysctl_register_oid(&sysctl__debug_nvaccel_present_fail);
      sysctl_register_oid(&sysctl__debug_nvaccel_present_busy);         sysctl_register_oid(&sysctl__debug_nvaccel_present_not_ready);
      sysctl_register_oid(&sysctl__debug_nvaccel_present_badarg);       sysctl_register_oid(&sysctl__debug_nvaccel_present_latch_timeouts);
      sysctl_register_oid(&sysctl__debug_nvaccel_present_ggtt_writes);  sysctl_register_oid(&sysctl__debug_nvaccel_present_phys_writes);
      sysctl_register_oid(&sysctl__debug_nvaccel_present_last_us);      sysctl_register_oid(&sysctl__debug_nvaccel_present_max_us); }
    { extern struct sysctl_oid sysctl__debug_nvaccel_vblank_reads, sysctl__debug_nvaccel_vblank_wraps,
          sysctl__debug_nvaccel_scanout_kms_ok, sysctl__debug_nvaccel_scanout_kms_not_ready,
          sysctl__debug_nvaccel_cursor_requests;
      sysctl_register_oid(&sysctl__debug_nvaccel_vblank_reads);         sysctl_register_oid(&sysctl__debug_nvaccel_vblank_wraps);
      sysctl_register_oid(&sysctl__debug_nvaccel_scanout_kms_ok);       sysctl_register_oid(&sysctl__debug_nvaccel_scanout_kms_not_ready);
      sysctl_register_oid(&sysctl__debug_nvaccel_cursor_requests); }
#endif
    gSysctlInstalled = true;
    ALOG("sysctl debug.xegfxaccelfb installed -- `sudo sysctl -w debug.xegfxaccelfb=1` registers the framebuffer");
#endif
}

static inline void nvAccelZero(void *p, unsigned long n)
{ volatile unsigned char *b = (volatile unsigned char *)p; while (n--) *b++ = 0; }

static struct NVRMRmHandles gRmHandles;
static bool                 gRmHandlesValid;

static unsigned nvRmHandlesLogged;

static bool nvAccelRmHandles(struct NVRMRmHandles *out)
{
    if (gRmHandlesValid) { *out = gRmHandles; return true; }
    NVAccel *a = NVAccel::gAccel;
    if (!a) {
        if (nvRmHandlesLogged < 8) { nvRmHandlesLogged++;
            ALOG("nvAccelRmHandles: no NVAccel instance yet -- too early"); }
        return false;
    }
    if (!a->fFB) {
        if (nvRmHandlesLogged < 8) { nvRmHandlesLogged++;
            ALOG("nvAccelRmHandles: no framebuffer has published yet -- will retry"); }
        return false;
    }
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_GPUVA_FN_HANDLES);
    if (!sym) {
        if (nvRmHandlesLogged < 8) { nvRmHandlesLogged++;
            ALOG("nvAccelRmHandles: OSSymbol allocation failed"); }
        return false;
    }
    struct NVRMRmHandles h;
    nvAccelZero(&h, sizeof h);
    h.version = NVRM_GPUVA_ABI_VERSION;
    IOReturn r = a->fFB->callPlatformFunction(sym, false, &h, nullptr, nullptr, nullptr);
    sym->release();
    if (r != kIOReturnSuccess || !h.kapiDevice) {
        if (nvRmHandlesLogged < 8) { nvRmHandlesLogged++;
            ALOG("nvAccelRmHandles: framebuffer gave no kapi device (ret 0x%x, kapiDevice %p)",
                 (unsigned)r, h.kapiDevice); }
        return false;
    }
    gRmHandles = h; gRmHandlesValid = true;
    ALOG("RM handles: kapiDevice %p (hClient/hDevice resolved inside NVRM by name) "
         "*** the accelerator can now build GPU page tables ***", h.kapiDevice);
    *out = h;
    return true;
}

static IOService *nvAccelNVRM()
{
    NVAccel *a = NVAccel::gAccel;
    if (!a) return nullptr;
    if (!a->fNVRM) {
        OSDictionary *m = IOService::serviceMatching("NVRM");
        if (m) a->fNVRM = IOService::waitForMatchingService(m, 100ULL * 1000 * 1000);
    }
    return a->fNVRM;
}

static IOReturn nvAccelGpuVaCall(const char *fn, struct NVRMGpuVaRequest *g)
{
    IOService *nvrm = nvAccelNVRM();
    if (!nvrm) return kIOReturnNotAttached;
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(fn);
    if (!sym) return kIOReturnNoMemory;
    IOReturn r = nvrm->callPlatformFunction(sym, false, g, nullptr, nullptr, nullptr);
    sym->release();
    return r;
}

#define NVRM_SS_KERNEL_ABI 1
#include "../nvrm_surfshare_abi.h"
extern "C" {
void *_ZN13IOSurfaceRoot13lookupSurfaceEjP4task(void *root, unsigned int id, task_t task);
unsigned int _ZNK9IOSurface11getLockSeedEv(const void *surface);
void *_ZN9IOSurface25deviceCacheForAcceleratorEPvjj(void *surface, void *key, unsigned int accelId, unsigned int plane);
void  _ZN20IOSurfaceDeviceCache14setControlFuncEPvPFvS0_PS_jyyE(void *cache, void *ctx,
          void (*fn)(void *key, void *cache, unsigned int op, unsigned long long a, unsigned long long b));
unsigned int _ZNK9IOSurface13getUnlockSeedEv(const void *surface);
unsigned int _ZNK9IOSurface8getWidthEv(const void *surface);
unsigned int _ZNK9IOSurface9getHeightEv(const void *surface);
void *_ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej(void *accel, void *surface, unsigned int plane);
void  _ZN16IOAccelVidMemory4wireEv(void *vidmem);
void  _ZN20IOSurfaceDeviceCache10setCurrentEv(void *cache);
void *_ZNK9IOSurface19getMemoryDescriptorEv(void *surface);
unsigned int _ZNK9IOSurface12getSurfaceIDEv(void *surface);
void  _ZN22IOGraphicsAccelerator29lock_busyEv(void *accel);
void  _ZN22IOGraphicsAccelerator211unlock_busyEv(void *accel);
}
static bool nvFamLock(NVAccel *a, bool tryOnly)
{
    unsigned char *b = (unsigned char *)a;
    IOLock *lk = *(IOLock *volatile *)(b + 0x88);
    if (!lk) return false;
    if (tryOnly) { if (!IOLockTryLock(lk)) return false; }
    else {
        OSIncrementAtomic((volatile SInt32 *)(b + 0x90));
        IOLockLock(lk);
        OSDecrementAtomic((volatile SInt32 *)(b + 0x90));
    }
    _ZN22IOGraphicsAccelerator29lock_busyEv(a);
    a->acceleratorDidLock("", 0);
    return true;
}
static void nvFamUnlock(NVAccel *a)
{
    a->acceleratorWillUnlock("", 0);
    _ZN22IOGraphicsAccelerator211unlock_busyEv(a);
    IOLockUnlock(*(IOLock *volatile *)((unsigned char *)a + 0x88));
}
static unsigned gNVSVLockMiss;
enum { kNVSVPend = 512 };
static unsigned gNVSVPendId[kNVSVPend];
static NVResource *gNVSVPendResource[kNVSVPend];
static IOSimpleLock *gNVSVPendLock;
static bool nvSVPend(unsigned id, int op, NVResource *resource = nullptr)
{
    if (!id) return op == 1 ? false : false;
    if (!gNVSVPendLock) return op == 1 ? false : false;
    bool r = false; int freeSlot = -1;
    IOSimpleLockLock(gNVSVPendLock);
    for (int i = 0; i < kNVSVPend; i++) {
        if (gNVSVPendId[i] == id) {
            r = true;
            if (op == 0) { gNVSVPendId[i] = 0; gNVSVPendResource[i] = nullptr; }
            else if (op == 1) gNVSVPendResource[i] = resource;
            break;
        }
        if (!gNVSVPendId[i] && freeSlot < 0) freeSlot = i;
    }
    if (op == 1 && !r) { if (freeSlot >= 0) { gNVSVPendId[freeSlot] = id; gNVSVPendResource[freeSlot] = resource; r = true; } }
    else if (op == 1) r = true;
    IOSimpleLockUnlock(gNVSVPendLock);
    return r;
}
// A pending mark belongs to the resource that last dirtied the surface. Never
// dereference a device cache during destruction, or clear a newer owner's mark.
static void nvSVForgetResource(NVResource *resource)
{
    if (!resource || !gNVSVPendLock) return;
    IOSimpleLockLock(gNVSVPendLock);
    for (unsigned i = 0; i < kNVSVPend; i++) if (gNVSVPendResource[i] == resource) {
        gNVSVPendId[i] = 0;
        gNVSVPendResource[i] = nullptr;
    }
    IOSimpleLockUnlock(gNVSVPendLock);
}
static void    *gNVSVRoot;
#ifdef NMX_XEGFX
// §36.9 lock watch (native-display docs/36-APPLE-INTEL-DRIVER.md): before WindowServer's own surfaces get a private
// Tile4 copy with Apple's page-off (a CPU lock converts it back to linear), measure how often they are locked for CPU
// access at all.  IOSurface::lockSurface bumps the kernel surface's lock seed on every lock; at each of WindowServer's
// commit marks the seed of the surface it draws is read (at most every 20 ms per surface), and the difference is the
// number of CPU locks since.  64 surfaces, the least recently marked one goes.  debug.xegfxaccel_iop_xe_locks prints
// them.  Read-only: nothing is changed on the surface.
struct NVXeLockEnt { unsigned int id, w, h, lockSeed, unlockSeed; uintptr_t surf; unsigned long long marks, samples, locks,
                     unlocks, firstAbs, lastMarkAbs, lastSampleAbs, lastLockAbs; };
static NVXeLockEnt gXeLock[64];
static IOLock *gXeLockLock;
static unsigned long long gXeLockTotal, gXeLockLookupFail;
static void *nvXeSurfRoot(void)
{
    static uint64_t triedAbs;
    if (gNVSVRoot) return gNVSVRoot;
    const uint64_t now = mach_absolute_time();
    if (triedAbs && nvIopUsBetween(triedAbs, now) < 1000000) return nullptr;
    triedAbs = now;
    OSDictionary *m = IOService::serviceMatching("IOSurfaceRoot");
    if (!m) return nullptr;
    IOService *r = IOService::copyMatchingService(m);   // no waiting on WindowServer's commit thread
    m->release();
    if (r) gNVSVRoot = r;   // kept for the boot, as the surfvram path keeps it
    return gNVSVRoot;
}
static const char gXeLockCountMarker[] __attribute__((used)) = "xegfxaccel-0.1.31 sel14-lockcounts screencap-garble-20261221";
static int nvXeLockCounts(unsigned int id, task_t task, unsigned int *roLocks, unsigned int *rwLocks)
{
    void *root = nvXeSurfRoot();
    if (!root || !id || !task) return 0;
    void *surf = _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, id, task);
    if (!surf) return 0;
    // IOSurface::lockSurface: read-only locks held at +0x228, write locks at +0x22c (macOS 25G241, as nvXePoCurrent)
    const uint32_t ro = *(volatile uint32_t *)((char *)surf + 0x228), rw = *(volatile uint32_t *)((char *)surf + 0x22c);
    ((OSObject *)surf)->release();
    if (ro >= 4096 || rw >= 4096) return 0;   // not the layout we know: say nothing
    *roLocks = ro; *rwLocks = rw;
    return 1;
}
static int nvXeLockSeeds(unsigned int id, task_t task, unsigned int *lockSeed, unsigned int *unlockSeed)
{
    void *root = nvXeSurfRoot();
    if (!root || !id || !task) return 0;
    void *surf = _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, id, task);
    if (!surf) return 0;
    *lockSeed = _ZNK9IOSurface11getLockSeedEv(surf);
    *unlockSeed = _ZNK9IOSurface13getUnlockSeedEv(surf);
    ((OSObject *)surf)->release();
    return 1;
}
// §37.17: selector 11 -- the surface's descriptor to the core for an import by surface (the core retains it)
static IOReturn nvXeSurfTicket(unsigned int id, uint64_t *ticket, uint64_t *size)
{
    void *root = nvXeSurfRoot();
    if (!root || !id) return kIOReturnNotReady;
    void *surf = _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, id, current_task());
    if (!surf) return kIOReturnNotFound;
    IOMemoryDescriptor *md = ((IOSurface *)surf)->getMemoryDescriptor();
    unsigned int t = 0; unsigned long long sz = 0;
    const IOReturn rc = md ? nvAccelResidentCall("xgSurfTicket", md, current_task(), &t, &sz) : kIOReturnNotFound;
    ((OSObject *)surf)->release();
    if (rc != kIOReturnSuccess) return rc;
    *ticket = t; *size = sz;
    return kIOReturnSuccess;
}
static void nvXeLockWatch(unsigned int id)
{
    if (!gXeLockLock) {
        IOLock *l = IOLockAlloc();
        if (!l || !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gXeLockLock)) { if (l) IOLockFree(l); }
        if (!gXeLockLock) return;
    }
    const uint64_t now = mach_absolute_time();
    IOLockLock(gXeLockLock);
    unsigned slot = 64, lru = 0;
    for (unsigned i = 0; i < 64; i++) {
        if (gXeLock[i].id == id) { slot = i; break; }
        if (gXeLock[i].lastMarkAbs < gXeLock[lru].lastMarkAbs) lru = i;
    }
    const bool fresh = slot == 64;
    if (fresh) { slot = lru; bzero(&gXeLock[slot], sizeof gXeLock[slot]); gXeLock[slot].id = id; gXeLock[slot].firstAbs = now; }
    NVXeLockEnt *e = &gXeLock[slot];
    e->marks++; e->lastMarkAbs = now;
    const bool sample = fresh || nvIopUsBetween(e->lastSampleAbs, now) >= 20000;
    IOLockUnlock(gXeLockLock);
    if (!sample) return;
    void *root = nvXeSurfRoot();
    void *surf = root ? _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, id, current_task()) : nullptr;
    if (!surf) { OSIncrementAtomic64((SInt64 *)&gXeLockLookupFail); return; }
    const unsigned int ls = _ZNK9IOSurface11getLockSeedEv(surf), us = _ZNK9IOSurface13getUnlockSeedEv(surf);
    const unsigned int w = _ZNK9IOSurface8getWidthEv(surf), h = _ZNK9IOSurface9getHeightEv(surf);
    IOLockLock(gXeLockLock);
    if (e->id == id) {
        if (e->samples && e->surf == (uintptr_t)surf) {
            const unsigned int dl = ls - e->lockSeed, du = us - e->unlockSeed;
            if (dl) { e->locks += dl; e->lastLockAbs = now; gXeLockTotal += dl; }
            e->unlocks += du;
        } else if (e->samples) {   // the ID now names another surface: start over
            e->marks = 1; e->locks = e->unlocks = 0; e->firstAbs = now; e->lastLockAbs = 0;
        }
        e->surf = (uintptr_t)surf; e->lockSeed = ls; e->unlockSeed = us; e->w = w; e->h = h;
        e->samples++; e->lastSampleAbs = now;
    }
    IOLockUnlock(gXeLockLock);
    ((OSObject *)surf)->release();
}
static int nvXeLockText(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    const size_t cap = 64 * 128 + 256;
    char *b = (char *)IOMalloc(cap);
    if (!b) return ENOMEM;
    size_t n = 0;
    const uint64_t now = mach_absolute_time();
    n += snprintf(b + n, cap - n, "CPU locks seen %llu, lookups failed %llu\n  id     size        marks    locks  unlocks  last lock\n",
                  gXeLockTotal, gXeLockLookupFail);
    if (gXeLockLock) {
        IOLockLock(gXeLockLock);
        for (unsigned i = 0; i < 64 && n < cap - 128; i++) {
            const NVXeLockEnt *e = &gXeLock[i];
            if (!e->id) continue;
            char ago[24];
            if (e->lastLockAbs) snprintf(ago, sizeof ago, "%llds ago", (long long)(nvIopUsBetween(e->lastLockAbs, now) / 1000000));
            else strlcpy(ago, "-", sizeof ago);
            n += snprintf(b + n, cap - n, "%5u %5ux%-5u %9llu %8llu %8llu  %s\n", e->id, e->w, e->h, e->marks, e->locks, e->unlocks, ago);
        }
        IOLockUnlock(gXeLockLock);
    }
    const int err = SYSCTL_OUT(req, b, strlen(b) + 1);
    IOFree(b, cap);
    return err;
}
// §36.12 device cache experiment (docs/36-APPLE-INTEL-DRIVER.md).  An IOSurfaceDeviceCache is IOSurface's record that a
// device holds a copy of the surface; while one is current, IOSurface::lockSurface (every CPU lock, read-only too) calls its
// control function -- op 0 page-off, then op 2 wait -- in the locking thread with the surface lock dropped, and the CPU copy
// is valid again.  The accel ID must not be 0: a CPU lock passes 0 and would count as the cache's own owner.  This is the
// hook a Tile4 private copy needs; selector 4 attaches an observer cache to a test surface to see the calls.
// The key must be an OSObject: IOSurfaceDeviceCache::init meta-casts it to IORegistryEntry and keeps its registry ID (a
// plain address there panicked, 2026-10-31 13:45).  It must not be this accelerator either: the family keys its own
// caches by the accelerator and would take ours for one of its resources.  A cache retains its surface, so a reference
// of ours is dropped as soon as the surface is not ours to watch any more (selector 4 with bit 31).
static IORegistryEntry *gXeDcKey;           // created once; never freed
#define NVXE_DC_ACCEL_ID 0x58474443u        // 'XGDC'
struct NVXeDcRec { unsigned int id; void *cache; };
static NVXeDcRec gXeDcTest[16];
static SInt64 gXeDcOps[11];                 // control calls per op, [10] = ops above 9
static SInt64 gXeDcLogged;
static void nvXeDcControl(void *key, void *cache, unsigned int op, unsigned long long a, unsigned long long b)
{
    OSIncrementAtomic64(&gXeDcOps[op < 10 ? op : 10]);
    const NVXeDcRec *r = cache ? *(NVXeDcRec *const volatile *)((const unsigned char *)cache + 0x20) : nullptr;
    if (OSIncrementAtomic64(&gXeDcLogged) < 64) {
        char nm[32] = { 0 };
        proc_selfname(nm, sizeof nm);
        ALOG("DC: control op %u a 0x%llx b 0x%llx surface %u key %s by %s[%d]", op, a, b, r ? r->id : 0u,
             key && key == gXeDcKey ? "ours" : "OTHER", nm, proc_selfpid());
    }
}
static int nvXeDcTest(unsigned int arg, task_t task, uint64_t *out, unsigned int n)
{
    const unsigned int id = arg & 0x7fffffffu;
    const bool drop = (arg & 0x80000000u) != 0;
    if (!gXeDcKey) {
        IORegistryEntry *k = OSTypeAlloc(IORegistryEntry);
        if (!k || !k->init()) { if (k) k->release(); return 0; }
        if (!OSCompareAndSwapPtr(nullptr, k, (void *volatile *)&gXeDcKey)) k->release();
    }
    void *root = nvXeSurfRoot();
    void *surf = (root && id) ? _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, id, task) : nullptr;
    if (!surf) return 0;
    static IOLock *l;
    if (!l) { IOLock *nl = IOLockAlloc(); if (!nl || !OSCompareAndSwapPtr(nullptr, nl, (void *volatile *)&l)) { if (nl) IOLockFree(nl); } }
    if (!l) { ((OSObject *)surf)->release(); return 0; }
    IOLockLock(l);
    NVXeDcRec *r = nullptr;
    for (unsigned i = 0; i < 16 && !r; i++) if (gXeDcTest[i].id == id) r = &gXeDcTest[i];
    for (unsigned i = 0; i < 16 && !r; i++) if (!gXeDcTest[i].id) r = &gXeDcTest[i];
    if (!r) { r = &gXeDcTest[0]; if (r->cache) ((OSObject *)r->cache)->release(); r->cache = nullptr; r->id = 0; }
    if (drop) {
        if (r->id == id && r->cache) { ((OSObject *)r->cache)->release(); ALOG("DC: observer cache of surface %u released", id); }
        if (r->id == id) { r->cache = nullptr; r->id = 0; }
        IOLockUnlock(l);
        ((OSObject *)surf)->release();
        if (n >= 3) { out[0] = (uint64_t)gXeDcOps[0]; out[1] = (uint64_t)gXeDcOps[2];
                      SInt64 o = 0; for (unsigned i = 0; i < 11; i++) if (i != 0 && i != 2) o += gXeDcOps[i]; out[2] = (uint64_t)o; }
        return 1;
    }
    if (r->id != id || !r->cache) {
        void *c = _ZN9IOSurface25deviceCacheForAcceleratorEPvjj(surf, gXeDcKey, NVXE_DC_ACCEL_ID, 0);   // +1, ours to keep
        if (c) {
            _ZN20IOSurfaceDeviceCache14setControlFuncEPvPFvS0_PS_jyyE(c, r, nvXeDcControl);
            if (r->cache) ((OSObject *)r->cache)->release();
            r->cache = c; r->id = id;
            ALOG("DC: observer cache %p attached to surface %u", c, id);
        }
    }
    if (r->cache) _ZN20IOSurfaceDeviceCache10setCurrentEv(r->cache);
    const bool ok = r->cache != nullptr;
    IOLockUnlock(l);
    ((OSObject *)surf)->release();
    if (n >= 3) { out[0] = (uint64_t)gXeDcOps[0]; out[1] = (uint64_t)gXeDcOps[2];
                  SInt64 o = 0; for (unsigned i = 0; i < 11; i++) if (i != 0 && i != 2) o += gXeDcOps[i]; out[2] = (uint64_t)o; }
    return ok;
}
// §36.12 page-off.  One entry per surface the plugin keeps a private copy of: our device cache on it (retained; the cache
// retains the surface), whether that cache is current (the GPU copy is newer than the pages), and the request/done
// sequence of the plugin's page-off thread.  A CPU lock of the surface calls nvXePoControl op 0 in the locking thread:
// this surface's committed GPU writes are waited for (its marks), a request is queued for the page-off thread, and the
// lock waits for it (300 ms at most; then the pages keep their last linear content -- old, never Tile4).  The flip
// worker does the same before it scans a surface whose copy is current.
struct NVXePo { unsigned int id; void *surf; void *cache; void *client; volatile SInt32 current;
                uint32_t seqReq, seqSent, seqDone; bool okDone; unsigned long long pageoffs, timeouts, flips; uint64_t lastAbs; };
static NVXePo gXePo[64];
static IOLock *gXePoLock;
static uint64_t gXePoServiceAbs;   // the plugin's page-off thread last asked for work
static int gXePoWork;              // event for the page-off thread
static SInt64 gCntPo, gCntPoTimeout, gCntPoNoService, gCntPoFlip, gCntPoAttach, gCntPoDetach, gCntPoUsMax, gCntPoUsSum, gCntPoLocked;
static bool nvXePoInit(void)
{
    if (!gXePoLock) { IOLock *l = IOLockAlloc(); if (!l || !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gXePoLock)) { if (l) IOLockFree(l); } }
    if (!gXeDcKey) {
        IORegistryEntry *k = OSTypeAlloc(IORegistryEntry);
        if (!k || !k->init()) { if (k) k->release(); return false; }
        if (!OSCompareAndSwapPtr(nullptr, k, (void *volatile *)&gXeDcKey)) k->release();
    }
    return gXePoLock && gXeDcKey;
}
static NVXePo *nvXePoFindLocked(unsigned int id)
{
    for (unsigned i = 0; i < 64; i++) if (gXePo[i].id == id) return &gXePo[i];
    return nullptr;
}
// the page-off of entry e for a CPU lock (why "lock") or a scan-out (why "flip"); the caller holds nothing
static void nvXePoPageoff(NVXePo *e, void *cache, const char *why, unsigned int timeoutMs)
{
    IOLockLock(gXePoLock);
    if (e->cache != cache || !cache || !e->current) { IOLockUnlock(gXePoLock); return; }
    e->current = 0;
    const unsigned int id = e->id;
    IOLockUnlock(gXePoLock);
    const uint64_t t0 = mach_absolute_time();
    (void)nvSurfWaitComplete(id);   // the composites already committed on it (X14: up to x13_ms, not 100 ms)
    IOLockLock(gXePoLock);
    if (e->id != id || e->cache != cache) { IOLockUnlock(gXePoLock); return; }
    if (!gXePoServiceAbs || nvIopUsBetween(gXePoServiceAbs, mach_absolute_time()) > 3000000) {
        IOLockUnlock(gXePoLock);
        OSAddAtomic64(1, &gCntPoNoService);
        return;
    }
    const uint32_t seq = ++e->seqReq;
    IOLockWakeup(gXePoLock, &gXePoWork, false);
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    while (e->id == id && (int32_t)(e->seqDone - seq) < 0)
        if (IOLockSleepDeadline(gXePoLock, &e->seqDone, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    const bool done = e->id == id && (int32_t)(e->seqDone - seq) >= 0 && e->okDone;
    if (e->id == id) { if (done) e->pageoffs++; else e->timeouts++; e->lastAbs = mach_absolute_time(); if (*why == 'f') e->flips++; }
    IOLockUnlock(gXePoLock);
    const SInt64 us = nvIopUsBetween(t0, mach_absolute_time());
    if (done) { OSAddAtomic64(1, &gCntPo); OSAddAtomic64(us, &gCntPoUsSum); if (us > gCntPoUsMax) gCntPoUsMax = us; }
    else OSAddAtomic64(1, &gCntPoTimeout);
    if (*why == 'f') OSAddAtomic64(1, &gCntPoFlip);
    const SInt64 n = gCntPo + gCntPoTimeout;
    if (n <= 16 || (n & 1023) == 0) {
        char nm[32] = { 0 };
        proc_selfname(nm, sizeof nm);
        ALOG("page-off: surface %u for a %s by %s %s in %lld us (%lld done, %lld timed out)", id, why, nm,
             done ? "done" : "TIMED OUT", (long long)us, (long long)gCntPo, (long long)gCntPoTimeout);
    }
}
static void nvXePoControl(void *key, void *cache, unsigned int op, unsigned long long, unsigned long long)
{
    if (op != 0 || !cache || key != gXeDcKey) return;   // 2 wait (done in 0), 3 end of sync, 4/5 cache life
    NVXePo *e = *(NVXePo *const volatile *)((const unsigned char *)cache + 0x20);
    if (e < &gXePo[0] || e >= &gXePo[64]) return;
    nvXePoPageoff(e, cache, "lock", 300);
}
// §37.14 (docs/37-RENDER-COMPRESSION.md): CoreDisplay sets each frame's surface on the display plane with
// IOAccelerator's setPlaneIOSurface, which calls IOSurfaceBindAccel(surface, the display pipe's accelerator ID, 0).  In
// the kernel IOSurface::bind_accel -> synchronize_device_caches(ID, 0) leaves the current device cache alone only when
// that cache's accelerator ID (+0x48) and plane (+0x54) are the ones asked for; otherwise it pages it off (and waits) --
// a 17 ms copy back to the pages inside every display transaction (11-03 17:2x sample: 458 ms of 8 s in
// IOSurfaceClientBindAccel), which demoted every compressed scanout image within a second.  So our caches carry this
// accelerator's own ID, as the family's caches do (IOGraphicsAccelerator2::deviceCacheForIOSurface passes the ID it
// keeps at +0x178): binding to the display we drive is no sync, a CPU lock (ID 0) or another device still pages off,
// and the flip pages a frame off itself before it scans its pages (nvXePoBeforeScan).  The ID is read from a cache the
// family made on the same surface for this accelerator (key: the accelerator), else from +0x178 (macOS 25G241).
static unsigned int gXeDcAccelId;
static unsigned int nvXeDcAccelId(void *surf)
{
    if (gXeDcAccelId) return gXeDcAccelId;
    if (!gXeAccelObj || !surf) return NVXE_DC_ACCEL_ID;
    unsigned int fam = 0;
    IOLock *sl = *(IOLock *const *)((const char *)surf + 0x50);   // the surface's lock (deviceCacheForAccelerator takes it)
    if (sl) {
        IOLockLock(sl);
        for (const char *c = *(const char *const *)((const char *)surf + 0x40); c; c = *(const char *const *)(c + 0x30))
            if (*(void *const *)(c + 0x18) == (void *)gXeAccelObj) { fam = *(const uint32_t *)(c + 0x48); break; }
        IOLockUnlock(sl);
    }
    const unsigned int off = *(const uint32_t *)((const char *)gXeAccelObj + 0x178);
    static bool said;
    if (fam) {
        gXeDcAccelId = fam;
        ALOG("page-off: device caches carry the accelerator's IOSurface ID %u (a family cache's; +0x178 holds %u%s)", fam, off,
             fam == off ? "" : " -- DIFFERENT");
        return fam;
    }
    if (!said) { said = true; ALOG("page-off: no family cache on surface yet; device caches carry +0x178's ID %u", off); }
    return off ? off : NVXE_DC_ACCEL_ID;
}
static int nvXePoCurrent(unsigned int id, task_t task, void *client)
{
    if (!nvXePoInit()) return 0;
    void *root = nvXeSurfRoot();
    void *surf = root ? _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, id, task) : nullptr;
    if (!surf) return 0;
    // §37.3 phase 1: a surface someone holds locked (WindowServer locks a screenshot surface before it draws it, and reads
    // it under that lock) must not take a current mark: the lock's page-off already ran, so the plugin copies out now.
    // IOSurface::lockSurface counts the read-only locks held at +0x228 and the write locks at +0x22c (macOS 25G241).
    const uint32_t roLocks = *(volatile uint32_t *)((char *)surf + 0x228), rwLocks = *(volatile uint32_t *)((char *)surf + 0x22c);
    if ((roLocks || rwLocks) && roLocks < 4096 && rwLocks < 4096) {
        IOLockLock(gXePoLock);
        NVXePo *l = nvXePoFindLocked(id);
        if (l && l->surf == surf) l->current = 0;   // the plugin's copy below brings the pages up to date
        IOLockUnlock(gXePoLock);
        const SInt64 n = OSAddAtomic64(1, &gCntPoLocked) + 1;
        if (n <= 8) ALOG("page-off: surface %u is locked (%u read-only, %u write): no current mark, copied out now", id, roLocks, rwLocks);
        ((OSObject *)surf)->release();
        return 0;
    }
    void *stale = nullptr, *cache = nullptr;
    IOLockLock(gXePoLock);
    NVXePo *e = nvXePoFindLocked(id);
    if (e && e->surf != surf) { stale = e->cache; bzero(e, sizeof *e); e = nullptr; }   // the ID names a new surface
    if (!e) {
        for (unsigned i = 0; i < 64 && !e; i++) if (!gXePo[i].id) e = &gXePo[i];
        if (e) {
            void *c = _ZN9IOSurface25deviceCacheForAcceleratorEPvjj(surf, gXeDcKey, nvXeDcAccelId(surf), 0);   // +1, ours (§37.14: the accelerator's ID)
            if (c) {
                bzero(e, sizeof *e);
                e->id = id; e->surf = surf; e->cache = c; e->client = client;
                _ZN20IOSurfaceDeviceCache14setControlFuncEPvPFvS0_PS_jyyE(c, e, nvXePoControl);
                OSAddAtomic64(1, &gCntPoAttach);
            } else e = nullptr;
        }
    }
    if (e) { cache = e->cache; ((OSObject *)cache)->retain(); e->current = 1; }
    IOLockUnlock(gXePoLock);
    if (stale) ((OSObject *)stale)->release();
    if (cache) { _ZN20IOSurfaceDeviceCache10setCurrentEv(cache); ((OSObject *)cache)->release(); }
    // a lock taken between the check above and the mark found no current cache and paged nothing off: take the mark
    // back, the plugin copies out instead
    if (cache && (*(volatile uint32_t *)((char *)surf + 0x228) || *(volatile uint32_t *)((char *)surf + 0x22c))) {
        IOLockLock(gXePoLock);
        NVXePo *l = nvXePoFindLocked(id);
        if (l && l->surf == surf) l->current = 0;
        IOLockUnlock(gXePoLock);
        OSAddAtomic64(1, &gCntPoLocked);
        ((OSObject *)surf)->release();
        return 0;
    }
    ((OSObject *)surf)->release();
    return cache != nullptr;
}
static unsigned long long nvXePoServiceWait(unsigned int timeoutMs)
{
    if (!nvXePoInit()) return 0;
    if (timeoutMs > 2000) timeoutMs = 2000;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    IOLockLock(gXePoLock);
    unsigned long long r = 0;
    for (;;) {
        gXePoServiceAbs = mach_absolute_time();
        for (unsigned i = 0; i < 64 && !r; i++) {
            NVXePo *e = &gXePo[i];
            if (e->id && e->seqSent != e->seqReq) { e->seqSent = e->seqReq; r = ((unsigned long long)e->id << 32) | e->seqReq; }
        }
        if (r) break;
        if (IOLockSleepDeadline(gXePoLock, &gXePoWork, deadline, THREAD_ABORTSAFE) != THREAD_AWAKENED) break;
    }
    gXePoServiceAbs = mach_absolute_time();
    IOLockUnlock(gXePoLock);
    return r;
}
static void nvXePoDone(unsigned int id, unsigned int seq, bool ok)
{
    if (!gXePoLock) return;
    IOLockLock(gXePoLock);
    NVXePo *e = nvXePoFindLocked(id);
    if (e && (int32_t)(seq - e->seqDone) > 0) { e->seqDone = seq; e->okDone = ok; IOLockWakeup(gXePoLock, &e->seqDone, false); }
    IOLockUnlock(gXePoLock);
}
static void nvXePoRelease(NVXePo *e, void **out)
{
    *out = e->cache;
    e->seqDone = e->seqReq; e->okDone = false;
    IOLockWakeup(gXePoLock, &e->seqDone, false);
    bzero(e, sizeof *e);
}
static void nvXePoDetach(unsigned int id, void *client)
{
    if (!gXePoLock || !id) return;
    void *c = nullptr;
    IOLockLock(gXePoLock);
    NVXePo *e = nvXePoFindLocked(id);
    if (e && e->client == client) nvXePoRelease(e, &c);
    IOLockUnlock(gXePoLock);
    if (c) { ((OSObject *)c)->release(); OSAddAtomic64(1, &gCntPoDetach); }
}
static void nvXePoDropClient(void *client)
{
    if (!gXePoLock) return;
    void *cs[64]; unsigned n = 0;
    IOLockLock(gXePoLock);
    for (unsigned i = 0; i < 64; i++) if (gXePo[i].id && gXePo[i].client == client) nvXePoRelease(&gXePo[i], &cs[n++]);
    IOLockUnlock(gXePoLock);
    for (unsigned i = 0; i < n; i++) if (cs[i]) ((OSObject *)cs[i])->release();
    if (n) { OSAddAtomic64(n, &gCntPoDetach); ALOG("page-off: client closed, %u surface copies dropped", n); }
}
// the display is about to read surface id's pages: bring them up to date first if the GPU copy is newer
static void nvXePoBeforeScan(unsigned int id, const char *why)
{
    if (!gXePoLock || !id) return;
    IOLockLock(gXePoLock);
    NVXePo *e = nvXePoFindLocked(id);
    void *c = (e && e->current) ? e->cache : nullptr;
    IOLockUnlock(gXePoLock);
    if (c) nvXePoPageoff(e, c, why, 50);
}
static int nvXePoText(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    const size_t cap = 64 * 96 + 512;
    char *b = (char *)IOMalloc(cap);
    if (!b) return ENOMEM;
    size_t n = snprintf(b, cap, "page-offs %lld (avg %lld us, max %lld us), timed out %lld, no service %lld, for scan-out %lld, "
                        "attached %lld, detached %lld, refused while locked %lld\n  id   current pageoffs timeouts flips\n", gCntPo,
                        gCntPo ? gCntPoUsSum / gCntPo : 0, gCntPoUsMax, gCntPoTimeout, gCntPoNoService, gCntPoFlip, gCntPoAttach, gCntPoDetach, gCntPoLocked);
    if (gXePoLock) {
        IOLockLock(gXePoLock);
        for (unsigned i = 0; i < 64 && n < cap - 96; i++) {
            const NVXePo *e = &gXePo[i];
            if (e->id) n += snprintf(b + n, cap - n, "%5u %7d %8llu %8llu %5llu\n", e->id, (int)e->current, e->pageoffs, e->timeouts, e->flips);
        }
        IOLockUnlock(gXePoLock);
    }
    const int err = SYSCTL_OUT(req, b, strlen(b) + 1);
    IOFree(b, cap);
    return err;
}
SYSCTL_PROC(_debug, OID_AUTO, nvaccel_iop_xe_po, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, nvXePoText, "A",
            "page-off: surfaces whose private GPU copy WindowServer keeps, and the page-offs done for CPU locks and scan-out");
// §37.9: the last 200 deferred frames, oldest first, as microsecond intervals between the steps of each frame, and
// "next": from this frame's signal to the next frame's queueing (WindowServer's turnaround)
static long long nvXeTlUs(uint64_t a, uint64_t b)
{
    if (!a || !b) return -1;
    if (b < a) return -(long long)nvIopUsBetween(b, a);
    return (long long)nvIopUsBetween(a, b);
}
static int nvXeTlText(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    const size_t cap = 200 * 100 + 256;
    char *b = (char *)IOMalloc(cap);
    if (!b) return ENOMEM;
    const uint32_t n = __atomic_load_n(&gXeTlN, __ATOMIC_ACQUIRE);
    const uint32_t cnt = n < 200 ? n : 200;
    size_t o = snprintf(b, cap, "frames %u (us)   gap  queued->pop  pop->mark  mark->arm  arm->latch  latch->sig  sig->next  sid e ok\n", n);
    for (uint32_t k = 0; k < cnt && o < cap - 100; k++) {
        const NVXeTl *r = &gXeTl[(n - cnt + k) % 256], *pr = k ? &gXeTl[(n - cnt + k - 1) % 256] : nullptr,
                     *nx = k + 1 < cnt ? &gXeTl[(n - cnt + k + 1) % 256] : nullptr;
        o += snprintf(b + o, cap - o, "%6lld %8lld %10lld %10lld %10lld %10lld %10lld %5u %u %u\n",
                      pr ? nvXeTlUs(pr->q, r->q) : -1, nvXeTlUs(r->q, r->pop), nvXeTlUs(r->pop, r->mark), nvXeTlUs(r->mark, r->arm),
                      nvXeTlUs(r->arm, r->latch), nvXeTlUs(r->latch, r->sig), nx ? nvXeTlUs(r->sig, nx->q) : -1, r->sid, r->early, r->ok);
    }
    const int err = SYSCTL_OUT(req, b, strlen(b) + 1);
    IOFree(b, cap);
    return err;
}
SYSCTL_PROC(_debug, OID_AUTO, nvaccel_iop_xe_tl, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, nvXeTlText, "A",
            "the last 200 deferred frames: queue gap, worker pickup, composite (mark), arm, latch, signal, turnaround (us)");
SYSCTL_PROC(_debug, OID_AUTO, nvaccel_iop_xe_locks, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, nvXeLockText, "A",
            "WindowServer's surfaces: GPU commit marks and CPU locks seen since each was first drawn");
#endif
static unsigned gNVSVOk, gNVSVRefused;
static inline void nvSVZero(void *p, unsigned long n) { volatile unsigned char *b = (volatile unsigned char *)p; while (n--) *b++ = 0; }

static unsigned gNVSVDirty, gNVSVDirtyRefused, gNVSVPageoff, gNVSVPageoffFail;
// sysctl debug.xegfxaccel_svdiag=N logs the next N surface dirty marks and page-offs (surface, result, path); 0 = off
static int gSVDiag;
SYSCTL_INT(_debug, OID_AUTO, nvaccel_svdiag, CTLFLAG_RW | CTLFLAG_LOCKED, &gSVDiag, 0, "log the next N surface dirty marks and page-offs");
static bool nvSVDiag() { return gSVDiag > 0 && OSDecrementAtomic(&gSVDiag) > 0; }
static unsigned nvAccelSurfDirty(void *cache, NVResource *res, unsigned plane)
{
    volatile unsigned char *r = (volatile unsigned char *)res;
    unsigned char type = r[0x14];
    unsigned int fl = *(volatile unsigned int *)(r + 0xc);
    volatile unsigned short *valid = *(unsigned short *volatile *)(r + 0x30);
    if (type != 0xc0 || (fl & 0x8000) || !valid || plane > 15) return NVRM_SS_NO_CACHE;
    if (!gNVSVPendLock) gNVSVPendLock = IOSimpleLockAlloc();
    if (!nvSVPend(_ZNK9IOSurface12getSurfaceIDEv(*(void *volatile *)((unsigned char *)cache + 0x10)), 1, res)) return NVRM_SS_NO_CACHE;
    _ZN20IOSurfaceDeviceCache10setCurrentEv(cache);
    valid[6] |= (unsigned short)(1u << plane);
    valid[0] &= (unsigned short)~(1u << plane);
    { NVVidMemory *vm = nvres_vidmem(res); res->fPluginWroteCookie = vm ? vm->fAllocationCookie : 0; }
    return 0;
}
// The caller holds the accelerator family lock. The plugin can still write a
// retained allocation after the family unwires it; make that same backing active
// before marking the GPU copy current. Never allocate fresh memory for this case.
static bool nvAccelRestoreParkedForDirty(NVResource *res, NVVidMemory *vm, unsigned plane)
{
    if (!res || !vm || vm->fRmHandle || !vm->fParkHandle) return true;
    const volatile unsigned char *r = (const volatile unsigned char *)res;
    const unsigned flags = *(const volatile unsigned *)(r + 0xc);
    const volatile unsigned short *valid = *(unsigned short *volatile const *)(r + 0x30);
    const unsigned long long want = *(const volatile unsigned long long *)((const unsigned char *)vm + 0x40);
    if (vm->fScanout || r[0x14] != 0xc0 || (flags & 0x8000) || !valid || plane > 15 ||
        !want || vm->fParkBytes < want || !vm->fParkPhys || !vm->fParkKva)
        return true;  // Preserve the original refusal and CPU-copy fallback.
    void *const handle = vm->fParkHandle;
    void *const mapping = vm->fParkKva;
    const unsigned long long bytes = vm->fParkBytes, phys = vm->fParkPhys, cookie = vm->fParkCookie;
    // IOAccelVidMemory::wire calls allocPhysical and updates family accounting;
    // it does not page CPU pixels in. The size check above selects allocPhysical's
    // retained-allocation branch, which moves the existing backing without copying.
    _ZN16IOAccelVidMemory4wireEv(vm);
    return vm->fRmHandle == handle && vm->fKva == mapping && vm->fPhys == phys &&
        vm->fBytes == bytes && vm->fAllocationCookie == cookie && !vm->fParkHandle;
}
// The marks arrive through NVK's surface escape (NVRM_ESC_SURF_DIRTY with plane NVRM_SS_PLANE_GPU_MARK | pending): the
// WindowServer sandbox denies sysctl writes. Only WindowServer's own marks are taken, so no other process can hold a swap.
static unsigned nvSurfGpuEscape(const struct NVRMSurfShareEsc *p)
{
    if (!gSurfGpuOn) return NVRM_SS_OFF;
    char nm[32] = { 0 };
    proc_selfname(nm, sizeof nm);
    if (strcmp(nm, "WindowServer")) return NVRM_SS_OFF;
    if (p->surfaceID) nvSurfMark(p->surfaceID, (p->plane & 1u) != 0);
    return 0;
}
static IOReturn nvAccelSurfVram(struct NVRMSurfShareEsc *p, task_t task, unsigned cmd)
{
    if (p->version == NVRM_SURFSHARE_VERSION && cmd == NVRM_ESC_SURF_DIRTY && (p->plane & NVRM_SS_PLANE_GPU_MARK)) {
        p->hSrcClient = p->hSrcMemory = 0;
        p->status = nvSurfGpuEscape(p);
        return kIOReturnSuccess;
    }
    p->hSrcClient = p->hSrcMemory = 0;
    if (p->version != NVRM_SURFSHARE_VERSION) { p->status = NVRM_SS_BAD_VERSION; return kIOReturnSuccess; }
    // The plugin re-marks a surface after its last GPU write on the thread that releases the pending marks. A page-off
    // waiting for one of those marks holds the accelerator lock, so that re-mark must not wait for the lock: it is
    // dropped instead, and the mark taken at commit stands.
    const bool tryOnly = cmd == NVRM_ESC_SURF_DIRTY && (p->plane & NVRM_SS_PLANE_TRYLOCK);
    p->plane &= ~(NVRM_SS_PLANE_TRYLOCK | NVRM_SS_PLANE_GPU_MARK);
    // plane is a full uint32 from the caller and reaches IOGraphicsAccelerator2::deviceCacheForIOSurface
    // below. The plane > 15 refusals further down run after that call, and only on the dirty path.
    if (p->plane > 15) { p->status = NVRM_SS_NO_CACHE; return kIOReturnSuccess; }
    NVAccel *a = NVAccel::gAccel;
    struct NVRMRmHandles h; nvSVZero(&h, sizeof h);
    if (!task || !a || !nvAccelRmHandles(&h)) { p->status = NVRM_SS_OFF; return kIOReturnSuccess; }
    if (!gNVSVRoot) {
        OSDictionary *m = IOService::serviceMatching("IOSurfaceRoot");
        if (m) { gNVSVRoot = IOService::waitForMatchingService(m, 5ULL * 1000 * 1000 * 1000); m->release(); }
        if (!gNVSVRoot) { p->status = NVRM_SS_OFF; return kIOReturnSuccess; }
    }
    void *surf = _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(gNVSVRoot, p->surfaceID, task);
    if (!surf) { p->status = NVRM_SS_NO_SURFACE; gNVSVRefused++; return kIOReturnSuccess; }
    if (!nvFamLock(a, tryOnly)) { ((OSObject *)surf)->release(); p->status = tryOnly ? NVRM_SS_BUSY : NVRM_SS_OFF; return kIOReturnSuccess; }
    void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)a, surf, p->plane);
    OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
    NVResource *res = OSDynamicCast(NVResource, ctx);
    NVVidMemory *vm = res ? nvres_vidmem(res) : nullptr;
    if (cmd == NVRM_ESC_SURF_DIRTY) {
        const bool sameBacking = nvAccelRestoreParkedForDirty(res, vm, p->plane);
        p->status = (sameBacking && cache && res && vm && vm->fRmHandle)
            ? nvAccelSurfDirty(cache, res, p->plane) : NVRM_SS_NO_CACHE;
        if (p->status == 0) gNVSVDirty++; else gNVSVDirtyRefused++;
        if (nvSVDiag()) ALOG("SVDIAG dirty surface %u plane %u -> %#x (cache %d res %d vm %d)", p->surfaceID, p->plane, p->status,
                             cache ? 1 : 0, res ? 1 : 0, (vm && vm->fRmHandle) ? 1 : 0);
        if (gNVSVDirty + gNVSVDirtyRefused <= 6 || ((gNVSVDirty + gNVSVDirtyRefused) & 4095) == 0)
            ALOG("surfvram dirty: surface %u plane %u type 0x%x -> %#x (dirty %u, refused %u)", p->surfaceID, p->plane,
                 res ? (unsigned)((volatile unsigned char *)res)[0x14] : 0u, p->status, gNVSVDirty, gNVSVDirtyRefused);
        if (cache) ((OSObject *)cache)->release();
        nvFamUnlock(a);
        ((OSObject *)surf)->release();
        return kIOReturnSuccess;
    }
    if (vm && !vm->fRmHandle && !vm->fScanout) _ZN16IOAccelVidMemory4wireEv(vm);
    if (!cache || !res) p->status = NVRM_SS_NO_CACHE;
    else if (!vm || !vm->fRmHandle || !vm->fBytes) p->status = NVRM_SS_NO_VRAM;
    else if (p->size > vm->fBytes) p->status = NVRM_SS_TOO_SMALL;
    else {
        struct NVRMSurfShareRm g; nvSVZero(&g, sizeof g);
        g.version = NVRM_SS_RM_VERSION; g.op = NVRM_SS_RM_SHARE_KAPI;
        g.kapiDevice = h.kapiDevice; g.kapiMemory = vm->fRmHandle; g.target = p->hClient; g.status = NVRM_SS_OFF;
        IOService *nvrm = nvAccelNVRM();
        const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_SS_FN_RM);
        if (nvrm && sym && nvrm->callPlatformFunction(sym, false, &g, nullptr, nullptr, nullptr) == kIOReturnSuccess) {}
        if (sym) sym->release();
        p->status = g.status; p->hSrcClient = g.hClient; p->hSrcMemory = g.hObject; p->size = vm->fBytes;
    }
    if (p->status == 0) gNVSVOk++; else gNVSVRefused++;
    if (gNVSVOk + gNVSVRefused <= 8 || ((gNVSVOk + gNVSVRefused) & 1023) == 0)
        ALOG("surfvram: surface %u plane %u -> cache %p res %p vidmem %p (%llu B) -> client %#x mem %#x status %#x (ok %u, refused %u)",
             p->surfaceID, p->plane, cache, res, vm, vm ? vm->fBytes : 0ull, p->hSrcClient, p->hSrcMemory, p->status, gNVSVOk, gNVSVRefused);
    if (cache) ((OSObject *)cache)->release();
    nvFamUnlock(a);
    ((OSObject *)surf)->release();
    return kIOReturnSuccess;
}

#include <mach/mach_time.h>
static IOLock *volatile gNVSVStageLock;
static IOBufferMemoryDescriptor *gNVSVStageBuf;
static unsigned gNVSVStaged, gNVSVStageNoBuf, gNVSVStageBackoff;
static IOLock *nvSVStageLock(void)
{
    if (!gNVSVStageLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gNVSVStageLock)) IOLockFree(l);
    }
    return gNVSVStageLock;
}
static IOBufferMemoryDescriptor *nvSVStage(unsigned long long len)
{
    if (gNVSVStageBuf && gNVSVStageBuf->getLength() >= len) return gNVSVStageBuf;
    if (len > (64ull << 20) || gNVSVStageBackoff) { if (gNVSVStageBackoff) gNVSVStageBackoff--; return nullptr; }
    const unsigned long long want = (len + 0xFFFFFull) & ~0xFFFFFull;
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                                      (vm_size_t)want, PAGE_SIZE);
    if (b && b->prepare() != kIOReturnSuccess) { b->release(); b = nullptr; }
    if (!b) {
        gNVSVStageNoBuf++; gNVSVStageBackoff = 1024;
        ALOG("surfvram pageoff: no %llu B physically contiguous staging buffer (miss %u) -- per-page copies for the next 1024", want, gNVSVStageNoBuf);
        return nullptr;
    }
    if (gNVSVStageBuf) { gNVSVStageBuf->complete(); gNVSVStageBuf->release(); }
    gNVSVStageBuf = b;
    ALOG("surfvram pageoff: staging buffer %llu B, physically contiguous", want);
    return b;
}

void NVResource::pageoff(IOAccelEvent *ev, bool a1, bool *out, unsigned long long a3)
{
    volatile unsigned char *r = (volatile unsigned char *)this;
    void *cache = *(void *volatile *)(r + 0xe0);
    NVVidMemory *vm = nvres_vidmem(this);
    struct NVRMRmHandles h; nvSVZero(&h, sizeof h);
    void *surf = (r[0x14] == 0xc0 && cache) ? *(void *volatile *)((unsigned char *)cache + 0x10) : nullptr;
    if (nvSVDiag()) {
        volatile unsigned short *vd = *(unsigned short *volatile *)(r + 0x30);
        ALOG("SVDIAG pageoff surface %u type 0x%x vm %d rm %d scanout %d valid0 %#x valid6 %#x", surf ? _ZNK9IOSurface12getSurfaceIDEv(surf) : 0u,
             (unsigned)r[0x14], vm ? 1 : 0, (vm && vm->fRmHandle) ? 1 : 0, vm ? (int)vm->fScanout : -1, vd ? vd[0] : 0xffff, vd ? vd[6] : 0xffff);
    }
    if (!surf || !vm || !vm->fRmHandle || vm->fScanout || !vm->fBytes || !nvAccelRmHandles(&h)) {
        IOAccelResource2::pageoff(ev, a1, out, a3);
        return;
    }
    // a CPU lock that arrives while WindowServer's GPU is still writing this surface waits for that write first, as a
    // normal IOSurfaceLock does on Apple's drivers (the commit marked it pending; see nvmtl_ws_mark_pending)
    nvSurfWaitComplete(_ZNK9IOSurface12getSurfaceIDEv(surf));   // X14: up to x13_ms, not 100 ms
    IOMemoryDescriptor *md = (IOMemoryDescriptor *)_ZNK9IOSurface19getMemoryDescriptorEv(surf);
    if (!md || md->prepare(kIODirectionNone) != kIOReturnSuccess) {
        gNVSVPageoffFail++;
        ALOG("surfvram pageoff: res %p surface pages could not be wired (md %p) -- family pageoff instead", this, md);
        IOAccelResource2::pageoff(ev, a1, out, a3);
        return;
    }
    bool mayUnwire = true;
    unsigned long long len = md->getLength();
    if (len > vm->fBytes) len = vm->fBytes;
    unsigned long long pages = (len + 4095) >> 12;
    bool ok = false; unsigned st = NVRM_SS_OFF; unsigned long long usec = 0, cpuUs = 0;
    bool staged = false;
    if (IOLock *lk = nvSVStageLock()) {
        IOLockLock(lk);
        IOBufferMemoryDescriptor *sb = nvSVStage(len);
        IOByteCount sl = 0;
        addr64_t sp = sb ? sb->getPhysicalSegment(0, &sl, kIOMemoryMapperNone) : 0;
        unsigned long long *spa = (sp && sl >= len && pages) ? (unsigned long long *)IOMalloc(pages * sizeof *spa) : nullptr;
        if (spa) {
            for (unsigned long long k = 0; k < pages; k++) spa[k] = sp + k * 4096;
            struct NVRMSurfPageoff q; nvSVZero(&q, sizeof q);
            q.version = NVRM_SS_RM_VERSION; q.status = NVRM_SS_OFF; q.kapiDevice = h.kapiDevice; q.kapiMemory = vm->fRmHandle;
            q.pages = spa; q.pageCount = pages; q.length = len;
            IOService *nvrm = nvAccelNVRM();
            const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_SS_FN_PAGEOFF);
            if (nvrm && sym) nvrm->callPlatformFunction(sym, false, &q, nullptr, nullptr, nullptr);
            if (sym) sym->release();
            st = q.status; usec = q.usec;
            if (st == 0) {
                const uint64_t t0 = mach_absolute_time();
                const IOByteCount w = md->writeBytes(0, sb->getBytesNoCopy(), (IOByteCount)len);
                cpuUs = (mach_absolute_time() - t0) / 1000;
                ok = (w == (IOByteCount)len);
                if (!ok) st = NVRM_SS_TOO_SMALL;
                else gNVSVStaged++;
            } else if (st == 0x65u) {
                ALOG("surfvram pageoff: CE copy TIMED OUT into the staging buffer -- abandoning it (%llu B)", (unsigned long long)sb->getLength());
                gNVSVStageBuf = nullptr;
            }
            staged = true;
            IOFree(spa, pages * sizeof *spa);
        }
        IOLockUnlock(lk);
    }
    unsigned long long *pa = (!staged && pages) ? (unsigned long long *)IOMalloc(pages * sizeof *pa) : nullptr;
    if (pa) {
        unsigned long long i = 0;
        for (IOByteCount off = 0; i < pages; ) {
            IOByteCount seglen = 0;
            addr64_t phys = md->getPhysicalSegment(off, &seglen, kIOMemoryMapperNone);
            if (!phys || !seglen) break;
            for (IOByteCount k = 0; k < seglen && i < pages; k += 4096, off += 4096) pa[i++] = phys + k;
        }
        if (i == pages) {
            struct NVRMSurfPageoff q; nvSVZero(&q, sizeof q);
            q.version = NVRM_SS_RM_VERSION; q.status = NVRM_SS_OFF; q.kapiDevice = h.kapiDevice; q.kapiMemory = vm->fRmHandle;
            q.pages = pa; q.pageCount = pages; q.length = len;
            IOService *nvrm = nvAccelNVRM();
            const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_SS_FN_PAGEOFF);
            if (nvrm && sym) nvrm->callPlatformFunction(sym, false, &q, nullptr, nullptr, nullptr);
            if (sym) sym->release();
            st = q.status; usec = q.usec; ok = st == 0;
            if (st == 0x65u) mayUnwire = false;
        }
        IOFree(pa, pages * sizeof *pa);
    }
    if (mayUnwire) md->complete(kIODirectionNone);
    else ALOG("surfvram pageoff: res %p CE copy TIMED OUT -- surface pages stay wired (%llu B)", this, len);
    if (ok) {
        nvSVPend(_ZNK9IOSurface12getSurfaceIDEv(surf), 0);
        volatile unsigned short *valid = *(unsigned short *volatile *)(r + 0x30);
        if (valid) valid[0] |= 1;
        gNVSVPageoff++;
    } else gNVSVPageoffFail++;
    if (out) *out = ok;
    if (gNVSVPageoff + gNVSVPageoffFail <= 8 || ((gNVSVPageoff + gNVSVPageoffFail) & 1023) == 0)
        ALOG("surfvram pageoff: res %p %llu B on the copy engine -> %#x in %llu us%s + cpu %llu us (ok %u, failed %u, staged %u)",
             this, len, st, usec, staged ? " (staged)" : " (per page)", cpuUs, gNVSVPageoff, gNVSVPageoffFail, gNVSVStaged);
}

static IOSurface *gIopFlipFront[kNvMaxFB], *gIopFlipPrev[kNvMaxFB];
static bool gIopFlipped[kNvMaxFB];
static unsigned gIopFlipLogs;
static bool nvAccelIopFlipNo(int why) { OSAddAtomic64(1, &gCntIopFlipNo[why & 7]); return false; }
struct NVIopFlipCache { IOSurface *s; NVResource *res; NVVidMemory *vm; void *kmem; unsigned long long bytes; unsigned long long use; };
static NVIopFlipCache gIopFlipCache[8];
static IOSimpleLock *gIopFlipCacheLock;
static unsigned long long gIopFlipCacheTick;
static bool nvAccelIopCacheGet(IOSurface *s, NVResource **res, NVVidMemory **vm, void **kmem, unsigned long long *bytes)
{
    if (!gIopFlipCacheLock) return false;
    bool hit = false;
    IOSimpleLockLock(gIopFlipCacheLock);
    for (unsigned i = 0; i < 8; i++) if (gIopFlipCache[i].s == s) {
        NVVidMemory *v = gIopFlipCache[i].vm;
        if (v && v->fRmHandle == gIopFlipCache[i].kmem && v->fBytes == gIopFlipCache[i].bytes) {
            *res = gIopFlipCache[i].res; *vm = v; *kmem = gIopFlipCache[i].kmem; *bytes = gIopFlipCache[i].bytes;
            gIopFlipCache[i].use = ++gIopFlipCacheTick; hit = true;
        }
        break;
    }
    IOSimpleLockUnlock(gIopFlipCacheLock);
    return hit;
}
static void nvAccelIopCachePut(IOSurface *s, NVResource *res, NVVidMemory *vm, void *kmem, unsigned long long bytes)
{
    if (!gIopFlipCacheLock) { IOSimpleLock *l = IOSimpleLockAlloc(); if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gIopFlipCacheLock)) IOSimpleLockFree(l); }
    if (!gIopFlipCacheLock) return;
    IOSurface *drop = nullptr;
    ((OSObject *)s)->retain();
    IOSimpleLockLock(gIopFlipCacheLock);
    unsigned k = 0;
    for (unsigned i = 0; i < 8; i++) {
        if (gIopFlipCache[i].s == s) { k = i; break; }
        if (!gIopFlipCache[i].s) { k = i; break; }
        if (gIopFlipCache[i].use < gIopFlipCache[k].use) k = i;
    }
    drop = gIopFlipCache[k].s;
    gIopFlipCache[k].s = s; gIopFlipCache[k].res = res; gIopFlipCache[k].vm = vm; gIopFlipCache[k].kmem = kmem;
    gIopFlipCache[k].bytes = bytes; gIopFlipCache[k].use = ++gIopFlipCacheTick;
    IOSimpleLockUnlock(gIopFlipCacheLock);
    if (drop) ((OSObject *)drop)->release();
}
extern "C" {
void _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(void *pipe, void *arg);
struct thread_call *thread_call_allocate(void (*func)(void *, void *), void *param0);
int thread_call_enter(struct thread_call *call);
}
// next/nextF: one frame WindowServer presented while the previous flip was still in flight past the bound, taken by
// the worker as soon as that flip lands (guarded by gIopAsLock, like busy's clearing).
struct NVIopAsync { void *pipe; IOService *fb; IOSurface *s; struct NVRMFlipRequest f; volatile SInt32 busy; struct thread_call *call;
                    IOSurface *next; struct NVRMFlipRequest nextF; };
static NVIopAsync gIopAs[kNvMaxFB];
static SInt32 gIopAsyncRefuseRun;
// WindowServer's next present waits here while the previous asynchronous flip is still on its way to the panel. It
// waited in IOSleep(1) steps, each overshooting by a millisecond or more - a large slice of a 6.9 ms frame at 144 Hz,
// where the desktop then ran near half the panel rate. The flip's worker wakes the waiter when it finishes; the busy
// flag is still re-read at least every 250 us. The bound is one refresh period and a quarter, published by the
// framebuffer from its mode (NVRMFlipWaitUs): a flip in flight lands at the next vblank, so a wait past that only
// holds WindowServer's thread; the frame is dropped instead and the next one follows the flip.
static IOLock *gIopAsLock;
static uint64_t nvAccelFlipWaitUs(IOService *fb)
{
    // A retained copy: a mode switch republishes the property, which releases the number getProperty would return.
    OSObject *o = fb ? fb->copyProperty("NVRMFlipWaitUs") : nullptr;
    OSNumber *n = OSDynamicCast(OSNumber, o);
    const uint64_t us = n ? n->unsigned64BitValue() : 0;
    if (o) o->release();
    return us ? us : 50000;   // before the framebuffer has a mode, the old 50 ms
}
// What the framebuffer's answer to a flip means for the frame: on the panel, kept (busy: the flip before it is still
// landing, the next present follows it), or refused (copied, and three in a row turn the asynchronous swap off).
enum { kNvFlipShown = 0, kNvFlipKept = 1, kNvFlipRefused = 2 };
static int nvAccelFlipOutcome(IOReturn rr)
{
    return rr == kIOReturnSuccess ? kNvFlipShown : rr == kIOReturnBusy ? kNvFlipKept : kNvFlipRefused;
}
static bool nvAccelIopAsyncBusy(const void *pipe)
{
    for (unsigned h = 0; h < kNvMaxFB; h++)
        if (gIopAs[h].pipe == pipe && __atomic_load_n(&gIopAs[h].busy, __ATOMIC_ACQUIRE)) return true;
    return false;
}
static void nvAccelIopAsyncRun(void *p0, void *)
{
    NVIopAsync *e = (NVIopAsync *)p0;
    const unsigned head = (unsigned)(e - gIopAs);
    IOSurface *s = e->s; e->s = nullptr;
  again:
    nvSurfWaitReady(s->getSurfaceID());   // WindowServer did not wait for this composite; the flip does, off its thread
    const OSSymbol *sym = OSSymbol::withCStringNoCopy("nvFlipToSurfacePure");
    IOReturn rr = sym ? e->fb->callPlatformFunction(sym, false, &e->f, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
    if (sym) sym->release();
    const int outcome = nvAccelFlipOutcome(rr);
    if (outcome == kNvFlipShown) {
        gIopAsyncRefuseRun = 0;
        if (gIopFlipPrev[head]) ((OSObject *)gIopFlipPrev[head])->release();
        gIopFlipPrev[head] = gIopFlipFront[head]; gIopFlipFront[head] = s; gIopFlipped[head] = true;
        const SInt64 n = OSAddAtomic64(1, &gCntIopFlip); OSAddAtomic64(1, &gCntIopAsync);
        if (n < 4 || n == 600 || (n & 0xffff) == 0)
            ALOG("iop: ASYNC swap #%lld head %u: surface 0x%x %ux%u pitch %u scanned out of its own VRAM (flipResult %d)",
                 (long long)n + 1, head, s->getSurfaceID(), e->f.width, e->f.height, e->f.pitch, e->f.flipResult);
    } else if (outcome == kNvFlipKept) {
        OSAddAtomic64(1, &gCntIopLate);
        ((OSObject *)s)->release();
    } else {
        OSAddAtomic64(1, &gCntIopAsyncRefused); OSAddAtomic64(1, &gCntIopFlipNo[7]);
        if (gIopFlipLogs < 8) { gIopFlipLogs++; ALOG("iop: async flip REFUSED (0x%x, flipResult %d) head %u -- that frame is not on the panel",
                                                     (unsigned)rr, e->f.flipResult, head); }
        if (++gIopAsyncRefuseRun >= 3 && gIopAsync) {
            gIopAsync = 0;
            ALOG("iop: b89k 3 async refusals in a row -- debug.xegfxaccel_iop_async=0 (synchronous flip, which copies on refusal)");
        }
        ((OSObject *)s)->release();
    }
    // A frame queued behind this flip follows it at once; otherwise the worker is free and the waiter is woken.
    IOSurface *queued = nullptr;
    if (gIopAsLock) {
        IOLockLock(gIopAsLock);
        queued = e->next; e->next = nullptr;
        if (queued) { for (unsigned i = 0; i < sizeof e->f; i++) ((volatile unsigned char *)&e->f)[i] = ((const volatile unsigned char *)&e->nextF)[i]; }
        else { __atomic_store_n(&e->busy, 0, __ATOMIC_RELEASE); IOLockWakeup(gIopAsLock, (event_t)&e->busy, false); }
        IOLockUnlock(gIopAsLock);
    } else {
        __atomic_store_n(&e->busy, 0, __ATOMIC_RELEASE);
    }
    _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(e->pipe, nullptr);
    if (queued) { s = queued; goto again; }
}
static bool nvAccelIopAsyncStart(void *pipe, IOService *fb, unsigned head, IOSurface *s, const struct NVRMFlipRequest *f)
{
    NVIopAsync *e = &gIopAs[head];
    if (!gIopAsLock) { IOLock *l = IOLockAlloc(); if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gIopAsLock)) IOLockFree(l); }
    if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE)) {
        uint64_t end = 0; clock_interval_to_deadline((uint32_t)nvAccelFlipWaitUs(fb), kMicrosecondScale, &end);
        while (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE) && mach_absolute_time() < end) {
            if (!gIopAsLock) { IOSleep(1); continue; }
            uint64_t next = 0; clock_interval_to_deadline(250, kMicrosecondScale, &next);
            if (next > end) next = end;
            IOLockLock(gIopAsLock);
            if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE))
                IOLockSleepDeadline(gIopAsLock, (event_t)&e->busy, next, THREAD_UNINT);
            IOLockUnlock(gIopAsLock);
        }
    }
    if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE) && gIopAsLock) {
        // Still in flight past the bound: this frame is queued for the worker instead of holding WindowServer any
        // longer, replacing an older queued frame (that one is the dropped frame the counter names).
        IOLockLock(gIopAsLock);
        if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE) && e->pipe == pipe && e->fb == fb) {
            IOSurface *old = e->next;
            ((OSObject *)s)->retain();
            e->next = s;
            for (unsigned i = 0; i < sizeof *f; i++) ((volatile unsigned char *)&e->nextF)[i] = ((const unsigned char *)f)[i];
            IOLockUnlock(gIopAsLock);
            if (old) { OSAddAtomic64(1, &gCntIopAsyncDrop); ((OSObject *)old)->release(); }
            return true;
        }
        IOLockUnlock(gIopAsLock);
    }
    if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE)) {
        OSAddAtomic64(1, &gCntIopAsyncDrop);
        return true;
    }
    if (!e->call) e->call = thread_call_allocate(nvAccelIopAsyncRun, e);
    if (!e->call) return false;
    ((OSObject *)s)->retain();
    e->pipe = pipe; e->fb = fb; e->s = s;
    for (unsigned i = 0; i < sizeof *f; i++) ((volatile unsigned char *)&e->f)[i] = ((const unsigned char *)f)[i];
    __atomic_store_n(&e->busy, 1, __ATOMIC_RELEASE);
    thread_call_enter(e->call);
    return true;
}
static bool nvAccelIopFlip(IOService *fb, unsigned head, IOSurface *s, void *pipe)
{
    if (!gIopFlip || !fb || !s || head >= kNvMaxFB) return false;
    // zero-copy scan-out is an NVIDIA display-engine flip; another vendor's panel (NMIntelFB) always takes the copy
    if (!fb->metaCast("NVRMNVDAFramebuffer")) return false;
    NVAccel *a = NVAccel::gAccel;
    if (!a) return nvAccelIopFlipNo(1);
    if (s->getPixelFormat() != 0x42475241u) return nvAccelIopFlipNo(2);
    NVResource *res = nullptr; NVVidMemory *vm = nullptr; void *kmem = nullptr; unsigned long long bytes = 0;
    if (nvAccelIopCacheGet(s, &res, &vm, &kmem, &bytes)) {
        OSAddAtomic64(1, &gCntIopFlipHit);
    } else {
        if (!nvFamLock(a, true)) return nvAccelIopFlipNo(3);
        void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)a, (void *)s, 0);
        OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
        res = OSDynamicCast(NVResource, ctx);
        vm = res ? nvres_vidmem(res) : nullptr;
        kmem = (vm && vm->fRmHandle && vm->fBytes && !vm->fScanout) ? vm->fRmHandle : nullptr;
        bytes = vm ? vm->fBytes : 0;
        if (cache) ((OSObject *)cache)->release();
        nvFamUnlock(a);
        OSAddAtomic64(1, &gCntIopFlipMiss);
        if (kmem) nvAccelIopCachePut(s, res, vm, kmem, bytes);
    }
    volatile unsigned short *valid = res ? *(unsigned short *volatile *)((volatile unsigned char *)res + 0x30) : nullptr;
    const bool vramNewest = valid && (valid[6] & 1u);
    if (!kmem) return nvAccelIopFlipNo(4);
    if (!vramNewest) return nvAccelIopFlipNo(5);
    // Checked against the allocation this flip submits (vm, resolved above and cached), not re-resolved from the
    // resource: this runs outside the family lock, and the record must describe the VRAM that is about to be scanned.
    if (!nvAccelIopVramFlippable(vramNewest, nvAccelPluginWrote(res->fPluginWroteCookie, vm->fAllocationCookie))) {
        const SInt64 n = OSAddAtomic64(1, &gCntIopUnwritten);
        if (n < 4 || (n & 0xfff) == 0)
            ALOG("iop: surface 0x%x: VRAM marked newest but the plugin never wrote it -- copying its system memory instead of flipping (%lld so far)",
                 s->getSurfaceID(), (long long)n + 1);
        return false;
    }
    const unsigned long long W = s->getWidth(), H = s->getHeight(), P = s->getBytesPerRow();
    if (!W || !H || P < 4 * W || H * P > bytes) return nvAccelIopFlipNo(6);
    struct NVRMFlipRequest f; nvSVZero(&f, sizeof f);
    f.version = NVRM_FLIP_ABI_VERSION; f.kapiMemory = kmem; f.allocationCookie = vm->fAllocationCookie; f.width = (unsigned)W; f.height = (unsigned)H; f.pitch = (unsigned)P;
    if (gIopAsync && pipe) return nvAccelIopAsyncStart(pipe, fb, head, s, &f);
    nvSurfWaitReady(s->getSurfaceID());
    const OSSymbol *sym = OSSymbol::withCStringNoCopy("nvFlipToSurfacePure");
    IOReturn rr = sym ? fb->callPlatformFunction(sym, false, &f, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
    if (sym) sym->release();
    if (nvAccelFlipOutcome(rr) == kNvFlipKept) { OSAddAtomic64(1, &gCntIopLate); return true; }   // the frame on the panel stays
    if (rr != kIOReturnSuccess) {
        if (gIopFlipLogs < 8) { gIopFlipLogs++; ALOG("iop: flip REFUSED (0x%x, flipResult %d) head %u %llux%llu pitch %llu -- copying",
                                                     (unsigned)rr, f.flipResult, head, W, H, P); }
        return nvAccelIopFlipNo(7);
    }
    ((OSObject *)s)->retain();
    if (gIopFlipPrev[head]) ((OSObject *)gIopFlipPrev[head])->release();
    gIopFlipPrev[head] = gIopFlipFront[head]; gIopFlipFront[head] = s; gIopFlipped[head] = true;
    const SInt64 n = OSAddAtomic64(1, &gCntIopFlip);
    if (n < 4 || n == 600 || (n & 0xffff) == 0)
        ALOG("iop: zero-copy swap #%lld head %u: surface 0x%x %llux%llu pitch %llu scanned out of its own VRAM (flipResult %d)",
             (long long)n + 1, head, s->getSurfaceID(), W, H, P, f.flipResult);
    return true;
}
static int nvaccel_crc_sysctl SYSCTL_HANDLER_ARGS
{
    unsigned v = 0;
    NVAccel *a = NVAccel::gAccel;
    IOService *fb = a ? a->fFB : nullptr;
    IOService *nub = fb ? fb->getProvider() : nullptr;
    OSNumber *n = nub ? OSDynamicCast(OSNumber, nub->getProperty("nvkms-kapi")) : nullptr;
    struct NvKmsKapiFunctionsTable *k = n ? (struct NvKmsKapiFunctionsTable *)(uintptr_t)n->unsigned64BitValue() : nullptr;
    struct NVRMRmHandles h; nvSVZero(&h, sizeof h);
    if (k && k->getCRC32 && gCrcHead >= 0 && gCrcHead < 8 && nvAccelRmHandles(&h) && h.kapiDevice) {
        struct NvKmsKapiCrcs c; nvSVZero(&c, sizeof c);
        if (k->getCRC32((struct NvKmsKapiDevice *)h.kapiDevice, (NvU32)gCrcHead, &c))
            v = c.compositorCrc32.supported ? c.compositorCrc32.value : (c.outputCrc32.supported ? c.outputCrc32.value : 0);
    }
    int out = (int)v;
    return sysctl_handle_int(oidp, &out, 0, req);
}
static void nvAccelIopHome(IOService *fb, unsigned head)
{
    if (!fb || head >= kNvMaxFB || !gIopFlipped[head] || !fb->metaCast("NVRMNVDAFramebuffer")) return;
    struct NVRMFlipRequest f; nvSVZero(&f, sizeof f);
    f.version = NVRM_FLIP_ABI_VERSION; f.flags = 1u;
    const OSSymbol *sym = OSSymbol::withCStringNoCopy("nvFlipToSurfacePure");
    IOReturn rr = sym ? fb->callPlatformFunction(sym, false, &f, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
    if (sym) sym->release();
    OSAddAtomic64(1, &gCntIopFlipHome);
    // Busy: the flip before HOME is still landing and HOME was not submitted, so the panel is not home yet and the
    // next copied frame tries again. Clearing the flag here left every later copy offscreen behind that flip.
    if (rr == kIOReturnBusy) return;
    if (rr != kIOReturnSuccess && gIopFlipLogs < 8) { gIopFlipLogs++; ALOG("iop: HOME flip refused (0x%x) head %u", (unsigned)rr, head); }
    gIopFlipped[head] = false;
}
static void nvAccelSurfScanoutSync(IOSurface *s)
{
    if (!s || !NVAccel::gAccel || !nvSVPend(_ZNK9IOSurface12getSurfaceIDEv((void *)s), 2)) return;
    NVAccel *a = NVAccel::gAccel;
    if (!nvFamLock(a, true)) {
        if (++gNVSVLockMiss <= 8 || (gNVSVLockMiss & 1023) == 0)
            ALOG("surfvram scanout: accelerator lock busy, surface %u stays pending (misses %u)",
                 _ZNK9IOSurface12getSurfaceIDEv((void *)s), gNVSVLockMiss);
        return;
    }
    void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)a, (void *)s, 0);
    OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
    NVResource *res = OSDynamicCast(NVResource, ctx);
    bool out = false;
    if (res) res->pageoff(nullptr, true, &out, 0);
    if (!out) nvSVPend(_ZNK9IOSurface12getSurfaceIDEv((void *)s), 0);
    if (cache) ((OSObject *)cache)->release();
    nvFamUnlock(a);
}
// True when the surface's system memory holds its newest pixels, after moving them there if the GPU drew them into VRAM.
// Unlike nvAccelSurfScanoutSync it waits a few ms for the accelerator lock and does not clear the pending mark when the
// page-off fails. At most 4 frames in a row are held back per head: a surface that never syncs is copied as before
// rather than freezing the panel.
static unsigned gIopCopyHeld[kNvMaxFB];
#ifdef NMX_XEGFX
// ---- X3i (extdisp-extend, hardware 12-15 22:04: the external display ran at ~5 fps) --------------------------------
// Head 5 used to do everything inside performTransaction on WindowServer's display thread: wait up to 100 ms for the
// composite's GPU mark, page the surface's private GPU copy off (a round trip through WindowServer's own page-off thread,
// avg 4 ms, max 105 ms), then copy 8 MB.  Meanwhile WindowServer could not present anything else, and the pipe's
// completion also waited for head 4's flip worker.  Now the transaction only queues the surface (newest wins; a
// replaced one is completed at once, like K9's overflow) and a thread call does the rest, then signals the pipe.
// Boot-arg xegfxx3sync=1 restores the synchronous path.
struct NVX3Pend { NVDisplayPipe *pipe; IOSurface *s; void *txn; };
// X8b: the transactions each external head has completed (signalled), newest 16; a resubmitted transaction is removed
static const void *gX8Done[2][16];
static unsigned gX8DonePos[2];
static IOLock *gX8TxnLock;
static bool nvX8TxnOn(void)
{
    static int v = -1;
    if (v < 0) { int x = 1; v = (PE_parse_boot_argn("xegfxx8txn", &x, sizeof x) && !x) ? 0 : 1; }
    return v == 1;
}
static void nvX8TxnLockInit(void)
{
    if (!gX8TxnLock) { IOLock *l = IOLockAlloc(); if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gX8TxnLock)) IOLockFree(l); }
}
static void nvX8TxnMark(unsigned w, const void *txn, bool done)
{
    if (!txn || w > 1 || !nvX8TxnOn()) return;
    nvX8TxnLockInit();
    if (!gX8TxnLock) return;
    IOLockLock(gX8TxnLock);
    for (unsigned i = 0; i < 16; i++) if (gX8Done[w][i] == txn) gX8Done[w][i] = nullptr;
    if (done) gX8Done[w][gX8DonePos[w]++ & 15] = txn;
    IOLockUnlock(gX8TxnLock);
}
static bool nvX8TxnIsDone(unsigned head, const void *txn)
{
    if (!txn || !gX8TxnLock || !nvX8TxnOn()) return false;
    const unsigned w = head == kNvExtHead2 ? 1u : 0u;
    bool d = false;
    IOLockLock(gX8TxnLock);
    for (unsigned i = 0; i < 16 && !d; i++) d = gX8Done[w][i] == txn;
    IOLockUnlock(gX8TxnLock);
    return d;
}
static void *gX3CurTxn[2];   // the transaction the worker is on (worker thread only)
static IOLock *gX3Lock;
static struct thread_call *gX3Call[2];   // X4: one worker per external head (5, 6)
static NVX3Pend gX3Next[2];
static volatile SInt32 gX3Running[2];
static SInt64 gCntX3Queued, gCntX3Dropped, gCntX3Done, gCntX3Late, gCntX3Scaled, gX3WorkLastUs, gX3WorkMaxUs;
extern "C" void _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(void *pipe, void *arg);
static bool nvX3AsyncOn(void)
{
    static int v = -1;
    if (v < 0) { int x = 0; v = (PE_parse_boot_argn("xegfxx3sync", &x, sizeof x) && x) ? 0 : 1; }
    return v == 1;
}
static bool nvX3AsyncBusyH(unsigned head) { return __atomic_load_n(&gX3Running[head == kNvExtHead2 ? 1 : 0], __ATOMIC_ACQUIRE) != 0; }
static bool nvX3AsyncBusy(void) { return nvX3AsyncBusyH(kNvExtHead) || nvX3AsyncBusyH(kNvExtHead2); }
// ---- X6 (extdisp-extend "cold hotplug", hardware 12-16 02:41): with no monitor at boot both external framebuffers
// start offline.  The boot arm still registers heads 5/6 once they are ready; if the family made no pipe for an offline
// head, the first mode change after a monitor comes online registers it here (as debug.xegfxaccelfb=3 does), from a
// thread call 1 s later so it never runs inside the family's notification.  Once per second at most.
static thread_call_t gXeExtPipeCall;
static volatile UInt32 gXeExtPipeArmed;
static void nvXeExtPipeRun(thread_call_param_t, thread_call_param_t)
{
    __atomic_store_n(&gXeExtPipeArmed, 0, __ATOMIC_RELEASE);
    const unsigned want = gNvHeadsPublished & ((1u << kNvExtHead) | (1u << kNvExtHead2));
    if (!NVAccel::gAccel || !gNvAccelArmed || !(want & ~gNvHeadsPiped)) return;
    ALOG("X6: external head(s) 0x%x published but without a display pipe -- registering them now", want & ~gNvHeadsPiped);
    NVAccel::triggerFromSysctl(3);
    ALOG("X6: heads piped 0x%x after the late registration", gNvHeadsPiped);
}
static void nvXeExtPipeCheck(const char *why)
{
    const unsigned want = gNvHeadsPublished & ((1u << kNvExtHead) | (1u << kNvExtHead2));
    if (!NVAccel::gAccel || !gNvAccelArmed || !(want & ~gNvHeadsPiped)) return;
    if (!gXeExtPipeCall)   // the family delivers mode changes on its one workloop thread: no race to allocate
        gXeExtPipeCall = thread_call_allocate(nvXeExtPipeRun, nullptr);
    if (!gXeExtPipeCall || !OSCompareAndSwap(0, 1, &gXeExtPipeArmed)) return;
    uint64_t d = 0;
    nanoseconds_to_absolutetime(1000000000ull, &d);
    thread_call_enter_delayed(gXeExtPipeCall, mach_absolute_time() + d);
    ALOG("X6: %s with external head(s) 0x%x unpiped: late registration in 1 s", why, want & ~gNvHeadsPiped);
}
// ---- X5 (extdisp-extend, hardware 12-16 02:24: the 4K LG on head 6 ran at ~20-30 fps) ------------------------------
// The CPU copy of a 3840x2160 frame (33 MB) took 27 ms, plus the page-off, on the worker.  Now a frame whose geometry is
// the plane's (no rotation, same size, pitch == PLANE_STRIDE, linear plane) is scanned where it is: its system pages go
// into a GGTT flip slot of the core's (slots 3-4 head 5, 5-6 head 6; the panel keeps 0-2), the core is told first
// ("xgX3Flip": its keepalive and post-commit reapply then keep this frame), PLANE_SURF_1_B/C is written and the worker
// waits for PLANE_SURFLIVE to show it before the transaction completes.  The two newest surfaces stay retained.
// Anything else (rotation, a mode the frame does not match, a refused map, no latch) copies as before; the core puts
// the adapter's scanout back first.  Boot-arg xegfxx3copy=1 keeps the copy path only.
static unsigned long long gX3FlipGgtt[8];
static unsigned gX3FlipN;
static volatile UInt32 gX3FlipBroken;
static int gX3FlipLive[2] = { -1, -1 };
static bool gX3Flipping[2];
// X9 (accel 0.1.21): the frame armed last and not yet seen live; the worker waits for it only when the next frame needs
// the other slot (just in time), not after every arming write.  Boot-arg xegfxx3pipe2=0: wait after arming (X7).
static uint32_t gX3PendGgtt[2];
static SInt64 gX3PreWaitLastUs[2], gX3PreWaitMaxUs[2], gX3PreWaits[2];
static bool nvX3Pipe2On(void)
{
    static int v = -1;
    if (v < 0) { int x = 1; v = (PE_parse_boot_argn("xegfxx3pipe2", &x, sizeof x) && !x) ? 0 : 1; }
    return v == 1;
}
static IOSurface *gX3FlipFront[2], *gX3FlipPrev[2], *gX3Retire[2][2];
static unsigned long long gX3FlipPhys[2][NV_XE_FLIP_MAX_PAGES];
struct NVX3HeadStat {
    SInt64 flips, copies, refused, latchMiss, flipLastUs, flipMaxUs, copyLastUs, copyMaxUs;
    SInt64 winFrames; uint64_t winStart; SInt64 fps;
    const char *lastWhy;
};
static NVX3HeadStat gX3Stat[2];
static bool nvX3ZeroCopyOn(void)
{
    static int v = -1;
    if (v < 0) { int x = 0; v = (PE_parse_boot_argn("xegfxx3copy", &x, sizeof x) && x) ? 0 : 1; }
    return v == 1 && !gX3FlipBroken;
}
static void nvX3StatFrame(unsigned w)
{
    NVX3HeadStat *st = &gX3Stat[w];
    const uint64_t now = mach_absolute_time();
    if (!st->winStart) st->winStart = now;
    st->winFrames++;
    const SInt64 us = (SInt64)nvIopUsBetween(st->winStart, now);
    if (us >= 1000000) { st->fps = st->winFrames * 1000000 / us; st->winFrames = 0; st->winStart = now; }
}
static void nvX3Retire(unsigned w)
{
    for (unsigned k = 0; k < 2; k++)
        if (gX3Retire[w][k]) { ((OSObject *)gX3Retire[w][k])->release(); gX3Retire[w][k] = nullptr; }
}
// Back to the adapter's scanout (the copy path): the core rewrites PLANE_SURF at once; the two flipped surfaces are
// released one frame later (nvX3Retire), when the plane no longer reads them.
static void nvX3FlipStop(unsigned head, unsigned w, const char *why)
{
    gX3Stat[w].lastWhy = why;
    if (!gX3Flipping[w]) return;
    gX3Flipping[w] = false; gX3FlipLive[w] = -1; gX3PendGgtt[w] = 0;
    (void)nvAccelResidentCall("xgX3Flip", (void *)(uintptr_t)(head == kNvExtHead2 ? 2u : 1u), nullptr, nullptr, nullptr);
    nvX3Retire(w);
    gX3Retire[w][0] = gX3FlipFront[w]; gX3Retire[w][1] = gX3FlipPrev[w];
    gX3FlipFront[w] = nullptr; gX3FlipPrev[w] = nullptr;
    ALOG("X5: head %u zero-copy off (%s): back to the copy path", head, why);
}
static void nvX3FlipKeep(unsigned w, IOSurface *s, unsigned slot)
{
    ((OSObject *)s)->retain();
    if (gX3FlipPrev[w]) ((OSObject *)gX3FlipPrev[w])->release();
    gX3FlipPrev[w] = gX3FlipFront[w]; gX3FlipFront[w] = s;
    gX3FlipLive[w] = (int)slot;
    gX3Flipping[w] = true;
}
static bool gX3Signalled[2];   // X7: nvX3Flip completed the transaction at its arming write (per worker)
static volatile UInt32 gX3InLatch[2];   // X7: the worker only waits for that frame's latch
static bool nvX3InLatchH(unsigned head) { return __atomic_load_n(&gX3InLatch[head == kNvExtHead2 ? 1 : 0], __ATOMIC_ACQUIRE) != 0; }
static int nvX3PipeliningOn(void)
{
    static int v = -1;
    if (v < 0) { int x = 0; v = (PE_parse_boot_argn("xegfxx3latchwait", &x, sizeof x) && x) ? 0 : 1; }
    return v;
}
static bool nvX3Flip(unsigned head, unsigned w, IOSurface *s, unsigned long long W, unsigned long long H,
                     unsigned long long P, NVDisplayPipe *dpipe)
{
    if (!gDispMmio || !nvX3ZeroCopyOn()) { gX3Stat[w].lastWhy = "off"; return false; }
    const unsigned pipe = head == kNvExtHead2 ? 2u : 1u;
    const uint32_t base = 0x1000u * pipe;
    if ((nvXeRd(0x70180u + base) & (7u << 10)) != 0) { nvX3FlipStop(head, w, "plane not linear"); return false; }
    const unsigned long long stride = (unsigned long long)(nvXeRd(0x70188u + base) & 0x3fffu) * 64ull;
    if (stride != P) { nvX3FlipStop(head, w, "pitch != plane stride"); return false; }
    if (nvSurfLayoutGet((unsigned)s->getSurfaceID())) { nvX3FlipStop(head, w, "tiled frame"); return false; }
    const unsigned long long bytes = P * H;
    if (!bytes || bytes > NV_XE_FLIP_SLOT_BYTES) { nvX3FlipStop(head, w, "frame too large"); return false; }
    if (gX3FlipN < 7) {
        unsigned int n = 0;
        if (nvAccelResidentCall("xgFlipInit", (void *)(uintptr_t)NV_XE_FLIP_SLOT_BYTES, (void *)(uintptr_t)7, gX3FlipGgtt, &n)
                != kIOReturnSuccess || n < 7) {
            OSCompareAndSwap(0, 1, &gX3FlipBroken);
            ALOG("X5: zero-copy needs 7 GGTT flip slots, the core gave %u: copy path only this boot", n);
            return false;
        }
        gX3FlipN = n;
        ALOG("X5: zero-copy flip slots 3-6 for the external heads (0x%llx .. 0x%llx, %llu bytes each)", gX3FlipGgtt[3],
             gX3FlipGgtt[6], (unsigned long long)NV_XE_FLIP_SLOT_BYTES);
    }
    if (gX3PendGgtt[w]) {   // X9: the other slot is free once the frame armed last is live
        const uint64_t tw = mach_absolute_time();
        bool live = false;
        for (unsigned i = 0; i < 60; i++) {
            if ((nvXeRd(0x701acu + base) & ~0xfffu) == gX3PendGgtt[w]) { live = true; break; }
            IOSleep(1);
        }
        const SInt64 wu = (SInt64)nvIopUsBetween(tw, mach_absolute_time());
        gX3PreWaitLastUs[w] = wu; if (wu > gX3PreWaitMaxUs[w]) gX3PreWaitMaxUs[w] = wu;
        if (wu > 200) gX3PreWaits[w]++;
        gX3PendGgtt[w] = 0;
        if (!live) {
            OSAddAtomic64(1, &gX3Stat[w].latchMiss);
            nvX3FlipStop(head, w, "previous frame not live in 60 ms");
            return false;
        }
    }
    const unsigned first = 3u + 2u * w, slot = gX3FlipLive[w] == (int)first ? first + 1u : first;
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    if (!md || md->getLength() < bytes || md->prepare(kIODirectionNone) != kIOReturnSuccess) {
        OSAddAtomic64(1, &gX3Stat[w].refused); nvX3FlipStop(head, w, "no memory descriptor"); return false;
    }
    unsigned long long *phys = gX3FlipPhys[w];
    const unsigned int need = (unsigned int)((bytes + 4095ull) >> 12);
    unsigned int npages = 0;
    IOByteCount off = 0;
    while (off < (IOByteCount)bytes && npages < need && npages < NV_XE_FLIP_MAX_PAGES) {
        IOByteCount segLen = 0;
        addr64_t pa = md->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen) break;
        IOByteCount remain = (IOByteCount)bytes - off;
        for (IOByteCount q = 0; q < segLen && npages < need && q < remain; q += 4096)
            phys[npages++] = ((unsigned long long)pa + q) & ~0xfffull;
        off += segLen;
    }
    const IOReturn mapRc = npages < need ? kIOReturnNoSpace :
        nvAccelResidentCall("xgFlipMap", (void *)(uintptr_t)slot, phys, (void *)(uintptr_t)npages, (void *)(uintptr_t)bytes);
    md->complete(kIODirectionNone);
    if (mapRc != kIOReturnSuccess) { OSAddAtomic64(1, &gX3Stat[w].refused); nvX3FlipStop(head, w, "GGTT map refused"); return false; }
    const uint32_t ggtt = (uint32_t)gX3FlipGgtt[slot];
    if (nvAccelResidentCall("xgX3Flip", (void *)(uintptr_t)pipe, (void *)(uintptr_t)ggtt, nullptr, nullptr) != kIOReturnSuccess) {
        OSAddAtomic64(1, &gX3Stat[w].refused); nvX3FlipStop(head, w, "core refused (pipe off)"); return false;
    }
    // X7: one frame in flight per head.  The frame before this one has latched (the worker waited for it), so the slot
    // just mapped was not being scanned.  Complete WindowServer's transaction now, at the arming write, as the panel's
    // K9 flip does (its `armed` callback): WindowServer composes the next frame while this one waits for the vblank.
    // The latch wait below then only paces this worker.  Boot-arg xegfxx3latchwait=1 completes after the latch (X5).
    const uint64_t t0 = mach_absolute_time();
    gDispMmio[(0x7019cu + base) / 4] = ggtt;
    if (dpipe && nvX3PipeliningOn()) {
        __atomic_store_n(&gX3InLatch[w], 1, __ATOMIC_RELEASE);
        nvX8TxnMark(w, gX3CurTxn[w], true);   // X8b
        _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(dpipe, nullptr);
        gX3Signalled[w] = true;
    }
    bool latched = false;
    if (nvX3Pipe2On() && gX3Signalled[w]) {
        // X9: do not wait here; the next frame waits for this one just before it remaps the other slot
        gX3PendGgtt[w] = ggtt;
        latched = true;
    } else
    for (unsigned i = 0; i < 60; i++) {   // PLANE_SURFLIVE: the plane scans the new frame (<= one refresh, 16.7 ms at 60 Hz)
        if ((nvXeRd(0x701acu + base) & ~0xfffu) == ggtt) { latched = true; break; }
        IOSleep(1);
    }
    __atomic_store_n(&gX3InLatch[w], 0, __ATOMIC_RELEASE);
    const bool wasOn = gX3Flipping[w];
    nvX3FlipKeep(w, s, slot);
    if (!latched) {
        // armed but not seen live (pipe going off?): the slot before may still be scanned, so go back to the scanout
        OSAddAtomic64(1, &gX3Stat[w].latchMiss);
        nvX3FlipStop(head, w, "no latch in 60 ms");
        return true;
    }
    if (!wasOn) ALOG("X5: head %u zero-copy ON: %llux%llu pitch %llu on pipe %c", head, W, H, P, (char)('A' + pipe));
    const SInt64 us = (SInt64)nvIopUsBetween(t0, mach_absolute_time());
    gX3Stat[w].flipLastUs = us; if (us > gX3Stat[w].flipMaxUs) gX3Stat[w].flipMaxUs = us;
    OSAddAtomic64(1, &gX3Stat[w].flips);
    gX3Stat[w].lastWhy = "flip";
    return true;
}
// X15c (accel 0.1.29, hotplug-h11): scaled copy for a scaled rotated desktop.  XeGfxDisplay 0.7.13 lists "looks like" sizes on a rotated external
// that are not a monitor raster; its xgGetScanoutInfo then reports the logical desktop size in XeGfxScanoutInfo.reserved (bit 0 = valid, bits 8..19 =
// width, bits 20..31 = height, bits 4..7 = rotation as before).  WindowServer renders that size, and this CPU path rotates and scales it into the
// raster, keeping the aspect (black bars).  The head-5/6 plane keeps scanning the same raster, so no plane/pipe register is touched.  Frames that already
// match the raster (or its rotation) never come here.
struct NVX3ScEnt { uint16_t i0, i1, w; };
enum { kX3ScMax = 5120 };
static NVX3ScEnt gX3ScX[2][kX3ScMax], gX3ScY[2][kX3ScMax];
static struct NVX3ScKey { unsigned W, H, PW, PH, rot, mode; } gX3ScKey[2];
static int gX3Scale = 1;   // debug.xegfxaccel_x3scale: 0 = off (scaled frames are dropped as before), 1 = bilinear, 2 = nearest
SYSCTL_INT(_debug, OID_AUTO, xegfxaccel_x3scale, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gX3Scale, 0,
           "1 = rotated external scales a non-raster desktop (bilinear), 2 = nearest, 0 = off (X15c hotplug-h11)");
static const char gX3ScaleMark[] = "X15c hotplug-h11 scaled rotated copy";
// table for one axis: dn destination pixels over sn source pixels, centres aligned; flip mirrors the source index
static void nvX3ScTab(NVX3ScEnt *t, unsigned dn, unsigned sn, bool flip, bool nearest)
{
    for (unsigned d = 0; d < dn; d++) {
        const SInt64 s16 = (SInt64)((((uint64_t)(2 * d + 1) * sn) << 16) / (2ull * dn)) - 32768;
        unsigned i0, i1, w;
        if (s16 <= 0) { i0 = i1 = 0; w = 0; }
        else { i0 = (unsigned)(s16 >> 16); w = (unsigned)((s16 & 0xffff) >> 8); i1 = i0 + 1;
               if (i0 >= sn - 1) { i0 = i1 = sn - 1; w = 0; } }
        if (nearest) { if (w >= 128) i0 = i1; i1 = i0; w = 0; }
        if (flip) { i0 = sn - 1 - i0; i1 = sn - 1 - i1; }
        t[d].i0 = (uint16_t)i0; t[d].i1 = (uint16_t)i1; t[d].w = (uint16_t)w;
    }
}
static inline uint32_t nvX3Lerp(uint32_t a, uint32_t b, unsigned w)   // w 0..255 on b; per-channel, two lanes at a time
{
    const uint32_t rb = (((a & 0x00ff00ffu) * (256u - w) + (b & 0x00ff00ffu) * w) >> 8) & 0x00ff00ffu;
    const uint32_t ag = (((a >> 8) & 0x00ff00ffu) * (256u - w) + ((b >> 8) & 0x00ff00ffu) * w) & 0xff00ff00u;
    return rb | ag;
}
// copy the W x H frame, rotated by rot (0, 0x30 = 90, 0x60 = 180, 0x50 = 270), scaled to fit the PW x PH plane, bars black.  Returns false if it cannot.
static bool nvX3ScaleCopy(unsigned xw, const unsigned char *src, unsigned long long P, unsigned W, unsigned H, unsigned char *dst, unsigned DP,
                          unsigned PW, unsigned PH, unsigned rot, int mode)
{
    const bool swap = (rot & 0x10u) != 0;
    const unsigned RW = swap ? H : W, RH = swap ? W : H;   // the frame after rotation
    if (!PW || !PH || PW > kX3ScMax || PH > kX3ScMax || !RW || !RH || RW > kX3ScMax || RH > kX3ScMax) return false;
    unsigned dw, dh;
    if ((uint64_t)RW * PH >= (uint64_t)RH * PW) { dw = PW; dh = (unsigned)(((uint64_t)RH * PW + RW / 2) / RW); }
    else { dh = PH; dw = (unsigned)(((uint64_t)RW * PH + RH / 2) / RH); }
    if (dw > PW) dw = PW; if (dh > PH) dh = PH; if (!dw) dw = 1; if (!dh) dh = 1;
    const unsigned ox = (PW - dw) / 2, oy = (PH - dh) / 2;
    NVX3ScKey *k = &gX3ScKey[xw];
    if (k->W != W || k->H != H || k->PW != PW || k->PH != PH || k->rot != rot || k->mode != (unsigned)mode) {
        // rotated-space x runs along the source y for 90/270 (flipped for 90), rotated-space y along the source x (flipped for 270)
        const bool fx = rot == 0x30u || rot == 0x60u, fy = rot == 0x50u || rot == 0x60u;
        nvX3ScTab(gX3ScX[xw], dw, RW, fx, mode == 2);
        nvX3ScTab(gX3ScY[xw], dh, RH, fy, mode == 2);
        k->W = W; k->H = H; k->PW = PW; k->PH = PH; k->rot = rot; k->mode = (unsigned)mode;
        ALOG("X15c: %s: head %u frame %ux%u rot 0x%x -> %ux%u of the %ux%u plane at +%u,+%u (%s)", gX3ScaleMark, 5u + xw, W, H, rot, dw, dh, PW, PH, ox, oy,
             mode == 2 ? "nearest" : "bilinear");
    }
    const NVX3ScEnt *tx = gX3ScX[xw], *ty = gX3ScY[xw];
    const uint32_t black = 0xff000000u;
    if (dh < PH || dw < PW)   // bars: whole rows above and below, the two sides of every picture row
        for (unsigned py = 0; py < PH; py++) {
            uint32_t *dr = (uint32_t *)(dst + (size_t)py * DP);
            if (py < oy || py >= oy + dh) { for (unsigned px = 0; px < PW; px++) dr[px] = black; }
            else { for (unsigned px = 0; px < ox; px++) dr[px] = black; for (unsigned px = ox + dw; px < PW; px++) dr[px] = black; }
        }
    enum { B = 64 };
    for (unsigned by = 0; by < dh; by += B)
        for (unsigned bx = 0; bx < dw; bx += B) {
            const unsigned ey = by + B < dh ? by + B : dh, ex = bx + B < dw ? bx + B : dw;
            for (unsigned py = by; py < ey; py++) {
                uint32_t *dr = (uint32_t *)(dst + (size_t)(oy + py) * DP) + ox;
                for (unsigned px = bx; px < ex; px++) {
                    // source x/y indices and weights: swap exchanges the two tables
                    const NVX3ScEnt &ex_ = swap ? ty[py] : tx[px], &ey_ = swap ? tx[px] : ty[py];
                    const uint32_t *r0 = (const uint32_t *)(src + (size_t)ey_.i0 * P);
                    uint32_t v = r0[ex_.i0];
                    if (ex_.w | ey_.w) {
                        const uint32_t *r1 = (const uint32_t *)(src + (size_t)ey_.i1 * P);
                        const uint32_t top = ex_.w ? nvX3Lerp(v, r0[ex_.i1], ex_.w) : v;
                        const uint32_t bot = ex_.w ? nvX3Lerp(r1[ex_.i0], r1[ex_.i1], ex_.w) : r1[ex_.i0];
                        v = ey_.w ? nvX3Lerp(top, bot, ey_.w) : top;
                    }
                    dr[px] = v;
                }
            }
        }
    return true;
}
static void nvX3CopyOne(NVDisplayPipe *pipe, IOSurface *s)
{
    if (__atomic_load_n(&gXeSysSleep, __ATOMIC_ACQUIRE)) { OSAddAtomic64(1, &gCntX3SleepSkip); return; }   // S1
    NVAccel *a = NVAccel::gAccel;
    unsigned head = 0;
    IOService *fb = a ? a->pipeFramebuffer(pipe, &head) : nullptr;
    if (!fb || !nvIsExtHead(head)) return;
    const unsigned id = (unsigned)s->getSurfaceID();
    if (!nvSurfWaitReady(id)) { OSAddAtomic64(1, &gCntX3Late); return; }
    nvXePoBeforeScan(id, "x3");
    if (!nvAccelSurfCopyReady(s, head)) return;
    if (s->getPixelFormat() != 0x42475241u) return;
    const unsigned long long W = s->getWidth(), H = s->getHeight(), P = s->getBytesPerRow();
    if (!W || !H || W > 16384 || H > 16384 || P < 4 * W || (P & 3)) return;
    // X3r: the external framebuffer describes its physical scanout and the rotation of its current mode
    // (XeGfxScanoutInfo.reserved = kIOScaleRotateFlags: 0x30 = 90, 0x60 = 180, 0x50 = 270)
    struct XeGfxScanoutInfo si; bzero(&si, sizeof si); si.version = NVXE_ABI_VERSION; si.size = sizeof si;
    {
        const OSSymbol *sym = OSSymbol::withCStringNoCopy("xgGetScanoutInfo");
        const IOReturn sr = sym ? fb->callPlatformFunction(sym, false, &si, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
        if (sym) sym->release();
        if (sr != kIOReturnSuccess || !si.kva || si.pitch < 4ull * si.width || !si.width || !si.height) return;
    }
    unsigned rot = si.reserved & 0xf0u;
    bool scaled = false;   // X15c
    const unsigned PW = si.width, PH = si.height, DP = si.pitch;
    const unsigned xw = head == kNvExtHead2 ? 1u : 0u;   // X5
    if (rot != 0 && rot != 0x30u && rot != 0x60u && rot != 0x50u) return;
    {
        // X7b (hardware 12-16 03:48, DELL at 90 degrees: frames silently dropped, picture frozen unrotated): with
        // IOFBTransform selected WindowServer may hand over frames it already rotated to the plane's own orientation.
        // A 90/270 frame of the plane's size is shown as it is (and may flip zero-copy); the logical (axis-swapped) frame
        // is still rotated here.  180 cannot be told apart by size: it follows what the 90/270 frames showed.
        static bool preRot[2];
        const bool swapRot = (rot & 0x10u) != 0;
        // X15c: a rotated mode whose logical desktop (lw x lh, reported by XeGfxDisplay 0.7.13) is not the raster: rotate and scale it
        const unsigned lw = (si.reserved >> 8) & 0xfffu, lh = (si.reserved >> 20) & 0xfffu;
        const bool scMode = rot != 0 && (si.reserved & 1u) && lw && lh && (swapRot ? (lw != PH || lh != PW) : (lw != PW || lh != PH));
        if (scMode) {
            if (gX3Scale && W == lw && H == lh) scaled = true;
            else if (gX3Scale && swapRot && W == lh && H == lw) { scaled = true; rot = 0; }   // WindowServer rotated it already: scale only
            if (!scaled) {
                static SInt64 smiss[2];
                const SInt64 n = OSAddAtomic64(1, &smiss[xw]);
                if (n < 8 || (n & 0x3ff) == 0)
                    ALOG("X15c: head %u frame %llux%llu does not match the scaled desktop %ux%u (plane %ux%u, rotation 0x%x, scaling %s) -- not shown (%lld)",
                         head, W, H, lw, lh, PW, PH, rot, gX3Scale ? "on" : "off", (long long)n + 1);
                gX3Stat[xw].lastWhy = "frame/scaled desktop mismatch";
                return;
            }
            OSAddAtomic64(1, &gCntX3Scaled);
        } else
        if (rot != 0 && swapRot && PW != PH && W == PW && H == PH) {
            if (!preRot[xw]) ALOG("X7b: head %u: WindowServer rotates the frames itself (%llux%llu on a %ux%u plane, transform 0x%x)",
                                  head, W, H, PW, PH, rot);
            preRot[xw] = true;
            rot = 0;
        } else if (rot == 0x60u && preRot[xw])
            rot = 0;
        const bool swap = (rot & 0x10u) != 0;
        if (!scaled && (swap ? (W != PH || H != PW) : (W != PW || H != PH))) {   // fits neither way: say so instead of dropping silently
            static SInt64 miss[2];
            const SInt64 n = OSAddAtomic64(1, &miss[xw]);
            if (n < 8 || (n & 0x3ff) == 0)
                ALOG("X7b: head %u frame %llux%llu fits neither the %ux%u plane nor its rotation 0x%x -- not shown (%lld)",
                     head, W, H, PW, PH, rot, (long long)n + 1);
            gX3Stat[xw].lastWhy = "frame/plane size mismatch";
            return;
        }
    }
    nvX3Retire(xw);
    if (scaled)
        nvX3FlipStop(head, xw, "scaled");
    else if (rot == 0) {
        if (nvX3Flip(head, xw, s, W, H, P, pipe)) {
            nvX3StatFrame(xw);
            OSAddAtomic64(1, &gCntIopSrcSurf); OSAddAtomic64(1, &gCntIopOk); OSAddAtomic64(1, &gCntIopOkHead[head]);
            return;
        }
    } else
        nvX3FlipStop(head, xw, "rotated");
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    if (!md) return;
    const unsigned char *src = (const unsigned char *)pipe->iopMapSurface(id, md, H * P);
    if (!src) return;
    unsigned char *dst = (unsigned char *)(uintptr_t)si.kva;
    const uint64_t c0 = mach_absolute_time();
    if (scaled) {
        if (!nvX3ScaleCopy(xw, src, P, (unsigned)W, (unsigned)H, dst, DP, PW, PH, rot, gX3Scale)) { gX3Stat[xw].lastWhy = "scaled copy refused"; return; }
    } else if (rot == 0) {
        if (DP == P) memcpy(dst, src, (size_t)(H * P));
        else {
            const size_t row = (size_t)((P < DP ? P : DP) & ~3ull);
            for (unsigned y = 0; y < H; y++) memcpy(dst + (size_t)y * DP, src + (size_t)y * P, row);
        }
    } else if (rot == 0x60u) {   // 180: dst(px,py) = src(PW-1-px, PH-1-py)
        for (unsigned py = 0; py < PH; py++) {
            const uint32_t *sr = (const uint32_t *)(src + (size_t)(PH - 1 - py) * P);
            uint32_t *dr = (uint32_t *)(dst + (size_t)py * DP);
            for (unsigned px = 0; px < PW; px++) dr[px] = sr[PW - 1 - px];
        }
    } else {                     // 90: dst(px,py) = src(x=py, y=PW-1-px); 270: dst(px,py) = src(x=PH-1-py, y=px)
        const bool r90 = rot == 0x30u;
        enum { B = 64 };          // 64x64 blocks: the source column walk stays inside a few cache lines per row
        for (unsigned by = 0; by < PH; by += B)
            for (unsigned bx = 0; bx < PW; bx += B) {
                const unsigned ey = by + B < PH ? by + B : PH, ex = bx + B < PW ? bx + B : PW;
                for (unsigned py = by; py < ey; py++) {
                    uint32_t *dr = (uint32_t *)(dst + (size_t)py * DP);
                    if (r90) { const unsigned sx = py;
                        for (unsigned px = bx; px < ex; px++) dr[px] = ((const uint32_t *)(src + (size_t)(PW - 1 - px) * P))[sx]; }
                    else { const unsigned sx = PH - 1 - py;
                        for (unsigned px = bx; px < ex; px++) dr[px] = ((const uint32_t *)(src + (size_t)px * P))[sx]; }
                }
            }
    }
    if (!nvXeFlushOff()) nvXeFlushRange(dst, (size_t)PH * (size_t)DP);
    if (gDispMmio && !__atomic_load_n(&gXeSysSleep, __ATOMIC_ACQUIRE)) {   // X3h (+S1: never once sleep began)
        static int noSurf = -1;
        if (noSurf < 0) { int x = 0; noSurf = (PE_parse_boot_argn("xegfxx3nosurfwrite", &x, sizeof x) && x) ? 1 : 0; }
        if (!noSurf) { const uint32_t reg = nvExtSurfReg(head), cur = nvXeRd(reg); if (cur & ~0xfffu) { gDispMmio[reg / 4] = cur; OSAddAtomic64(1, &gCntX3SurfWrites); } }
    }
    nvIopStat(&gIopCopyLastUs, &gIopCopyMaxUs, &gIopCopySumUs, nvIopUsBetween(c0, mach_absolute_time()));
    {   // X5: per-head copy stats
        const SInt64 cu = (SInt64)nvIopUsBetween(c0, mach_absolute_time());
        gX3Stat[xw].copyLastUs = cu; if (cu > gX3Stat[xw].copyMaxUs) gX3Stat[xw].copyMaxUs = cu;
        OSAddAtomic64(1, &gX3Stat[xw].copies); nvX3StatFrame(xw);
    }
    OSAddAtomic64(1, &gCntIopSrcSurf); OSAddAtomic64(1, &gCntIopOk); OSAddAtomic64(1, &gCntIopOkHead[head]);
}
static void nvX3AsyncRun(void *p0, void *)
{
    const unsigned w = (unsigned)(uintptr_t)p0 ? 1u : 0u;   // X4: worker 0 = head 5, 1 = head 6
    for (;;) {
        IOLockLock(gX3Lock);
        NVX3Pend p = gX3Next[w];
        gX3Next[w].pipe = nullptr; gX3Next[w].s = nullptr; gX3Next[w].txn = nullptr;
        if (!p.s) { __atomic_store_n(&gX3Running[w], 0, __ATOMIC_RELEASE); IOLockUnlock(gX3Lock); return; }
        IOLockUnlock(gX3Lock);
        const uint64_t t0 = mach_absolute_time();
        gX3Signalled[w] = false;
        gX3CurTxn[w] = p.txn;
        nvX3CopyOne(p.pipe, p.s);
        gX3WorkLastUs = (SInt64)nvIopUsBetween(t0, mach_absolute_time());
        if (gX3WorkLastUs > gX3WorkMaxUs) gX3WorkMaxUs = gX3WorkLastUs;
        OSAddAtomic64(1, &gCntX3Done);
        { unsigned eh = 0; NVAccel *xa = NVAccel::gAccel; if (xa && xa->pipeFramebuffer(p.pipe, &eh)) nvX8Note(eh, p.s, 1); }   // X8
        ((OSObject *)p.s)->release();
        if (!gX3Signalled[w]) { nvX8TxnMark(w, p.txn, true); _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(p.pipe, nullptr); }   // X7: else done at arming
        ((OSObject *)p.pipe)->release();
    }
}
static bool nvX3AsyncQueue(NVDisplayPipe *pipe, IOSurface *s, unsigned head, void *txn)
{
    const unsigned w = head == kNvExtHead2 ? 1u : 0u;
    nvX8TxnMark(w, txn, false);   // X8b: a (re)submitted transaction is not done
    if (!gX3Lock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gX3Lock)) IOLockFree(l);
    }
    if (gX3Lock && !gX3Call[w]) {   // made once, under the lock (no free path needed)
        IOLockLock(gX3Lock);
        if (!gX3Call[w]) gX3Call[w] = thread_call_allocate(nvX3AsyncRun, (thread_call_param_t)(uintptr_t)w);
        IOLockUnlock(gX3Lock);
    }
    if (!gX3Lock || !gX3Call[w]) return false;
    ((OSObject *)s)->retain();
    ((OSObject *)pipe)->retain();
    IOLockLock(gX3Lock);
    NVX3Pend old = gX3Next[w];
    gX3Next[w].pipe = pipe; gX3Next[w].s = s; gX3Next[w].txn = txn;
    const bool start = __atomic_load_n(&gX3Running[w], __ATOMIC_ACQUIRE) == 0;
    if (start) __atomic_store_n(&gX3Running[w], 1, __ATOMIC_RELEASE);
    IOLockUnlock(gX3Lock);
    OSAddAtomic64(1, &gCntX3Queued);
    if (old.s) {   // a newer frame replaced it before the worker took it: complete it now, unshown
        OSAddAtomic64(1, &gCntX3Dropped);
        ((OSObject *)old.s)->release();
        nvX8TxnMark(w, old.txn, true);   // X8b
        _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(old.pipe, nullptr);
        ((OSObject *)old.pipe)->release();
    }
    if (start) thread_call_enter(gX3Call[w]);
    return true;
}
static int nvX3StatText(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char b[1024];
    int n = snprintf(b, sizeof b, "X3i async %s: queued %lld done %lld dropped %lld late %lld; work last %lld us max %lld us; copy last %lld us; "
             "surf rewrites %lld; sleep skips %lld wait %lld us; X5 zero-copy %s; X15c scaled frames %lld (%s)", nvX3AsyncOn() ? "on" : "off (xegfxx3sync)", (long long)gCntX3Queued, (long long)gCntX3Done,
             (long long)gCntX3Dropped, (long long)gCntX3Late, (long long)gX3WorkLastUs, (long long)gX3WorkMaxUs,
             (long long)gIopCopyLastUs, (long long)gCntX3SurfWrites,
             (long long)gCntX3SleepSkip, (long long)gCntX3SleepWaitUs, nvX3ZeroCopyOn() ? "on" : "off (xegfxx3copy)",
             (long long)gCntX3Scaled, gX3Scale == 2 ? "nearest" : gX3Scale ? "bilinear" : "off (debug.xegfxaccel_x3scale)");
    for (unsigned w = 0; w < 2 && n > 0 && (size_t)n < sizeof b; w++) {
        const NVX3HeadStat *st = &gX3Stat[w];
        n += snprintf(b + n, sizeof b - (size_t)n, " | head %u: %lld fps, flips %lld (last %lld us max %lld us), copies %lld "
                      "(last %lld us max %lld us), refused %lld, latch miss %lld, last %s", 5u + w, (long long)st->fps,
                      (long long)st->flips, (long long)st->flipLastUs, (long long)st->flipMaxUs, (long long)st->copies,
                      (long long)st->copyLastUs, (long long)st->copyMaxUs, (long long)st->refused, (long long)st->latchMiss,
                      st->lastWhy ? st->lastWhy : "-");
        if (n > 0 && (size_t)n < sizeof b)
            n += snprintf(b + n, sizeof b - (size_t)n, ", X9 pre-map wait last %lld us max %lld us (%lld waited)",
                          (long long)gX3PreWaitLastUs[w], (long long)gX3PreWaitMaxUs[w], (long long)gX3PreWaits[w]);
    }
    return SYSCTL_OUT(req, b, strlen(b) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, xegfxaccel_x3, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, nvX3StatText, "A",
            "X3i: the external display's asynchronous copy worker");
#endif
static bool nvAccelSurfCopyReady(IOSurface *s, unsigned head)
{
    NVAccel *a = NVAccel::gAccel;
    if (!s || !a) return true;
    const unsigned id = _ZNK9IOSurface12getSurfaceIDEv((void *)s);
    bool ready = !nvSVPend(id, 2);
    if (!ready) {
        bool locked = false;
        for (unsigned i = 0; i < 8 && !(locked = nvFamLock(a, true)); i++) IOSleep(1);
        if (locked) {
            void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)a, (void *)s, 0);
            OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
            NVResource *res = OSDynamicCast(NVResource, ctx);
            volatile unsigned short *valid = res ? *(unsigned short *volatile *)((volatile unsigned char *)res + 0x30) : nullptr;
            if (!res || !valid || (valid[0] & 1u)) ready = true;
            else if (!nvAccelIopCopyNeedsPageoff(false, nvAccelResPluginWrote(res))) { ready = true; OSAddAtomic64(1, &gCntIopCopyUnwritten); }
            else { bool out = false; res->pageoff(nullptr, true, &out, 0); ready = out || (valid[0] & 1u); }
            if (ready) nvSVPend(id, 0);
            if (cache) ((OSObject *)cache)->release();
            nvFamUnlock(a);
        }
    }
    if (head >= kNvMaxFB) return true;
    if (ready) { gIopCopyHeld[head] = 0; return true; }
    if (++gIopCopyHeld[head] > 4) {
#ifdef NMX_XEGFX
        if (head == 4 && nvXeIsKmsFB(a->fFB)) {
            gIopCopyHeld[head] = 4;
            OSAddAtomic64(1, &gCntIopCopySkip);
            return false; // Repeated failure does not make stale CPU backing ready.
        }
#endif
        gIopCopyHeld[head] = 0; return true;
    }
    OSAddAtomic64(1, &gCntIopCopySkip);
    return false;
}

static unsigned nvVaAllocLogged, nvVaMapLogged;

static unsigned long long nvAccelGpuVaAlloc(IOAccelMemoryMap *map,
                                            unsigned long long len, unsigned long long align)
{
    NVMemoryMap *mm = OSDynamicCast(NVMemoryMap, map);
    if (!mm || !len) return 0;
    if (mm->fGpuVa) return mm->fGpuVa;
#ifdef NMX_XEGFX
    {
        if (!gXeVaLock) gXeVaLock = IOLockAlloc();
        if (!gXeVaLock) return 0;
        IOLockLock(gXeVaLock);
        if (!gXeVa) gXeVa = IORangeAllocator::withRange(0x10000000000ull, 0, 0, IORangeAllocator::kLocking);
        IORangeScalar va = 0;
        const unsigned long long a = align > 4096 ? align : 4096, l = (len + 4095) & ~4095ull;
        bool ok = gXeVa && gXeVa->allocate(l, &va, a);
        IOLockUnlock(gXeVaLock);
        if (!ok) return 0;
        mm->fHVirt = 1; mm->fGpuVa = 0x100000000ull + va; mm->fVaLen = l;
        return mm->fGpuVa;
    }
#endif

    struct NVRMRmHandles h;
    if (!nvAccelRmHandles(&h)) return 0;

    struct NVRMGpuVaRequest g;
    nvAccelZero(&g, sizeof g);
    g.version = NVRM_GPUVA_ABI_VERSION;
    g.kapiDevice = h.kapiDevice;
    g.size = len; g.align = align;
    if (nvAccelGpuVaCall(NVRM_GPUVA_FN_ALLOC, &g) != kIOReturnSuccess || !g.gpuva) {
        if (nvVaAllocLogged < 8) { nvVaAllocLogged++;
            ALOG("gpuVaAlloc: RM refused %llu bytes (align %llu) -> status 0x%x", len, align, g.status); }
        return 0;
    }
    mm->fHVirt = g.hVirt; mm->fGpuVa = g.gpuva; mm->fVaLen = len;
    if (nvVaAllocLogged < 8) { nvVaAllocLogged++;
        ALOG("gpuVaAlloc: %llu bytes -> gpuVA 0x%llx (hVirt 0x%x)", len, g.gpuva, g.hVirt); }
    return g.gpuva;
}

static void nvAccelGpuVaFree(IOAccelMemoryMap *map)
{
    NVMemoryMap *mm = OSDynamicCast(NVMemoryMap, map);
    if (!mm || !mm->fHVirt) return;
#ifdef NMX_XEGFX
    if (gXeVa && mm->fGpuVa) gXeVa->deallocate(mm->fGpuVa - 0x100000000ull, mm->fVaLen);
    OSAddAtomic64(1, &gCntMapFree);
    mm->fHVirt = 0; mm->fGpuVa = 0; mm->fVaLen = 0; mm->fMapped = false;
    return;
#endif
    struct NVRMRmHandles h;
    if (!nvAccelRmHandles(&h)) return;
    struct NVRMGpuVaRequest g;
    nvAccelZero(&g, sizeof g);
    g.version = NVRM_GPUVA_ABI_VERSION;
    g.kapiDevice = h.kapiDevice;
    g.hVirt = mm->fHVirt; g.hMemory = mm->fMapped ? mm->fHRmMemory : 0; g.size = mm->fVaLen;
    g.gpuva = mm->fGpuVa;
    nvAccelGpuVaCall(NVRM_GPUVA_FN_FREE, &g);
    OSAddAtomic64(1, &gCntMapFree);
    mm->fHVirt = 0; mm->fGpuVa = 0; mm->fVaLen = 0; mm->fMapped = false;
}

bool NVMemoryMap::commitIntoGPUPageTable()
{
    if (fMapped) return true;
#ifdef NMX_XEGFX
    // no GPU page table to fill: ANV renders through its own GEM objects, these addresses are bookkeeping only
    fMapped = true; OSAddAtomic64(1, &gCntMapCommit);
    return true;
#endif
    NVVidMemory *vm = OSDynamicCast(NVVidMemory, fMem);
    void *kapiMem = vm ? vm->fRmHandle : nullptr;
    unsigned long long len = fVaLen ? fVaLen : getLength();
    if (!fHVirt || !kapiMem || !len) {
        if (fCommits < 8) { fCommits++;
            ALOG("MM commit: NOT MAPPED -- hVirt 0x%x kapiMem %p len %llu (mem %p%s)",
                 fHVirt, kapiMem, len, fMem, vm ? "" : ", not an NVVidMemory"); }
        return false;
    }
    struct NVRMRmHandles h;
    if (!nvAccelRmHandles(&h)) return false;
    struct NVRMGpuVaRequest g;
    nvAccelZero(&g, sizeof g);
    g.version = NVRM_GPUVA_ABI_VERSION;
    g.kapiDevice = h.kapiDevice; g.kapiMemory = kapiMem;
    g.hVirt = fHVirt; g.size = len;
    g.isVidmem = 1;
    if (nvAccelGpuVaCall(NVRM_GPUVA_FN_MAP, &g) != kIOReturnSuccess) {
        if (fCommits < 8) { fCommits++;
            ALOG("MM commit: MAP_MEMORY_DMA refused gpuVA 0x%llx len %llu -> status 0x%x",
                 fGpuVa, len, g.status); }
        return false;
    }
    fHRmMemory = g.hMemory; fMapped = true;
    OSAddAtomic64(1, &gCntMapCommit);
    if (g.gpuva) fGpuVa = g.gpuva;
    if (fCommits < 8) { fCommits++;
        ALOG("MM commit: MAPPED gpuVA 0x%llx len %llu <- hMem 0x%x  *** the GPU can reach these bytes ***",
             fGpuVa, len, g.hMemory); }
    return true;
}

void NVMemoryMap::releaseFromGPUPageTable()
{
    if (!fMapped || !fHVirt) return;
#ifdef NMX_XEGFX
    fMapped = false; OSAddAtomic64(1, &gCntMapRelease);
    return;
#endif
    struct NVRMRmHandles h;
    if (!nvAccelRmHandles(&h)) return;
    struct NVRMGpuVaRequest g;
    nvAccelZero(&g, sizeof g);
    g.version = NVRM_GPUVA_ABI_VERSION;
    g.kapiDevice = h.kapiDevice;
    g.hVirt = fHVirt; g.hMemory = fHRmMemory; g.size = fVaLen;
    g.gpuva = fGpuVa;
    g.flags = NVRM_GPUVA_FLAG_UNMAP_ONLY;
    nvAccelGpuVaCall(NVRM_GPUVA_FN_FREE, &g);
    fMapped = false;
    OSAddAtomic64(1, &gCntMapRelease);
}

static void nvAccelWriteStamp(int index, unsigned int value)
{
    NVAccel *a = NVAccel::gAccel;
    if (!a || !a->fStamps || index < 0 || index >= 4096) return;
    volatile unsigned int *base = (volatile unsigned int *)a->fStamps->getBytesNoCopy();
    if (!base) return;
    base[index] = value;
}

static unsigned nvFrontSamples, nvFrontFlips;
static unsigned nvFrontLastSum;
static void nvAccelSampleFront(NVVidMemory *vm, unsigned w, unsigned h, unsigned pitch)
{
    if (!vm || !vm->fKva || !pitch || !w || !h) return;
#define NVFRONT_EVERY 10u
    if (++nvFrontFlips % NVFRONT_EVERY) return;
    if (nvFrontSamples >= 40) return;
    nvFrontSamples++;
    const volatile unsigned int *px = (const volatile unsigned int *)vm->fKva;
    const unsigned ppr = pitch / 4;
    unsigned n = 0, nonzero = 0, sum = 0;
    for (unsigned y = 0; y < h; y += 8)
        for (unsigned x = 0; x < w; x += 8) {
            unsigned v = px[y * ppr + x];
            sum = sum * 33u + v; if (v) nonzero++; n++;
        }
    const unsigned p1 = (w > 100  && h > 100)  ? px[100  * ppr + 100]  : 0u;
    const unsigned p2 = (w > 960  && h > 540)  ? px[540  * ppr + 960]  : 0u;
    const unsigned p3 = (w > 1800 && h > 1000) ? px[1000 * ppr + 1800] : 0u;
    const bool moved = (nvFrontSamples > 1) && (sum != nvFrontLastSum);
    ALOG("FRONT SURFACE sample %u: sum 0x%08x %s nonzero %u/%u "
         "px(100,100)=0x%08x px(960,540)=0x%08x px(1800,1000)=0x%08x %ux%u pitch %u",
         nvFrontSamples, sum,
         moved ? "*** MOVED -- A LIVE WRITER IS PAINTING THE SCANNED-OUT SURFACE ***"
               : (nvFrontSamples > 1 ? "(UNCHANGED since last sample -- frozen, not proof of a picture)"
                                     : "(first sample -- motion is the proof, wait for the next)"),
         nonzero, n, p1, p2, p3, w, h, pitch);
    nvFrontLastSum = sum;
}

static unsigned nvSwapProbes;
static void nvAccelResStats(IOAccelResource2 *res, const char *tag)
{
    if (!res) { ALOG("  swap %s: (null)", tag); return; }
    NVVidMemory *vm = nvres_vidmem(res);
    const unsigned char *r = (const unsigned char *)res;
    const unsigned w     = *(const volatile unsigned short *)(r + 0xb0);
    const unsigned h     = *(const volatile unsigned short *)(r + 0xb2);
    const unsigned pitch = *(const volatile unsigned int   *)(r + 0xb8);
    if (!vm || !vm->fKva || !pitch || !w || !h) {
        ALOG("  swap %s: %ux%u pitch %u vm %p kva %p scanout %d -- NOT SAMPLEABLE",
             tag, w, h, pitch, vm, vm ? vm->fKva : nullptr, vm ? (int)vm->fScanout : -1);
        return;
    }
    const volatile unsigned int *px = (const volatile unsigned int *)vm->fKva;
    const unsigned ppr = pitch / 4;
    unsigned n = 0, nonzero = 0, sum = 0;
    for (unsigned y = 0; y < h; y += 8)
        for (unsigned x = 0; x < w; x += 8) {
            unsigned v = px[y * ppr + x];
            sum = sum * 33u + v; if (v) nonzero++; n++;
        }
    ALOG("  swap %s: %ux%u pitch %u scanout %d  sum 0x%08x  nonzero %u/%u  %s",
         tag, w, h, pitch, (int)vm->fScanout, sum, nonzero, n,
         nonzero ? "*** HAS CONTENT -- THIS IS THE SOURCE ***" : "(empty)");
}
bool nvAccelResHasContent(IOAccelResource2 *res)
{
    if (!res) return false;
    NVVidMemory *vm = nvres_vidmem(res);
    if (!vm || !vm->fKva) return false;
    const unsigned char *r = (const unsigned char *)res;
    const unsigned w     = *(const volatile unsigned short *)(r + 0xb0);
    const unsigned h     = *(const volatile unsigned short *)(r + 0xb2);
    const unsigned pitch = *(const volatile unsigned int   *)(r + 0xb8);
    if (!w || !h || pitch < 4) return false;
    const volatile unsigned int *px = (const volatile unsigned int *)vm->fKva;
    const unsigned ppr = pitch / 4;
    for (unsigned iy = 1; iy <= 4; iy++)
        for (unsigned ix = 1; ix <= 4; ix++) {
            const unsigned x = (w * ix) / 5, y = (h * iy) / 5;
            if (x < w && y < h && px[y * ppr + x]) return true;
        }
    return false;
}

void nvAccelSwapProbe(IOAccelResource2 *a1, IOAccelResource2 *a2)
{
    if (nvSwapProbes >= 6) return;
    nvSwapProbes++;
    ALOG("SWAP PROBE %u -- which argument holds the composited frame?", nvSwapProbes);
    nvAccelResStats(a1, "a1");
    nvAccelResStats(a2, "a2");
}

static unsigned nvFlipWhy = 0;
#define NVFLIPWHY(...) do { if (nvFlipWhy < 20) { nvFlipWhy++; ALOG(__VA_ARGS__); } } while (0)

#define NVSCANOUT_COPY_MAX 120
static unsigned nvScanoutCopies = 0;
#ifdef NMX_XEGFX
// over XeGfx this copy is how WindowServer's frames reach the panel (N-254), not a bring-up probe: no cap, counted
static SInt64 gCntScanoutCopies;
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_scanout_copies, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntScanoutCopies,
            "composited frames copied onto the boot framebuffer by the swap path");
// the copy runs on ws_main_thread, so its cost is WindowServer's frame time: last, max, total in us, and self-copies skipped
static SInt64 gScanoutLastUs, gScanoutMaxUs, gScanoutSumUs, gCntScanoutSelf;
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_scanout_last_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gScanoutLastUs, "last scanout copy, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_scanout_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gScanoutMaxUs, "slowest scanout copy, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_scanout_sum_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gScanoutSumUs, "all scanout copies, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_scanout_self, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntScanoutSelf,
            "swaps whose source was the scanout itself (copy skipped)");
// the display-pipe copy path (performTransaction): copy/transaction/gap times in us, and the copy implementation switch
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_copy_last_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopCopyLastUs, "last display-pipe copy, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_copy_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopCopyMaxUs, "slowest display-pipe copy, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_copy_sum_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopCopySumUs, "all display-pipe copies, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_txn_last_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopTxnLastUs, "last display-pipe transaction, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_txn_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopTxnMaxUs, "slowest display-pipe transaction, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_txn_sum_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopTxnSumUs, "all display-pipe transactions, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_gap_last_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopGapLastUs, "gap since the previous display-pipe transaction, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_gap_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopGapMaxUs, "longest gap between display-pipe transactions, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_gap_sum_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopGapSumUs, "all gaps between display-pipe transactions, us");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_memcpy, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopMemcpy, 0,
           "1 = copy the frame with memcpy (default), 0 = the word-by-word loop");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_vblank, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopVblank, 0,
           "1 = copy each frame right after the panel's vblank (default), 0 = copy as soon as the transaction arrives");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_flip, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeFlip, 0,
    "1 = flip the compositor's own pages through reserved GGTT slots (zero copy), 0 = CPU copy (default)");
// K9: deferred zero-copy flip (plan 2): the display thread only queues the frame, a worker waits for GT idle
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_defer, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeDefer, 0,
    "1 = defer the Intel zero-copy plane write to a worker that waits for the GPU to be idle, 0 = synchronous flip (default)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_wait_idle, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeWaitIdle, 0,
    "1 = the deferred flip waits for the GPU to be idle before the plane write (default), 0 = arm without ordering");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_idle_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeIdleMs, 0,
    "longest wait for the GPU to be idle in the deferred flip, ms (on a timeout the frame is armed anyway)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_report_busy, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeReportBusy, 0,
    "1 = isTransactionComplete is false while a deferred flip is queued/in flight (default), 0 = always complete");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_snap, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeSnap, 0,
    "1 = a deferred flip waits for the GPU work submitted before its transaction (default), 0 = for the whole GPU to idle");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_snap_waits, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeSnapWaits, "deferred flips ordered on their fence snapshot");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_snap_timeouts, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeSnapTimeouts, "fence snapshots not done within idle_ms (armed anyway)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_snap_fallback, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeSnapFallback, "snapshots unusable (overflow): the idle poll instead");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_snap_fences, CTLFLAG_RD | CTLFLAG_LOCKED, &gXeSnapFencesLast, "fences in the last snapshot waited for");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_mark_last_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gXeMarkWaitLastUs, "last deferred-flip wait for its surface mark, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_mark_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gXeMarkWaitMaxUs, "longest deferred-flip wait for its surface mark, us");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_tile4, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeTile4, 0,
    "1 = WindowServer's scanout surfaces are drawn and scanned Tile4, 0 = linear (default; the plugin re-lays them out)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_tile4_plane, CTLFLAG_RD | CTLFLAG_LOCKED, &gXePlaneTile4, 0, "the plane's layout: -1 unknown, 0 linear, 1 Tile4, 2 Tile4 + RC CCS");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_tile4_frames, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeTile4Frames, "frames flipped Tile4");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_tile4_switches, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeTile4Switches, "plane layout changes (each a plane-only commit)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_tile4_fail, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeTile4Fail, "plane layout changes the core refused");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_colour, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopColour, 0,
           "37.28: 1 = commit the transactions' colour state to the pipe (degamma, CSC, gamma), 0 = note and log only");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_colour_mtx, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopColourMtx, 0,
           "37.28: colour matrix layout, bit 0: 3x3 then offsets (else 3x4 row-major), bit 1: transposed");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_colour_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopColourMs, 0,
           "37.28: at least this many ms between two colour commits");
NVACCEL_CNT(nvaccel_iop_colour_tx,      gCntColourTx,      "37.28: transactions carrying colour state");
NVACCEL_CNT(nvaccel_iop_colour_changes, gCntColourChanges, "37.28: colour state changes noted");
NVACCEL_CNT(nvaccel_iop_colour_applied, gCntColourApplied, "37.28: colour commits the core made");
NVACCEL_CNT(nvaccel_iop_colour_same, gCntColourSame, "37.29: colour changes skipped, same state as the last commit");
NVACCEL_CNT(nvaccel_iop_colour_fail,    gCntColourFail,    "37.28: colour commits refused");
NVACCEL_CNT(nvaccel_iop_colour_last_us, gColourLastUs,     "37.28: the last colour commit, us");
NVACCEL_CNT(nvaccel_iop_colour_max_us,  gColourMaxUs,      "37.28: the longest colour commit, us");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_ccs, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeCcs, 0,
           "37.14: 1 = scan the plugin's compressed (MTL RC CCS) images of scanout surfaces");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_ccs_frames, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeCcsFrames, "frames scanned compressed");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_ccs_regs, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeCcsRegs, "compressed images registered");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_ccs_fail, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeCcsFail, "compressed images or frames refused");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_markonly, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeMarkOnly, 0,
    "1 = while WindowServer's surface marks are live a deferred flip waits only for its own mark (default), 0 = the fence snapshot too");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_markonly_flips, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeMarkOnly, "deferred flips that waited only for their surface mark");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_mark_timeouts, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeMarkTimeouts, "deferred flips whose surface mark was not released within mark_ms");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_mark_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeMarkMs, 0, "§37.29: longest wait for a frame's composite before it is armed anyway, ms");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_boost_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeBoostUs, 0, "§37.29: a composite not finished this long after its flip was taken raises the GPU clock floor (0 = never)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_boost_hold_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeBoostHoldMs, 0, "§37.29: the floor goes back this long after the last late frame");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_boost_mhz, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeBoostMhz, 0, "§37.29: the raised floor, MHz (0 = the maximum)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_boost_floor, CTLFLAG_RD | CTLFLAG_LOCKED, &gXeBoostFloor, 0, "§37.29: the floor the boost holds now, MHz (0 = not raised)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_boosts, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeBoosts, "§37.29: times the GPU clock floor was raised");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_late, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeLate, "§37.29: deferred flips whose composite was not finished after boost_us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_late_cleared, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeLateCleared, "§37.29: composites a flip stopped waiting for that finished later");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_xe_early, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopXeEarly, 0,
    "E2: 1 = signal a deferred flip at its plane write once WindowServer rotates >= 3 surfaces (default), 0 = after the latch");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_early_signals, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeEarlySignals, "E2: deferred flips signalled before their latch");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_early_hazards, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeEarlyHazards, "E2: frames on the surface scanned during the previous early-signalled arm");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_defer_queued, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeDeferQueued, "frames handed to the deferred flip worker");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_defer_armed, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeDeferArmed, "deferred frames that reached the panel");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_defer_coalesced, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeDeferCoalesced, "queued deferred frames replaced by a newer one");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_defer_dropped, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeDeferDropped, "deferred frames that never reached the panel");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_defer_signals, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeDeferSignals, "display-pipe transaction interrupts signalled by the deferred flip worker");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_defer_forced, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeDeferForced, "deferred flips whose busy state was dropped by the stuck-worker escape hatch");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_defer_max_depth, CTLFLAG_RD | CTLFLAG_LOCKED, &gXeDeferQMaxDepth, "longest deferred flip queue, frames");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_idle_waits, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeDeferIdleWait, "deferred flips that waited for GT idle successfully");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_idle_forced, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXeDeferIdleForced, "deferred flips armed without a GT-idle confirmation (timeout)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_idle_last_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gXeDeferIdleLastUs, "last GT-idle wait, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_idle_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gXeDeferIdleMaxUs, "longest GT-idle wait, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_arm_last_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gXeDeferArmLastUs, "last deferred arm+latch, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_xe_arm_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gXeDeferArmMaxUs, "longest deferred arm+latch, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_vblank_waits, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntIopVblankWaits, "frames copied after a vblank wait");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_vblank_skips, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntIopVblankSkips, "frames copied without a vblank wait (no MMIO, gate off, or timeout)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_vblank_last_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopVblankLastUs, "wait for the last vblank, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_vblank_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopVblankMaxUs, "longest vblank wait, us");
// M3d: the adapter present path (docs/20-M3D-ACCEL.md).  `debug.xegfxaccel_present` is the one switch to turn the
// adapter's register writes off without touching anything else; the counters say what the adapter asked for.
SYSCTL_INT(_debug, OID_AUTO, nvaccel_present, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXePresent, 0,
           "M3d: accept adapter xgFlipPresent calls (1) or leave the plane untouched (0)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_ok, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPresentOk, "adapter frames programmed on head 4");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_fail, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPresentFail, "adapter presents that failed (previous frame kept)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_busy, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPresentBusy, "adapter presents refused because the K9b flip worker owns the plane");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_not_ready, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPresentNotReady, "adapter presents before XeGfxFbReady (no register write)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_badarg, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPresentBadArg, "adapter presents that did not fit the contract");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_latch_timeouts, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPresentLatchTimeouts, "adapter presents written but not latched inside 25 ms (previous frame put back)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_ggtt_writes, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPresentGgttWrites, "adapter presents programmed by a direct GGTT offset");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_phys_writes, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPresentPhysWrites, "adapter presents programmed through a reserved GGTT slot");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_last_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gXePresentLastUs, "last adapter present, us (map + plane write + latch)");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_present_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gXePresentMaxUs, "slowest adapter present, us");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_vblank_reads, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntVblankReads, "xgVblankCount/xgVblankTime reads that observed a new frame");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_vblank_wraps, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntVblankWraps, "frame-counter 32-bit wraps the accelerator extended");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_scanout_kms_ok, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntKmsScanoutOk, "xgGetScanoutInfo imports of the adapter scanout");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_scanout_kms_not_ready, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntKmsScanoutNotReady, "xgGetScanoutInfo answers that were not ready");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_cursor_requests, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntCursorRequests, "xgCursorImage requests (skeleton: validated, not programmed)");
// how far CoreDisplay gets with the display pipe (thanhnndev: it submits transactions only after AGDC 0x2001 is accepted)
SInt64 gCntPipeInit, gCntPipeValidate, gCntPipeComplete, gCntPipePerform;
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_pipe_init, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPipeInit, "NVDisplayPipe::initFramebufferResource calls");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_pipe_validate, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPipeValidate, "validateTransaction calls");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_pipe_complete, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPipeComplete, "isTransactionComplete calls");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_pipe_perform, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntPipePerform, "performTransaction calls");
SYSCTL_QUAD(_debug, OID_AUTO, xegfxaccel_dm_dup_sleep_skip, CTLFLAG_RD | CTLFLAG_LOCKED, &gCntDmDupSleepSkip, "duplicate display_mode_will_change skipped while asleep");
static int xegfxaccel_dm_state_sysctl SYSCTL_HANDLER_ARGS
{
    char buf[128];
    uint32_t mc = 0xffffffffu, aflags = 0u, fbc = 0xffffffffu;
    if (NVAccel *a = NVAccel::gAccel) {
        aflags = *reinterpret_cast<const volatile uint32_t *>(reinterpret_cast<const uint8_t *>(a) + 0xc78);
        if (NVDisplayMachine *dm = a->fDM) {
            fbc = *reinterpret_cast<const volatile uint32_t *>(reinterpret_cast<const uint8_t *>(dm) + 0x108);
            mc  = *reinterpret_cast<const volatile uint32_t *>(reinterpret_cast<const uint8_t *>(dm) + 0x10c);
        }
    }
    snprintf(buf, sizeof(buf), "fbc=%u mc=%u flags=0x%x will=%lld did=%lld dup_skip=%lld",
             fbc, mc, aflags, (long long)gCntDmWillChange, (long long)gCntDmDidChange, (long long)gCntDmDupSleepSkip);
    return sysctl_handle_string(oidp, buf, sizeof(buf), req);
}
SYSCTL_PROC(_debug, OID_AUTO, xegfxaccel_dm_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, xegfxaccel_dm_state_sysctl, "A", "DisplayMachine mode-change counter & accel flags");
#endif
#ifdef NMX_XEGFX
// Every 5 s the counters go to XeGfx's NVRAM trace (xegfx-accel) when they changed: N-258 and N-260 froze with the
// unified log lost, so the last line in NVRAM dates the freeze against the frames WindowServer had sent
static struct thread_call *gXeTraceCall;
static IOService *gXeResident;
static void nvXeTraceFire(void *, void *)
{
    static char last[96];
    char b[96];
    snprintf(b, sizeof(b), "copies %lld pipe %lld/%lld/%lld/%lld iop4 %lld vm %lld", (long long)gCntScanoutCopies,
             (long long)gCntPipeInit, (long long)gCntPipeValidate, (long long)gCntPipeComplete, (long long)gCntPipePerform,
             (long long)gCntIopOkHead[4], (long long)gCntVmAlloc);
    if (strcmp(b, last) != 0) {
        if (!gXeResident)
            if (OSDictionary *m = IOService::serviceMatching("XeGfxResident")) {
                gXeResident = IOService::copyMatchingService(m);   // kept for the boot: the accelerator never unloads
                m->release();
            }
        if (gXeResident) {
            const OSSymbol *fn = OSSymbol::withCStringNoCopy("xgTrace");
            if (fn && gXeResident->callPlatformFunction(fn, false, b, nullptr, nullptr, nullptr) == kIOReturnSuccess)
                strlcpy(last, b, sizeof(last));
            if (fn) fn->release();
        }
    }
    uint64_t dl;
    clock_interval_to_deadline(5, 1000000000u, &dl);
    thread_call_enter_delayed(gXeTraceCall, dl);
}
static void nvXeTraceStart(void)
{
    if (gXeTraceCall) return;
    gXeTraceCall = thread_call_allocate(&nvXeTraceFire, nullptr);
    if (gXeTraceCall) nvXeTraceFire(nullptr, nullptr);
}
#endif

static bool nvAccelCopyToScanout(IOAccelResource2 *res)
{
#ifndef NMX_XEGFX
    if (nvScanoutCopies >= NVSCANOUT_COPY_MAX) return false;
#endif
    if (!res) return false;
    NVAccel *a = NVAccel::gAccel;
    if (!a || !a->fFB) { NVFLIPWHY("copyToScanout: no accelerator/framebuffer"); return false; }
    if (gNvHeadsPiped & (gNvHeadsPiped - 1)) { NVFLIPWHY("copyToScanout: refused -- heads piped 0x%x, no way to tell whose frame this is", gNvHeadsPiped); return false; }
    NVVidMemory *vm = nvres_vidmem(res);
    if (!vm || !vm->fKva) { NVFLIPWHY("copyToScanout: source has no kva"); return false; }

    const unsigned char *rr = (const unsigned char *)res;
    const unsigned w     = *(const volatile unsigned short *)(rr + 0xb0);
    const unsigned h     = *(const volatile unsigned short *)(rr + 0xb2);
    const unsigned pitch = *(const volatile unsigned int   *)(rr + 0xb8);
    if (!w || !h || pitch < 4) { NVFLIPWHY("copyToScanout: source geometry %ux%u pitch %u", w, h, pitch); return false; }

    struct NVRMVramRequest q;
    for (unsigned i = 0; i < sizeof q; i++) ((volatile unsigned char *)&q)[i] = 0;
    q.version = NVRM_VRAM_ABI_VERSION;
    IOReturn ret = a->askFramebufferForScanout(&q);
    if (ret != kIOReturnSuccess || !q.kva || !q.pitch) {
        NVFLIPWHY("copyToScanout: framebuffer would not describe its scanout (0x%x kva %p pitch %u)",
                  (unsigned)ret, q.kva, q.pitch);
        return false;
    }

#ifdef NMX_XEGFX
    if (nvXeIsKmsFB(a->fFB) &&
        (w != q.width || h != q.height || (pitch & 3u) || (q.pitch & 3u) || pitch < (uint64_t)w * 4 ||
         q.pitch < (uint64_t)q.width * 4 || vm->fBytes < (uint64_t)pitch * h ||
         q.actualSize < (uint64_t)q.pitch * q.height)) {
        NVFLIPWHY("copyToScanout: KMS geometry or backing length mismatch -- frame rejected");
        return false;
    }
#endif

#ifdef NMX_XEGFX
    // a swap with an empty a2 names the scanout itself (a1): copying it onto itself reads 16 MB of write-combined
    // memory, ~0.8 s on ws_main_thread every other swap (N-255..N-280), and changes nothing on the panel
    if (vm->fScanout || (const void *)vm->fKva == (const void *)q.kva) {
        OSAddAtomic64(1, &gCntScanoutSelf);
        return true;
    }
    const uint64_t t0 = mach_absolute_time();
#endif
    const unsigned rows = (h < q.height) ? h : q.height;
    const unsigned rowb = ((pitch < q.pitch) ? pitch : q.pitch) & ~3u;
    const unsigned words = rowb / 4;
    const unsigned spr = pitch / 4, dpr = q.pitch / 4;
    const volatile unsigned int *s = (const volatile unsigned int *)vm->fKva;
    volatile unsigned int *d = (volatile unsigned int *)q.kva;
    for (unsigned y = 0; y < rows; y++) {
        const volatile unsigned int *sp = s + (unsigned long)y * spr;
        volatile unsigned int *dp = d + (unsigned long)y * dpr;
        for (unsigned x = 0; x < words; x++) dp[x] = sp[x];
    }
    nvScanoutCopies++;
#ifdef NMX_XEGFX
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    const SInt64 us = (SInt64)(ns / 1000);
    gScanoutLastUs = us;
    if (us > gScanoutMaxUs) gScanoutMaxUs = us;
    OSAddAtomic64(us, &gScanoutSumUs);
    OSAddAtomic64(1, &gCntScanoutCopies);
    if (nvScanoutCopies <= 3)
#else
    if (nvScanoutCopies <= 3 || nvScanoutCopies == NVSCANOUT_COPY_MAX)
#endif
        ALOG("*** COPIED THE COMPOSITED FRAME ONTO THE PANEL *** #%u: %ux%u, %u rows x %u bytes, "
             "src kva %p pitch %u -> scanout kva %p phys 0x%llx pitch %u%s",
             nvScanoutCopies, w, h, rows, rowb, vm->fKva, pitch, q.kva,
             (unsigned long long)q.phys, q.pitch,
             nvScanoutCopies == NVSCANOUT_COPY_MAX ? "  [CAP REACHED -- stopping, panel keeps this frame]" : "");
    return true;
}

#ifdef NMX_XEGFX
bool nvAccelXeSwapCopy(IOAccelResource2 *source)
{
    NVAccel *a = NVAccel::gAccel;
    if (!a || !nvXeIsKmsFB(a->fFB)) return false;
    // submitSwapCopy's second resource is the completed composite. A black
    // frame is valid; the old front buffer is never a substitute for it.
    if (!nvAccelCopyToScanout(source))
        NVFLIPWHY("KMS swap: no valid completed swap source; keeping the previous frame");
    return true; // Handled even on rejection: never fall back to the old front.
}
#endif

static bool nvAccelFlipTo(IOAccelResource2 *res)
{
    if (!res) { NVFLIPWHY("nvAccelFlipTo: no resource"); return false; }
    NVAccel *a = NVAccel::gAccel;
    if (!a || !a->fFB) { NVFLIPWHY("nvAccelFlipTo: accel %p fFB %p", a, a ? a->fFB : nullptr); return false; }
    if (gNvHeadsPiped & (gNvHeadsPiped - 1)) { NVFLIPWHY("nvAccelFlipTo: refused -- heads piped 0x%x, no way to tell whose surface this is", gNvHeadsPiped); return false; }
    NVVidMemory *vm = nvres_vidmem(res);
    if (!vm || !vm->fRmHandle) {
        NVFLIPWHY("nvAccelFlipTo: vm %p fRmHandle %p -- the composited surface has no RM memory to flip to",
                  vm, vm ? vm->fRmHandle : nullptr);
        return false;
    }
    if (vm->fScanout) { NVFLIPWHY("nvAccelFlipTo: already the scanout"); return false; }

    const unsigned char *r = (const unsigned char *)res;
    const unsigned w     = *(const volatile unsigned short *)(r + 0xb0);
    const unsigned h     = *(const volatile unsigned short *)(r + 0xb2);
    const unsigned pitch = *(const volatile unsigned int   *)(r + 0xb8);
    if (!w || !h || !pitch) { NVFLIPWHY("nvAccelFlipTo: geometry %ux%u pitch %u", w, h, pitch); return false; }

    struct NVRMFlipRequest f;
    volatile unsigned char *z = (volatile unsigned char *)&f;
    for (unsigned i = 0; i < sizeof f; i++) z[i] = 0;
    f.version = NVRM_FLIP_ABI_VERSION;
    f.kapiMemory = vm->fRmHandle; f.allocationCookie = vm->fAllocationCookie;
    f.width = w; f.height = h; f.pitch = pitch;

    const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_FLIP_FN);
    if (!sym) { NVFLIPWHY("nvAccelFlipTo: OSSymbol allocation failed"); return false; }
    IOReturn rr = a->fFB->callPlatformFunction(sym, false, &f, nullptr, nullptr, nullptr);
    sym->release();
    if (rr != kIOReturnSuccess) {
        NVFLIPWHY("nvAccelFlipTo: framebuffer refused the flip (0x%x, flipResult %d) for %ux%u pitch %u kapiMemory %p",
                  (unsigned)rr, f.flipResult, w, h, pitch, vm->fRmHandle);
        return false;
    }
    NVFLIPWHY("nvAccelFlipTo: *** FLIPPED *** to %ux%u pitch %u kapiMemory %p (flipResult %d)",
              w, h, pitch, vm->fRmHandle, f.flipResult);
    nvAccelSampleFront(vm, w, h, pitch);
    return true;
}

IOReturn NVAccel::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fn && p1 && fn->isEqualTo(NVACCEL_SS_FN))
        return nvAccelSurfVram((struct NVRMSurfShareEsc *)p1, (task_t)p2, (unsigned)(uintptr_t)p3);
#ifdef NMX_XEGFX
    // M3d: the adapter -> accelerator direction (XeGfxDisplay.kext finds this object through the XeGfxAccelPresent
    // property).  These are the only entry points that can write PLANE_SURF_1_A on the adapter's behalf; each one is
    // gated by nvXePresentReady() (XeGfxFbReady), so a call before the adapter has claimed its mode and scanout
    // touches no register.  Contract and error codes: docs/20-M3D-ACCEL.md.  xgFlipPresent may block up to ~25 ms
    // (vblank latch wait) and must be called from thread context; flags bit1 makes it return immediately.
    if (fn) {
        if (fn->isEqualTo("xgFlipPresent"))     return nvXePresent((struct XeGfxPresent *)p1);
        if (fn->isEqualTo("xgVblankCount"))     return nvXeVblankCount(p1, p2);
        if (fn->isEqualTo("xgVblankTime"))      return nvXeVblankTime(p1, p2);
        if (fn->isEqualTo("xgGetPresentInfo"))  return nvXeGetPresentInfo((struct XeGfxPresentInfo *)p1);
        if (fn->isEqualTo("xgCursorImage"))     return nvXeCursor((struct XeGfxCursorImage *)p1);
    }
#endif
    return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

NM_TAHOE_FWD_DEFS
