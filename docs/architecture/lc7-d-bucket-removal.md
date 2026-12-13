# LC7: D-Bucket Std Knowledge Removal Audit

> Status — proposed. Reviewed at `a84c4a7b0`.

Part 1 completes `src/annotations.cpp`, `src/lowering/abi.cpp`, and `src/modules.cpp`.

Per [structural-capabilities.md §7](structural-capabilities.md#7-std-knowledge-buckets) and
[std-provenance.md](std-provenance.md#remaining-module-checks), Bucket D covers removable
special cases where compiler C++ code matches standard library module names by string comparison.

## Part 1 — Cleaned Files

| File | Before | After |
| --- | --- | --- |
| `src/annotations.cpp` | No `@runtime::hook` annotation | Registers `runtime::hook` (`Function` target, `Argument::Choice` in `{"args", "ignore_sigpipe", "main_thread", "executable"}`) |
| `src/lowering/abi.cpp:688-697` | Hardcoded `"std.env"`, `"std.io"`, `"std.io."`, `"std.thread"`, `"std.crash"`, `"std.os.signal"` checks | Scans `@runtime::hook(...)` annotations on `unit->shipped_std` functions |
| `src/modules.cpp:2699-2700` | `"std.sys.vendor."` prefix check in `collect_program_link_demands` | Determines vendored archives solely from `vendor_dir() / name / "DEPS"` |

### Non-D-Bucket / Retained Sites in Part 1 Files

- `src/modules.cpp:254, 613, 1199, 1209, 1228, 1737`: reserved `std` root provenance checks
  (`name == "std" || name.starts_with("std.")`, Bucket A/B module resolution per SC §3).
- `src/modules.cpp:2746-2765` (`vendor_archive_system_links`): keyed on C archive names
  (`"aws-lc"`, `"argon2"`, `"sqlite"`, `"ngtcp2"`), not `std.*` module names; move OS system
  libraries into `@link::library` / `DEPS` when stdlib unlocks.

## Part 2 — Remaining Sites (Deferred Until Stdlib & Shared Files Unlock)

| File & Location | Current String Check | Part 2 Replacement |
| --- | --- | --- |
| `stdlib/std/{env,io/*,thread,crash,os/signal}.cx` | Implicit module-name startup hooks | Attach `@runtime::hook("args" \| "ignore_sigpipe" \| "main_thread" \| "executable")` |
| `src/build_cache.cpp:874-885` | `"std.env"`, `"std.io"`, `"std.io."`, `"std.thread"`, `"std.crash"`, `"std.os.signal"` | Hash `@runtime::hook(...)` flags matching `abi.cpp` |
| `src/checker.cpp:22162` | `u->module.name != "std.fmt"` | Track `@runtime::print` / `Handler` provenance without module name check + enforce `shipped_std` guard on `@runtime::hook` |
| `src/checker.cpp:26637` | `const_constructors` std path table | Generalize `const fn` / marker evaluation |
| `src/checker.cpp:29146` | `"std.sys.vendor."` prefix check | Derive/structural check or provenance marker |
| `tests/test_lang_item_inventory.py:92-94` | Tracks remaining LC7 entries | Retire `lc7` list as Part 2 removes `build_cache.cpp` / `checker.cpp` sites |
