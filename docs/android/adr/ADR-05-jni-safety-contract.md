# ADR-05: Typed JNI Safety Contract and Binding Generation

- **Status**: Accepted
- **Date**: 2027-01-01
- **Requirements**: `A4-01..A4-08`, `B09`, `B10`
- **Owners**: `@a4-jni-kotlin`, `@qa-reviewer`

## Context

Hand-written JNI glue is notoriously error-prone: mismatched JVM descriptors, static vs. instance receiver confusion (`jclass` vs `jobject` on Kotlin `object` methods), R8 shrinking removing reflectively bound methods, Modified UTF-8 corrupting supplementary Unicode or embedded NUL bytes, raw native pointers passed as `Long` causing use-after-free, retained local references exhausting CheckJNI tables, and uncaught pending exceptions crashing ART.

## Decision

1. **Deterministic Typed Binding Generator (`tools/android/bindgen/agni_bindgen.py`)**:
   - Consumes a versioned JSON descriptor (`schema: 1`) and validates every bound export against the compiler-generated C header using a **structured C declaration parser** (regex scraping is prohibited).
   - Rejects signature drift, unsupported generics, object graphs, variadic functions, mutable aliased pointers, mixed static/instance overloads, and unknown-lifetime callbacks before packaging (`A4-08`).
   - Emits deterministic LF-normalized outputs (zero timestamps):
     - Typed Kotlin facade (`internal object` with `AgniStatus`/`AgniResult<T>`). `methods[].is_static` defaults to `false` (`(JNIEnv*, jobject, ...)`); setting `is_static: true` explicitly emits `@JvmStatic` and `(JNIEnv*, jclass, ...)`.
     - C JNI adapter using `JNINativeMethod` + `JNI_OnLoad` `RegisterNatives` (fast, zero I/O, local-ref cleanup, error checks).
     - Linker version script exporting **only** `JNI_OnLoad` (plus `JNI_OnUnload` only when explicitly requested).
     - Method-specific R8/ProGuard keep rules preserving exact registered native signatures after shrinking (`A4-01`).
     - Deterministic binding manifest JSON with SHA-256 hashes of all inputs and outputs.
2. **Hardened C Bridge Runtime (`runtime/jni/`)**:
   - **UTF-16 <-> Validated UTF-8**: Strict conversion preserving embedded NUL and supplementary code points (`U+10000..U+10FFFF`) and rejecting unpaired surrogates in strict APIs—never JNI Modified UTF-8. An explicit transitional mode is provided solely for live IME composition (`A4-03`).
   - **Byte Arrays & Direct Buffers**: Bounded copy / region APIs with zero retained pinned arrays; critical regions are never held across JNI calls or blocking operations. Direct buffers validate directness, capacity, position, offset, alignment, endianness, and synchronous lifetime.
   - **Opaque Generation-Tagged Session Handles**: Native resources are exposed ONLY as opaque generation-tagged IDs `(kind, slot, generation)`—raw native pointers are never passed as `Long`. Forged, wrong-kind, or stale-generation tokens fail deterministically without dereferencing memory (`A4-04`).
   - **Thread Attachment & Exceptions**: `JavaVM*` holder with RAII-style attach guard (attaches only if unattached, pushes/pops local frames, detaches only if attached by guard). Pending JNI exceptions are checked before JNI calls without double-throwing or blanket-clearing.
   - **Single-Terminal Async Requests**: Tracked by `(session_generation, monotonic_request_id, atomic_terminal_state)` with single compare-and-transition (`completed | cancelled | failed`), bounded queue with busy status, single payload release on late completion, and main-thread callback affinity (`A4-06`).
   - **Panic Isolation**: Public C exports are audited with `--deny-panic-from`; recoverable errors map to a stable typed status enum (`A4-07`).

## Consequences

- CheckJNI stress tests (1,000,000 scalar calls + 10,000 reference-bearing calls) complete with zero retained references and zero CheckJNI warnings (`A4-05`, `B09`).
- Native library export surface is minimized to `JNI_OnLoad`, preventing accidental ABI leakage.
