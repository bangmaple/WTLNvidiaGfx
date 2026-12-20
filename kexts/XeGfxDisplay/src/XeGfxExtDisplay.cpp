/*
 * XeGfxExtDisplay.cpp -- X3 (extdisp-extend-20261215): XeGfxExtFramebuffer, the external display (pipe B) as its own
 * IOFramebuffer.  See XeGfxExtDisplay.h.  Nothing here runs unless the core published an XeGfxExtDisplayNub, which
 * it only does with NVRAM xegfx-disp-extend=1 and an external display connected at boot.
 *
 * Stage A scope: modes from the monitor's EDID (as the core filtered them), one scanout sized for the largest mode,
 * PLANE_SURF_1_B pointed at it by the core, EDID through getDDCBlock, a timer vblank at the mode's refresh, the native
 * IOGraphics power path.  No hardware cursor, no gamma, no hotplug.  This kext writes no display register.
 */

#include "XeGfxExtDisplay.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <string.h>
#include <pexpert/pexpert.h>          /* PE_parse_boot_argn */

extern int gH10RotRasters;           /* hotplug-h10: debug.xegfxdisplay_rot_rasters (XeGfxDisplay.cpp) */
extern int gH11RotScaled;           /* hotplug-h11: debug.xegfxdisplay_rot_scaled (XeGfxDisplay.cpp) */
extern int gH3RotModes;               /* hotplug-h3: debug.xegfxdisplay_rot_modes (XeGfxDisplay.cpp) */

/* IOFramebuffer keeps a detailed timing's mode id in the first reserved word (as XeGfxDisplay.cpp names it) */
#ifndef detailedTimingModeID
#define detailedTimingModeID __reservedA[0]
#endif

