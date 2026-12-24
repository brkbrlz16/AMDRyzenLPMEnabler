//
//  AMDRyzenLPMEnabler.hpp
//
//  Gives macOS Low Power Mode a working back end on AMD Ryzen Hackintoshes.
//
//  powerd applies Low Power Mode on x86 through /dev/xcpm, a device that only
//  exists when Apple's XCPM runs (Intel). On AMD it is missing, so powerd's
//  set_lpm_x86 fails, its state stays off and the toggle flips back. This kext
//  provides /dev/xcpm, answers powerd's two commands, and turns Low Power Mode
//  into power-saving CPU settings through AMDRyzenCPUPowerManagement.
//

#ifndef AMDRyzenLPMEnabler_hpp
#define AMDRyzenLPMEnabler_hpp

#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>

// The CPU settings Low Power Mode can change, in the order they are applied
// (the same order RyzenStatus applies a profile in, EPP near the end).
enum LeverId : uint32_t {
    kLeverC6 = 0,      // CC6 idle                         read 34[2]      write 61
    kLeverCPB,         // Core Performance Boost           read 11         write 12
    kLeverPPT,         // package power limit (mW)         read 36 cache   write 41
    kLeverCHTC,        // cHTC thermal limit (°C)          read 45 cache   write 46
    kLeverBoost,       // boost clock ceiling (MHz)        read 62[4] cache write 67
    kLeverCPPC,        // CPPC min/max perf                read 68[5,6]    write 69
    kLeverEPP,         // energy-performance preference    read 23[1]      write 25
    kLeverLegacy,      // P-state stepping limit, Zen 1/2  read 13 + 18    write 14 / 19
    kLeverCount
};

struct LeverValue {
    uint64_t a = 0;    // EPP, 0/1 switches, legacy limit, PPT mW, °C, MHz, CPPC min
    uint64_t b = 0;    // PPT TDC mA, CPPC max
    uint64_t c = 0;    // PPT EDC mA
};

struct Lever {
    bool        wanted = false;     // asked for by LPMSettings
    bool        supported = false;  // the CPU and the AMD kext can do it
    bool        haveTarget = false; // target has been worked out
    bool        saved = false;      // prev holds the value from before Low Power Mode
    bool        applied = false;    // we wrote target during this Low Power Mode session
    LeverValue  prev;
    LeverValue  target;
    const char *note = "";
};

class AMDRyzenLPMEnabler : public IOService {
    OSDeclareDefaultStructors(AMDRyzenLPMEnabler)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    // Called from the /dev/xcpm ioctl handler (powerd's thread).
    uint32_t xcpmVersion() const { return fCfg.xcpmVersion; }
    void requestLPM(bool on);

private:
    // ---- settings (Info.plist LPMSettings) ----
    struct Config {
        bool     eppControl = true;
        uint32_t epp = 255;
        bool     disableBoost = true;
        bool     enableC6Idle = true;
        bool     enableLegacyLPM = true;
        bool     customProfile = false;
        uint32_t pptWatts = 0;
        uint32_t chtcCelsius = 0;
        uint32_t boostLimitMHz = 0;
        uint32_t minClockMHz = 0;
        uint32_t maxClockMHz = 0;
        bool     applyUnsaveable = false;
        uint32_t wakeDelaySeconds = 6;
        bool     enforce = false;
        uint32_t enforceIntervalSeconds = 10;
        uint32_t xcpmVersion = 2;
        bool     verbose = false;
    } fCfg;
    void loadConfig();

    // ---- /dev/xcpm ----
    bool createDevice();
    void removeDevice();
    int   fMajor = -1;
    void *fDevNode = nullptr;

    // ---- workloop ----
    IOWorkLoop          *fWorkLoop = nullptr;
    IOCommandGate       *fGate = nullptr;
    IOTimerEventSource  *fTimer = nullptr;
    IONotifier          *fPowerNotifier = nullptr;

    static IOReturn gatedRequest(OSObject *owner, void *on, void *, void *, void *);
    static IOReturn powerHandler(void *target, void *refCon, UInt32 messageType,
                                 IOService *provider, void *messageArgument, vm_size_t argSize);
    static IOReturn gatedPowerEvent(OSObject *owner, void *msg, void *, void *, void *);
    void timerFired(IOTimerEventSource *sender);
    void schedule(uint32_t ms);

    // ---- charger ----
    enum : UInt32 { kChargerUnknown = 0, kChargerOff = 1, kChargerOn = 2 };
    void watchCharger();
    static bool batteryFound(void *target, void *refCon, IOService *battery, IONotifier *notifier);
    static IOReturn batteryChanged(void *target, void *refCon, UInt32 messageType,
                                   IOService *battery, void *messageArgument, vm_size_t argSize);
    void noteCharger(IOService *battery);
    void limitTimerFired(IOTimerEventSource *sender);
    void resendLimits();
    IOTimerEventSource  *fLimitTimer = nullptr;
    IONotifier          *fBatteryMatch = nullptr;
    IONotifier          *fBatteryInterest = nullptr;
    volatile UInt32      fCharger = kChargerUnknown;
    volatile uint32_t    fChargerPass = 0;
    uint32_t             fChargerResends = 0;

    // ---- AMD kext access (our workloop only) ----
    bool     openClient();
    void     closeClient();
    IOReturn callAMD(uint32_t selector, const uint64_t *in, uint32_t inCount,
                     uint64_t *out = nullptr, uint32_t outCount = 0,
                     void *structOut = nullptr, uint32_t *structOutSize = nullptr);
    bool     probe();                     // capabilities, once per connection
    IOUserClient *fClient = nullptr;
    IOService    *fAMD = nullptr;
    bool     fProbed = false;
    bool     fHaveCaps = false;
    uint64_t fCaps = 0;                   // selector 62 [0]
    uint64_t fProfileFlags = 0;           // selector 26 flags

    // ---- levers ----
    Lever fLevers[kLeverCount];
    void     resetLevers();
    void     updateWanted();
    bool     leverSupported(LeverId id, const char *&why);
    IOReturn readLever(LeverId id, LeverValue &cur, bool &known);
    bool     maybeThrottled();
    IOReturn writeLever(LeverId id, const LeverValue &v);
    bool     computeTarget(LeverId id, const LeverValue &cur, LeverValue &target,
                           const char *&why, bool &pending);
    bool     sameValue(LeverId id, const LeverValue &x, const LeverValue &y) const;
    void     describe(LeverId id, const LeverValue &v, char *buf, size_t len) const;

    // ---- policy ----
    bool ensure(bool afterWake);          // false = something is still pending
    bool restore();                       // false = something is still pending

    bool     fLpmRequested = false;
    bool     fWakePending = false;        // next ensure() is the after-wake one
    bool     fRestorePending = false;
    bool     fWaitingForCool = false;     // EPP hidden by thermal throttling
    uint32_t fRetries = 0;
    bool     fAsleep = false;
    IOReturn fLastError = kIOReturnSuccess;

    void publishState();
};

#endif /* AMDRyzenLPMEnabler_hpp */
