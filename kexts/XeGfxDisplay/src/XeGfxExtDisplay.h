/*
 * XeGfxExtDisplay.h -- X3 (extdisp-extend-20261215): the external display as a second, independent IOFramebuffer.
 *
 * The core (XeGfx 0.0.44 + patch 07) runs pipe B on the external connector's own EDID mode when NVRAM
 * xegfx-disp-extend=1 (with xegfx-disp-ext=1), and publishes an XeGfxExtDisplayNub carrying:
 *     "xegfx-kms-ext-kapi"  8-byte pointer to struct XeGfxX3Kapi (below)
 *     "xegfx-kms-kapi"      8-byte pointer to the v1 KMS KAPI (only its scanout alloc/free/get slots are used here)
 *     "fb-index"            1
 * XeGfxExtFramebuffer matches that nub (its own class: an older XeGfxDisplay never sees it).  It allocates one KAPI
 * scanout big enough for every mode, asks the core to point PLANE_SURF_1_B at it, and serves it as its aperture, so
 * WindowServer gets a second display it can arrange.  The accelerator (XeGfxAccel with the X3 patch) gives it display
 * pipe head 5 and CPU-copies WindowServer's frames into this scanout; without that patch WindowServer draws into the
 * aperture itself (or the display stays black: see the README for what is proven).
 *
 * The X3 KAPI layout must match gpu/xkpi/src/i915/xg_display_hook.c (struct xg_x3_kapi / xg_x3_info / xg_x3_mode).
 */
#ifndef _XEGFX_EXT_DISPLAY_H_
#define _XEGFX_EXT_DISPLAY_H_

#include "XeGfxDisplay.h"

#define XEGFX_X3_KAPI_MAGIC     0x58474b58u   /* 'XGKX' */
#define XEGFX_X3_KAPI_VERSION   1u
#define XEGFX_X3_MAX_MODES      32u
#define XEGFX_X3_EDID_MAX       512u
#define XEGFX_X3_HEAD           5u            /* the accelerator's head for the external display */

struct XeGfxX3Info {                /* 32 u32 */
    uint32_t size;                  /* caller: 128 */
    uint32_t connected;
    uint32_t connType;              /* XEGFX_CONN_HDMI / XEGFX_CONN_DP */
    uint32_t pipe;
    uint32_t modeCount;
    int32_t  modeCur;
    int32_t  modePref;
    uint32_t width, height, refreshMHz, pitch;
    uint32_t edidLen;
    uint32_t surfGgtt;
    uint32_t widthMm, heightMm;
    uint32_t presents, reapplied;
    uint32_t reserved[15];
};

struct XeGfxX3Mode {                /* 16 u32 */
    uint32_t clockKHz;
    uint32_t hdisplay, hsyncStart, hsyncEnd, htotal;
    uint32_t vdisplay, vsyncStart, vsyncEnd, vtotal;
    uint32_t refreshMHz;
    uint32_t flags;                 /* 1 hsync+, 2 vsync+, 4 preferred, 8 current */
    uint32_t reserved[5];
};

struct XeGfxX3Kapi {
    uint32_t magic, version, size, flags;
    uint32_t (*getInfo)(void *ctx, struct XeGfxX3Info *out);
    uint32_t (*getEdid)(void *ctx, void *buf, uint32_t bufSize, uint32_t *outSize);
    uint32_t (*getMode)(void *ctx, uint32_t n, struct XeGfxX3Mode *out);
    uint32_t (*setMode)(void *ctx, uint32_t n);
    uint32_t (*present)(void *ctx, uint32_t handle, uint32_t offset);
    uint32_t (*waitVblank)(void *ctx, uint64_t last, uint32_t timeoutUs, uint64_t *count, uint64_t *ageNs);
    uint64_t reserved[8];
    void    *ctx;
};

static_assert(sizeof(struct XeGfxX3Info) == 128, "XeGfxX3Info must be 128 bytes");
static_assert(sizeof(struct XeGfxX3Mode) == 64, "XeGfxX3Mode must be 64 bytes");
static_assert(sizeof(struct XeGfxX3Kapi) == 136, "XeGfxX3Kapi must be 136 bytes");