extern int gH5Trace, gH5Budget;        /* hotplug-h9: the same sysctls as the built-in trace (XeGfxDisplay.cpp) */
static uint64_t h7Ms(void) { uint64_t a, ns; clock_get_uptime(&a); absolutetime_to_nanoseconds(a, &ns); return ns / 1000000u; }
#define H7_NOISY(sel) ((sel) == 'hdcs' || (sel) == 'hdcp' || (sel) == 'sHDC' || (sel) == 'crsr' || (sel) == 'mirr')
static bool gH7Probed, gH7InfoLogged;
#define H7(fmt, ...) do { if (gH5Trace && gH5Budget > 0) { gH5Budget--; \
    IOLog(XEGFX_DISPLAY_LOG_PREFIX "hotplug-h10: ext%s up %llu ms edid %u online %d " fmt "\n", fIdx >= 2 ? "/2" : "", \
          (unsigned long long)h7Ms(), (unsigned)fEdidLen, fOnline ? 1 : 0, ##__VA_ARGS__); } } while (0)
#define H7_PROBE() do { if (!gH7Probed) { gH7Probed = true; H7("FIRST IOGraphics call"); } } while (0)

#define XXLOG(fmt, ...) IOLog(XEGFX_DISPLAY_LOG_PREFIX "X3%s: " fmt "\n", fIdx >= 2 ? "/2" : "", ##__VA_ARGS__)	/* X4: "X3/2" = pipe C */

OSDefineMetaClassAndStructors(XeGfxExtFramebuffer, IOFramebuffer)

/*
 * Same test as XeGfxFramebuffer's xgKernelPointerOk (a canonical kernel-half address).  The X3 build first required
 * >= 0xffffff8000000000 and so refused the core's tables: XeGfx.kext lives in the Aux KC at 0xffffff7f9..., below that
 * bound (hardware log 12-15 18:29, "KAPI pointers not in kernel memory").  The tables' magic/version/size are what
 * prove them; this only rejects NULL, user and misaligned values.
 */
static bool
xxKernelPointer(uint64_t p)
{
    return p != 0 && (p >> 48) == 0xffffull && (p & 7u) == 0;
}

static uint32_t
xxPitch(uint32_t w)
{
    return (w * 4u + 255u) & ~255u;        /* = the core's KAPI scanout pitch */
}

static uint64_t
xxNowNs(void)
{
    uint64_t abs = mach_absolute_time(), ns = 0;
    absolutetime_to_nanoseconds(abs, &ns);
    return ns;
}

IOService *
XeGfxExtFramebuffer::probe(IOService *provider, SInt32 *score)
{
    if (!provider || !OSDynamicCast(OSData, provider->getProperty("xegfx-kms-ext-kapi")))
        return nullptr;
    if (score && *score < 10000)
        *score = 10000;
    return this;
}

bool
XeGfxExtFramebuffer::readKapi(IOService *provider)
{
    OSData *e = OSDynamicCast(OSData, provider->getProperty("xegfx-kms-ext-kapi"));
    OSData *k = OSDynamicCast(OSData, provider->getProperty("xegfx-kms-kapi"));
    uint64_t ep = 0, kp = 0;

    if (!e || e->getLength() != sizeof(ep) || !k || k->getLength() != sizeof(kp)) {
        XXLOG("nub has no X3/KMS KAPI pointers");
        return false;
    }
    memcpy(&ep, e->getBytesNoCopy(), sizeof(ep));
    memcpy(&kp, k->getBytesNoCopy(), sizeof(kp));
    if (!xxKernelPointer(ep) || !xxKernelPointer(kp)) {
        XXLOG("KAPI pointers not in kernel memory (0x%llx 0x%llx)", ep, kp);
        return false;
    }
    const struct XeGfxX3Kapi *x3 = (const struct XeGfxX3Kapi *)(uintptr_t)ep;
    const struct XeGfxKmsKapi *km = (const struct XeGfxKmsKapi *)(uintptr_t)kp;
    if (x3->magic != XEGFX_X3_KAPI_MAGIC || x3->version != XEGFX_X3_KAPI_VERSION ||
        x3->size != sizeof(struct XeGfxX3Kapi) || !x3->getInfo || !x3->getEdid || !x3->getMode ||
        !x3->setMode || !x3->present) {
        XXLOG("X3 KAPI header mismatch (magic 0x%x version %u size %u)", x3->magic, x3->version, x3->size);
        return false;
    }
    if (!xegfxKmsHasScanout(km)) {
        XXLOG("KMS KAPI has no scanout extension");
        return false;
    }
    fX3 = x3;
    fKapi = km;
    return true;
}

static void
xxTiming(const struct XeGfxX3Mode *m, IODetailedTimingInformationV2 *dt)
{
    bzero(dt, sizeof(*dt));
    dt->pixelClock = (UInt64)m->clockKHz * 1000ull;
    dt->minPixelClock = dt->maxPixelClock = dt->pixelClock;   /* equal, as XeGfxFramebuffer (setVBLTiming) */
    dt->horizontalActive = m->hdisplay;
    dt->horizontalBlanking = m->htotal - m->hdisplay;
    dt->horizontalSyncOffset = m->hsyncStart - m->hdisplay;
    dt->horizontalSyncPulseWidth = m->hsyncEnd - m->hsyncStart;
    dt->verticalActive = m->vdisplay;
    dt->verticalBlanking = m->vtotal - m->vdisplay;
    dt->verticalSyncOffset = m->vsyncStart - m->vdisplay;
    dt->verticalSyncPulseWidth = m->vsyncEnd - m->vsyncStart;
    dt->horizontalSyncConfig = (m->flags & 1u) ? kIOSyncPositivePolarity : 0;
    dt->verticalSyncConfig = (m->flags & 2u) ? kIOSyncPositivePolarity : 0;
    dt->signalConfig = kIODigitalSignal;
    dt->numLinks = 1;
    dt->bitsPerColorComponent = 8;
}

bool
XeGfxExtFramebuffer::buildModes(bool allowOffline)
{
    struct XeGfxX3Info info;
    bzero(&info, sizeof(info));
    info.size = sizeof(info);
    uint32_t rc = fX3->getInfo(fX3->ctx, &info);
    if (rc != XEGFX_OK || (!info.connected && !allowOffline) || info.modeCount == 0) {
        XXLOG("getInfo 0x%x connected %u modes %u: nothing to drive", rc, info.connected, info.modeCount);
        return false;
    }
    fModeCount = 0;
    fCur = -1;
    for (uint32_t i = 0; i < info.modeCount && fModeCount < XEGFX_X3_MAX_MODES; i++) {
        Mode *m = &fModes[fModeCount];
        bzero(m, sizeof(*m));
        if (fX3->getMode(fX3->ctx, i, &m->x) != XEGFX_OK || !m->x.hdisplay || !m->x.vdisplay || !m->x.clockKHz)
            continue;
        if (m->x.htotal <= m->x.hdisplay || m->x.vtotal <= m->x.vdisplay)
            continue;
        m->id = (IODisplayModeID)(i + 1);       /* the core's mode index + 1: stable for the boot */
        m->pitch = xxPitch(m->x.hdisplay);
        xxTiming(&m->x, &m->dt);
        if ((int32_t)i == info.modeCur)
            fCur = (int)fModeCount;
        fModeCount++;
    }
    if (fCur < 0) {
        XXLOG("the core's current mode %d is not in the list", info.modeCur);
        return false;
    }
    uint32_t n = 0;
    if (fX3->getEdid(fX3->ctx, fEdid, sizeof(fEdid), &n) == XEGFX_OK && n >= 128)
        fEdidLen = n - n % 128u;
    fWidthMm = info.widthMm;
    fHeightMm = info.heightMm;
    fGen = info.reserved[0];   /* X3k */
    if (allowOffline)
        fOnline = info.connected != 0;   /* X4: the idle pipe C instance starts offline */
    if ((!fWidthMm || !fHeightMm) && fEdidLen >= 128) {
        fWidthMm = fEdid[21] * 10u;
        fHeightMm = fEdid[22] * 10u;
    }
    if (fWidthMm > 2000 || fHeightMm > 2000)
        fWidthMm = fHeightMm = 0;
    XXLOG("%u mode(s), current %ux%u@%u.%03u (id %d), EDID %u B, %ux%u mm, pipe %u", fModeCount,
          fModes[fCur].x.hdisplay, fModes[fCur].x.vdisplay, fModes[fCur].x.refreshMHz / 1000u,
          fModes[fCur].x.refreshMHz % 1000u, (int)fModes[fCur].id, fEdidLen, fWidthMm, fHeightMm, info.pipe);
    if (fEdidLen >= 128)
        H7("EDID valid now (%u B)", (unsigned)fEdidLen);
    if (fEdidLen >= 128) {
        if (OSData *d = OSData::withBytes(fEdid, fEdidLen)) {
            setProperty("XeGfxExtEdid", d);       /* for diagnostics; IODisplay reads it through getDDCBlock */
            d->release();
        }
    }
    return true;
}

bool
XeGfxExtFramebuffer::allocScanout()
{
    XeGfxKmsAllocScanoutFn alloc = xegfxKmsAllocScanout(fKapi);
    uint32_t maxW = 0, maxH = 0;

    if (!alloc)
        return false;
    for (uint32_t i = 0; i < fModeCount; i++) {
        if (fModes[i].x.hdisplay > maxW) maxW = fModes[i].x.hdisplay;
        if (fModes[i].x.vdisplay > maxH) maxH = fModes[i].x.vdisplay;
    }
    if (maxW > XEGFX_KMS_SCANOUT_MAX_WIDTH) maxW = XEGFX_KMS_SCANOUT_MAX_WIDTH;
    if (maxH > XEGFX_KMS_SCANOUT_MAX_HEIGHT) maxH = XEGFX_KMS_SCANOUT_MAX_HEIGHT;
    while ((uint64_t)xxPitch(maxW) * maxH > (40ull << 20) && maxH > fModes[fCur].x.vdisplay)
        maxH = fModes[fCur].x.vdisplay;         /* keep contiguous allocations at a size the main panel got */
    bzero(&fSo, sizeof(fSo));
    uint32_t rc = alloc(fKapi->ctx, maxW, maxH, 4, XEGFX_KMS_SCANOUT_FLAG_ZERO, &fSo);
    if (rc != XEGFX_OK) {
        XXLOG("scanout %ux%u: 0x%x; trying the current mode only", maxW, maxH, rc);
        maxW = fModes[fCur].x.hdisplay;
        maxH = fModes[fCur].x.vdisplay;
        bzero(&fSo, sizeof(fSo));
        rc = alloc(fKapi->ctx, maxW, maxH, 4, XEGFX_KMS_SCANOUT_FLAG_ZERO, &fSo);
    }
    if (rc != XEGFX_OK || !fSo.phys || !fSo.kva || !fSo.length || fSo.phys + fSo.length > 0x100000000ull) {
        XXLOG("scanout allocation failed (0x%x)", rc);
        bzero(&fSo, sizeof(fSo));
        return false;
    }
    fSoHandle = fSo.surfaceId;
    fSoGgtt = fSo.reserved;
    /* every mode whose pixels do not fit the allocation is dropped (the current one always fits) */
    uint32_t keep = 0;
    IODisplayModeID curId = fModes[fCur].id;
    for (uint32_t i = 0; i < fModeCount; i++) {
        if ((uint64_t)fModes[i].pitch * fModes[i].x.vdisplay > fSo.length)
            continue;
        fModes[keep++] = fModes[i];
    }
    fModeCount = keep;
    fCur = modeIndex(curId);
    XXLOG("scanout handle 0x%x %ux%u, %llu bytes at phys 0x%llx ggtt 0x%x; %u mode(s) fit", fSoHandle, maxW, maxH,
          (unsigned long long)fSo.length, (unsigned long long)fSo.phys, fSoGgtt, fModeCount);
    setProperty("XeGfxExtScanoutHandle", (unsigned long long)fSoHandle, 32);
    setProperty("XeGfxExtScanoutBytes", (unsigned long long)fSo.length, 64);
    return fCur >= 0;
}

/* PLANE_SURF_1_B -> our scanout.  Cheap when already there (one register read in the core). */
uint32_t
XeGfxExtFramebuffer::present(const char *why)
{
    if (!fX3 || !fSoHandle)
        return XEGFX_ERR_NOT_READY;
    uint32_t rc = fX3->present(fX3->ctx, fSoHandle, 0);
    if (rc != fPresentRc || (rc == XEGFX_OK && !fPresented)) {
        XXLOG("present (%s): 0x%x", why, rc);
        setProperty("XeGfxExtPresentRc", (unsigned long long)rc, 32);
    }
    fPresentRc = rc;
    if (rc == XEGFX_OK && !fPresented) {
        fPresented = true;
        setProperty("XeGfxExtPresented", kOSBooleanTrue);
    }
    return rc;
}

int
XeGfxExtFramebuffer::modeIndex(IODisplayModeID id) const
{
    for (uint32_t i = 0; i < fModeCount; i++)
        if (fModes[i].id == id)
            return (int)i;
    /*
     * X4/X3q: IOGraphicsLib's own ID (0x80000000 + seed + index) for one of our unscaled rasters.  After a connect
     * change on the controller WindowServer may restore a display to it; refusing it takes the display offline.
     */
    for (uint32_t i = 0; i < fNPlain; i++)
        if (fPlainId[i] == id && fPlainBase[i] < fModeCount)
            return (int)fPlainBase[i];
    return -1;
}

uint32_t
XeGfxExtFramebuffer::periodUs() const
{
    uint32_t mhz = (fCur >= 0) ? fModes[fCur].x.refreshMHz : 60000u;
    if (mhz < 20000u || mhz > 250000u)
        mhz = 60000u;
    return (uint32_t)(1000000000ull / mhz);
}

void
XeGfxExtFramebuffer::l0Call(thread_call_param_t p0, thread_call_param_t)
{
    XeGfxExtFramebuffer *self = (XeGfxExtFramebuffer *)p0;
    if (!self || !self->fStarted)
        return;
    /* the accelerator (X3 build) registers head 5 only after this: IOFramebuffer::start() has long returned */
    self->setProperty("XeGfxL0Ready", kOSBooleanTrue);
    IOLog(XEGFX_DISPLAY_LOG_PREFIX "X3%s: XeGfxL0Ready (head %u may be paired)\n", self->fIdx >= 2 ? "/2" : "",
          4u + self->fIdx);
}

bool
XeGfxExtFramebuffer::start(IOService *provider)
{
    XXLOG("starting on %s", provider ? provider->getName() : "(none)");
    if (!provider)
        return false;
    fLock = IOLockAlloc();
    if (!fLock)
        return false;
    if (OSNumber *ix = OSDynamicCast(OSNumber, provider->getProperty("fb-index")))
        fIdx = ix->unsigned32BitValue() == 2 ? 2 : 1;   /* X4 */
    if (!readKapi(provider) || !buildModes(true) || !allocScanout())
        return false;
    XXLOG("fb-index %u, dependent index %u, accel head %u, %s at start", fIdx, fIdx, 4u + fIdx,
          fOnline ? "online" : "offline");
    (void)present("start");

    setProperty("XeGfxDisplayVersion", "0.6-x3");
    setProperty("XeGfxExtDisplay", kOSBooleanTrue);
    /*
     * X3d: the panel's dependent ID, index 1 -- two heads of one controller, as Apple's own framebuffers publish them.
     * Rev 1/2 gave this framebuffer its own ID with index 0, the same index as the panel; on the 12-15 20:12 boot
     * CoreDisplay's Framebuffer constructor then logged an [ERROR] from its DisplayPipe hash-map insert for FB 2 of 2
     * (a key collision), and WindowServer never sent pipe 1 a transaction although the pipe was active.  Boot-arg
     * xegfxx3depid=2 brings the separate-ID layout back for an A/B.
     */
    int sepId = 0;
    if (PE_parse_boot_argn("xegfxx3depid", &sepId, sizeof sepId) && sepId == 2) {
        setProperty("IOFBDependentID", 0x5845474600000002ull, 64);
        setProperty("IOFBDependentIndex", 0ull, 32);
    } else {
        setProperty("IOFBDependentID", 0x5845474600000001ull, 64);
        setProperty("IOFBDependentIndex", (unsigned long long)fIdx, 32);   /* X4: 1 (pipe B) or 2 (pipe C) */
    }
    fCurId = fModes[fCur].id;
    publishScalerCaps();   /* X3r: kIOScaleCanRotate -> Rotation in System Settings */
    if (!IOFramebuffer::start(provider)) {
        XXLOG("IOFramebuffer::start failed");
        return false;
    }
    fStarted = true;
    setProperty("XeGfxFbRegistered", kOSBooleanTrue);

    IOWorkLoop *wl = getWorkLoop();
    if (wl) {
        fVblTimer = IOTimerEventSource::timerEventSource(this, &XeGfxExtFramebuffer::vblTimerAction);
        if (fVblTimer && wl->addEventSource(fVblTimer) == kIOReturnSuccess) {
            fVblTimer->enable();
            fVblTimer->setTimeoutMS(1000);     /* keepalive re-present until a vblank client arrives */
        } else if (fVblTimer) {
            fVblTimer->release();
            fVblTimer = nullptr;
        }
    }
    fL0Call = thread_call_allocate(&XeGfxExtFramebuffer::l0Call, this);
    if (fL0Call) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(3000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(fL0Call, deadline);
    }
    XXLOG("ready: %ux%u, workloop %s, vblank timer %s", fModes[fCur].x.hdisplay, fModes[fCur].x.vdisplay,
          wl ? "yes" : "NO", fVblTimer ? "yes" : "NO");
    return true;
}

void
XeGfxExtFramebuffer::stop(IOService *provider)
{
    if (fL0Call) {
        /* as XeGfxFramebuffer: a call that is running keeps its thread_call (free fails), never freed under it */
        thread_call_cancel(fL0Call);
        if (thread_call_free(fL0Call))
            fL0Call = nullptr;
    }
    if (fVblTimer) {
        fVblTimer->cancelTimeout();
        if (IOWorkLoop *wl = getWorkLoop())
            wl->removeEventSource(fVblTimer);
        fVblTimer->release();
        fVblTimer = nullptr;
    }
    /* the placeholder back on PLANE_SURF_1_B; the scanout is freed only once that latched (a vblank or two), and
     * kept (leaked for the boot, as XeGfxFramebuffer does) when the core could not take it back */
    if (fX3 && fSoHandle) {
        if (fX3->present(fX3->ctx, 0, 0) == XEGFX_OK) {
            IOSleep(100);
            if (XeGfxKmsFreeScanoutFn fr = xegfxKmsFreeScanout(fKapi))
                (void)fr(fKapi->ctx, fSoHandle);
        }
        fSoHandle = 0;
    }
    fStarted = false;
    IOFramebuffer::stop(provider);
}

void
XeGfxExtFramebuffer::free()
{
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    IOFramebuffer::free();
}

IOReturn
XeGfxExtFramebuffer::enableController()
{
    if (!fSoHandle || fCur < 0)
        return kIOReturnNotReady;
    (void)present("enableController");
    initForPM();
    return kIOReturnSuccess;
}

/* ---- modes ---------------------------------------------------------------------------------------------- */

IOItemCount
XeGfxExtFramebuffer::getDisplayModeCount()
{
    return fModeCount + fNRotDT;
}

IOReturn
XeGfxExtFramebuffer::getDisplayModes(IODisplayModeID *all)
{
    if (!all)
        return kIOReturnBadArgument;
    for (uint32_t i = 0; i < fModeCount; i++)
        all[i] = fModes[i].id;
    for (uint32_t k = 0; k < fNRotDT; k++)
        all[fModeCount + k] = (IODisplayModeID)fRotDT[k].detailedTimingModeID;
    H7_PROBE();
    H7("getDisplayModes %u ids: first 0x%x last 0x%x (%u plain + %u scaled)", (unsigned)(fModeCount + fNRotDT),
       fModeCount ? (unsigned)fModes[0].id : 0u, fModeCount + fNRotDT ? (unsigned)all[fModeCount + fNRotDT - 1] : 0u,
       (unsigned)fModeCount, (unsigned)fNRotDT);
    return kIOReturnSuccess;
}

IOReturn
XeGfxExtFramebuffer::getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info)
{
    IOReturn r = getInformationForDisplayModeImpl(mode, info);
    H7_PROBE();
    if (r != kIOReturnSuccess || !gH7InfoLogged)
        H7("getInformationForDisplayMode 0x%x -> 0x%x flags 0x%x %ux%u", (unsigned)mode, (unsigned)r,
           info ? (unsigned)info->flags : 0u, info ? (unsigned)info->nominalWidth : 0u, info ? (unsigned)info->nominalHeight : 0u);
    gH7InfoLogged = true;
    return r;
}

