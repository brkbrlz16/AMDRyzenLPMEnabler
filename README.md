# AMDRyzenLPMEnabler

Makes macOS **Low Power Mode** work on AMD Ryzen Hackintoshes: the native toggle
(Control Center, System Settings › Battery, `pmset lowpowermode`) stays on, and
turning it on switches the CPU to AMD's power-saving EPP.

## Why it is needed

On x86 Macs, `powerd` applies Low Power Mode through `/dev/xcpm`, a device that
Apple's Intel CPU power management (XCPM) provides. On AMD it does not exist, so
`powerd` logs

```
PMH: failed to open /dev/xcpm (-2)
PMH: set_lpm_x86 failed
PMH: inconsistent state (powerd:0 != notifyd:1), file a radar!
```

keeps its own state off, and the toggle flips back by itself.

## What it does

- Creates `/dev/xcpm` and answers the only two commands `powerd` sends to it:
  the version check (`0xC0045800`, answers `2`) and Low Power Mode on/off
  (`0xC0045822`). `powerd` then records the state, so the toggle and the
  `com.apple.system.lowpowermode` notification behave as on a real Mac.
- Low Power Mode **on**: reads the EPP in force from AMDRyzenCPUPowerManagement,
  remembers it, and sets EPP **255** (power save, the same value as RyzenStatus'
  Eco preset and Linux amd-pstate's `power`).
- Low Power Mode **off**: gives the remembered EPP back, unless something else
  changed EPP in the meantime.
- While Low Power Mode is on, checks every 10 s and puts EPP 255 back if
  something else wrote another EPP (for example RyzenStatus re-applying a
  profile at login). That newer EPP becomes the one restored later. Thermal
  throttling (EPP 255 forced by the AMD kext) is left alone.
- After wake: re-applies 6 s after wake, after RyzenStatus has re-applied its
  saved profile.
- After a restart with Low Power Mode left on: `powerd` turns it on again at
  boot, the kext waits for AMDRyzenCPUPowerManagement and applies it.

EPP is changed through AMDRyzenCPUPowerManagement's own interface (read 23,
write 25), from the kernel task, so it works without `-amdpnopchk` and keeps that
kext's state and locking consistent. It is not tied to any laptop model.

## Requirements

- AMDRyzenCPUPowerManagement (the RyzenStatus / SMCAMDProcessor build that has
  selectors 23 and 25) on a CPU with CPPC EPP.
- No Lilu.

If AMDRyzenCPUPowerManagement is missing or the CPU has no CPPC EPP, the kext
still answers `powerd` (so the toggle works and apps see Low Power Mode) but
does not change EPP.

## Install

1. Copy `AMDRyzenLPMEnabler.kext` to `EFI/OC/Kexts`.
2. In `config.plist` › Kernel › Add, add an entry:
   - BundlePath: `AMDRyzenLPMEnabler.kext`
   - ExecutablePath: `Contents/MacOS/AMDRyzenLPMEnabler`
   - PlistPath: `Contents/Info.plist`
   - Arch: `x86_64`, Enabled: `true`, MinKernel/MaxKernel: empty
3. Reboot.

## Boot arguments

| Argument | Effect |
|---|---|
| `amdlpmepp=N` | EPP to use in Low Power Mode (0–255, default 255) |
| `-amdlpmoff` | Answer `powerd` only; never touch EPP |
| `amdlpmxcpmver=N` | Version answered to `powerd` (default 2), in case a future macOS expects another |

## Checking it

```bash
ls -l /dev/xcpm
ioreg -rc AMDRyzenLPMEnabler | grep -E '"(LowPowerMode|LPMApplied|LPMEPP|PreviousEPP|AMDKextConnected|EPPControl|LastError)"'
log show --last 10m --predicate 'process == "powerd" AND eventMessage CONTAINS "PMH"'
log show --last 10m --predicate 'sender == "AMDRyzenLPMEnabler"'
```

With Low Power Mode on, `powerd` should log `PMH: State is now ON` and no
`set_lpm_x86 failed`; `ioreg` should show `LPMApplied = Yes` and `LPMEPP = 255`.

## Notes

- Using Low Power Mode engages CPPC active mode if it was off (the AMD kext's
  EPP write always does); turning Low Power Mode off restores the EPP value but
  leaves CPPC engaged until restart.
- While Low Power Mode is on, EPP changes made in RyzenStatus are held back and
  applied when Low Power Mode turns off.

## Build

```bash
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK
make zip VERSION=$(cat VERSION)
```

GitHub Actions builds it on every push (`.github/workflows/build.yml`).
