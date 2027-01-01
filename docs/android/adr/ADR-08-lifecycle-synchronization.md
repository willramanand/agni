# ADR-08: Android Lifecycle Synchronization, Thread Ownership, IME & Accessibility

- **Status**: Accepted
- **Date**: 2027-01-01
- **Requirements**: `A6-04`, `A7-03..A7-08`, `A7-10`, `A8-01..A8-02`, `B17`, `B18`, `B22`
- **Owners**: `@a7-veyl`, `@a6-rhift`, `@a8-services`, `@qa-reviewer`

## Context

Android's Activity and `SurfaceView` lifecycle introduces concurrent hazards absent from desktop windows: `surfaceDestroyed` requires immediate cessation of `ANativeWindow` usage before the callback returns; configuration changes destroy and recreate Activities while native sessions may persist; OS process death terminates the process without calling destructors or `JNI_OnUnload`; IME `InputConnection` calls arrive synchronously on the Android main thread while native state evolves; and TalkBack requires stable 32-bit virtual view IDs over Veyl's 64-bit `(id, incarnation)` accessibility tree.

## Decision

1. **Strict Three-Thread Ownership Model (Deadlock-Free)**:
   - **Android Main Thread**: Owns Android framework APIs (`Activity`, `SurfaceHolder`, `Choreographer`, `InputConnection`, `AccessibilityNodeProvider`, `ActivityResultLauncher`). Submits non-blocking owned event batches carrying `(host_generation, sequence, monotonic_timestamp_ns, coordinate_space_generation)`. Never blocks on GPU work except the bounded `surfaceDestroyed` detach barrier.
   - **Serialized Veyl State Owner**: Processes atomic event batches (`validate whole batch -> commit or rollback all; unchanged batch = zero-work no-op`). Never synchronously waits on the Android main thread.
   - **Dedicated Rhift Renderer Thread**: Acquires `RenderSurfaceLease` for the active generation, renders frames, and checks `poll_pending_detach()`. Never synchronously waits on the Android main thread, guaranteeing the detach barrier cannot deadlock.
2. **Synchronous `surfaceDestroyed` Detach Barrier (`A6-04`, `B18`)**:
   - On `surfaceDestroyed(gen)`, the main thread atomically revokes admission for `gen`, signals the renderer, and waits on a bounded, lock-order-safe acknowledgement gate without holding any mutex needed by the renderer (`p95 <= 50 ms` on D1).
   - `DetachResult { generation, status, detached, timed_out, released_window_ref }` confirms zero renderer accesses can occur after `surfaceDestroyed` returns (`B18`).
3. **Configuration Change, Backgrounding & Process-Death State Restoration (`A7-04`)**:
   - Configuration changes retain the controller/session without leaking any `Activity` or `Context` reference in global statics.
   - Backgrounding / memory pressure stops Choreographer callbacks immediately and checkpoints serializable state.
   - Process death restores ONLY bounded, versioned serializable state (route, text, selection, scroll offset); pointers, session handles, and surface tokens are NEVER persisted.
4. **Main-Thread UTF-16 IME Mirror & Collision-Free Accessibility Virtual IDs (`A7-07`, `A7-08`)**:
   - Custom `InputConnection` serves synchronous Android IME queries from a bounded main-thread UTF-16 mirror keyed by `(session, editor_id, editor_generation, document_revision)` with exact tested conversion across UTF-8 bytes, UTF-16 code units, code points, and grapheme clusters; stale revisions are rejected and resynced; sensitive fields are redacted from logs/dumps.
   - `AccessibilityNodeProvider` maps Veyl's 64-bit `(node_id, incarnation)` pairs to collision-free session-local 32-bit virtual IDs (never truncating 64-bit IDs), pinning/retiring incarnations so stale TalkBack actions are rejected safely.
5. **Platform Service Lifecycle Discipline (`A8-01..A8-02`, `B22`)**:
   - Zero global `Activity` singletons; `ActivityResultLauncher`s register strictly before `STARTED`; conflicting dialogs are admission-guarded; late handles are released on cancel; persisted restorable operations reconcile on restart without auto-reissuing user prompts, shares, or purchases.

## Consequences

- Automated 1,000-transition + 25 process-restore stress suites run without late surface access, lost edits, leaked sessions, ANRs, or stuck callbacks (`A7-10`, `B17`).
- Main-thread platform service dispatch stays within `<= 2 ms` p95 (`B22`).
