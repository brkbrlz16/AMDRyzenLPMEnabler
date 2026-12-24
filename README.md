# AMDRyzenLPMEnabler

Makes macOS **Low Power Mode** work on AMD Ryzen Hackintoshes. The native toggle
(Control Center, System Settings › Battery, `pmset lowpowermode`) stays on, and
turning it on switches the CPU to power-saving settings. Turning it off puts the
previous settings back.

## What it does

- **Makes the toggle stick.** On x86, macOS applies Low Power Mode through
  `/dev/xcpm`, which only exists on Intel. Without it `powerd` fails
  (`set_lpm_x86 failed`) and the toggle flips back. This kext provides
  `/dev/xcpm` and answers `powerd`, so Low Power Mode turns on as on a real Mac:
  the toggle stays on, the battery icon turns yellow and apps are told.
- **Changes CPU settings in Low Power Mode**, through AMDRyzenCPUPowerManagement:

  | Setting | Default in Low Power Mode |
  |---|---|
  | EPP (energy-performance preference) | 255, power save |
  | Core Performance Boost | off |
  | CC6 idle (deep core sleep) | on |
  | Legacy P-state limit (Zen 1/2 only) | LPM |

  Optional, off by default: power limit, thermal limit, boost clock ceiling and
  min/max clock (see [Custom profile](#custom-profile)).
- **Puts everything back.** Each setting is saved before it is changed and
  restored when Low Power Mode turns off. If something else changed a setting
  while Low Power Mode was on, that newer value is kept.
- **Survives sleep and restart.** After wake it re-applies its settings. After a
  restart with Low Power Mode left on, macOS turns it back on and the kext applies
  it once AMDRyzenCPUPowerManagement is ready.
- **Survives plugging in and unplugging.** Some laptop firmware loads its own
  power limits when the charger is connected or removed. The kext sends its
  limits again a few seconds later.

## What it doesn't do

- It does not enable Intel power management (XCPM). `/dev/xcpm` here only
  answers the two commands `powerd` sends for Low Power Mode.
- It does not touch voltages, curve optimizer, overclocking or fans.
- It does not change anything while Low Power Mode is off.
- It does not write anything to disk or NVRAM. Saved values live in memory.
- It does not work without AMDRyzenCPUPowerManagement (the toggle still works,
  but no CPU setting changes).

## Dependencies

- macOS on an AMD Ryzen CPU, booted with OpenCore.
- **AMDRyzenCPUPowerManagement** (SMCAMDProcessor) with a user client that
  provides the selectors listed under [How it talks to the CPU](#how-it-talks-to-the-cpu).
  3.41.0 or later for everything; older versions lose the settings they lack.
- A CPU with CPPC for EPP and the clock range; settings the CPU lacks are
  skipped.
- No Lilu.

Recommended boot argument for AMDRyzenCPUPowerManagement: `-amdcppcactive`, so
CPPC is active from boot. Without it, the first EPP change engages CPPC, and it
stays engaged until restart.

`-amdpnopchk` is **not** needed: the kext talks to AMDRyzenCPUPowerManagement
from inside the kernel.

## Setup

1. Download the release zip and copy `AMDRyzenLPMEnabler.kext` to `EFI/OC/Kexts`.
2. In `config.plist` › Kernel › Add, add an entry after AMDRyzenCPUPowerManagement:
   - BundlePath: `AMDRyzenLPMEnabler.kext`
   - ExecutablePath: `Contents/MacOS/AMDRyzenLPMEnabler`
   - PlistPath: `Contents/Info.plist`
   - Arch: `x86_64`, Enabled: `true`, MinKernel/MaxKernel: empty
3. Optional: edit the settings (below).
4. Reboot, then turn Low Power Mode on.

Safe first test: set `EPPControl` to `false`, reboot and check that the toggle
stays on. Then set it back to `true`.

## Settings

All settings are in the kext's own `Contents/Info.plist`, under
`IOKitPersonalities › AMDRyzenLPMEnabler › LPMSettings`. Edit the file in
`EFI/OC/Kexts`, then reboot. To undo a change, put the old file back.

### Defaults (applied in Low Power Mode)

| Key | Default | Meaning |
|---|---|---|
| `EPPControl` | `true` | `false`: only make the toggle work, never change CPU settings |
| `EPP` | `255` | EPP in Low Power Mode, 0 (performance) to 255 (power save) |
| `DisableBoost` | `true` | Turn Core Performance Boost off |
| `EnableC6Idle` | `true` | Turn CC6 idle on. Set to `false` if you turned CC6 off because of hangs |
| `EnableLegacyLPM` | `true` | Legacy P-state limit LPM. Zen 1/2 only, skipped on newer CPUs |

Each one is saved before it is changed and restored exactly.

### Custom profile

Hardware-specific values, all ignored unless `CustomProfile` is `true`. Each key
is independent; `0` means "not changed".

| Key | Range | Meaning |
|---|---|---|
| `CustomProfile` | `false` | Master switch for the keys below |
| `PPTWatts` | 1–500 | Package power limit |
| `CHTCCelsius` | 40–95 | Thermal limit |
| `BoostLimitMHz` | 400–10000 | Boost clock ceiling |
| `MinClockMHz` | 400–10000 | Lowest clock (CPPC minimum) |
| `MaxClockMHz` | 400–10000 | Highest clock (CPPC maximum), applies under load too |
| `ApplyUnsaveable` | `false` | See below |

**Not every chip has all of these.** Most laptop chips have no boost ceiling, and
many have no thermal limit either: Renoir, Lucienne, Cezanne (for example the
Ryzen 7 5800H), Rembrandt, Phoenix and Hawk Point have neither. Unsupported
settings are skipped, and the kext's `CPUSettings` in `ioreg` says so.

**About power limit, thermal limit and boost ceiling:** the firmware cannot
report them. The kext can only save them when a tool has set them since boot or
the last wake. When their previous value is unknown, the kext leaves them alone.
`ApplyUnsaveable` = `true` changes them anyway; they then stay at the Low Power
Mode value until a tool sets them again, the next sleep or a restart. Only turn
it on if a tool re-applies your settings when Low Power Mode turns off.

### Behaviour

| Key | Default | Meaning |
|---|---|---|
| `WakeDelaySeconds` | `6` | Re-apply this long after wake, after tools restore their own settings |
| `Enforce` | `false` | Check every setting periodically and re-apply it if a tool changed it. The changed value becomes the one restored later |
| `EnforceIntervalSeconds` | `10` | How often `Enforce` checks |
| `XCPMVersion` | `2` | Version reported to `powerd` (change only if a future macOS asks for another) |
| `Verbose` | `false` | Log more detail |

## Working with other tools

Apps that set CPU power settings (EPP, boost, power limits) will overwrite the
Low Power Mode values when they apply their own settings, for example at login
or after wake. Either:

- make the tool hold its settings while Low Power Mode is on, and re-apply them
  a couple of seconds after it turns off. A tool can detect this Low Power Mode
  as: notify key `com.apple.system.lowpowermode` is 1 **and** `/dev/xcpm` exists;
- or turn on `Enforce`.

Do not set `MinClockMHz`/`MaxClockMHz` if another tool manages the CPPC clock
range (for example an idle clock limit); the two would overwrite each other.

## Checking it

Turn Low Power Mode on, then:

```bash
ioreg -rc AMDRyzenLPMEnabler -d 1 -w0
```

`CPUSettings` shows for each setting whether it is enabled, the value saved from
before, the Low Power Mode value and a note (applied, restored, or skipped and
why). `Charger` shows the charger state the kext sees, and `ChargerResends` how
many times it sent a limit again after a charger change.

To check that macOS accepted Low Power Mode:

```bash
ls -l /dev/xcpm
log show --last 10m --predicate 'process == "powerd" AND eventMessage CONTAINS "PMH"'
```

`powerd` should log `PMH: State is now ON`. The kext logs its changes too, but
macOS does not keep kext messages on every system, so rely on `ioreg`.

## How it talks to the CPU

AMDRyzenCPUPowerManagement user client, opened from the kernel task:

| Setting | Read | Write |
|---|---|---|
| EPP | 23 | 25 |
| Core Performance Boost | 11 | 12 |
| CC6 idle | 34 | 61 |
| Legacy P-state limit | 13, 18 | 14, 19 |
| Power limit | 36 (last value set) | 41 |
| Thermal limit | 45 (last value set) | 46 |
| Boost ceiling | 62 (last value set) | 67 |
| CPPC min/max | 68 | 69 |

Capabilities (62) and CPU flags (26) decide which settings are used.

## Build

```bash
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK
make zip VERSION=$(cat VERSION)
```

GitHub Actions builds it on every push (`.github/workflows/build.yml`).

## License and credits

BSD 3-Clause, see [LICENSE](LICENSE). Credits are in [CREDITS.md](CREDITS.md).
