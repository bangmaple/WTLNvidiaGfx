/*
 * XeGfx system sleep, XNU side (HP ProBook 4 G1i port).
 *
 * XeGfxResident becomes a power child of the GPU's IOPCIDevice (PM plane only), so on system sleep macOS calls
 * setPowerState(0) on it before the PCI function is powered down, and setPowerState(1) after it is powered up again.
 *   sleep: close the gate (new GPU entries block or get NotReady), drain the ones in flight, run i915's suspend
 *          sequence (xg_i915_pm.c: s2idle path, device -> D3hot).
 *   wake:  run i915's resume sequence, open the gate.
 * Boot argument xegfxpm=0 leaves the driver out of the power tree (behaviour before this file).
 *
 * HP S0ix (xegfxpcipm=1, default off): on macOS the PCI function's D-state at system sleep belongs to IOPCIFamily,
 * not to the driver.  S0ixStandby saw 00:02.0 in D0 at the Deep Idle sleep action although i915's suspend_late had
 * asked for D3hot.  With the flag the GPU nub gets enablePCIPowerManagement(D3) from kIOMessageSystemWillSleep to
 * kIOMessageSystemHasPoweredOn only, so IOPCIFamily itself writes D3hot when the IOPCIDevice powers down for the sleep
 * (and D0 + its config restore before XeGfxResident's resume), as -s0ixwifipm does for the Wi-Fi function.  Outside
 * system sleep (restart, shutdown, idle) PCI power management stays off, exactly as before.
 *
 * v2 (after five hard boot freezes with v1, gone with xegfxpm=0):
 *   - the gate is lock-free while open: v1 took an IOLock on every xg* call, and those calls can come from contexts
 *     that must not block;
 *   - the attach waits until 60 s after XeGfxResident started (v1 joined the power tree in the middle of the GPU
 *     bring-up) and declares state 1 as the initial device state, so joining never calls setPowerState;
 *   - setPowerState(0) suspends only between kIOMessageSystemWillSleep and the next power-on (v1 suspended on any
 *     power-down request, including one during boot);
 *   - the GPU nub is found from registry properties, without config-space reads of other devices.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/OSAtomic.h>
#include <sys/proc.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>

extern "C" {
int xg_i915_pm_suspend(void);
int xg_i915_pm_resume(void);
int xg_i915_pm_text(char *out, int max);
struct drm_i915_private;
struct drm_i915_private *xg_i915_dev(void);
int xg_pm_enter(int block);
extern int xg_pm_audio_release;	/* xg_i915_pm.c, patch 45 */
void xg_pm_exit(void);
}

#define XG_PM_ATTACH_DELAY_S	60u

static IOLock *gPmLock;
static volatile SInt32 gPmClosed, gPmActive, gPmSysSleep;
static int gPmPciPm;		/* xegfxpcipm=1 */
static IOService *gPmDriver;
static IOPCIDevice *gPmPci;
static IONotifier *gPmSleepNotifier;
static thread_call_t gPmAttachCall;
static int gPmAttachTries;
static uint64_t gPmStartAbs;

static IOPMPowerState gPmStates[2] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable | kIOPMInitialDeviceState, kIOPMPowerOn, kIOPMPowerOn,
	  0, 0, 0, 0, 0, 0, 0, 0 },
};

static void
xg_pm_drop(void)
{
	/* the last one out while the gate is closing wakes xg_pm_close */
	if (OSDecrementAtomic(&gPmActive) == 1 && gPmClosed) {
		IOLockLock(gPmLock);
		IOLockWakeup(gPmLock, (void *)&gPmActive, false);
		IOLockUnlock(gPmLock);
	}
}

/* 1: go ahead (call xg_pm_exit when done); 0: suspended (non-blocking caller) or timed out */
extern "C" int
xg_pm_enter(int block)
{
	if (gPmLock == nullptr)
		return 1;
	for (;;) {
		OSIncrementAtomic(&gPmActive);	/* locked instruction: full barrier before reading gPmClosed */
		if (!gPmClosed)
			return 1;		/* fast path: no lock taken */
		xg_pm_drop();
		if (!block)
			return 0;
		uint64_t dl;
		clock_interval_to_deadline(120, NSEC_PER_SEC, &dl);
		IOLockLock(gPmLock);
		while (gPmClosed) {
			if (IOLockSleepDeadline(gPmLock, (void *)&gPmClosed, dl, THREAD_UNINT) == THREAD_TIMED_OUT &&
			    gPmClosed) {
				IOLockUnlock(gPmLock);
				return 0;
			}
		}
		IOLockUnlock(gPmLock);
	}
}

