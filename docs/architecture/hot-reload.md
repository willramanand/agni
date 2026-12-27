# Development Hot Reload Architecture

> Status — proposed. Reviewed at `3d136175d`.

Design proposal for Kiln / Vortex (SEQ 39 / SEQ 40), building on existing `--lib reloadable`, `std::dylib::reload`, and `ReloadSafe` (`E0864`).

## 1. Goal & Scope

Enable sub-2-second live code reload of Agni packages in development builds while keeping world state, players, and window intact.

- **Unit of reload:** Package (one reloadable package builds to one dev-only dynamic library). A game can start immediately with an existing gameplay/kit package (e.g., `combat`, `creatures`, `powers`) without splitting monolithic game roots up front.
- **Development builds only:** Shipped `--release` executables and libraries contain **zero** reload loader code, zero reload exports, and zero reload metadata tables.
- **Explicit non-goals:** Live data-layout migration on player machines, shipping hot reload in production builds, or replacing WebAssembly mod sandboxing.

## 2. What Already Exists in Agni (Baseline)

Agni already ships the core dev-only reload transport and compile-time safety marker:

| Capability | Existing Implementation |
| --- | --- |
| Dev-only reloadable library target | `--lib reloadable` / `[lib] kind = "reloadable"` (rejected under `--release` with `E0005` / `PKG0001`). |
| Unique debug symbols per reload | Per-build PDB nonce (`<stem>-<pid>-<seq>.pdb`) + atomic `<output>.reload` stamp ([LinkPublication.cpp](../../src/driver/LinkPublication.cpp)). |
| Shadow staging & Windows lock avoidance | [stdlib/std/dylib/reload.agni](../../stdlib/std/dylib/reload.agni) copies each generation into owner-only `.agni/hot/<pid>-<nonce>/`, binds host allocator/stdout/panic hooks (`agni_rt_bind_host`), and keeps retired DLLs mapped. |
| Explicit tick-boundary swap | `Reloadable<Api>::poll()` swaps only when the host calls it (e.g., between simulation ticks). |
| Compile-time code-pointer rejection | Structural `ReloadSafe` marker trait (`E0864`) enforced on `reload::info<Api, S: ReloadSafe>()` and stdlib containers (`ArrayList`, `Map`, `Deque`, `Store`, `Unique`, etc.) — statically rejects function pointers, closures, and interface objects in persisted state. |
| Working end-to-end sample | [examples/hot_reload/README.md](../../examples/hot_reload/README.md) (`host.agni` + `guest.agni`). |

## 3. Gaps Required by Kiln (SEQ 39 & SEQ 40)

To turn the baseline into a production-grade game development loop, six concrete additions are needed:

1. **`--opt-level=1` reloadable builds:** Currently `--lib reloadable` rejects `--release`, and dev builds default to `O0` (too slow for voxel/lighting loops). Allow `--lib reloadable --opt-level=1` (dev profile with O1 optimization, still rejecting shipped `--release` unless dev-only reload profile is explicitly active; zero loader/exports in shipped binaries).
2. **Compiler-emitted ABI & layout descriptor table (`reload_manifest_v2`):** Replace the opaque 128-bit `LayoutId` hash mismatch (`"state layout changed without migration"`) with a structured read-only descriptor table emitted in `.rdata` / `.rodata` by the compiler for `--lib reloadable`, covering:
   - Every exported function signature (name, ABI, parameter types, return type).
   - Every border-crossing struct/enum type: size, alignment, field names, field byte offsets, field type identities, and enum variant names + discriminant values.
   - Destructor presence & drop-glue structural fingerprint for each border type (detecting added/removed/changed `Drop` semantics).
   - Guest `static` variables: symbol name, type layout, size, and whether marked `@reload::persist`.
   - On any mismatch before swap, `Reloadable::poll()` refuses the swap, keeps the old generation running, and formats an exact diagnostic naming **`Type.field`** (or `Enum::Variant`, `fn name`, `drop Type`, `static name`) and old vs. new values.
3. **Border-crossing code-pointer audit (compile-time + load-time):**
   - Compile-time (`ReloadSafe` / `E0864`): every state type crossing the reload boundary (and every `@reload::persist` static) must satisfy `ReloadSafe`. Diagnostics name the exact offending **`Type.field`** chain (e.g., `WorldState.hooks -> EventBus.on_tick: fn(...)` or `Entity.ai: own AiBehavior`), refusing raw fn pointers, closures, and interface objects in persisted state.
   - Host/guest API table check: verify no `Api` function accepts or returns non-`ReloadSafe` lasting state handles without explicit opt-in, and emit a load-time refusal naming `Api.method` / `Type.field` if a mismatched guest DLL attempts to smuggle one across.
4. **Honest retired-image accounting (no silent stale execution):**
   - Keeping retired DLLs mapped prevents use-after-unmap crashes for stack frames or diagnostic symbolization, **never** to silently keep running old behavior.
   - `Reloadable::poll()` tracks an active-call epoch counter (`AtomicU64`) around guest entry points and reports `ReloadOutcome::swapped` only once the active-call count for the previous generation is `0` (all guest calls drained).
   - If any worker thread is still executing inside the guest when `poll()` is called, `poll()` either waits up to a host-configured drain timeout (`poll_with_timeout(dur)`) or refuses with `ReloadOutcome::refused { reason: "N worker calls still active in generation G" }` — never swapping mid-call.
   - If any host-registered callback or retained symbol could still reach a retired generation, `Reloadable` reports it explicitly (`retired_reachable: bool` / warning diagnostic) rather than silently running old code.