IOReturn
XeGfxExtFramebuffer::getInformationForDisplayModeImpl(IODisplayModeID mode, IODisplayModeInformation *info)
{
    int k = rotIndex(mode);
    if (k >= 0 && info) {   /* X3r: a rotated desktop on base mode fRotBase[k] */
        const Mode *b = &fModes[fRotBase[k]];
        bzero(info, sizeof(*info));
        info->nominalWidth = fRotDT[k].horizontalScaled;
        info->nominalHeight = fRotDT[k].verticalScaled;
        info->refreshRate = (IOFixed1616)(((uint64_t)b->x.refreshMHz << 16) / 1000u);
        info->imageWidth = (UInt16)((fRotDT[k].scalerFlags & kIOScaleSwapAxes) ? fHeightMm : fWidthMm);
        info->imageHeight = (UInt16)((fRotDT[k].scalerFlags & kIOScaleSwapAxes) ? fWidthMm : fHeightMm);
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeNotPresetFlag;
        return kIOReturnSuccess;
    }
    int i = modeIndex(mode);
    if (i < 0 || !info)
        return kIOReturnBadArgument;
    const Mode *m = &fModes[i];
    bzero(info, sizeof(*info));
    info->nominalWidth = m->x.hdisplay;
    info->nominalHeight = m->x.vdisplay;
    info->refreshRate = (IOFixed1616)(((uint64_t)m->x.refreshMHz << 16) / 1000u);
    info->maxDepthIndex = 0;
    info->imageWidth = (UInt16)fWidthMm;
    info->imageHeight = (UInt16)fHeightMm;
    info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag;
    if (m->x.flags & 4u)
        info->flags |= kDisplayModeDefaultFlag | kDisplayModeNativeFlag;
    return kIOReturnSuccess;
}

