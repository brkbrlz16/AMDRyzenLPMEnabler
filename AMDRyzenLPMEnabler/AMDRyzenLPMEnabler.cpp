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
//  EPP goes through AMDRyzenCPUPowerManagement's own user client, opened from
//  the kernel task (root, so its write selectors accept us):
//    23  read  -> [0] CPPC active and engaged, [1] EPP in force
//    25  write -> EPP 0 (performance) ... 255 (power save); engages CPPC
//

#include "AMDRyzenLPMEnabler.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/conf.h>
#include <miscfs/devfs/devfs.h>

#define LOG(fmt, ...) IOLog("AMDRyzenLPMEnabler: " fmt "\n", ##__VA_ARGS__)

OSDefineMetaClassAndStructors(AMDRyzenLPMEnabler, IOService)

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

#define kXcpmIocVersion   _IOWR('X', 0x00, uint32_t)   // 0xC0045800
#define kXcpmIocLpmCtl    _IOWR('X', 0x22, uint32_t)   // 0xC0045822
static_assert(kXcpmIocVersion == 0xC0045800UL, "XCPM version ioctl");
static_assert(kXcpmIocLpmCtl  == 0xC0045822UL, "XCPM LPM ioctl");

static const uint32_t kSelGetCPPC = 23;   // read: active, EPP
static const uint32_t kSelSetEPP  = 25;   // write: EPP

static const uint32_t kPollMs      = 10000; // while LPM is on: keep our EPP in force
static const uint32_t kRetryMs     = 2000;  // AMD kext not there / not ready yet
static const uint32_t kWakeDelayMs = 6000;  // after RyzenStatus re-applies its profile (~2 s)
static const uint32_t kRestoreTries = 5;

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
// Lifecycle
// ---------------------------------------------------------------------------

bool AMDRyzenLPMEnabler::start(IOService *provider) {
    if (!IOService::start(provider)) return false;

    if (gInstance) {
        LOG("already running");
        return false;
    }

    uint32_t v = 0;
    if (PE_parse_boot_argn("amdlpmepp", &v, sizeof(v))) fLpmEpp = (uint8_t)(v > 0xFF ? 0xFF : v);
    if (PE_parse_boot_argn("amdlpmxcpmver", &v, sizeof(v))) fXcpmVersion = v;
    char flag[8];
    if (PE_parse_boot_argn("-amdlpmoff", flag, sizeof(flag))) fDisabled = true;

    fWorkLoop = IOWorkLoop::workLoop();
    if (!fWorkLoop) return false;
    fGate = IOCommandGate::commandGate(this);
    fTimer = IOTimerEventSource::timerEventSource(this,
        OSMemberFunctionCast(IOTimerEventSource::Action, this, &AMDRyzenLPMEnabler::timerFired));
    if (!fGate || !fTimer ||
        fWorkLoop->addEventSource(fGate) != kIOReturnSuccess ||
        fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
        LOG("workloop setup failed");
        stop(provider);
        return false;
    }

    fPowerNotifier = registerPrioritySleepWakeInterest(&AMDRyzenLPMEnabler::powerHandler, this);
    if (!fPowerNotifier) LOG("no sleep/wake notifications; EPP is re-applied by the poll only");

    gInstance = this;
    if (!createDevice()) {
        stop(provider);
        return false;
    }

    publishState();
    registerService();
    LOG("started: /dev/xcpm v%u, LPM EPP %u%s", fXcpmVersion, fLpmEpp,
        fDisabled ? " (EPP control off: -amdlpmoff)" : "");
    return true;
}

void AMDRyzenLPMEnabler::stop(IOService *provider) {
    if (gInstance == this) gInstance = nullptr;
    removeDevice();

    if (fPowerNotifier) { fPowerNotifier->remove(); fPowerNotifier = nullptr; }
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

IOReturn AMDRyzenLPMEnabler::gatedRequest(OSObject *owner, void *onArg, void *, void *, void *) {
    auto *self = OSDynamicCast(AMDRyzenLPMEnabler, owner);
    if (!self) return kIOReturnBadArgument;
    bool on = (uintptr_t)onArg != 0;

    if (on != self->fLpmRequested) LOG("powerd: Low Power Mode %s", on ? "ON" : "OFF");

    if (on) {
        if (!self->fLpmRequested) {
            // A fresh LPM session: forget any earlier "previous" EPP.
            self->fHavePrev = false;
            self->fLpmApplied = false;
        }
        self->fLpmRequested = true;
        self->fRestorePending = false;
    } else {
        if (self->fLpmRequested) {
            self->fRestorePending = true;
            self->fRestoreTries = 0;
        }
        self->fLpmRequested = false;
    }

    // Do the actual work on the workloop, never on powerd's thread.
    if (self->fTimer && !self->fAsleep) self->fTimer->setTimeoutMS(1);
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
        // The AMD kext re-applies its EPP on its first tick after wake and
        // RyzenStatus re-applies its saved profile ~2 s later; go after both.
        if (self->fLpmRequested) self->fTimer->setTimeoutMS(kWakeDelayMs);
        else if (self->fRestorePending) self->fTimer->setTimeoutMS(kRetryMs);
    }
    return kIOReturnSuccess;
}