class XeGfxExtFramebuffer : public IOFramebuffer
{
    OSDeclareDefaultStructors(XeGfxExtFramebuffer)

public:
    virtual IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
    virtual bool      start(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual void      stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual void      free() APPLE_KEXT_OVERRIDE;

    virtual IOReturn  enableController() APPLE_KEXT_OVERRIDE;
    virtual const char *getPixelFormats() APPLE_KEXT_OVERRIDE { return IO32BitDirectPixels; }
    virtual IOItemCount getConnectionCount() APPLE_KEXT_OVERRIDE { return 1; }
    virtual bool        isConsoleDevice() APPLE_KEXT_OVERRIDE { return false; }

    virtual IOItemCount getDisplayModeCount() APPLE_KEXT_OVERRIDE;
    virtual IOReturn    getDisplayModes(IODisplayModeID *allDisplayModes) APPLE_KEXT_OVERRIDE;
    virtual IOReturn    getInformationForDisplayMode(IODisplayModeID mode,
                                                     IODisplayModeInformation *info) APPLE_KEXT_OVERRIDE;
    virtual IOReturn    getTimingInfoForDisplayMode(IODisplayModeID mode,
                                                    IOTimingInformation *info) APPLE_KEXT_OVERRIDE;
    virtual IOReturn    getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) APPLE_KEXT_OVERRIDE;
    virtual IOReturn    setDisplayMode(IODisplayModeID mode, IOIndex depth) APPLE_KEXT_OVERRIDE;
    virtual IOReturn    getPixelInformation(IODisplayModeID mode, IOIndex depth,
                                            IOPixelAperture aperture,
                                            IOPixelInformation *info) APPLE_KEXT_OVERRIDE;
    virtual UInt64      getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) APPLE_KEXT_OVERRIDE { return 0; }
    virtual IOReturn    setStartupDisplayMode(IODisplayModeID, IOIndex) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
    virtual IOReturn    getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) APPLE_KEXT_OVERRIDE
                        { return getCurrentDisplayMode(mode, depth); }
    virtual IOReturn    validateDetailedTiming(void *description, IOByteCount size) APPLE_KEXT_OVERRIDE;   /* X3r */
    virtual IOReturn    setDetailedTimings(OSArray *array) APPLE_KEXT_OVERRIDE;                             /* X3r */
    virtual void        getVBLTime(AbsoluteTime *time, AbsoluteTime *delta) APPLE_KEXT_OVERRIDE;

    virtual IODeviceMemory *getApertureRange(IOPixelAperture aperture) APPLE_KEXT_OVERRIDE;
    virtual IODeviceMemory *getVRAMRange() APPLE_KEXT_OVERRIDE { return getApertureRange(kIOFBSystemAperture); }
    virtual IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }

    virtual IOReturn getAttribute(IOSelect attribute, uintptr_t *value) APPLE_KEXT_OVERRIDE;
    virtual IOReturn setAttribute(IOSelect attribute, uintptr_t value) APPLE_KEXT_OVERRIDE;
    virtual IOReturn getAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                               uintptr_t *value) APPLE_KEXT_OVERRIDE;
    virtual IOReturn setAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                               uintptr_t value) APPLE_KEXT_OVERRIDE;
    virtual IOReturn getAppleSense(IOIndex, UInt32 *, UInt32 *, UInt32 *, UInt32 *) APPLE_KEXT_OVERRIDE;
    virtual bool     hasDDCConnect(IOIndex) APPLE_KEXT_OVERRIDE;
    IOReturn getAttributeForConnectionImpl(IOIndex connectIndex, IOSelect attribute, uintptr_t *value);
    IOReturn getDDCBlockImpl(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType,
                             IOOptionBits options, UInt8 *data, IOByteCount *length);
    IOReturn getInformationForDisplayModeImpl(IODisplayModeID mode, IODisplayModeInformation *info);
    IOReturn setDisplayModeImpl(IODisplayModeID mode, IOIndex depth);
    IOReturn validateDetailedTimingImpl(void *description, IOByteCount size);
    virtual IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType,
                                 IOOptionBits options, UInt8 *data, IOByteCount *length) APPLE_KEXT_OVERRIDE;

    virtual IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target,
                                              void *ref, void **interruptRef) APPLE_KEXT_OVERRIDE;
    virtual IOReturn unregisterInterrupt(void *interruptRef) APPLE_KEXT_OVERRIDE;
    virtual IOReturn setInterruptState(void *interruptRef, UInt32 state) APPLE_KEXT_OVERRIDE;

    virtual IOReturn setCursorImage(void *) APPLE_KEXT_OVERRIDE { return kIOReturnUnsupported; }
    virtual IOReturn setCursorState(SInt32, SInt32, bool) APPLE_KEXT_OVERRIDE { return kIOReturnUnsupported; }
    virtual IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
    virtual IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
    virtual IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) APPLE_KEXT_OVERRIDE
                     { return kIOReturnSuccess; }

    virtual IOReturn setPowerState(unsigned long ordinal, IOService *device) APPLE_KEXT_OVERRIDE;
    virtual IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                          void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;