5. **`@reload::persist` statics (good-to-have):**
   - Ordinary guest statics re-initialize cleanly in the new DLL generation.
   - Statics annotated `@reload::persist` must satisfy `ReloadSafe`; their descriptor entry records `(symbol, size, align, layout_fingerprint, address)`. On swap, if the fingerprint matches, the loader copies bytes from the old DLL's static into the new DLL's static before exposing the new generation (and refuses naming `static module::NAME` if the type or layout changed).
6. **Panic file:line & compile-error isolation:**
   - Already guaranteed by atomic `.reload` stamp publication (a failed compile never updates `.reload` or the published DLL, leaving the running game untouched) and unique per-generation PDB / DWARF debug info so panics in reloaded code resolve directly to the new source file and line.
   - Verify panic symbolization on Windows (`SymbolizeLog`) resolves frames inside `.agni/hot/<pid>-<nonce>/gen-N.dll` via its sibling unique PDB.

## 4. Contract the Game Code Keeps

1. **State separated from logic:** Persistent world/entity/render state lives in `ReloadSafe` structs owned by the host (or passed as `&mut State` into guest tick functions).
2. **Handles instead of stored code pointers:** Lasting state stores integer/enum handles or dispatch indices rather than function pointers, closures, or trait objects (`ReloadSafe` enforces this at compile time with `E0864`).
3. **Explicit swap point:** Host calls `rel.poll()` (or `rel.poll_with_timeout(...)`) at a known quiescence point between ticks after draining or pausing worker jobs that touch the guest package.
4. **Dev-only gating:** Host gates `std::dylib::reload` behind `@target::profile("dev")` (or a dev Cargo-style feature) and links the same package statically in `--release` builds, guaranteeing zero loader code and zero reload exports in shipped binaries.

## 5. Compiler & Runtime Architecture

```
  [Edit guest/*.agni]
         │
         ▼
  agni build --lib reloadable --opt-level=1 --dev-shared-deps
    ├── Fast incremental check (pkg_snapshot + fn_reuse)   < 0.5 s
    ├── Lower + O1 codegen (only edited CGU)               < 0.8 s
    ├── Emit `.agni_reload_manifest` section (ABI/layout/drop/static table)
    ├── Link guest.dll + guest-<nonce>.pdb against dev-deps.lib   < 0.4 s
    └── Atomic publish guest.dll + guest.dll.reload stamp
         │
         ▼  (Host tick boundary: rel.poll())
  std::dylib::reload::Reloadable<Api>
    ├── Check stamp -> shadow-copy to .agni/hot/<pid>-<nonce>/gen-N.dll
    ├── Drain / verify active-call epoch == 0 (or refuse with active count)
    ├── LoadLibrary / dlopen + agni_rt_bind_host
    ├── Diff old vs new `reload_manifest_v2` (API, structs, enums, drop, statics)
    │     └── Any diff -> refuse naming `Type.field` / `Enum::Variant` / `fn`
    ├── Copy `@reload::persist` statics (verified fingerprint match)
    └── Atomic swap `current` table; retire old image safely
```

## 6. Relationship to Step A (`--opt-level=1 < 15 s`)

Step A is the direct foundation for Step B:
- Fast `pkg_snapshot` + `fn_reuse` + O1 `--dev-shared-deps` (with `@codegen::inline` and generics preserved across the DLL border) makes rebuilding a single reloadable kit/gameplay package take **~1–2 s** at `--opt-level=1` instead of re-linking 40 engine packages.
- Without Step A, rebuilding the guest DLL at O1 would miss the 2 s reload target.

## 7. Phased Implementation Plan (After Kiln Sign-Off)

- **Phase 1 — O1 reloadable + Windows hot-PDB symbolization:** Lift `--lib reloadable` to allow `--opt-level=1` in dev/custom profiles (keep `--release` rejected), verify `dev-deps` linking into reloadable DLLs, and verify panic file:line resolution from `.agni/hot/` shadow DLLs.
- **Phase 2 — `reload_manifest_v2` & field-level diffing:** Emit compiler descriptor table for API signatures, border types (fields/offsets/sizes/aligns), enum discriminants, drop fingerprints, and statics; wire field-level refusal diagnostics (`Type.field`) into `std::dylib::reload`.
- **Phase 3 — Epoch drain guard + `ReloadSafe` path diagnostics:** Add scoped call-guard / active-worker drain check (`poll_with_timeout`) and enhance `E0864` messages to print full `Outer.mid.leaf` field chains.
- **Phase 4 — `@reload::persist` statics + multi-package watcher integration:** Support `@reload::persist` static preservation across swaps and optional `agni build --watch --lib reloadable`.

## 8. Open Questions for Kiln Before Implementation

1. Is starting with one existing kit package (e.g., `combat` or `powers`) behind a `reflect c struct` API table + `&mut State` sufficient for Phase 1–2 validation?
2. For worker-thread drain at the swap point, do you prefer `poll_with_timeout(Duration)` (blocks up to a short budget, then refuses) or non-blocking `poll()` that immediately refuses when any worker is in flight?
3. Are `@reload::persist` statics needed in Phase 1, or is Phase 4 (after O1 reload + field-level diffing) fine?