/*
 * core18c: a debug.xegfx_gt* sysctl asked while the gate is closed.  The GPU is in D3hot then (IOPCIFamily moves it to
 * D0 only after the dark wake, GFX0 setPCIPowerState(ON)); every BAR read returns 0xFFFFFFFF and a forcewake get
 * wedges the GT (intel_uncore.c fw_domain_wait_ack_clear -> intel_gt_set_wedged_async).  Counts the refusals and logs
 * the first 8 with the caller's process name.
 */
static volatile SInt32 gPmRefused;
extern "C" void
xg_pm_refused(const char *what)
{
	SInt32 n = OSIncrementAtomic(&gPmRefused) + 1;
	char nm[32] = { 0 };

	if (n <= 8) {
		proc_selfname(nm, sizeof(nm));
		IOLog("XeGfx: pm: core18c refused %s from %s while suspended (%d refused so far)\n", what, nm, (int)n);
	}
}

extern "C" void
xg_pm_exit(void)
{
	if (gPmLock == nullptr)
		return;
	xg_pm_drop();
}

/* returns the number of calls still in flight after `ms` */
static int
xg_pm_close(unsigned int ms)
{
	OSCompareAndSwap(0, 1, (volatile UInt32 *)&gPmClosed);
	OSSynchronizeIO();
	for (unsigned int waited = 0; gPmActive > 0 && waited < ms; waited += 10) {
		uint64_t dl;
		clock_interval_to_deadline(10, NSEC_PER_MSEC, &dl);
		IOLockLock(gPmLock);
		if (gPmActive > 0)
			IOLockSleepDeadline(gPmLock, (void *)&gPmActive, dl, THREAD_UNINT);
		IOLockUnlock(gPmLock);
	}
	return (int)gPmActive;
}

static void
xg_pm_open(void)
{
	IOLockLock(gPmLock);
	OSCompareAndSwap(1, 0, (volatile UInt32 *)&gPmClosed);
	IOLockWakeup(gPmLock, (void *)&gPmClosed, false);
	IOLockUnlock(gPmLock);
}

static void
xg_pm_publish(const char *what)
{
	char b[320], t[256];

	xg_i915_pm_text(t, sizeof(t));
	snprintf(b, sizeof(b), "%s | %s", what, t);
	if (gPmDriver)
		gPmDriver->setProperty("XeGfxPM", b);
	IOLog("XeGfx: pm: %s\n", b);
}

/* XeGfxResident::setPowerState lands here (IOPM work loop, thread context) */
extern "C" IOReturn
xg_pm_set_power(unsigned long ordinal)
{
	if (gPmLock == nullptr || gPmPci == nullptr || xg_i915_dev() == nullptr)
		return kIOPMAckImplied;
	if (ordinal == 0) {
		if (!gPmSysSleep) {
			xg_pm_publish("power-down request outside system sleep ignored");
			return kIOPMAckImplied;
		}
		int left = xg_pm_close(3000);
		if (left)
			IOLog("XeGfx: pm: %d GPU calls still in flight after 3 s, suspending anyway\n", left);
		int rc = xg_i915_pm_suspend();
		xg_pm_publish(rc ? "suspend FAILED" : "suspended");
		if (rc) {
			/* i915 did not suspend: IOPCIFamily must not put the running device in D3hot under it */
			if (gPmPciPm)
				gPmPci->enablePCIPowerManagement(kPCIPMCSPowerStateD0);
			xg_pm_open();	/* the device stayed up: let the clients run */
		}
	} else {
		int rc = xg_i915_pm_resume();
		xg_pm_publish(rc ? "resume FAILED" : "resumed");
		xg_pm_open();
	}
	return kIOPMAckImplied;
}

/* system sleep/wake messages from IOPMrootDomain (priority clients are told before the drivers power down) */
static IOReturn
xg_pm_sys_msg(void *, void *, UInt32 type, IOService *, void *, vm_size_t)
{
	switch (type) {
	case kIOMessageSystemWillSleep:
		OSCompareAndSwap(0, 1, (volatile UInt32 *)&gPmSysSleep);
		if (gPmPciPm && gPmPci)
			gPmPci->enablePCIPowerManagement(kPCIPMCSPowerStateD3);
		break;
	case kIOMessageSystemWillPowerOn:
		OSCompareAndSwap(1, 0, (volatile UInt32 *)&gPmSysSleep);
		break;
	case kIOMessageSystemHasPoweredOn:
		OSCompareAndSwap(1, 0, (volatile UInt32 *)&gPmSysSleep);
		/* after the wake (IOPCIFamily already wrote D0 and restored config): PCI PM off again until the next sleep */
		if (gPmPciPm && gPmPci)
			gPmPci->enablePCIPowerManagement(kPCIPMCSPowerStateD0);
		break;
	default:
		break;
	}
	return kIOReturnSuccess;
}