private:
    struct Mode {
        IODisplayModeID               id;
        struct XeGfxX3Mode            x;
        IODetailedTimingInformationV2 dt;
        uint32_t                      pitch;
    };

    const struct XeGfxKmsKapi *fKapi = nullptr;
    const struct XeGfxX3Kapi  *fX3   = nullptr;
    Mode     fModes[XEGFX_X3_MAX_MODES];
    uint32_t fModeCount = 0;
    int      fCur = -1;                     /* index into fModes */
    /* X3r rotation: detailed timings IOGraphicsLib hands us for a rotated transform (scaler flags 90/180/270) */
    enum { kMaxRotDT = 64 };   /* hotplug-h3: IOGraphicsLib's own + one synthesized per raster (XEGFX_X3_MAX_MODES) */
    IODetailedTimingInformationV2 fRotDT[kMaxRotDT];
    uint8_t  fRotBase[kMaxRotDT];
    uint32_t fNRotDT = 0;
    IODisplayModeID fCurId = 0;             /* the current mode id: a base mode or a rotated detailed timing */
    uint32_t fRot = 0;                      /* kIOScaleRotateFlags of the current mode */
    /* X3k hotplug: the core's connection state (getInfo connected / reserved[0] generation) and IOFramebuffer's
     * connect-change interrupt (kIOFBConnectInterruptType), raised when it flips */
    bool     fOnline = true;
    uint32_t fIdx = 1;                      /* X4: the nub's fb-index: 1 = pipe B (head 5), 2 = pipe C (head 6) */
    static const uint32_t kMaxPlain = 8;    /* X4/X3q: IOGraphicsLib's IDs for our own unscaled rasters */
    IODisplayModeID fPlainId[kMaxPlain];
    uint8_t  fPlainBase[kMaxPlain];
    uint32_t fNPlain = 0;
    uint32_t fGen = 0;
    IOFBInterruptProc fConnProc = nullptr;
    OSObject *fConnTarget = nullptr;
    void    *fConnRef = nullptr;
    bool     fConnOn = false;
    void     checkLink();
    int      baseForTiming(const IODetailedTimingInformationV2 *dt) const;
    bool     logicalScaled(int k) const;   /* hotplug-h11 */
    int      rasterForDesktop(const IODetailedTimingInformationV2 *dt, int base, bool swap) const;
    bool     rotTimingOk(const IODetailedTimingInformationV2 *dt, int *base, uint32_t *rot, const char **why) const;
    int      rotIndex(IODisplayModeID id) const;
    void     publishScalerCaps();
    uint8_t  fEdid[XEGFX_X3_EDID_MAX];
    uint32_t fEdidLen = 0;
    uint32_t fWidthMm = 0, fHeightMm = 0;
    struct XeGfxKmsScanoutInfo fSo;         /* the one scanout, sized for the largest mode */
    uint32_t fSoHandle = 0;
    uint32_t fSoGgtt = 0;
    bool     fStarted = false;
    bool     fPresented = false;
    uint32_t fPresentRc = 0;
    IOLock  *fLock = nullptr;

    /* vblank: a timer at the mode's refresh (stage A) */
    IOTimerEventSource *fVblTimer = nullptr;
    IOFBInterruptProc   fVblProc = nullptr;
    OSObject           *fVblTarget = nullptr;
    void               *fVblRef = nullptr;
    bool                fVblOn = false;
    uint64_t            fVblNs = 0, fVblCount = 0;
    uint32_t            fTicks = 0;

    /* power, as XeGfxFramebuffer's native IOGraphics path */
    bool     fPMRegistered = false;
    uint32_t fFbPowerState = 2;
    thread_call_t  fL0Call = nullptr;

    bool     readKapi(IOService *provider);
    bool     buildModes(bool allowOffline = false);
    bool     allocScanout();
    uint32_t present(const char *why);
    int      modeIndex(IODisplayModeID id) const;
    uint32_t periodUs() const;
    void     initForPM();
    IOReturn nativePowerState(uint32_t newState);
    static void vblTimerAction(OSObject *owner, IOTimerEventSource *src);
    static void l0Call(thread_call_param_t p0, thread_call_param_t p1);
};

#endif /* _XEGFX_EXT_DISPLAY_H_ */
