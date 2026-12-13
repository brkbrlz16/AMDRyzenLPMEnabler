//
//  AMDRyzenLPMEnabler.hpp
//
//  Gives macOS Low Power Mode a working back end on AMD Ryzen Hackintoshes.
//
//  powerd applies Low Power Mode on x86 through /dev/xcpm, a device that only
//  exists when Apple's XCPM runs (Intel). On AMD it is missing, so powerd's
//  set_lpm_x86 fails, its state stays off and the Control Center toggle flips
//  back. This kext provides /dev/xcpm, answers powerd's two commands, and turns
//  Low Power Mode into the power-saving CPPC EPP through
//  AMDRyzenCPUPowerManagement's user client.
//

#ifndef AMDRyzenLPMEnabler_hpp
#define AMDRyzenLPMEnabler_hpp

#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>

class AMDRyzenLPMEnabler : public IOService {
    OSDeclareDefaultStructors(AMDRyzenLPMEnabler)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    // Called from the /dev/xcpm ioctl handler (powerd's thread).
    uint32_t xcpmVersion() const { return fXcpmVersion; }
    void requestLPM(bool on);

private:
    // ---- device node ----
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

    // ---- AMD kext access (runs on our workloop only) ----
    bool        openClient();
    void        closeClient();
    IOReturn    callAMD(uint32_t selector, const uint64_t *in, uint32_t inCount,
                        uint64_t *out, uint32_t outCount);
    bool        readEPP(bool &active, uint8_t &epp);
    IOUserClient *fClient = nullptr;
    IOService    *fAMD = nullptr;

    // ---- policy ----
    void applyLPM();       // LPM on: make sure the LPM EPP is in force
    void restoreEPP();     // LPM off: give the previous EPP back
    void publishState();

    uint32_t fXcpmVersion = 2;     // what powerd's /dev/xcpm version check wants
    uint8_t  fLpmEpp = 0xFF;       // AMD "power save" EPP (RyzenStatus Eco)
    bool     fDisabled = false;    // -amdlpmoff: answer powerd, never touch EPP

    bool     fLpmRequested = false;
    bool     fLpmApplied = false;  // our EPP has been written since LPM turned on
    bool     fHavePrev = false;
    bool     fPrevActive = false;
    uint8_t  fPrevEpp = 0;
    bool     fRestorePending = false;
    uint32_t fRestoreTries = 0;
    bool     fAsleep = false;
    bool     fUnsupported = false; // AMD kext says this CPU has no CPPC EPP
    IOReturn fLastError = kIOReturnSuccess;
};

#endif /* AMDRyzenLPMEnabler_hpp */