IOReturn
XeGfxExtFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info)
{
    int k = rotIndex(mode);
    if (k >= 0 && info) {
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        info->flags = kIODetailedTimingValid | kIOScalingInfoValid;
        info->detailedInfo.v2 = fRotDT[k];
        return kIOReturnSuccess;
    }
    int i = modeIndex(mode);
    if (i < 0 || !info)
        return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    info->appleTimingID = kIOTimingIDInvalid;
    info->flags = kIODetailedTimingValid;
    info->detailedInfo.v2 = fModes[i].dt;
    return kIOReturnSuccess;
}

IOReturn
XeGfxExtFramebuffer::getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth)
{
    IODisplayModeID cur = fCurId ? fCurId : (fCur >= 0 ? fModes[fCur].id : 0);
    /*
     * X7b (hardware 12-16 03:48): a rotation request selects IOFBTransform and raises a connect change; IOGraphicsLib
     * then lists only the transformed modes, and WindowServer restores the display to our current mode first.  That was
     * still the unrotated base mode ("IOFBSetDisplayModeAndDepth: Failed to obtain mode info") and System Settings lost
     * the display.  Report the variant of the current base mode that matches the selected transform (rotated detailed
     * timing, or the base mode again for 0) as soon as setDetailedTimings has handed us the transformed timings.
     */
    if (fCur >= 0) {
        uint32_t want = 0;
        if (OSNumber *t = OSDynamicCast(OSNumber, getProperty("IOFBTransform")))
            want = t->unsigned32BitValue() & kIOScaleRotateFlags;
        if (want != fRot) {
            if (want == 0)
                cur = fModes[fCur].id;
            else
                for (uint32_t k = 0; k < fNRotDT; k++)
                    if (fRotBase[k] == (uint32_t)fCur && (fRotDT[k].scalerFlags & kIOScaleRotateFlags) == want) {
                        cur = (IODisplayModeID)fRotDT[k].detailedTimingModeID;
                        break;
                    }
        }
    }
    if (mode)
        *mode = cur;
    if (depth)
        *depth = 0;
    return kIOReturnSuccess;
}

IOReturn
XeGfxExtFramebuffer::setDisplayMode(IODisplayModeID mode, IOIndex depth)
{
    IOReturn r = setDisplayModeImpl(mode, depth);
    H7_PROBE();
    H7("setDisplayMode 0x%x depth %d -> 0x%x (cur 0x%x)", (unsigned)mode, (int)depth, (unsigned)r, (unsigned)fCurId);
    return r;
}

IOReturn
XeGfxExtFramebuffer::setDisplayModeImpl(IODisplayModeID mode, IOIndex depth)
{
    uint32_t rot = 0;
    int i = modeIndex(mode);
    const int k = rotIndex(mode);
    if (k >= 0) { i = fRotBase[k]; rot = fRotDT[k].scalerFlags & kIOScaleRotateFlags; }
    if (i < 0 || depth != 0)
        return kIOReturnBadArgument;
    if (i == fCur) {
        if (rot != fRot || mode != fCurId)
            XXLOG("rotation 0x%x -> 0x%x (mode id 0x%x on %ux%u)", fRot, rot, (unsigned)mode, fModes[i].x.hdisplay,
                  fModes[i].x.vdisplay);
        fRot = rot;
        fCurId = mode;
        setProperty("XeGfxExtRotation", (unsigned long long)fRot, 32);
        return kIOReturnSuccess;
    }
    uint32_t core = (uint32_t)fModes[i].id - 1u;
    uint64_t t0 = xxNowNs();
    uint32_t rc = fX3->setMode(fX3->ctx, core);
    XXLOG("setDisplayMode %ux%u@%u.%03u (core mode %u) -> 0x%x in %llu us", fModes[i].x.hdisplay,
          fModes[i].x.vdisplay, fModes[i].x.refreshMHz / 1000u, fModes[i].x.refreshMHz % 1000u, core, rc,
          (unsigned long long)((xxNowNs() - t0) / 1000ull));
    if (rc != XEGFX_OK) {
        (void)present("setDisplayMode refused");    /* the core went back to the old mode */
        return kIOReturnUnsupported;
    }
    fCur = i;
    fRot = rot;
    fCurId = mode;
    setProperty("XeGfxExtRotation", (unsigned long long)fRot, 32);
    fPresentRc = 0xffffffffu;                        /* log the next present */
    (void)present("setDisplayMode");
    return kIOReturnSuccess;
}

IOReturn
XeGfxExtFramebuffer::getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                         IOPixelInformation *info)
{
    int i = modeIndex(mode);
    const int k = rotIndex(mode);
    if (k >= 0) i = fRotBase[k];
    if (i < 0 || !info || depth != 0 || aperture != kIOFBSystemAperture)
        return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    info->activeWidth = fModes[i].x.hdisplay;
    info->activeHeight = fModes[i].x.vdisplay;
    info->bytesPerRow = fModes[i].pitch;
    if (k >= 0 && (fRotDT[k].scalerFlags & kIOScaleSwapAxes)) {   /* X3r: the logical (rotated) desktop */
        info->activeWidth = fModes[i].x.vdisplay;
        info->activeHeight = fModes[i].x.hdisplay;
        info->bytesPerRow = info->activeWidth * 4u;
    }
    if (k >= 0 && logicalScaled(k)) {   /* hotplug-h11: a scaled desktop that is not the raster: the surface has the desktop's size */
        info->activeWidth = fRotDT[k].horizontalScaled;
        info->activeHeight = fRotDT[k].verticalScaled;
        info->bytesPerRow = info->activeWidth * 4u;
    }
    info->bytesPerPlane = info->bytesPerRow * info->activeHeight;
    info->bitsPerPixel = 32;
    info->pixelType = kIORGBDirectPixels;
    info->componentMasks[0] = 0x00FF0000;
    info->componentMasks[1] = 0x0000FF00;
    info->componentMasks[2] = 0x000000FF;
    info->componentMasks[3] = 0xFF000000;
    info->bitsPerComponent = 8;
    strlcpy(info->pixelFormat, IO32BitDirectPixels, sizeof(info->pixelFormat));
    return kIOReturnSuccess;
}

IODeviceMemory *
XeGfxExtFramebuffer::getApertureRange(IOPixelAperture aperture)
{
    if (aperture != kIOFBSystemAperture || !fSo.phys || !fSo.length)
        return nullptr;
    /* the whole allocation: IOFBMemorySize, so every mode that fits stays in CoreDisplay's list */
    return IODeviceMemory::withRange((IOPhysicalAddress)fSo.phys, (IOByteCount)fSo.length);
}

/* ---- vblank (timer) -------------------------------------------------------------------------------------- */

void
XeGfxExtFramebuffer::vblTimerAction(OSObject *owner, IOTimerEventSource *src)
{
    XeGfxExtFramebuffer *self = OSDynamicCast(XeGfxExtFramebuffer, owner);
    if (!self || !self->fStarted)
        return;
    uint32_t period = self->periodUs();
    bool on;

    IOLockLock(self->fLock);
    on = self->fVblOn && self->fVblProc;
    IOFBInterruptProc proc = self->fVblProc;
    OSObject *target = self->fVblTarget;
    void *ref = self->fVblRef;
    IOLockUnlock(self->fLock);

    self->fVblNs = xxNowNs();
    self->fVblCount++;
    if (on && proc)
        proc(target, ref);
    /* about once a second: undo a commit or a resume that put pipe B's placeholder back */
    uint32_t perSec = on ? (1000000u / (period ? period : 16666u)) : 1u;
    if (++self->fTicks >= (perSec ? perSec : 1u)) {
        self->fTicks = 0;
        /* X3s: nothing touches the core while the framebuffer is below full power (display sleep, system sleep and
         * its transition): power-on re-presents and re-checks the connection (nativePowerState) */
        if (self->fFbPowerState >= 2) {
            (void)self->present("keepalive");
            self->checkLink();   /* X3k: unplug / replug */
        }
    }
    src->setTimeoutUS(on ? period : 1000000u);
}

