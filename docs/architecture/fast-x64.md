# Fast x64 emission

> Status — implemented. Reviewed at `79c559ca0`.

The `agni_fast_x64` library emits COFF for Windows x64 and ELF64 for Linux x64.
Its [driver API](../../src/backend/x64/EmitX64.hpp) accepts one code generation
unit (CGU) at a time. The driver chooses the backend, manages cache entries
and invokes LLVM when required. The fast emitter links to `crux_frontend`
for typed lowering. It has no LLVM or linker dependency.

## Driver contract

Call `FastX64Eligible` before starting work. A negative result sends the unit
straight to LLVM. Eligible units still need to pass the instruction and ABI
checks while lowering. `EmitCguFastX64` returns owned bytes on success and
a fallback reason on rejection. Allocation failure propagates. The driver
keeps successful units and retries only the rejected ones with LLVM.

[The sink](../../src/backend/x64/Sink.hpp) owns one unit's records. IR types
belong to the enclosing emission call. Per-function indices and symbolic
references stay valid across vector reallocations. [The encoder](../../src/backend/x64/Function.hpp)
borrows that state, assigns stack slots and returns code, relocations and
source line entries. [The ABI planner](../../src/backend/x64/Abi.cpp) assigns
the same signature at the call site and the callee. See the
[variadic call rules](fast-sysv-variadics.md).

[The object model](../../src/backend/x64/Object.hpp) preserves section and
symbol order. The [COFF](../../src/backend/x64/Coff.cpp) and
[ELF](../../src/backend/x64/Elf.cpp) writers resolve relocations and emit
the target's unwind records. The sink associates Windows function sections
with their unwind entries. See [section groups and retention](fast-x64-comdat.md).

## Verification

Build `agni-fast-x64-tests` and run `ctest -R '^fast-x64-contract$'` in the
build directory. This exercises both object formats on either host. The
[fixture suite](../../tests/backend/x64/BackendTests.cpp) checks complete
object fingerprints against the pre-split emitter at `4b9cc393a`, including
large section tables and debug records. A mismatch calls for inspecting
the changed bytes before updating any expectation.

The `hash` test independently decodes object structures. The Phase 5A and
6A tests in `tests/test_compiler.py` compare programs with LLVM and check
mixed-backend counts, incremental reuse, atomics, wide integers and line
tables. `c-variadic-twins`, `l5-0-comdat` and `l9-3-backend-matrix` exercise
the C calling convention, section retention and runtime checks.
