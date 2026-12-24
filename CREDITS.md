# Credits

AMDRyzenLPMEnabler is written by **brkbrlz16** and released under the BSD
3-Clause License (see [LICENSE](LICENSE)). It builds on, works with, or learned
from, the work below. None of these people or projects endorse it.

## Used to build the kext

| Project | Used for | License |
|---|---|---|
| [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) by Acidanthera (its own credits: Roman Peshkov, cjiang, ocbuild) | Apple kernel headers and the `libkmod` link library | Apple Public Source License 2.0 |

The build downloads it; it is not included in this repository.

## Works with

- **[AMDRyzenCPUPowerManagement](https://github.com/DrogaBox/ryzenstatus-utils)**
  by DrogaBox, based on trulyspinach's
  [SMCAMDProcessor](https://github.com/trulyspinach/SMCAMDProcessor) (BSD
  3-Clause). Every CPU setting goes through this kext's user-client interface,
  as documented in its source. It is not included here: install it from
  DrogaBox's releases.

## References (knowledge, no code copied)

- **[RyzenStatus](https://github.com/DrogaBox/ryzenstatus-utils)** by DrogaBox
  (GPL-3.0): the order the CPU settings are applied in, and how a clock in MHz
  maps to a CPPC performance value. No RyzenStatus code is used.
- **Apple's `powerd`**: the two `/dev/xcpm` commands it sends for Low Power Mode
  were worked out from its log messages and its binary. No Apple code is
  included.

## Development

Developed by brkbrlz16, with **Claude** (Anthropic) as AI contributor for code,
analysis and documentation. All testing on real hardware by brkbrlz16.

## Trademarks

AMD and Ryzen are trademarks of Advanced Micro Devices, Inc. Apple, Mac and
macOS are trademarks of Apple Inc. RyzenStatus is a trademark of its maintainer.
This project is not affiliated with or endorsed by AMD, Apple, DrogaBox or
RyzenStatus.