static bool
xg_pm_data_u32(IOService *s, const char *key, uint32_t *out)
{
	OSData *d = OSDynamicCast(OSData, s->getProperty(key));

	if (d == nullptr || d->getLength() < 4)
		return false;
	memcpy(out, d->getBytesNoCopy(), 4);
	return true;
}

static IOPCIDevice *
xg_pm_find_gpu(void)
{
	OSDictionary *m = IOService::serviceMatching("IOPCIDevice");
	OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
	IOPCIDevice *found = nullptr;

	if (m)
		m->release();
	if (it == nullptr)
		return nullptr;
	while (OSObject *o = it->getNextObject()) {
		IOPCIDevice *p = OSDynamicCast(IOPCIDevice, o);
		uint32_t ven = 0, cls = 0;

		if (p == nullptr || !xg_pm_data_u32(p, "vendor-id", &ven) || !xg_pm_data_u32(p, "class-code", &cls))
			continue;
		if ((ven & 0xffff) == 0x8086 && ((cls >> 16) & 0xff) == 0x03 && p->getBusNumber() == 0) {
			found = p;
			found->retain();
			break;
		}
	}
	it->release();
	return found;
}

static void
xg_pm_attach(thread_call_param_t, thread_call_param_t)
{
	uint64_t now, ns;

	if (gPmDriver == nullptr || gPmPci != nullptr)
		return;
	now = mach_absolute_time();
	absolutetime_to_nanoseconds(now - gPmStartAbs, &ns);
	/* i915 not probed yet, or still inside the boot bring-up window: try again in 5 s, up to 10 min */
	if (xg_i915_dev() == nullptr || ns < (uint64_t)XG_PM_ATTACH_DELAY_S * NSEC_PER_SEC) {
		if (++gPmAttachTries < 120) {
			uint64_t dl;
			clock_interval_to_deadline(5, NSEC_PER_SEC, &dl);
			thread_call_enter_delayed(gPmAttachCall, dl);
		} else {
			IOLog("XeGfx: pm: i915 never came up, system sleep support off\n");
		}
		return;
	}
	IOPCIDevice *pci = xg_pm_find_gpu();
	if (pci == nullptr) {
		IOLog("XeGfx: pm: no Intel display IOPCIDevice, system sleep support off\n");
		return;
	}
	gPmSleepNotifier = registerPrioritySleepWakeInterest(xg_pm_sys_msg, nullptr, nullptr);
	if (gPmSleepNotifier == nullptr) {
		IOLog("XeGfx: pm: no sleep/wake notifier, system sleep support off\n");
		pci->release();
		return;
	}
	gPmPci = pci;
	gPmDriver->PMinit();
	gPmPci->joinPMtree(gPmDriver);
	gPmDriver->registerPowerDriver(gPmDriver, gPmStates, 2);
	gPmDriver->changePowerStateTo(1);
	xg_pm_publish(gPmPciPm ? (xg_pm_audio_release ? "attached under the GPU IOPCIDevice, xegfxpcipm=3 (D3hot + audio PW_2 released at sleep)"
	    : "attached under the GPU IOPCIDevice, xegfxpcipm=1 (IOPCIFamily D3hot at sleep)") : "attached under the GPU IOPCIDevice");
}

/* from XeGfxResident::start */
extern "C" void
xg_pm_init(IOService *resident)
{
	int on = 1;

	if (PE_parse_boot_argn("xegfxpm", &on, sizeof(on)) && !on) {
		IOLog("XeGfx: pm: off (boot argument xegfxpm=0)\n");
		return;
	}
	if (!PE_parse_boot_argn("xegfxpcipm", &gPmPciPm, sizeof(gPmPciPm)))
		gPmPciPm = 0;
	xg_pm_audio_release = (gPmPciPm & 2) != 0;	/* patch 45: xegfxpcipm=3 = PCI PM + audio wakeref released for sleep */
	gPmPciPm &= 1;
	gPmStartAbs = mach_absolute_time();
	gPmLock = IOLockAlloc();
	gPmDriver = resident;
	gPmAttachCall = thread_call_allocate(xg_pm_attach, nullptr);
	if (gPmLock && gPmAttachCall) {
		uint64_t dl;
		clock_interval_to_deadline(XG_PM_ATTACH_DELAY_S, NSEC_PER_SEC, &dl);
		thread_call_enter_delayed(gPmAttachCall, dl);
	}
}
