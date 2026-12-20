# LLVM emission and ownership

> Status — implemented. Reviewed at `c81977860`.

`agni_llvm` compiles modules to native objects or ThinLTO bitcode. It links the
front end and the independent `agni_lowering` library. The application, backend and
focused LLVM tests use the vendored C headers privately. `GetLlvmApi()` resolves
the selected LLVM library on demand through the table in
`src/backend/llvm/llvm_api.inc`. The native linker and fast x64 emitter have no
dependency on this archive.

## Entry points

| Header under `src/backend/llvm/` | Contract |
| --- | --- |
| `targets.h` | Register targets and fuzzer coverage before workers start. Resolve native CPU settings only on a request that needs them. |
| `lower.h` | `LowerToLlvm` lowers one code generation unit in the supplied context. The caller owns the returned module. |
| `sink_check.h` | Compare simplified text and a clone of the built module. Preserve the original module and the established mismatch diagnostic. |
| `optimization.h` | `SelectOptRecipe` chooses optimization level, tuning flags and pre-link pipeline. The cache and emitter share the O1 override validation in `platform/o1_pipeline.h`. |
| `emit.h` | `EmitObject` borrows and transforms the module. Error results contain no object. `WarmLlvmParallelEmit` primes process-wide state before concurrent emission. |

The file driver chooses the backend and reports compiler diagnostics. It passes
the pool policy from `driver/llvm_session.h` to emission. The driver registers
daemon eviction and observes resident machine hits. The backend owns the pool
and retains no request callback. A failed pass prevents reuse of its target
machine. Pass-builder options are keyed separately by the four tuning flags.
The native linker owns ThinLTO job and cache arguments in `link/thin_lto.h`.

## Handle lifetimes

- `LlvmModule` disposes its module before the context. `SinkResources` owns
  the module, instruction builders and debug builder during construction.
  Constructor failure releases every acquired handle. `TakeModule` finalizes
  debug information and transfers the module to its caller.
- `LlvmBuffer` retains the input during the borrowing IR parser call. The
  legacy parser in `sink_check.cc` consumes its buffer even on failure.
- LLVM result messages and pass errors use different deallocators.
  `TakeLlvmMessage` and `TakePassError` perform the matching conversion and
  release in `ownership.h`.

## Focused checks

Run `ctest --test-dir <build> -C Release -R "^llvm-" --output-on-failure`
after building the LLVM tests. `llvm-ownership` and `llvm-sink-resources`
check cleanup, partial construction and transfer. `llvm-emission` compares
objects across cold, warm and evicted machines, exercises optimization and
ThinLTO choices, and checks recovery from a failed pass. `llvm-sink` compares
the two lowering sinks. `llvm-smoke` also invokes the native linker and runs
the generated program.