void AMDRyzenLPMEnabler::timerFired(IOTimerEventSource *) {
    if (fAsleep) return;

    if (fLpmRequested) {
        applyLPM();
        if (!fUnsupported && !fDisabled) fTimer->setTimeoutMS(fLpmApplied ? kPollMs : kRetryMs);
    } else if (fRestorePending) {
        restoreEPP();
    }
    publishState();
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
}

IOReturn AMDRyzenLPMEnabler::callAMD(uint32_t selector, const uint64_t *in, uint32_t inCount,
                                     uint64_t *out, uint32_t outCount) {
    if (!openClient()) return kIOReturnNotReady;

    IOExternalMethodArguments args;
    bzero(&args, sizeof(args));
    args.version = kIOExternalMethodArgumentsCurrentVersion;
    args.selector = selector;
    args.scalarInput = in;
    args.scalarInputCount = inCount;
    args.scalarOutput = out;
    args.scalarOutputCount = outCount;

    IOReturn r = fClient->externalMethod(selector, &args, nullptr, nullptr, nullptr);
    if (r == kIOReturnNotReady || r == kIOReturnNoDevice || r == kIOReturnOffline || r == kIOReturnAborted)
        closeClient();   // reconnect next time
    return r;
}

bool AMDRyzenLPMEnabler::readEPP(bool &active, uint8_t &epp) {
    uint64_t out[2] = {0, 0};
    IOReturn r = callAMD(kSelGetCPPC, nullptr, 0, out, 2);
    if (r != kIOReturnSuccess) {
        fLastError = r;
        return false;
    }
    active = out[0] != 0;
    epp = (uint8_t)(out[1] & 0xFF);
    return true;
}

// ---------------------------------------------------------------------------
// Policy
// ---------------------------------------------------------------------------

void AMDRyzenLPMEnabler::applyLPM() {
    if (fDisabled || fUnsupported) return;

    bool active = false;
    uint8_t epp = 0;
    if (!readEPP(active, epp)) return;   // retried by the timer

    if (active && epp == fLpmEpp) {
        fLpmApplied = true;
        return;
    }

    // The AMD kext forces 0xFF while thermally throttled and then goes back
    // to the requested EPP (ours). Not someone else's choice: leave it.
    if (fLpmApplied && active && epp == 0xFF && fLpmEpp != 0xFF) return;

    // Anything else is someone else's EPP (the state before LPM, or a
    // profile RyzenStatus applied at login / after wake / by hand). Keep the
    // newest one to give back when LPM turns off, then put ours back.
    fPrevActive = active;
    fPrevEpp = epp;
    fHavePrev = true;

    uint64_t in = fLpmEpp;
    IOReturn r = callAMD(kSelSetEPP, &in, 1, nullptr, 0);
    if (r == kIOReturnSuccess) {
        fLpmApplied = true;
        fLastError = kIOReturnSuccess;
        LOG("LPM: EPP %u%s -> %u", epp, active ? "" : " (CPPC was off)", fLpmEpp);
    } else if (r == kIOReturnUnsupported) {
        fUnsupported = true;
        fLastError = r;
        LOG("this CPU has no CPPC EPP; Low Power Mode will only be acknowledged");
    } else {
        fLastError = r;
        LOG("LPM: setting EPP %u failed (0x%x), will retry", fLpmEpp, r);
    }
}

void AMDRyzenLPMEnabler::restoreEPP() {
    if (fDisabled || fUnsupported || !fHavePrev || !fLpmApplied) {
        fRestorePending = false;
        fHavePrev = false;
        fLpmApplied = false;
        return;
    }

    bool active = false;
    uint8_t epp = 0;
    if (!readEPP(active, epp)) {
        if (++fRestoreTries < kRestoreTries) {
            fTimer->setTimeoutMS(kRetryMs);
        } else {
            LOG("LPM off: AMD kext unreachable, previous EPP %u not restored", fPrevEpp);
            fRestorePending = false;
        }
        return;
    }

    if (active && epp == fLpmEpp) {
        uint64_t in = fPrevEpp;
        IOReturn r = callAMD(kSelSetEPP, &in, 1, nullptr, 0);
        if (r != kIOReturnSuccess && ++fRestoreTries < kRestoreTries) {
            fLastError = r;
            fTimer->setTimeoutMS(kRetryMs);
            return;
        }
        if (r == kIOReturnSuccess) LOG("LPM off: EPP %u -> %u", fLpmEpp, fPrevEpp);
        else LOG("LPM off: restoring EPP %u failed (0x%x)", fPrevEpp, r);
        fLastError = r;
    } else {
        // Changed in the last few seconds by someone else: that wins.
        LOG("LPM off: EPP is %u now, not ours; leaving it", epp);
    }

    fRestorePending = false;
    fHavePrev = false;
    fLpmApplied = false;
}

void AMDRyzenLPMEnabler::publishState() {
    setProperty("LowPowerMode", fLpmRequested);
    setProperty("LPMApplied", fLpmApplied);
    setProperty("LPMEPP", fLpmEpp, 8);
    setProperty("XCPMVersion", fXcpmVersion, 32);
    setProperty("EPPControl", !(fDisabled || fUnsupported));
    setProperty("AMDKextConnected", fClient != nullptr);
    setProperty("LastError", (unsigned long long)fLastError, 32);
    if (fHavePrev) setProperty("PreviousEPP", fPrevEpp, 8);
    else removeProperty("PreviousEPP");
}
