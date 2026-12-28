# Development Hot Reload Architecture

> Status — proposed. Reviewed at `3f014b299`.

Design proposal for Kiln / Vortex (SEQ 39, SEQ 40, SEQ 43), building on existing `--lib reloadable`, `std::dylib::reload`, and `ReloadSafe` (`E0864`).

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

## 3. Gaps Required by Kiln (SEQ 39, SEQ 40 & SEQ 43)

To turn the baseline into a production-grade game development loop, the following additions are specified:

1. **`--opt-level=1` reloadable builds (Phase 1):** Currently `--lib reloadable` rejects `--release`, and dev builds default to `O0` (too slow for voxel/lighting loops). Allow `--lib reloadable --opt-level=1` (dev profile with O1 optimization, still rejecting shipped `--release`; zero loader/exports in shipped binaries).
2. **Compiler-emitted ABI, layout, constant, and shared-deps descriptor table (`reload_manifest_v2`, Phase 2):** Replace the opaque 128-bit `LayoutId` hash mismatch (`"state layout changed without migration"`) with a structured read-only descriptor table emitted in `.rdata` / `.rodata` by the compiler for `--lib reloadable`, covering:
   - **`dev_deps_key: [u8; 32]` & sharded `dev-deps` DLLs (SEQ 43 #3 & SEQ 46 Q1):** Exact `dev-deps` DLL bundle identity that the guest was linked against. Both host and reloadable guest **must** bind to the exact same `dev-deps` bundle so `std` and engine packages (`interners`, `pools`, `caches`, job system, allocator) exist as a single process-wide static instance. When total DLL exports exceed Windows PE/COFF's 60,000-export per-DLL cap, Agni shards eligible candidates into multiple DLLs (`dev-deps-<key>-s0.dll`, `dev-deps-<key>-s1.dll`, ..., each ≤ 60,000 exports, keeping DATA-coupled objects in the same shard and pre-generating `.lib` import libs via `lld-link /LIB /DEF:` so cross-shard calls resolve cleanly) and **exports every eligible symbol** across the shards. Because exports are never filtered to `exeUndefs` in sharded mode, `dev_deps_key` stays stable even when an edit in a reloaded guest starts calling a previously uncalled `std` or engine function. If a guest DLL was built against a different `dev-deps` key (or static `std`/engine copies), `poll()` refuses the swap immediately and names both expected and actual `dev-deps` keys (and if an indivisible component forces referenced-only exports and a guest edit calls an unexported symbol, the link/refusal names the missing symbol).
   - **Exported function signatures:** Name, ABI, parameter types, and return type.
   - **Border-crossing struct/enum types:** Size, alignment, field names, field byte offsets, field type identities, and enum variant names + discriminant values.
   - **Public `const` / compile-time values (SEQ 43 #2):** Every exported `pub const` name, type, and serialized evaluated byte value. If a `const` built into the host changes in a reloaded guest, `poll()` refuses the swap and names `const module::NAME` (old vs. new value) rather than letting host and guest silently disagree.
   - **Destructor presence & drop-glue structural fingerprint:** Detects added, removed, or changed `Drop` semantics on every border type.
   - **Guest `static` variables:** Symbol name, type layout, size, and whether marked `@reload::persist`.
   - On any mismatch before swap, `Reloadable::poll()` refuses the swap, keeps the old generation running, and formats an exact diagnostic naming **`Type.field`** (or `Enum::Variant`, `const module::NAME`, `fn name`, `drop Type`, `static name`, or `dev-deps key`) and old vs. new values.
3. **Other packages directly importing the reloaded package (SEQ 43 #1):**
   - **Phases 1–3 (enforced refusal — option `c`):** If the host or any non-reloaded package directly imports a `kind = "reloadable"` package (which would allow direct calls, external generic instantiations, or Step 3 cross-border `@codegen::inline` copies to remain stuck on old code in the host), the build **refuses with a hard compile error** naming the offending `import` site and package (never a warning or silent stale copy).
   - **Phase 4 / daily multi-package workflow (compiler-generated dispatch — option `b`, with subgraph fallback `a`):** For ~30 kit packages used via ordinary imports without hand-written `Api` tables, packages listed in `[dev.reload] packages = [...]` will compile with:
     1. Cross-border inlining (`@codegen::inline`) and external generic instantiation across the reload border suppressed in reloadable dev builds (generic calls instantiated inside the reloadable package or dispatched via its table, or refused when unmonomorphizable across the border).
     2. Direct calls across the reload border routed through a compiler-generated indirect dispatch table swapped atomically by `Reloadable::poll()`.
     3. When a caller package holds non-indirectable dependencies on a reloadable package (e.g., compile-time generic specialization), the driver either reloads the connected caller subgraph together (option `a`) or names the exact symbol forcing subgraph reload.
4. **Border-crossing code-pointer audit (compile-time + load-time):**
   - Compile-time (`ReloadSafe` / `E0864`): every state type crossing the reload boundary (and every `@reload::persist` static) must satisfy `ReloadSafe`. Diagnostics name the exact offending **`Type.field`** chain (e.g., `WorldState.hooks -> EventBus.on_tick: fn(...)` or `Entity.ai: own AiBehavior`), refusing raw fn pointers, closures, and interface objects in persisted state.
   - Host/guest API table check: verify no `Api` function accepts or returns non-`ReloadSafe` lasting state handles without explicit opt-in, and emit a load-time refusal naming `Api.method` / `Type.field` if a mismatched guest DLL attempts to smuggle one across.
5. **Non-blocking tick-boundary drain, panic safety, and queued job tokens (SEQ 43 #5, #6 & Q2):**
   - **Non-blocking `poll()` is primary:** `Reloadable::poll()` checks the generation's `AtomicU64` active-call counter and immediately refuses with `ReloadOutcome::busy { active_calls: N, generation: G }` when `N > 0`, so the host simply retries on the next tick. `poll_with_timeout(Duration)` is optional.
   - **Panic-safe call guard (SEQ 43 #5):** Every guest entry point enters through an RAII/defer `CallGuard` whose `Drop` unconditionally decrements the generation's active-call counter on both normal return and panic unwind — a panic inside guest code can never leak the counter or deadlock future swaps.
   - **Queued background jobs counted as active (SEQ 43 #6):** Any closure or task submitted to the job system during a guest call must acquire a generation `EpochToken` (incrementing the active-call counter at **enqueue** time and decrementing via `Drop` only when the job finishes or is cancelled). A queued job that has not started yet keeps `active_calls > 0` and blocks `poll()` until drained.
   - **Honest retired-image accounting:** If any host-registered callback or retained symbol could still reach a retired generation, `Reloadable` reports it explicitly (`retired_reachable: bool` / warning diagnostic) rather than silently running old code.
6. **Retired-image constant data permanence & memory budget (SEQ 43 #4):**
   - **Guarantee:** Retired DLL generations are **never unmapped** for the lifetime of the development process. Any `StringView` or `Slice<u8>` in host state pointing to string literals or constant `.rdata`/`.rodata` tables in an earlier generation remains valid indefinitely without use-after-unmap.
   - **Memory budget (~200 reloads):** A typical reloaded kit DLL is `0.5–3 MiB` of code + `.rdata` (PDBs are only read by the debugger or on panic symbolization, not pinned in working set). Retaining 200 retired generations uses **`~100–600 MiB`** of virtual address space on a 64-bit dev host, with untouched old `.text` pages eligible to page out under OS memory pressure while only referenced `.rdata` pages remain resident.
7. **`@reload::persist` statics (Phase 4):**
   - Ordinary guest statics re-initialize cleanly in the new DLL generation.
   - Statics annotated `@reload::persist` must satisfy `ReloadSafe`; their manifest entry records `(symbol, size, align, layout_fingerprint, address)`. On swap, if the fingerprint matches, the loader copies bytes from the old DLL's static into the new DLL's static before exposing the new generation (and refuses naming `static module::NAME` if the type or layout changed).
8. **Panic file:line & compile-error isolation (Phase 1):**
   - Already guaranteed by atomic `.reload` stamp publication (a failed compile never updates `.reload` or the published DLL, leaving the running game untouched) and unique per-generation PDB / DWARF debug info so panics in reloaded code resolve directly to the new source file and line.
   - Phase 1 verifies Windows panic symbolization (`SymbolizeLog`) resolves frames inside `.agni/hot/<pid>-<nonce>/gen-N.dll` via its sibling unique PDB.

## 4. Contract the Game Code Keeps

1. **State separated from logic:** Persistent world/entity/render state lives in `ReloadSafe` structs owned by the host (or passed as `&mut State` into guest tick functions).
2. **Handles instead of stored code pointers:** Lasting state stores integer/enum handles or dispatch indices rather than function pointers, closures, or trait objects (`ReloadSafe` enforces this at compile time with `E0864`).
3. **Explicit swap point & job tokens:** Host drains workers between ticks, wraps guest-originated jobs in `EpochToken`, and calls non-blocking `rel.poll()` (retrying next tick on `ReloadOutcome::busy`).
4. **Shared dev-deps binding:** Host and reloadable guest build with matching `--dev-shared-deps` configuration so engine/std statics stay single-instance.
5. **Dev-only gating:** Host gates `std::dylib::reload` behind `@target::profile("dev")` (or a dev feature) and links the same package statically in `--release` builds, guaranteeing zero loader code and zero reload exports in shipped binaries.

## 5. Compiler & Runtime Architecture (Latency Numbers Are Targets, Not Yet Measured)

> **Note:** The timings below are **design targets** (not yet measured). Phase 1 concludes by measuring actual wall times on a Kiln kit package.

```
  [Edit guest/*.agni]
         │
         ▼
  agni build --lib reloadable --opt-level=1 --dev-shared-deps
    ├── Fast incremental check (pkg_snapshot + fn_reuse)            target < 0.5 s
    ├── Lower + O1 codegen (only edited CGU)                        target < 0.8 s
    ├── Emit `.agni_reload_manifest` section (dev_deps_key, API,
    │   types, consts, drop, statics)
    ├── Link guest.dll + guest-<nonce>.pdb against dev-deps.lib     target < 0.4 s
    └── Atomic publish guest.dll + guest.dll.reload stamp
         │
         ▼  (Host tick boundary: rel.poll())
  std::dylib::reload::Reloadable<Api>
    ├── Check stamp -> shadow-copy to .agni/hot/<pid>-<nonce>/gen-N.dll
    ├── Verify active-call epoch == 0 (incl. queued EpochTokens; else return busy{N})
    ├── LoadLibrary / dlopen + agni_rt_bind_host
    ├── Diff old vs new `reload_manifest_v2` (dev_deps_key, API, types, consts, drop, statics)
    │     └── Any diff -> refuse naming `Type.field` / `Enum::Variant` / `const` / `fn` / `dev-deps`
    ├── Copy `@reload::persist` statics (verified fingerprint match)
    └── Atomic swap `current` table; retire old image permanently mapped
```

## 6. Relationship to Step A (`--opt-level=1 < 15 s`)

Step A is the direct foundation for Step B:
- Fast `pkg_snapshot` + `fn_reuse` + O1 `--dev-shared-deps` (with shared engine/std DLL reuse) makes rebuilding a single reloadable kit/gameplay package target **~1–2 s** at `--opt-level=1` instead of re-linking 40 engine packages.
- Without Step A, rebuilding the guest DLL at O1 would miss the 2 s reload target.

## 7. Phased Implementation Plan

- **Phase 1 (approved by Kiln after SEQ 44 #1) — O1 reloadable + Windows hot-PDB symbolization:** Lift `--lib reloadable` to allow `--opt-level=1` in dev/custom profiles (keep `--release` rejected), wire `dev-deps` linking into reloadable DLLs, verify panic file:line resolution from `.agni/hot/` shadow DLLs, and benchmark actual reload wall time on a Kiln kit package.
- **Phase 2 (pending Kiln sign-off on §3.2–3.3) — `reload_manifest_v2`, field-level diffing, direct-import refusal, `const` & `dev-deps` key checks:** Emit compiler descriptor table for `dev_deps_key`, API signatures, border types (fields/offsets/sizes/aligns), enum discriminants, `pub const` values, drop fingerprints, and statics; enforce hard compile refusal (option `c`) when a non-reloaded package directly imports a `reloadable` package; wire field-level refusal diagnostics (`Type.field`, `const module::NAME`, `dev-deps key`) into `std::dylib::reload`.
- **Phase 3 — Non-blocking epoch drain guard, panic-safe `CallGuard`, `EpochToken` for queued jobs & `ReloadSafe` path diagnostics:** Add RAII `CallGuard`, `EpochToken` for background job closures, non-blocking `poll()` returning `busy { active_calls }`, optional `poll_with_timeout`, and full `Outer.mid.leaf` `E0864` chains.
- **Phase 4 — `@reload::persist` statics + compiler-generated multi-package reload border (option `b`/`a`):** Support `@reload::persist` static preservation across swaps, compiler-generated indirect dispatch tables for `[dev.reload]` kit packages without hand-written `Api` structs, and optional `agni build --watch --lib reloadable`.