IOReturn
XeGfxExtFramebuffer::registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref,
                                              void **interruptRef)
{
    if (type == kIOFBConnectInterruptType) {   /* X3k: IOFramebuffer's connectChangeInterrupt */
        if (!proc || !interruptRef)
            return kIOReturnBadArgument;
        IOLockLock(fLock);
        fConnProc = proc; fConnTarget = target; fConnRef = ref; fConnOn = true;
        IOLockUnlock(fLock);
        *interruptRef = (void *)((uintptr_t)this + 1);
        return kIOReturnSuccess;
    }
    if (type != kIOFBVBLInterruptType)
        return kIOReturnUnsupported;
    if (!proc || !interruptRef)
        return kIOReturnBadArgument;
    IOLockLock(fLock);
    if (fVblProc && (fVblProc != proc || fVblTarget != target || fVblRef != ref)) {
        IOLockUnlock(fLock);
        return kIOReturnNoResources;
    }
    fVblProc = proc;
    fVblTarget = target;
    fVblRef = ref;
    fVblOn = true;
    IOLockUnlock(fLock);
    *interruptRef = this;
    if (!fVblTimer) {   /* no workloop at start(): IOFramebuffer has one by the time WindowServer registers */
        IOWorkLoop *wl = getWorkLoop();
        IOTimerEventSource *t = wl ? IOTimerEventSource::timerEventSource(this, &XeGfxExtFramebuffer::vblTimerAction) : nullptr;
        if (t && wl->addEventSource(t) == kIOReturnSuccess) {
            t->enable();
            fVblTimer = t;
        } else if (t) {
            t->release();
        }
    }
    if (fVblTimer)
        fVblTimer->setTimeoutUS(periodUs());
    XXLOG("vblank: client registered (timer, %u us)", periodUs());
    return kIOReturnSuccess;
}

IOReturn
XeGfxExtFramebuffer::unregisterInterrupt(void *interruptRef)
{
    if (interruptRef == (void *)((uintptr_t)this + 1)) {   /* X3k */
        IOLockLock(fLock);
        fConnProc = nullptr; fConnTarget = nullptr; fConnRef = nullptr; fConnOn = false;
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }
    IOLockLock(fLock);
    fVblProc = nullptr;
    fVblTarget = nullptr;
    fVblRef = nullptr;
    fVblOn = false;
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn
XeGfxExtFramebuffer::setInterruptState(void *interruptRef, UInt32 state)
{
    if (interruptRef == (void *)((uintptr_t)this + 1)) {   /* X3k */
        IOLockLock(fLock);
        fConnOn = fConnProc != nullptr && state != 0;
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }
    if (interruptRef != this)
        return kIOReturnBadArgument;
    IOLockLock(fLock);
    bool have = fVblProc != nullptr;
    fVblOn = have && state != 0;
    IOLockUnlock(fLock);
    return have ? kIOReturnSuccess : kIOReturnNotOpen;
}

void
XeGfxExtFramebuffer::getVBLTime(AbsoluteTime *time, AbsoluteTime *delta)
{
    uint64_t ns = fVblNs ? fVblNs : xxNowNs();
    if (time)
        nanoseconds_to_absolutetime(ns, time);
    if (delta)
        nanoseconds_to_absolutetime((uint64_t)periodUs() * 1000ull, delta);
}

/* ---- attributes ------------------------------------------------------------------------------------------ */

IOReturn
XeGfxExtFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value)
{
    if (attribute == kIOWindowServerActiveAttribute) {
        if (value) *value = 1;
        return kIOReturnSuccess;
    }
    if (attribute == kIOHardwareCursorAttribute) {
        if (value) *value = 0;                  /* WindowServer draws the cursor */
        return kIOReturnSuccess;
    }
    return IOFramebuffer::getAttribute(attribute, value);
}

IOReturn
XeGfxExtFramebuffer::setAttribute(IOSelect attribute, uintptr_t value)
{
    switch (attribute) {
    case kIOPowerStateAttribute:
        return nativePowerState((uint32_t)value);
    case kIOWindowServerActiveAttribute:
        if (value)
            setProperty("IOFBServerReady", kOSBooleanTrue);
        return kIOReturnSuccess;
    default:
        return IOFramebuffer::setAttribute(attribute, value);
    }
}

IOReturn
XeGfxExtFramebuffer::getAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t *value)
{
    IOReturn r = getAttributeForConnectionImpl(connectIndex, attribute, value);
    H7_PROBE();
    if (!H7_NOISY((unsigned)attribute))
        H7("GC '%c%c%c%c' idx %d -> 0x%x val 0x%lx", (char)(attribute >> 24), (char)(attribute >> 16), (char)(attribute >> 8),
           (char)attribute, (int)connectIndex, (unsigned)r, (unsigned long)(value && r == kIOReturnSuccess ? *value : 0));
    return r;
}

IOReturn
XeGfxExtFramebuffer::getAppleSense(IOIndex, UInt32 *, UInt32 *, UInt32 *, UInt32 *)
{
    H7_PROBE();
    H7("getAppleSense -> Unsupported");
    return kIOReturnUnsupported;
}

bool
XeGfxExtFramebuffer::hasDDCConnect(IOIndex)
{
    const bool r = fOnline && fEdidLen >= 128;
    H7_PROBE();
    H7("hasDDCConnect -> %d", r ? 1 : 0);
    return r;
}

IOReturn
XeGfxExtFramebuffer::getAttributeForConnectionImpl(IOIndex connectIndex, IOSelect attribute, uintptr_t *value)
{
    if (connectIndex != 0)
        return kIOReturnBadArgument;
    switch (attribute) {
    case kConnectionFlags:
        if (value) *value = 0;                  /* external: not built in */
        return kIOReturnSuccess;
    case kConnectionEnable:                     /* X3k: online only while the monitor is plugged in */
    case kConnectionCheckEnable:
        if (value) *value = fOnline ? 1 : 0;
        return kIOReturnSuccess;
    case kConnectionSupportsHLDDCSense:
        if (value) *value = 1;
        return hasDDCConnect(0) ? kIOReturnSuccess : kIOReturnUnsupported;
    case kConnectionSupportsLLDDCSense:
    case kConnectionSupportsAppleSense:
    case kConnectionDisplayParameterCount:
    case kConnectionDisplayParameters:
        return kIOReturnUnsupported;
    default:
        return IOFramebuffer::getAttributeForConnection(connectIndex, attribute, value);
    }
}

IOReturn
XeGfxExtFramebuffer::setAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t value)
{
    if (connectIndex != 0)
        return kIOReturnBadArgument;
    switch (attribute) {
    case kConnectionEnable:
    case kConnectionPower:
    case kConnectionFlushParameters:
        return kIOReturnSuccess;
    default:
        return IOFramebuffer::setAttributeForConnection(connectIndex, attribute, value);
    }
}

IOReturn
XeGfxExtFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType,
                                 IOOptionBits options, UInt8 *data, IOByteCount *length)
{
    IOReturn r = getDDCBlockImpl(connectIndex, blockNumber, blockType, options, data, length);
    H7_PROBE();
    H7("getDDCBlock %u type 0x%x -> 0x%x", (unsigned)blockNumber, (unsigned)blockType, (unsigned)r);
    return r;
}

IOReturn
XeGfxExtFramebuffer::getDDCBlockImpl(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType,
                                 IOOptionBits options, UInt8 *data, IOByteCount *length)
{
    (void)options;
    if (connectIndex != 0 || blockType != kIODDCBlockTypeEDID || blockNumber == 0 || blockNumber * 128u > fEdidLen)
        return kIOReturnUnsupported;
    if (!data || !length || *length < 128)
        return kIOReturnBadArgument;
    memcpy(data, fEdid + (blockNumber - 1) * 128u, 128);
    *length = 128;
    return kIOReturnSuccess;
}

/* ---- power: XeGfxFramebuffer's native IOGraphics path (IONDRVFramebuffer::initForPM, IOGraphics-600) ------ */

