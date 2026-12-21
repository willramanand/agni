# Compiler C++ style

> Status — superseded. Reviewed at `b85a76874`.

All first-party host C++ libraries, tools, tests, and fuzz harnesses now follow
[Agni C++ Engineering Standard 1.1](../../STYLE_GUIDE.md), enforced from the
repository root by [.clang-format](../../.clang-format),
[.clang-tidy](../../.clang-tidy), `scripts/check_host_standard.py`, and
`scripts/check_cpp.py`. Vendor code, C test fixtures (`tests/bind_c/`,
`tests/fuzz/bind_c/`), generated tables, and runtime C sources retain separate
ownership and build rules.

## Run the gates

Start with a configured Ninja build with `BUILD_TESTING=ON`. Use the matching
configuration for a multi-config build. For example, in a Release build run

```sh
cmake --build build --config Release --target host-standard
cmake --build build --config Release --target quality
```

`host-standard` runs positive and negative fixtures in
`tests/test_host_standard.py`, verifies zero nested `.clang-format`/`.clang-tidy`
overrides under `src/` or `tests/`, validates target compiler flags, file roles,
header isolation, formatting stability, and all 290 enabled `clang-tidy` checks
across the complete first-party host C++ inventory, and executes the host
profile test binaries. `quality` runs `host-standard` together with root
`scripts/check_cpp.py` formatting and compilation-database verification.

## Toolchain pins

Use matching releases of `clang++`, `clang-format`, and `clang-tidy` matching
[the host manifest](../../cmake/HostToolchains.json). The configured
`AGNI_LLVM_VERSION` must match all three exactly. Windows development uses
23.1.1, compiler quality CI uses the checksum-pinned Linux 23.1.6 archive, and
the checker also accepts the Linux 23.1.7 and 23.1.8 configurations.
