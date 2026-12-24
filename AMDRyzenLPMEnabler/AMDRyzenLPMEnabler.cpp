//
//  AMDRyzenLPMEnabler.cpp
//
//  See AMDRyzenLPMEnabler.hpp for the overview.
//
//  powerd (macOS 26, x86_64) does exactly this with /dev/xcpm and nothing else:
//    open("/dev/xcpm", O_RDWR), kept open
//    ioctl(fd, 0xC0045800, &u32)  -> must return 0 and set u32 == 2 (version)
//    ioctl(fd, 0xC0045822, &u32)  -> u32 = 1 (LPM on) / 0 (LPM off), must return 0
//  On success it posts com.apple.system.lowpowermode and records the new state.
//
//  CPU settings go through AMDRyzenCPUPowerManagement's own user client,
//  opened from the kernel task (root, so its write selectors accept us).
//  Rule: save every value that can be read before changing it, change only
//  what was saved (unless ApplyUnsaveable), and put the saved values back when
//  Low Power Mode turns off, unless something else changed them meanwhile.
//

#include "AMDRyzenLPMEnabler.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/libkern.h>
#include <kern/task.h>
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/conf.h>
#include <miscfs/devfs/devfs.h>

#define LOG(fmt, ...)  IOLog("AMDRyzenLPMEnabler: " fmt "\n", ##__VA_ARGS__)
#define VLOG(fmt, ...) do { if (fCfg.verbose) LOG(fmt, ##__VA_ARGS__); } while (0)

OSDefineMetaClassAndStructors(AMDRyzenLPMEnabler, IOService)

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

#define kXcpmIocVersion   _IOWR('X', 0x00, uint32_t)   // 0xC0045800
#define kXcpmIocLpmCtl    _IOWR('X', 0x22, uint32_t)   // 0xC0045822
static_assert(kXcpmIocVersion == 0xC0045800UL, "XCPM version ioctl");
static_assert(kXcpmIocLpmCtl  == 0xC0045822UL, "XCPM LPM ioctl");

// AMDRyzenCPUPowerManagement selectors
enum : uint32_t {
    kSelPStateClocks = 1,   // struct out: float MHz[8], [0] = P0 (base clock)
    kSelMetrics      = 4,   // struct out: floats, [0] package W, [1] package temperature C
    kSelCPBRead      = 11,  // struct out: u64[2] supported, on
    kSelCPBWrite     = 12,  // in: 1/0
    kSelPPMRead      = 13,  // struct out: u64 limit != 0
    kSelPPMWrite     = 14,  // in: 1 -> limit 1, 0 -> limit 0
    kSelLPMRead      = 18,  // struct out: u64 limit == 2
    kSelLPMWrite     = 19,  // in: 1 -> limit 2, 0 -> limit 1
    kSelCPPCRead     = 23,  // out: [0] active+engaged, [1] EPP in force
    kSelEPPWrite     = 25,  // in: EPP 0..255
    kSelProfileInfo  = 26,  // struct out: name[16] + u64 flags
    kSelCStatePolicy = 34,  // out: [2] CC6 on, [4] CC6 switchable, [5] forbidden
    kSelPPTRead      = 36,  // out: PPT mW, TDC mA, EDC mA (cache, 0 = never set)
    kSelPPTWrite     = 41,  // in: PPT mW, TDC mA, EDC mA (1000..500000 each)
    kSelCHTCRead     = 45,  // out: °C (cache, 0 = never set)
    kSelCHTCWrite    = 46,  // in: °C 40..95
    kSelC6Write      = 61,  // in: 1/0
    kSelCaps         = 62,  // out: [0] caps bitmask, [4] boost ceiling cache MHz
    kSelBoostWrite   = 67,  // in: MHz
    kSelRangeRead    = 68,  // out: [1] lowest [3] nominal [4] highest [5] min [6] max
    kSelRangeWrite   = 69,  // in: min perf, max perf (0 = CPU bound)
};

// selector 62 [0] bits
enum : uint64_t {
    kCapPPTDesktop = 1ULL << 0,
    kCapPPTApu     = 1ULL << 1,
    kCapCHTC       = 1ULL << 2,
    kCapBoost      = 1ULL << 9,
    kCapC6         = 1ULL << 11,
    kCapEPP        = 1ULL << 12,
    kCapCPPCRange  = 1ULL << 13,
};

// selector 26 flags
enum : uint64_t {
    kFlagPMDispatch   = 1ULL << 0,
    kFlagLegacyPState = 1ULL << 1,
};

static const uint32_t kRetryMs       = 2000;
static const uint32_t kSlowRetryMs   = 30000;
static const uint32_t kFastRetries   = 30;
static const uint32_t kRestoreTries  = 5;
static const uint32_t kHotRetryMs    = 5000;
// Laptop firmware may load its own power limits when the charger is connected
// or removed. Send ours again after that, and once more for slower firmware.
static const uint32_t kChargerDelayMs[] = { 3000, 9000 };
static const uint32_t kChargerPasses    = sizeof(kChargerDelayMs) / sizeof(kChargerDelayMs[0]);
// The AMD kext holds EPP at 255 from above 95 C until below 85 C. Under 80 C
// an EPP of 255 is certainly a setting and not the throttle.
static const uint32_t kThrottleMaybeC = 80;
static const uint64_t kApuCurrentMa  = 100000;   // TDC/EDC placeholder, ignored on APUs

static const char *const kLeverName[kLeverCount] = {
    "C6Idle", "CPB", "PPT", "CHTC", "BoostLimit", "CPPCRange", "EPP", "LegacyLPM"
};

static bool transientError(IOReturn r) {
    return r == kIOReturnNotReady || r == kIOReturnBusy || r == kIOReturnTimeout ||
           r == kIOReturnNoDevice || r == kIOReturnOffline || r == kIOReturnAborted;
}