void
XeGfxExtFramebuffer::initForPM()
{
    if (fPMRegistered)
        return;
    static IOPMPowerState states[3] = {
        { 1, 0,                0,           0,           0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, 0,                0,           IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, IOPMDeviceUsable, IOPMPowerOn, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    IOReturn r = registerPowerDriver(this, states, 3);
    if (r != kIOReturnSuccess) {
        XXLOG("power: registerPowerDriver 0x%x", r);
        return;
    }
    fPMRegistered = true;
    temporaryPowerClampOn();
    changePowerStateTo(1);
    setProperty("XeGfxFbPMRegistered", kOSBooleanTrue);
}

IOReturn
XeGfxExtFramebuffer::setPowerState(unsigned long ordinal, IOService *device)
{
    return IOFramebuffer::setPowerState(ordinal, device);
}

IOReturn
XeGfxExtFramebuffer::nativePowerState(uint32_t newState)
{
    if (newState > 2)
        newState = 2;
    const uint32_t oldState = fFbPowerState;
    if (newState == oldState)
        return kIOReturnSuccess;
    IOIndex postEvent = 0;
    if (oldState == 2) {
        handleEvent(kIOFBNotifyWillPowerOff);
        postEvent = kIOFBNotifyDidPowerOff;
    } else if (newState == 2) {
        handleEvent(kIOFBNotifyWillPowerOn);
        postEvent = kIOFBNotifyDidPowerOn;
    }
    fFbPowerState = newState;
    if (oldState == 0 && newState > 0)
        handleEvent(kIOFBNotifyDidWake, (void *)true);
    if (postEvent)
        handleEvent(postEvent);
    if (newState == 2) {
        (void)present("power on");
        checkLink();   /* X3s: a monitor may have been unplugged / plugged in while asleep */
    }
    setProperty("XeGfxFbPowerState", (unsigned long long)newState, 32);
    return kIOReturnSuccess;
}

/* ---- accel -> FB ----------------------------------------------------------------------------------------- */

IOReturn
XeGfxExtFramebuffer::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                          void *param1, void *param2, void *param3, void *param4)
{
    if (functionName && functionName->isEqualTo(XEGFX_M3D_FN_SCANOUT_INFO)) {
        struct XeGfxScanoutInfo *out = (struct XeGfxScanoutInfo *)param1;
        if (!out || !xxKernelPointer((uint64_t)(uintptr_t)out))
            return kIOReturnBadArgument;
        if (out->version != XEGFX_M3D_SCANOUT_INFO_VERSION || out->size != XEGFX_M3D_SCANOUT_INFO_BYTES)
            return kIOReturnBadArgument;
        bzero(out, sizeof(*out));
        out->version = XEGFX_M3D_SCANOUT_INFO_VERSION;
        out->size = XEGFX_M3D_SCANOUT_INFO_BYTES;
        out->head = 4u + fIdx;   /* X4: head 5 (pipe B) or 6 (pipe C) */
        if (!fStarted || !fSoHandle || fCur < 0)
            return kIOReturnNotReady;
        /* the current mode's view of the one allocation: pitch and size follow the mode */
        out->phys = fSo.phys;
        out->kva = (uint64_t)(uintptr_t)fSo.kva;
        out->pitch = fModes[fCur].pitch;
        out->width = fModes[fCur].x.hdisplay;
        out->height = fModes[fCur].x.vdisplay;
        out->format = XEGFX_M3D_FORMAT_ARGB;
        out->flags = XEGFX_M3D_SCANOUT_READY | XEGFX_M3D_SCANOUT_FBOWNS | (fSoGgtt ? XEGFX_M3D_SCANOUT_GGTT : 0);
        out->activeScanout = 0;
        out->scanoutCount = 1;
        out->vblankCount = fVblCount;
        out->vblankNs = fVblNs;
        out->ggtt = fSoGgtt;
        out->reserved = fRot;   /* X3r: kIOScaleRotateFlags the accel applies while copying (0 = none) */
        {   /* hotplug-h11: bit 0 + bits 8..19 / 20..31 = the logical desktop size when it is not the raster (accel scales it); older accels read only bits 4..7 */
            const int ck = fRot ? rotIndex(fCurId) : -1;
            if (ck >= 0 && logicalScaled(ck) && fRotDT[ck].horizontalScaled < 4096 && fRotDT[ck].verticalScaled < 4096)
                out->reserved |= 1u | (fRotDT[ck].horizontalScaled << 8) | (fRotDT[ck].verticalScaled << 20);
        }
        return kIOReturnSuccess;
    }
    return IOFramebuffer::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

/* ---- X3r: rotation through the scaler interface (IOGraphicsLib builds rotated detailed timings) --------------- */

int
XeGfxExtFramebuffer::baseForTiming(const IODetailedTimingInformationV2 *dt) const
{
    for (uint32_t i = 0; i < fModeCount; i++) {
        const XeGfxX3Mode *m = &fModes[i].x;
        if (dt->horizontalActive != m->hdisplay || dt->verticalActive != m->vdisplay) continue;
        if (dt->horizontalActive + dt->horizontalBlanking != m->htotal) continue;
        if (dt->verticalActive + dt->verticalBlanking != m->vtotal) continue;
        const uint64_t khz = dt->pixelClock / 1000ull;
        if (khz + 1 < m->clockKHz || khz > m->clockKHz + 1) continue;
        return (int)i;
    }
    return -1;
}

/*
 * hotplug-h10 (root cause, proven in MonitorPanel): -[MPDisplayMgr _updateDisplaysList] 0x7FFA1CF0E08E/0x7FFA1CF0E093 drops a display whose
 * defaultMode is nil, and -[MPDisplay refreshModes] only sets it from a mode with kDisplayModeDefaultFlag.  IOGraphicsLib
 * (IOFBLookDefaultDisplayMode IOGraphicsLib.c:3113, IOFBGetDisplayModeInformation :4124) hands out Default only to a mode that is not
 * mirror-only (kDisplayModeValidForMirroring/AirPlay).  Rotated, the only timings we accepted were the swapped raster, which IOGraphicsLib
 * installs from its mirror-only scale-resolutions entries (flags 0x1300003), so no mode could ever be the default.  Its ordinary scaled
 * desktops (IOFBInstallScaledModes :3658) were rejected.  Accept a scaled desktop when the monitor has a raster of exactly that size
 * (swapped for 90/270): the mode then scans out that raster 1:1 and the accelerator only rotates, no scaling is needed.
 */
int
XeGfxExtFramebuffer::rasterForDesktop(const IODetailedTimingInformationV2 *dt, int base, bool swap) const
{
    if (!gH10RotRasters || base < 0)
        return -1;
    const uint32_t w = swap ? dt->verticalScaled : dt->horizontalScaled, h = swap ? dt->horizontalScaled : dt->verticalScaled;
    int best = -1; uint32_t bestd = 0xffffffffu;
    for (uint32_t i = 0; i < fModeCount; i++) {
        if (fModes[i].x.hdisplay != w || fModes[i].x.vdisplay != h) continue;
        const uint32_t a = fModes[i].x.refreshMHz, c = fModes[base].x.refreshMHz;
        const uint32_t d = a > c ? a - c : c - a;
        if (d < bestd) { bestd = d; best = (int)i; }
    }
    return best;
}

/*
 * hotplug-h11: a scaled rotated desktop that is not a monitor raster (from H4 hotplugH4Scaled).  The raster stays the scanout, the accelerator
 * (XeGfxAccel >= 0.1.29, nvX3ScaleCopy) rotates and scales the frames into it, aspect kept.  swap = 90/270 (limit is the swapped raster).
 */
static bool
hotplugH11Scaled(const IODetailedTimingInformationV2 *dt, bool swap)
{
    if (!gH11RotScaled || !(dt->scalerFlags & kIOScaleRotateFlags))
        return false;
    const uint32_t sw = dt->horizontalScaled, sh = dt->verticalScaled;
    const uint32_t mw = swap ? dt->verticalActive : dt->horizontalActive, mh = swap ? dt->horizontalActive : dt->verticalActive;
    return sw >= 640 && sh >= 400 && sw <= mw && sh <= mh && !(sw & 15u);
}

bool
XeGfxExtFramebuffer::rotTimingOk(const IODetailedTimingInformationV2 *dt, int *base, uint32_t *rot, const char **why) const
{
    const uint32_t flags = dt->scalerFlags & ~(uint32_t)kIOScaleStretchToFit;
    const uint32_t r = flags & kIOScaleRotateFlags;
    const char *w = nullptr;
    int b = baseForTiming(dt);
    if (b < 0) w = "raster is not one of the monitor's modes";
    else if (flags & ~(uint32_t)kIOScaleRotateFlags) w = "scaler flags other than rotation";
    else if (r != kIOScaleRotate0 && r != kIOScaleRotate90 && r != kIOScaleRotate180 && r != kIOScaleRotate270) w = "not a 90/180/270 rotation";
    else if (dt->horizontalScaledInset || dt->verticalScaledInset) w = "inset";
    else if (dt->horizontalBorderLeft | dt->horizontalBorderRight | dt->verticalBorderTop | dt->verticalBorderBottom) w = "borders";
    else if (r & kIOScaleSwapAxes) {
        if (dt->horizontalScaled != dt->verticalActive || dt->verticalScaled != dt->horizontalActive) {
            const int j = rasterForDesktop(dt, b, true);
            if (j >= 0) b = j; else if (!hotplugH11Scaled(dt, true)) w = "rotated size is not the swapped raster";
        }
    } else if (r && gH10RotRasters && (dt->horizontalScaled || dt->verticalScaled) &&
               (dt->horizontalScaled != dt->horizontalActive || dt->verticalScaled != dt->verticalActive)) {
        const int j = rasterForDesktop(dt, b, false);
        if (j >= 0) b = j; else if (!hotplugH11Scaled(dt, false)) w = "rotated size is not a monitor raster";
    } else if ((dt->horizontalScaled || dt->verticalScaled) &&
               (dt->horizontalScaled != dt->horizontalActive || dt->verticalScaled != dt->verticalActive))
        w = "scaling (only rotation is offered)";
    if (why) *why = w ? w : "";
    if (base) *base = b;
    if (rot) *rot = r;
    return w == nullptr;
}

int
XeGfxExtFramebuffer::rotIndex(IODisplayModeID id) const
{
    for (uint32_t k = 0; k < fNRotDT; k++)
        if ((IODisplayModeID)fRotDT[k].detailedTimingModeID == id)
            return (int)k;
    return -1;
}

/* hotplug-h11: rotated mode k shows a desktop whose size differs from the (rotated) raster of its base mode */
bool
XeGfxExtFramebuffer::logicalScaled(int k) const
{
    if (k < 0 || !(fRotDT[k].scalerFlags & kIOScaleRotateFlags) || !(fRotDT[k].horizontalScaled && fRotDT[k].verticalScaled))
        return false;
    const XeGfxX3Mode *m = &fModes[fRotBase[k]].x;
    const bool sw = (fRotDT[k].scalerFlags & kIOScaleSwapAxes) != 0;
    return fRotDT[k].horizontalScaled != (sw ? m->vdisplay : m->hdisplay) || fRotDT[k].verticalScaled != (sw ? m->hdisplay : m->vdisplay);
}

IOReturn
XeGfxExtFramebuffer::validateDetailedTiming(void *description, IOByteCount size)
{
    if (!description || size < sizeof(IODetailedTimingInformationV2))
        return kIOReturnBadArgument;
    IODetailedTimingInformationV2 *dt = size == sizeof(IOFBDisplayModeDescription)
        ? &((IOFBDisplayModeDescription *)description)->timingInfo.detailedInfo.v2
        : (IODetailedTimingInformationV2 *)description;
    int base = -1; uint32_t rot = 0; const char *why = "";
    const bool ok = rotTimingOk(dt, &base, &rot, &why);
    H7_PROBE();
    H7("validate %ux%u scaled %ux%u id 0x%x -> %s", (unsigned)dt->horizontalActive, (unsigned)dt->verticalActive,
       (unsigned)dt->horizontalScaled, (unsigned)dt->verticalScaled, (unsigned)dt->detailedTimingModeID, ok ? "OK" : why);
    static SInt32 logged;
    if (OSIncrementAtomic(&logged) < 48 || ok)
        XXLOG("validate %ux%u scaled %ux%u flags 0x%x clk %llu -> %s", (unsigned)dt->horizontalActive,
              (unsigned)dt->verticalActive, (unsigned)dt->horizontalScaled, (unsigned)dt->verticalScaled,
              (unsigned)dt->scalerFlags, (unsigned long long)dt->pixelClock, ok ? "OK" : why);
    if (!ok)
        return kIOReturnUnsupportedMode;
    if (size == sizeof(IOFBDisplayModeDescription)) {
        IODisplayModeInformation *info = &((IOFBDisplayModeDescription *)description)->info;
        const uint64_t tot = (uint64_t)(dt->horizontalActive + dt->horizontalBlanking) * (dt->verticalActive + dt->verticalBlanking);
        info->maxDepthIndex = 0;
        info->nominalWidth = dt->horizontalScaled ? dt->horizontalScaled : dt->horizontalActive;
        info->nominalHeight = dt->verticalScaled ? dt->verticalScaled : dt->verticalActive;
        info->refreshRate = tot ? (UInt32)((dt->pixelClock << 16) / tot) : 0;
    }
    return kIOReturnSuccess;
}

IOReturn
XeGfxExtFramebuffer::setDetailedTimings(OSArray *array)
{
    uint32_t n = 0, offered = array ? array->getCount() : 0, rotated = 0, plain = 0;
    for (uint32_t i = 0; i < offered && n < kMaxRotDT; i++) {
        OSData *e = OSDynamicCast(OSData, array->getObject(i));
        if (!e || e->getLength() < sizeof(IODetailedTimingInformationV2))
            continue;
        const IODetailedTimingInformationV2 *dt = (const IODetailedTimingInformationV2 *)e->getBytesNoCopy();
        int base = -1; uint32_t rot = 0;
        if (!(dt->horizontalScaled || dt->verticalScaled) && (dt->detailedTimingModeID & 0x80000000u) &&
            plain < kMaxPlain && (base = baseForTiming(dt)) >= 0) {
            fPlainId[plain] = (IODisplayModeID)dt->detailedTimingModeID;   /* X4/X3q */
            fPlainBase[plain] = (uint8_t)base;
            plain++;
            continue;
        }
        base = -1;
        if (!rotTimingOk(dt, &base, &rot, nullptr) || !(dt->horizontalScaled || dt->verticalScaled) ||
            !dt->detailedTimingModeID || modeIndex((IODisplayModeID)dt->detailedTimingModeID) >= 0)
            continue;   /* only scaler (rotated / same-size) timings become extra modes; plain rasters are our own modes */
        fRotDT[n] = *dt;
        fRotBase[n] = (uint8_t)base;
        if (rot) rotated++;
        n++;
    }
    /*
     * hotplug-h3 (root cause of "Displays lists only the Built-in Display" after a rotation): IOGraphicsLib builds scaled
     * and rotated timings only on the native raster (every offered timing was 1920x1080), and validateDetailedTiming
     * rejects every scaled size but the swapped raster.  With a transform set it lists only transformed modes, so the
     * display kept ONE mode (1080x1920) where it had one mode per raster unrotated, and System Settings dropped it.
     * Give every other raster its own rotated mode (same raster, swapped scaled size; the scanout and plane logic are
     * unchanged: setDisplayMode already switches the base raster and the accelerator rotates the frames).
     */
    uint32_t synth = 0;
    const IODetailedTimingInformationV2 *tpl = nullptr;
    for (uint32_t k = 0; gH3RotModes && k < n && !tpl; k++)
        if (fRotDT[k].scalerFlags & kIOScaleRotateFlags)
            tpl = &fRotDT[k];
    if (tpl) {
        const uint32_t sf = tpl->scalerFlags;
        const uint32_t rf = sf & kIOScaleRotateFlags;
        for (uint32_t i = 0; i < fModeCount && n < kMaxRotDT; i++) {
            bool have = false;
            for (uint32_t k = 0; k < n; k++)
                if (fRotBase[k] == i && (fRotDT[k].scalerFlags & kIOScaleRotateFlags) == rf)
                    have = true;
            if (have)
                continue;
            IODetailedTimingInformationV2 d = fModes[i].dt;
            const bool sw = (rf & kIOScaleSwapAxes) != 0;
            d.scalerFlags = sf;
            d.horizontalScaled = sw ? d.verticalActive : d.horizontalActive;
            d.verticalScaled = sw ? d.horizontalActive : d.verticalActive;
            d.horizontalScaledInset = d.verticalScaledInset = 0;
            d.detailedTimingModeID = 0x7e000000u | ((rf & 0xffu) << 8) | (i + 1u);   /* driver range: no clash with 0x8xxxxxxx or fModes ids */
            int b2 = -1; uint32_t r2 = 0;
            if (!rotTimingOk(&d, &b2, &r2, nullptr) || b2 != (int)i || r2 != rf)
                continue;
            fRotDT[n] = d;
            fRotBase[n] = (uint8_t)i;
            rotated++;
            synth++;
            n++;
        }
    }
    fNRotDT = n;
    fNPlain = plain;
    if (array) setProperty(kIOFBDetailedTimingsKey, array);
    uint32_t scaledN = 0;
    for (uint32_t k = 0; k < n; k++) if (logicalScaled((int)k)) scaledN++;
    XXLOG("setDetailedTimings: %u offered, %u scaler mode(s) kept (%u rotated, %u synthesized per raster: hotplug-h3; %u need accel scaling: hotplug-h11), %u unscaled ID(s) mapped (X3q)",
          offered, n, rotated, synth, scaledN, plain);
    return kIOReturnSuccess;
}

/* the scaler can rotate (no scaling): System Settings then offers Rotation for this display */
void
XeGfxExtFramebuffer::publishScalerCaps()
{
    IODisplayScalerInformation si;
    bzero(&si, sizeof si);
    /*
     * X3r2 (hardware 12-16 00:37): CanRotate alone produced no Rotation menu -- IOGraphicsLib then only validated the two
     * unscaled rasters and never built scaler modes (no setDetailedTimings call, no IOFBDetailedTimings in IOFBConfig).
     * Publish the scaler the way the panel does (up/down sampling + an IOFBTimingRange) so IOGraphicsLib runs its scaled
     * and rotated mode installation; validateDetailedTiming still accepts only same-size or axis-swapped rasters, so
     * no real scaling (which the head-5 copy cannot do) is ever offered.
     */
    si.scalerFeatures = kIOScaleCanRotate | kIOScaleCanUpSamplePixels | kIOScaleCanDownSamplePixels;
    uint32_t mx = 0;
    for (uint32_t i = 0; i < fModeCount; i++) {
        if (fModes[i].x.hdisplay > mx) mx = fModes[i].x.hdisplay;
        if (fModes[i].x.vdisplay > mx) mx = fModes[i].x.vdisplay;
    }
    si.maxHorizontalPixels = mx;
    si.maxVerticalPixels = mx;
    /*
     * X7 (rotation menu): CoreDisplay's CGXSetDisplayRotation (macOS 26) reads this framebuffer's "IOFBProbeOptions"
     * and refuses the rotation (0x3f2) unless kIOFBSetTransform (0x400) is set, then asks for it with
     * IOServiceRequestProbe(kIOFBSetTransform | transform << 16).  IONDRVFramebuffer publishes the bit whenever its
     * scaler can rotate; we never published the property, so System Settings offered no Rotation for these displays.
     */
    setProperty(kIOFBProbeOptionsKey, 0x400ull, 32);   /* kIOFBSetTransform (IOGraphicsTypesPrivate.h) */
    if (OSData *d = OSData::withBytes(&si, sizeof si)) {
        setProperty(kIOFBScalerInfoKey, d);
        d->release();
    }
    /* the panel framebuffer's IOFBTimingRange (XeGfxFramebuffer::publishScalerCaps), unchanged */
    IODisplayTimingRangeV1 r;
    bzero(&r, sizeof r);
    r.minPixelClock = 25000000ull; r.maxPixelClock = 1200000000ull; r.maxPixelError = 0;
    r.supportedSyncFlags = kIORangeSupportsSeparateSyncs;
    r.supportedSignalLevels = 0; r.supportedSignalConfigs = kIODigitalSignal;
    r.minFrameRate = 23; r.maxFrameRate = 500; r.minLineRate = 10000; r.maxLineRate = 1000000;
    r.maxHorizontalTotal = 16384; r.maxVerticalTotal = 16384;
    r.charSizeHorizontalActive = r.charSizeHorizontalBlanking = r.charSizeHorizontalSyncOffset = r.charSizeHorizontalSyncPulse = 1;
    r.charSizeVerticalActive = r.charSizeVerticalBlanking = r.charSizeVerticalSyncOffset = r.charSizeVerticalSyncPulse = 1;
    r.charSizeHorizontalBorderLeft = r.charSizeHorizontalBorderRight = r.charSizeVerticalBorderTop = r.charSizeVerticalBorderBottom = 1;
    r.charSizeHorizontalTotal = r.charSizeVerticalTotal = 1;
    r.minHorizontalActiveClocks = 320;  r.maxHorizontalActiveClocks = 8192;
    r.minHorizontalBlankingClocks = 0;  r.maxHorizontalBlankingClocks = 8192;
    r.minHorizontalSyncOffsetClocks = 0; r.maxHorizontalSyncOffsetClocks = 8192;
    r.minHorizontalPulseWidthClocks = 1; r.maxHorizontalPulseWidthClocks = 8192;
    r.minVerticalActiveClocks = 200;    r.maxVerticalActiveClocks = 8192;
    r.minVerticalBlankingClocks = 0;    r.maxVerticalBlankingClocks = 8192;
    r.minVerticalSyncOffsetClocks = 0;  r.maxVerticalSyncOffsetClocks = 8192;
    r.minVerticalPulseWidthClocks = 1;  r.maxVerticalPulseWidthClocks = 8192;
    r.maxNumLinks = 1; r.minLink0PixelClock = 25000; r.maxLink0PixelClock = 1200000;
    r.supportedPixelEncoding = kIORangePixelEncodingRGB444; r.supportedBitsPerColorComponent = kIORangeBitsPerColorComponent8;
    r.supportedColorimetryModes = kIORangeColorimetryNativeRGB | kIORangeColorimetrysRGB;
    r.supportedDynamicRangeModes = kIORangeDynamicRangeSDR;
    if (OSData *g = OSData::withBytes(&r, sizeof r)) {
        setProperty(kIOFBTimingRangeKey, g);
        g->release();
    }
    XXLOG("rotation: published IOFBScalerInfo (CanRotate + up/down sampling, max %u) + IOFBTimingRange", mx);
}

/* ---- X3k: unplug / replug, from the core's 1 s poll (getInfo connected + generation) ------------------------------ */
void
XeGfxExtFramebuffer::checkLink()
{
    if (!fX3 || !fStarted)
        return;
    struct XeGfxX3Info info;
    bzero(&info, sizeof(info));
    info.size = sizeof(info);
    const uint32_t rc = fX3->getInfo(fX3->ctx, &info);
    const bool online = rc == XEGFX_OK && info.connected;
    const uint32_t gen = rc == XEGFX_OK ? info.reserved[0] : fGen;
    if (online == fOnline && gen == fGen)
        return;
    XXLOG("hotplug: %s -> %s (gen %u -> %u, rc 0x%x)", fOnline ? "online" : "offline", online ? "online" : "offline",
          fGen, gen, rc);
    fGen = gen;
    if (online) {
        /* a (possibly different) monitor: its modes again, then the ones that fit the scanout we already own */
        const uint32_t cap = (uint32_t)fSo.length;
        if (buildModes()) {
            uint32_t keep = 0;
            const IODisplayModeID curId = fModes[fCur].id;
            for (uint32_t i = 0; i < fModeCount; i++)
                if ((uint64_t)fModes[i].pitch * fModes[i].x.vdisplay <= cap)
                    fModes[keep++] = fModes[i];
            fModeCount = keep;
            fCur = modeIndex(curId);
        }
        if (fCur < 0 || !fModeCount) {
            XXLOG("hotplug: the new monitor's current mode does not fit the %u-byte scanout; staying offline", cap);
            fOnline = false;
            setProperty("XeGfxExtOnline", kOSBooleanFalse);
            return;
        }
        fNRotDT = 0;
        fNPlain = 0;
        fRot = 0;
        fCurId = fModes[fCur].id;
        fPresentRc = 0xffffffffu;
        (void)present("replug");
    }
    fOnline = online;
    setProperty("XeGfxExtOnline", fOnline ? kOSBooleanTrue : kOSBooleanFalse);
    IOLockLock(fLock);
    IOFBInterruptProc proc = fConnOn ? fConnProc : nullptr;
    OSObject *target = fConnTarget;
    void *ref = fConnRef;
    IOLockUnlock(fLock);
    if (proc) {
        proc(target, ref);
        XXLOG("hotplug: connect change sent to IOFramebuffer (%s)", fOnline ? "online" : "offline");
    } else
        XXLOG("hotplug: no connect-change client registered");
}
