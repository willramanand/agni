# Baseline Compatibility Report (windows-x64)

- Generated: `2027-01-01T07:56:39.190717+00:00`
- Mode: `provisioned`
- Host: `windows-x64` (Windows 11, Python 3.13.14)
- Git HEAD: `ba4c953daa42ac5f0b57192f4686c7f61585be10` (dirty: `True`)
- LLVM release pin (from HostToolchains.json): `23.1.6`
- LLVM local pin (from HostToolchains.json): `23.1.1`
- Inspected binaries: `1`
- Vendored C providers: `11` (12 static archives)

## Classification Summary

| Class | Count |
|---|---|
| `os-baseline` | 16 |
| `private-bundled` | 18 |
| `forbidden-ambient` | 4 |
| `project-optional` | 0 |

## Forbidden / Ambient Findings

- agni.exe: forbidden/ambient PE import `MSVCP140.dll` (VC++ redistributable runtime import not guaranteed on clean Windows)
- agni.exe: forbidden/ambient PE import `WINHTTP.dll` (undeclared Windows DLL dependency outside OS allowlist)
- agni.exe: forbidden/ambient PE import `VCRUNTIME140.dll` (VC++ redistributable runtime import not guaranteed on clean Windows)
- agni.exe: forbidden/ambient PE import `VCRUNTIME140_1.dll` (VC++ redistributable runtime import not guaranteed on clean Windows)

## Reference Notes

- Profile disposition: `legacy-externally-managed` (experimental: `False`)
- Triple: `x86_64-pc-windows-msvc` / linkFlavor: `coff-msvc`
- Archive pattern: `agni-{version}-windows-x64.zip`