// IEEE 754 single -> whole MHz, without touching the FPU in the kernel.
static uint32_t floatBitsToUInt(uint32_t bits) {
    uint32_t exp = (bits >> 23) & 0xFF;
    if ((bits >> 31) || exp < 127 || exp == 255) return 0;
    int e = (int)exp - 127;
    uint64_t m = (bits & 0x7FFFFF) | 0x800000;
    if (e > 40) return 0;
    return e >= 23 ? (uint32_t)(m << (e - 23)) : (uint32_t)(m >> (23 - e));
}

// ---------------------------------------------------------------------------
// /dev/xcpm
// ---------------------------------------------------------------------------

static AMDRyzenLPMEnabler *gInstance = nullptr;

static int xcpm_open(dev_t, int, int, struct proc *)  { return 0; }
static int xcpm_close(dev_t, int, int, struct proc *) { return 0; }
static int xcpm_rw(dev_t, struct uio *, int)          { return ENODEV; }
static int xcpm_stop(struct tty *, int)               { return 0; }
static int xcpm_reset(int)                            { return 0; }
static int xcpm_select(dev_t, int, void *, struct proc *) { return 0; }
static int xcpm_mmap(void)                            { return ENODEV; }
static void xcpm_strategy(struct buf *)               { }

static int xcpm_ioctl(dev_t, u_long cmd, caddr_t data, int, struct proc *) {
    AMDRyzenLPMEnabler *self = gInstance;
    if (!self || !data) return ENXIO;

    switch (cmd) {
        case kXcpmIocVersion:
            *(uint32_t *)data = self->xcpmVersion();
            return 0;
        case kXcpmIocLpmCtl:
            self->requestLPM(*(uint32_t *)data != 0);
            return 0;
        default:
            LOG("unhandled /dev/xcpm ioctl 0x%lx", (unsigned long)cmd);
            return ENOTTY;
    }
}

static struct cdevsw gXcpmCdevsw = {
    xcpm_open, xcpm_close, xcpm_rw, xcpm_rw, xcpm_ioctl,
    xcpm_stop, xcpm_reset, nullptr, xcpm_select, xcpm_mmap,
    xcpm_strategy, nullptr, nullptr, 0
};

