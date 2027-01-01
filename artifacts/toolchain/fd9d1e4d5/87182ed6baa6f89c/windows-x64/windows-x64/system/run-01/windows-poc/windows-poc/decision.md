# Windows GNU/UCRT Viability Decision (windows-x64-gnu)

**Decision: BLOCKED**

| Gate | ID | Status |
|---|---|---|
| Host launch & PE imports | P07-01 | `passed` |
| C reference EXE + DLL link | P07-02 | `blocked` |
| Win64 LLP64 ABI & runtime probes | P07-03 | `blocked` |
| Vendor feasibility matrix | P07-04 | `blocked` |

## Blockers / Missing Prerequisites

- [link] MinGW-w64/UCRT --sysroot not supplied
- [abi] MinGW-w64/UCRT --sysroot not supplied
- [vendor:argon2] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:aws-lc] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:blake3] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:c-ares] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:llhttp] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:lz4] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:nghttp2] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:ngtcp2] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:sqlite] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:zlib-ng] blocked: MinGW-w64/UCRT --sysroot not supplied
- [vendor:zstd] blocked: MinGW-w64/UCRT --sysroot not supplied

## Host VC Runtime Imports Observed

- `agni`: MSVCP140.dll, VCRUNTIME140.dll, VCRUNTIME140_1.dll