bool AMDRyzenLPMEnabler::createDevice() {
    fMajor = cdevsw_add(-1, &gXcpmCdevsw);
    if (fMajor < 0) {
        LOG("cdevsw_add failed (%d)", fMajor);
        return false;
    }
    fDevNode = devfs_make_node(makedev(fMajor, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "xcpm");
    if (!fDevNode) {
        LOG("could not create /dev/xcpm (does it already exist?)");
        cdevsw_remove(fMajor, &gXcpmCdevsw);
        fMajor = -1;
        return false;
    }
    return true;
}

void AMDRyzenLPMEnabler::removeDevice() {
    if (fDevNode) { devfs_remove(fDevNode); fDevNode = nullptr; }
    if (fMajor >= 0) { cdevsw_remove(fMajor, &gXcpmCdevsw); fMajor = -1; }
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

static bool cfgBool(OSDictionary *d, const char *key, bool def) {
    if (!d) return def;
    OSObject *o = d->getObject(key);
    if (auto *b = OSDynamicCast(OSBoolean, o)) return b->isTrue();
    if (auto *n = OSDynamicCast(OSNumber, o)) return n->unsigned32BitValue() != 0;
    return def;
}

static uint32_t cfgNum(OSDictionary *d, const char *key, uint32_t def) {
    if (!d) return def;
    if (auto *n = OSDynamicCast(OSNumber, d->getObject(key))) return n->unsigned32BitValue();
    return def;
}

void AMDRyzenLPMEnabler::loadConfig() {
    OSDictionary *d = OSDynamicCast(OSDictionary, getProperty("LPMSettings"));
    if (!d) LOG("no LPMSettings in Info.plist, using defaults");

    Config c;
    c.eppControl      = cfgBool(d, "EPPControl", c.eppControl);
    c.epp             = cfgNum(d, "EPP", c.epp);
    c.disableBoost    = cfgBool(d, "DisableBoost", c.disableBoost);
    c.enableC6Idle    = cfgBool(d, "EnableC6Idle", c.enableC6Idle);
    c.enableLegacyLPM = cfgBool(d, "EnableLegacyLPM", c.enableLegacyLPM);
    c.customProfile   = cfgBool(d, "CustomProfile", c.customProfile);
    c.pptWatts        = cfgNum(d, "PPTWatts", 0);
    c.chtcCelsius     = cfgNum(d, "CHTCCelsius", 0);
    c.boostLimitMHz   = cfgNum(d, "BoostLimitMHz", 0);
    c.minClockMHz     = cfgNum(d, "MinClockMHz", 0);
    c.maxClockMHz     = cfgNum(d, "MaxClockMHz", 0);
    c.applyUnsaveable = cfgBool(d, "ApplyUnsaveable", c.applyUnsaveable);
    c.wakeDelaySeconds = cfgNum(d, "WakeDelaySeconds", c.wakeDelaySeconds);
    c.enforce         = cfgBool(d, "Enforce", c.enforce);
    c.enforceIntervalSeconds = cfgNum(d, "EnforceIntervalSeconds", c.enforceIntervalSeconds);
    c.xcpmVersion     = cfgNum(d, "XCPMVersion", c.xcpmVersion);
    c.verbose         = cfgBool(d, "Verbose", c.verbose);

    if (c.epp > 255) { LOG("EPP %u out of range (0-255), using 255", c.epp); c.epp = 255; }
    if (c.pptWatts && (c.pptWatts < 1 || c.pptWatts > 500)) {
        LOG("PPTWatts %u out of range (1-500), ignored", c.pptWatts); c.pptWatts = 0;
    }
    if (c.chtcCelsius && (c.chtcCelsius < 40 || c.chtcCelsius > 95)) {
        LOG("CHTCCelsius %u out of range (40-95), ignored", c.chtcCelsius); c.chtcCelsius = 0;
    }
    if (c.boostLimitMHz && (c.boostLimitMHz < 400 || c.boostLimitMHz > 10000)) {
        LOG("BoostLimitMHz %u out of range (400-10000), ignored", c.boostLimitMHz); c.boostLimitMHz = 0;
    }
    if (c.minClockMHz && (c.minClockMHz < 400 || c.minClockMHz > 10000)) {
        LOG("MinClockMHz %u out of range (400-10000), ignored", c.minClockMHz); c.minClockMHz = 0;
    }
    if (c.maxClockMHz && (c.maxClockMHz < 400 || c.maxClockMHz > 10000)) {
        LOG("MaxClockMHz %u out of range (400-10000), ignored", c.maxClockMHz); c.maxClockMHz = 0;
    }
    if (c.minClockMHz && c.maxClockMHz && c.minClockMHz > c.maxClockMHz) {
        LOG("MinClockMHz is above MaxClockMHz, both ignored");
        c.minClockMHz = c.maxClockMHz = 0;
    }
    if (c.wakeDelaySeconds > 120) c.wakeDelaySeconds = 120;
    if (c.enforceIntervalSeconds < 2) c.enforceIntervalSeconds = 2;
    if (c.enforceIntervalSeconds > 3600) c.enforceIntervalSeconds = 3600;

    fCfg = c;
}

void AMDRyzenLPMEnabler::updateWanted() {
    for (auto &lv : fLevers) lv.wanted = false;
    if (!fCfg.eppControl) return;

    fLevers[kLeverEPP].wanted    = true;
    fLevers[kLeverCPB].wanted    = fCfg.disableBoost;
    fLevers[kLeverC6].wanted     = fCfg.enableC6Idle;
    fLevers[kLeverLegacy].wanted = fCfg.enableLegacyLPM;
    if (fCfg.customProfile) {
        fLevers[kLeverPPT].wanted   = fCfg.pptWatts != 0;
        fLevers[kLeverCHTC].wanted  = fCfg.chtcCelsius != 0;
        fLevers[kLeverBoost].wanted = fCfg.boostLimitMHz != 0;
        fLevers[kLeverCPPC].wanted  = fCfg.minClockMHz != 0 || fCfg.maxClockMHz != 0;
    }
}

void AMDRyzenLPMEnabler::resetLevers() {
    for (auto &lv : fLevers) {
        bool wanted = lv.wanted;
        lv = Lever();
        lv.wanted = wanted;
    }
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool AMDRyzenLPMEnabler::start(IOService *provider) {
    if (!IOService::start(provider)) return false;

    if (gInstance) {
        LOG("already running");
        return false;
    }

    loadConfig();
    updateWanted();

    fWorkLoop = IOWorkLoop::workLoop();
    if (!fWorkLoop) return false;
    fGate = IOCommandGate::commandGate(this);
    fTimer = IOTimerEventSource::timerEventSource(this,
        OSMemberFunctionCast(IOTimerEventSource::Action, this, &AMDRyzenLPMEnabler::timerFired));
    fLimitTimer = IOTimerEventSource::timerEventSource(this,
        OSMemberFunctionCast(IOTimerEventSource::Action, this, &AMDRyzenLPMEnabler::limitTimerFired));
    if (!fGate || !fTimer || !fLimitTimer ||
        fWorkLoop->addEventSource(fGate) != kIOReturnSuccess ||
        fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess ||
        fWorkLoop->addEventSource(fLimitTimer) != kIOReturnSuccess) {
        LOG("workloop setup failed");
        stop(provider);
        return false;
    }

    fPowerNotifier = registerPrioritySleepWakeInterest(&AMDRyzenLPMEnabler::powerHandler, this);
    if (!fPowerNotifier) LOG("no sleep/wake notifications");

    gInstance = this;
    if (!createDevice()) {
        stop(provider);
        return false;
    }

    publishState();
    watchCharger();
    registerService();
    LOG("started: /dev/xcpm v%u, CPU control %s, EPP %u, boost %s, C6 %s, legacy LPM %s, custom profile %s",
        fCfg.xcpmVersion, fCfg.eppControl ? "on" : "off", fCfg.epp,
        fCfg.disableBoost ? "off" : "unchanged", fCfg.enableC6Idle ? "on" : "unchanged",
        fCfg.enableLegacyLPM ? "on" : "unchanged", fCfg.customProfile ? "on" : "off");
    return true;
}

void AMDRyzenLPMEnabler::stop(IOService *provider) {
    if (gInstance == this) gInstance = nullptr;
    removeDevice();

    if (fPowerNotifier) { fPowerNotifier->remove(); fPowerNotifier = nullptr; }
    if (fBatteryMatch) { fBatteryMatch->remove(); fBatteryMatch = nullptr; }
    if (fBatteryInterest) { fBatteryInterest->remove(); fBatteryInterest = nullptr; }
    if (fLimitTimer) {
        fLimitTimer->cancelTimeout();
        if (fWorkLoop) fWorkLoop->removeEventSource(fLimitTimer);
        OSSafeReleaseNULL(fLimitTimer);
    }
    if (fTimer) {
        fTimer->cancelTimeout();
        if (fWorkLoop) fWorkLoop->removeEventSource(fTimer);
        OSSafeReleaseNULL(fTimer);
    }
    if (fGate) {
        if (fWorkLoop) fWorkLoop->removeEventSource(fGate);
        OSSafeReleaseNULL(fGate);
    }
    closeClient();
    OSSafeReleaseNULL(fWorkLoop);

    IOService::stop(provider);
}

void AMDRyzenLPMEnabler::free() {
    closeClient();
    IOService::free();
}

// ---------------------------------------------------------------------------
// Requests (powerd thread / PM thread) -> workloop
// ---------------------------------------------------------------------------

void AMDRyzenLPMEnabler::requestLPM(bool on) {
    if (fGate) fGate->runAction(&AMDRyzenLPMEnabler::gatedRequest, (void *)(uintptr_t)on);
}

void AMDRyzenLPMEnabler::schedule(uint32_t ms) {
    if (fTimer && !fAsleep) fTimer->setTimeoutMS(ms ? ms : 1);
}

IOReturn AMDRyzenLPMEnabler::gatedRequest(OSObject *owner, void *onArg, void *, void *, void *) {
    auto *self = OSDynamicCast(AMDRyzenLPMEnabler, owner);
    if (!self) return kIOReturnBadArgument;
    bool on = (uintptr_t)onArg != 0;

    // powerd may repeat the state it already set: nothing to do, and a wake
    // delay or a retry that is running must not be cut short.
    if (on == self->fLpmRequested) return kIOReturnSuccess;
    LOG("powerd: Low Power Mode %s", on ? "ON" : "OFF");

    if (on) {
        if (!self->fLpmRequested) {
            // A new session. If the last one is still being restored, keep
            // its saved values: they are still the ones from before LPM.
            if (!self->fRestorePending) self->resetLevers();
            self->fRestorePending = false;
            self->fWakePending = false;
            self->fRetries = 0;
        }
        self->fLpmRequested = true;
    } else {
        if (self->fLpmRequested) {
            self->fRestorePending = true;
            self->fRetries = 0;
        }
        self->fLpmRequested = false;
    }

    // Do the work on the workloop, never on powerd's thread.
    self->schedule(1);
    return kIOReturnSuccess;
}

IOReturn AMDRyzenLPMEnabler::powerHandler(void *target, void *, UInt32 messageType,
                                          IOService *, void *, vm_size_t) {
    auto *self = (AMDRyzenLPMEnabler *)target;
    if (self && self->fGate &&
        (messageType == kIOMessageSystemWillSleep || messageType == kIOMessageSystemHasPoweredOn)) {
        self->fGate->runAction(&AMDRyzenLPMEnabler::gatedPowerEvent, (void *)(uintptr_t)messageType);
    }
    return kIOReturnSuccess;
}

IOReturn AMDRyzenLPMEnabler::gatedPowerEvent(OSObject *owner, void *msgArg, void *, void *, void *) {
    auto *self = OSDynamicCast(AMDRyzenLPMEnabler, owner);
    if (!self || !self->fTimer) return kIOReturnBadArgument;
    UInt32 msg = (UInt32)(uintptr_t)msgArg;

    if (msg == kIOMessageSystemWillSleep) {
        self->fAsleep = true;
        self->fTimer->cancelTimeout();
    } else if (msg == kIOMessageSystemHasPoweredOn) {
        self->fAsleep = false;
        // Sleep resets the SMU limits to firmware defaults, and tools put
        // their profile back a moment after wake: re-apply after both.
        if (self->fLpmRequested) {
            self->fWakePending = true;
            self->fRetries = 0;
            self->schedule(self->fCfg.wakeDelaySeconds * 1000);
        } else if (self->fRestorePending) {
            self->schedule(kRetryMs);
        }
    }
    return kIOReturnSuccess;
}

void AMDRyzenLPMEnabler::timerFired(IOTimerEventSource *) {
    if (fAsleep) return;

    if (fLpmRequested) {
        if (ensure(fWakePending)) {
            fWakePending = false;
            fRetries = 0;
            if (fWaitingForCool) schedule(kHotRetryMs);
            else if (fCfg.enforce && fCfg.eppControl) schedule(fCfg.enforceIntervalSeconds * 1000);
        } else {
            fRetries++;
            schedule(fRetries < kFastRetries ? kRetryMs : kSlowRetryMs);
        }
    } else if (fRestorePending) {
        bool done = restore();
        if (done || ++fRetries >= kRestoreTries) {
            if (!done) {
                LOG("Low Power Mode off: AMD kext unreachable, some settings were not restored");
                resetLevers();
            }
            fRestorePending = false;
            fRetries = 0;
        } else {
            schedule(kRetryMs);
        }
    }
    publishState();
}

// ---------------------------------------------------------------------------
// Charger connected / removed
// ---------------------------------------------------------------------------

// Every macOS battery driver is an IOPMPowerSource that publishes
// ExternalConnected and tells its clients when it updates. Desktops have none,
// and then nothing here ever runs.
void AMDRyzenLPMEnabler::watchCharger() {
    OSDictionary *match = IOService::serviceMatching("IOPMPowerSource");
    if (!match) return;
    fBatteryMatch = IOService::addMatchingNotification(gIOFirstMatchNotification, match,
        &AMDRyzenLPMEnabler::batteryFound, this);
    match->release();
}

bool AMDRyzenLPMEnabler::batteryFound(void *target, void *, IOService *battery, IONotifier *) {
    auto *self = (AMDRyzenLPMEnabler *)target;
    if (!self || !battery || self->fBatteryInterest) return true;
    self->noteCharger(battery);
    self->fBatteryInterest = battery->registerInterest(gIOGeneralInterest,
        &AMDRyzenLPMEnabler::batteryChanged, self);
    return true;
}

IOReturn AMDRyzenLPMEnabler::batteryChanged(void *target, void *, UInt32, IOService *battery,
                                            void *, vm_size_t) {
    auto *self = (AMDRyzenLPMEnabler *)target;
    if (self && battery) self->noteCharger(battery);
    return kIOReturnSuccess;
}

// Runs on the battery driver's thread: only remember the state and start the
// timer, never wait here.
void AMDRyzenLPMEnabler::noteCharger(IOService *battery) {
    OSObject *o = battery->copyProperty("ExternalConnected");
    OSBoolean *b = OSDynamicCast(OSBoolean, o);
    UInt32 now = b ? (b->isTrue() ? kChargerOn : kChargerOff) : kChargerUnknown;
    if (o) o->release();

    UInt32 before = fCharger;
    if (now == kChargerUnknown || now == before) return;
    if (!OSCompareAndSwap(before, now, &fCharger)) return;
    if (before == kChargerUnknown) return;        // first reading, not a change
    fChargerPass = 0;
    if (fLimitTimer) fLimitTimer->setTimeoutMS(kChargerDelayMs[0]);
}

void AMDRyzenLPMEnabler::limitTimerFired(IOTimerEventSource *) {
    // Asleep or just awake: the after-wake pass sends everything anyway.
    if (!fAsleep && !fWakePending && fLpmRequested) resendLimits();
    if (++fChargerPass < kChargerPasses && fLimitTimer)
        fLimitTimer->setTimeoutMS(kChargerDelayMs[fChargerPass]);
    publishState();
}

// The firmware can replace these limits without the AMD kext knowing, so its
// record still shows ours: send them again without comparing.
void AMDRyzenLPMEnabler::resendLimits() {
    static const LeverId limits[] = { kLeverPPT, kLeverCHTC, kLeverBoost };
    if (!fCfg.eppControl || !probe()) return;

    for (LeverId id : limits) {
        Lever &lv = fLevers[id];
        if (!lv.wanted || !lv.supported || !lv.haveTarget || !(lv.saved || lv.applied)) continue;

        LeverValue cur;
        bool known = false;
        if (readLever(id, cur, known) != kIOReturnSuccess) continue;
        if (known && !sameValue(id, cur, lv.target)) continue;   // another tool set it: theirs

        IOReturn r = writeLever(id, lv.target);
        if (r == kIOReturnSuccess) {
            lv.applied = true;
            lv.note = "applied (sent again after a charger change)";
            fChargerResends++;
            LOG("%s: sent again (charger %s)", kLeverName[id], fCharger == kChargerOn ? "connected" : "removed");
        } else {
            fLastError = r;
        }
    }
}

// ---------------------------------------------------------------------------
// AMDRyzenCPUPowerManagement user client
// ---------------------------------------------------------------------------

bool AMDRyzenLPMEnabler::openClient() {
    if (fClient && !fClient->isInactive() && fAMD && !fAMD->isInactive()) return true;
    closeClient();

    OSDictionary *match = IOService::serviceMatching("AMDRyzenCPUPowerManagement");
    if (!match) return false;
    IOService *svc = IOService::copyMatchingService(match);
    match->release();
    if (!svc) return false;

    // Runs on our workloop thread, so current_task() is the kernel task (root).
    IOUserClient *client = nullptr;
    IOReturn r = svc->newUserClient(current_task(), nullptr, 0, nullptr, &client);
    if (r != kIOReturnSuccess || !client) {
        LOG("could not open AMDRyzenCPUPowerManagement (0x%x)", r);
        if (client) client->release();
        svc->release();
        fLastError = r;
        return false;
    }

    fAMD = svc;
    fClient = client;
    fProbed = false;
    LOG("connected to AMDRyzenCPUPowerManagement");
    return true;
}

void AMDRyzenLPMEnabler::closeClient() {
    if (fClient) {
        fClient->clientClose();
        fClient->release();
        fClient = nullptr;
    }
    OSSafeReleaseNULL(fAMD);
    fProbed = false;
}

IOReturn AMDRyzenLPMEnabler::callAMD(uint32_t selector, const uint64_t *in, uint32_t inCount,
                                     uint64_t *out, uint32_t outCount,
                                     void *structOut, uint32_t *structOutSize) {
    if (!openClient()) return kIOReturnNotReady;

    // Some selectors write their scalar outputs unconditionally, as the
    // user-space path always provides room for them: do the same.
    uint64_t scalarOut[16];
    bzero(scalarOut, sizeof(scalarOut));

    IOExternalMethodArguments args;
    bzero(&args, sizeof(args));
    args.version = kIOExternalMethodArgumentsCurrentVersion;
    args.selector = selector;
    args.scalarInput = in;
    args.scalarInputCount = inCount;
    args.scalarOutput = scalarOut;
    args.scalarOutputCount = 16;
    args.structureOutput = structOut;
    args.structureOutputSize = (structOut && structOutSize) ? *structOutSize : 0;

    IOReturn r = fClient->externalMethod(selector, &args, nullptr, nullptr, nullptr);

    if (out) {
        for (uint32_t i = 0; i < outCount; i++)
            out[i] = (i < args.scalarOutputCount && i < 16) ? scalarOut[i] : 0;
    }
    if (structOutSize) *structOutSize = args.structureOutputSize;

    if (r == kIOReturnNoDevice || r == kIOReturnOffline || r == kIOReturnAborted)
        closeClient();   // reconnect next time
    return r;
}

bool AMDRyzenLPMEnabler::probe() {
    if (fProbed && fClient) return true;
    if (!openClient()) return false;

    uint64_t caps[5] = {0, 0, 0, 0, 0};
    IOReturn r = callAMD(kSelCaps, nullptr, 0, caps, 5);
    if (transientError(r)) { fLastError = r; return false; }   // still starting: ask again
    fHaveCaps = r == kIOReturnSuccess;
    fCaps = fHaveCaps ? caps[0] : 0;

    uint8_t info[24];
    bzero(info, sizeof(info));
    uint32_t size = sizeof(info);
    fProfileFlags = 0;
    r = callAMD(kSelProfileInfo, nullptr, 0, nullptr, 0, info, &size);
    if (transientError(r)) { fLastError = r; return false; }
    if (r == kIOReturnSuccess && size >= 24)
        memcpy(&fProfileFlags, info + 16, sizeof(fProfileFlags));

    fProbed = true;
    LOG("AMDRyzenCPUPowerManagement capabilities 0x%llx%s, CPU flags 0x%llx",
        fCaps, fHaveCaps ? "" : " (not reported)", fProfileFlags);
    return true;
}

// ---------------------------------------------------------------------------
// Levers
// ---------------------------------------------------------------------------

bool AMDRyzenLPMEnabler::leverSupported(LeverId id, const char *&why) {
    switch (id) {
        case kLeverEPP:
            if (fHaveCaps && !(fCaps & kCapEPP)) { why = "no CPPC EPP on this CPU"; return false; }
            return true;
        case kLeverCPB:
            return true;   // read 11 tells, see readLever
        case kLeverC6:
            if (!fHaveCaps || !(fCaps & kCapC6)) { why = "CC6 idle control not available"; return false; }
            return true;
        case kLeverLegacy:
            if ((fProfileFlags & (kFlagPMDispatch | kFlagLegacyPState)) != (kFlagPMDispatch | kFlagLegacyPState)) {
                why = "legacy P-state control only exists on Zen 1/2";
                return false;
            }
            return true;
        case kLeverPPT:
            if (!fHaveCaps || !(fCaps & (kCapPPTDesktop | kCapPPTApu))) { why = "power limits not available"; return false; }
            return true;
        case kLeverCHTC:
            if (!fHaveCaps || !(fCaps & kCapCHTC)) { why = "cHTC limit not available"; return false; }
            return true;
        case kLeverBoost:
            if (!fHaveCaps || !(fCaps & kCapBoost)) { why = "boost ceiling not available"; return false; }
            return true;
        case kLeverCPPC:
            if (!fHaveCaps || !(fCaps & kCapCPPCRange)) {
                why = "CPPC range not available";
                return false;
            }
            return true;
        default:
            why = "unknown";
            return false;
    }
}

IOReturn AMDRyzenLPMEnabler::readLever(LeverId id, LeverValue &cur, bool &known) {
    cur = LeverValue();
    known = false;
    uint64_t o[8];
    bzero(o, sizeof(o));
    IOReturn r;

    switch (id) {
        case kLeverC6:
            r = callAMD(kSelCStatePolicy, nullptr, 0, o, 6);
            if (r != kIOReturnSuccess) return r;
            if (o[5]) return kIOReturnUnsupported;      // forbidden by amdcstate=1
            cur.a = o[2] ? 1 : 0;
            known = true;
            return r;

        case kLeverCPB: {
            uint64_t s[2] = {0, 0};
            uint32_t size = sizeof(s);
            r = callAMD(kSelCPBRead, nullptr, 0, nullptr, 0, s, &size);
            if (r != kIOReturnSuccess) return r;
            if (!s[0]) return kIOReturnUnsupported;
            cur.a = s[1] ? 1 : 0;
            known = true;
            return r;
        }

        case kLeverPPT:
            r = callAMD(kSelPPTRead, nullptr, 0, o, 3);
            if (r != kIOReturnSuccess) return r;
            cur.a = o[0]; cur.b = o[1]; cur.c = o[2];
            known = o[0] != 0;
            return r;

        case kLeverCHTC:
            r = callAMD(kSelCHTCRead, nullptr, 0, o, 1);
            if (r != kIOReturnSuccess) return r;
            cur.a = o[0];
            known = o[0] != 0;
            return r;

        case kLeverBoost:
            r = callAMD(kSelCaps, nullptr, 0, o, 5);
            if (r != kIOReturnSuccess) return r;
            cur.a = o[4];
            known = o[4] != 0;
            return r;

        case kLeverCPPC:
            r = callAMD(kSelRangeRead, nullptr, 0, o, 8);
            if (r != kIOReturnSuccess) return r;
            cur.a = o[5]; cur.b = o[6];
            known = true;
            return r;

        case kLeverEPP:
            r = callAMD(kSelCPPCRead, nullptr, 0, o, 2);
            if (r != kIOReturnSuccess) return r;
            cur.a = o[1] & 0xFF;
            cur.b = o[0] ? 1 : 0;           // the CPU only uses EPP with CPPC active
            known = true;
            return r;

        case kLeverLegacy: {
            uint64_t ppm = 0, lpm = 0;
            uint32_t size = sizeof(ppm);
            r = callAMD(kSelPPMRead, nullptr, 0, nullptr, 0, &ppm, &size);
            if (r != kIOReturnSuccess) return r;
            size = sizeof(lpm);
            r = callAMD(kSelLPMRead, nullptr, 0, nullptr, 0, &lpm, &size);
            if (r != kIOReturnSuccess) return r;
            cur.a = lpm ? 2 : (ppm ? 1 : 0);
            known = true;
            return r;
        }

        default:
            return kIOReturnBadArgument;
    }
}

// True when an EPP of 255 may be the AMD kext's thermal throttle rather than a
// setting: the EPP it will go back to can't be read then.
bool AMDRyzenLPMEnabler::maybeThrottled() {
    uint32_t m[80];                    // up to 64 cores + 3 values
    bzero(m, sizeof(m));
    uint32_t size = sizeof(m);
    if (callAMD(kSelMetrics, nullptr, 0, nullptr, 0, m, &size) != kIOReturnSuccess || size < 8) return false;
    return floatBitsToUInt(m[1]) >= kThrottleMaybeC;
}

IOReturn AMDRyzenLPMEnabler::writeLever(LeverId id, const LeverValue &v) {
    uint64_t in[3] = {v.a, v.b, v.c};
    switch (id) {
        case kLeverC6:    return callAMD(kSelC6Write, in, 1);
        case kLeverCPB:   return callAMD(kSelCPBWrite, in, 1);
        case kLeverPPT:   return callAMD(kSelPPTWrite, in, 3);
        case kLeverCHTC:  return callAMD(kSelCHTCWrite, in, 1);
        case kLeverBoost: return callAMD(kSelBoostWrite, in, 1);
        case kLeverCPPC:  return callAMD(kSelRangeWrite, in, 2);
        case kLeverEPP:   return callAMD(kSelEPPWrite, in, 1);
        case kLeverLegacy: {
            uint64_t one = 1, zero = 0;
            if (v.a >= 2) return callAMD(kSelLPMWrite, &one, 1);
            if (v.a == 1) return callAMD(kSelPPMWrite, &one, 1);
            return callAMD(kSelPPMWrite, &zero, 1);
        }
        default: return kIOReturnBadArgument;
    }
}

bool AMDRyzenLPMEnabler::computeTarget(LeverId id, const LeverValue &cur, LeverValue &t,
                                       const char *&why, bool &pending) {
    t = LeverValue();
    pending = false;
    switch (id) {
        case kLeverEPP:    t.a = fCfg.epp; return true;
        case kLeverCPB:    t.a = 0; return true;
        case kLeverC6:     t.a = 1; return true;
        case kLeverLegacy: t.a = 2; return true;
        case kLeverCHTC:   t.a = fCfg.chtcCelsius; return true;
        case kLeverBoost:  t.a = fCfg.boostLimitMHz; return true;

        case kLeverPPT:
            t.a = (uint64_t)fCfg.pptWatts * 1000;
            if (fCaps & kCapPPTDesktop) {
                // Desktop parts set TDC and EDC with PPT: keep the ones in force.
                // Sleep clears the record of them: use the ones saved before.
                const Lever &lv = fLevers[kLeverPPT];
                t.b = cur.b ? cur.b : (lv.saved ? lv.prev.b : 0);
                t.c = cur.c ? cur.c : (lv.saved ? lv.prev.c : 0);
                if (!t.b || !t.c) { why = "TDC/EDC unknown until a tool sets them"; return false; }
            } else {
                t.b = t.c = kApuCurrentMa;   // laptop APUs ignore them
            }
            return true;

        case kLeverCPPC: {
            uint64_t r[8];
            bzero(r, sizeof(r));
            if (callAMD(kSelRangeRead, nullptr, 0, r, 8) != kIOReturnSuccess) {
                why = "CPPC range not readable"; pending = true; return false;
            }
            uint64_t lowest = r[1], nominal = r[3], highest = r[4];
            if (!lowest || nominal < lowest || highest < nominal) {
                why = "CPPC range not known yet"; pending = true; return false;
            }
            uint32_t clk[8];
            bzero(clk, sizeof(clk));
            uint32_t size = sizeof(clk);
            if (callAMD(kSelPStateClocks, nullptr, 0, nullptr, 0, clk, &size) != kIOReturnSuccess) {
                why = "base clock not readable"; pending = true; return false;
            }
            uint64_t baseMHz = floatBitsToUInt(clk[0]);
            if (baseMHz < 400) { why = "base clock unknown"; return false; }

            auto perfFor = [&](uint32_t mhz) -> uint64_t {
                uint64_t p = (uint64_t)mhz * nominal / baseMHz;
                if (p < lowest) p = lowest;
                if (p > highest) p = highest;
                return p;
            };
            uint64_t minP = cur.a, maxP = cur.b;
            if (fCfg.minClockMHz) { minP = perfFor(fCfg.minClockMHz); if (minP <= lowest) minP = 0; }
            if (fCfg.maxClockMHz) { maxP = perfFor(fCfg.maxClockMHz); if (maxP >= highest) maxP = 0; }
            if (minP && maxP && minP > maxP) { why = "MinClockMHz is above MaxClockMHz on this CPU"; return false; }
            t.a = minP; t.b = maxP;
            return true;
        }

        default:
            why = "unknown";
            return false;
    }
}

bool AMDRyzenLPMEnabler::sameValue(LeverId id, const LeverValue &x, const LeverValue &y) const {
    if (id == kLeverCPPC) return x.a == y.a && x.b == y.b;
    return x.a == y.a;   // PPT compares the power limit only
}

void AMDRyzenLPMEnabler::describe(LeverId id, const LeverValue &v, char *buf, size_t len) const {
    switch (id) {
        case kLeverCPB:
        case kLeverC6:     snprintf(buf, len, "%s", v.a ? "on" : "off"); break;
        case kLeverLegacy: snprintf(buf, len, "%s", v.a >= 2 ? "LPM" : (v.a == 1 ? "PPM" : "off")); break;
        case kLeverPPT:    snprintf(buf, len, "%llu W", v.a / 1000); break;
        case kLeverCHTC:   snprintf(buf, len, "%llu C", v.a); break;
        case kLeverBoost:  snprintf(buf, len, "%llu MHz", v.a); break;
        case kLeverCPPC:   snprintf(buf, len, "min %llu / max %llu perf", v.a, v.b); break;
        default:           snprintf(buf, len, "%llu", v.a); break;
    }
}

// ---------------------------------------------------------------------------
// Policy
// ---------------------------------------------------------------------------

bool AMDRyzenLPMEnabler::ensure(bool afterWake) {
    if (!fCfg.eppControl) return true;
    if (!probe()) return false;

    bool pending = false;
    fWaitingForCool = false;
    char from[48], to[48];

    for (uint32_t i = 0; i < kLeverCount; i++) {
        LeverId id = (LeverId)i;
        Lever &lv = fLevers[i];
        if (!lv.wanted) continue;

        const char *why = "";
        if (!leverSupported(id, why)) { lv.supported = false; lv.note = why; continue; }
        lv.supported = true;

        LeverValue cur;
        bool known = false;
        IOReturn r = readLever(id, cur, known);
        if (r == kIOReturnUnsupported) { lv.supported = false; lv.note = "not supported on this CPU"; continue; }
        if (r != kIOReturnSuccess) {
            lv.note = "AMD kext not ready, retrying";
            fLastError = r;
            pending = true;
            continue;
        }

        LeverValue tgt;
        bool pend = false;
        if (!computeTarget(id, cur, tgt, why, pend)) {
            lv.note = why;
            if (pend) pending = true;
            continue;
        }
        lv.target = tgt;
        lv.haveTarget = true;

        // First look at EPP while the CPU may be throttled: 255 is in force now,
        // but it goes back to the EPP requested before, which can't be read or
        // saved yet. Wait until it can.
        if (id == kLeverEPP && !lv.applied && cur.a == 0xFF && maybeThrottled()) {
            lv.note = "CPU is hot, waiting to read the real EPP";
            fWaitingForCool = true;
            continue;
        }

        bool inUse = id != kLeverEPP || cur.b;     // an EPP without CPPC does nothing yet
        if (known && inUse && sameValue(id, cur, tgt)) {
            // Remember it: after a sleep it may read differently, and it is
            // still the value from before Low Power Mode.
            if (!lv.applied && !lv.saved) { lv.prev = cur; lv.saved = true; }
            lv.note = lv.applied ? "applied" : "already at the Low Power Mode value";
            continue;
        }

        // The AMD kext forces EPP 255 while thermally throttled, then goes back
        // to the EPP requested (ours). Not someone else's choice: leave it.
        if (id == kLeverEPP && lv.applied && cur.a == 0xFF && tgt.a != 0xFF) {
            lv.note = "thermal throttling (EPP 255 for now)";
            continue;
        }

        // A known value that is not ours is the one to give back later. After
        // wake keep the one saved before sleep (sleep reset the SMU limits).
        if (known && (!afterWake || !lv.saved)) {
            if (!lv.saved || !sameValue(id, lv.prev, cur)) {
                lv.prev = cur;
                lv.saved = true;
                describe(id, cur, from, sizeof(from));
                VLOG("%s: saved %s", kLeverName[i], from);
            }
        }

        if (!lv.saved && !fCfg.applyUnsaveable) {
            lv.note = "previous value unknown, not changed";
            continue;
        }

        r = writeLever(id, tgt);
        if (r == kIOReturnSuccess) {
            lv.applied = true;
            lv.note = "applied";
            if (known) describe(id, cur, from, sizeof(from));
            else strlcpy(from, "unknown", sizeof(from));
            describe(id, tgt, to, sizeof(to));
            LOG("%s: %s -> %s%s", kLeverName[i], from, to, afterWake ? " (after wake)" : "");
        } else if (transientError(r)) {
            lv.note = "AMD kext busy, retrying";
            fLastError = r;
            pending = true;
        } else {
            lv.note = "write refused";
            fLastError = r;
            LOG("%s: setting %s failed (0x%x)", kLeverName[i], (describe(id, tgt, to, sizeof(to)), to), r);
        }
    }
    return !pending;
}

bool AMDRyzenLPMEnabler::restore() {
    if (!fCfg.eppControl) { resetLevers(); return true; }
    if (!probe()) return false;

    bool pending = false;
    char now[48], back[48];

    for (uint32_t i = 0; i < kLeverCount; i++) {
        LeverId id = (LeverId)i;
        Lever &lv = fLevers[i];
        if (!lv.applied) { lv.saved = false; continue; }

        LeverValue cur;
        bool known = false;
        IOReturn r = readLever(id, cur, known);
        if (r != kIOReturnSuccess) {
            if (transientError(r)) { pending = true; continue; }
            known = false;
        }

        // EPP 255 on a hot CPU is the throttle hiding our EPP, not another tool's.
        bool hidden = id == kLeverEPP && known && cur.a == 0xFF && lv.target.a != 0xFF && maybeThrottled();
        if (known && !hidden && !sameValue(id, cur, lv.target)) {
            describe(id, cur, now, sizeof(now));
            LOG("%s: changed to %s while Low Power Mode was on, left as is", kLeverName[i], now);
            lv.note = "changed by something else, left as is";
            lv.applied = lv.saved = false;
            continue;
        }
        if (!lv.saved) {
            describe(id, lv.target, now, sizeof(now));
            LOG("%s: previous value unknown, stays at %s", kLeverName[i], now);
            lv.note = "previous value unknown, left at the Low Power Mode value";
            lv.applied = false;
            continue;
        }

        LeverValue v = lv.prev;
        if (id == kLeverPPT && !(fCaps & kCapPPTDesktop)) v.b = v.c = kApuCurrentMa;

        r = writeLever(id, v);
        if (r == kIOReturnSuccess) {
            describe(id, lv.target, now, sizeof(now));
            describe(id, v, back, sizeof(back));
            LOG("%s: %s -> %s (restored)", kLeverName[i], now, back);
            lv.note = "restored";
            lv.applied = lv.saved = false;
        } else if (transientError(r)) {
            pending = true;
        } else {
            LOG("%s: restoring failed (0x%x)", kLeverName[i], r);
            lv.note = "restore refused";
            fLastError = r;
            lv.applied = lv.saved = false;
        }
    }
    return !pending;
}

// ---------------------------------------------------------------------------
// ioreg
// ---------------------------------------------------------------------------

void AMDRyzenLPMEnabler::publishState() {
    setProperty("LowPowerMode", fLpmRequested);
    setProperty("CPUControl", fCfg.eppControl);
    setProperty("AMDKextConnected", fClient != nullptr);
    setProperty("XCPMVersion", fCfg.xcpmVersion, 32);
    setProperty("Charger", fCharger == kChargerOn ? "connected" :
                           fCharger == kChargerOff ? "not connected" : "no battery found");
    setProperty("ChargerResends", (unsigned long long)fChargerResends, 32);
    setProperty("LastError", (unsigned long long)fLastError, 32);

    OSDictionary *all = OSDictionary::withCapacity(kLeverCount);
    if (!all) return;
    char buf[64];
    for (uint32_t i = 0; i < kLeverCount; i++) {
        const Lever &lv = fLevers[i];
        OSDictionary *d = OSDictionary::withCapacity(6);
        if (!d) continue;
        d->setObject("Enabled", lv.wanted ? kOSBooleanTrue : kOSBooleanFalse);
        if (lv.wanted) {
            d->setObject("Applied", lv.applied ? kOSBooleanTrue : kOSBooleanFalse);
            if (lv.saved) {
                describe((LeverId)i, lv.prev, buf, sizeof(buf));
                if (OSString *s = OSString::withCString(buf)) { d->setObject("Saved", s); s->release(); }
            }
            if (lv.haveTarget) {
                describe((LeverId)i, lv.target, buf, sizeof(buf));
                if (OSString *s = OSString::withCString(buf)) { d->setObject("Target", s); s->release(); }
            }
            if (lv.note && lv.note[0]) {
                if (OSString *s = OSString::withCString(lv.note)) { d->setObject("Note", s); s->release(); }
            }
        }
        all->setObject(kLeverName[i], d);
        d->release();
    }
    setProperty("CPUSettings", all);
    all->release();
}
