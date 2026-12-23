# OS and files: `std::env`, `std::path`, `std::fs`

The process's surroundings: its arguments, environment and working directory (`std::env`), paths as
bytes with Windows and POSIX rules (`std::path`), and files and directories (`std::fs`). Every call that
reaches the operating system fails with an `io::IoError` ([chapter 20](20-io.md)) whose kind reads as
text (`not found`, `permission denied`, ..). Input the OS would misread is refused before the call, as
`invalid_input`: a NUL byte inside a path or variable name, and on Windows path bytes that are not
WTF-8 (the OS would see U+FFFD there, so two different paths would name one file). The last section
covers standard output next to C code.

## Mental model: lexical paths vs. live filesystem vs. process state

Working with operating systems is easier to reason about when you separate **three layers**:

1. **Process surroundings (`std::env`)** — snapshots and process-wide settings (`args`, `var_os`,
   `var_str`, `vars`, `current_dir`, `set_current_dir`, `temp_dir`, `current_exe`). Everything
   arrives as raw OS bytes (`OsString`: arbitrary non-NUL bytes on POSIX, WTF-8 on Windows) so valid
   OS data never gets corrupted by lossy UTF-8 decoding.
2. **Lexical path algebra (`std::path`)** — pure string/byte manipulation (`PathView`, `Path`,
   `Component`). Calling `join`, `parent`, `extension`, or `normalize` touches **zero** files and
   makes **zero** OS calls; it cannot see symlinks, case-insensitivity, or permissions.
3. **Kernel objects (`std::fs`, `std::process`, `std::os`)** — system calls (`File`, `Metadata`,
   `Command`, `Child`, `WaitHandle`). Every path is validated for NUL bytes and valid OS encoding
   before the syscall, and every handle is created non-inheritable (`O_CLOEXEC` / non-inheritable
   Win32 handle) and closed deterministically on `drop`.

## Why this design

- **WTF-8 in `OsString` and `Path` instead of strict UTF-8 or raw `u16`.** Windows filenames and
  environment strings are UTF-16 and may contain unpaired surrogates; POSIX paths are arbitrary
  bytes. Strict UTF-8 would make some real files unopenable, while `u16` on Windows / `u8` on POSIX
  would break cross-platform APIs. Encoding unpaired surrogates as 3-byte WTF-8 sequences lets every
  platform store `OsString` as bytes and round-trip Windows `*W` APIs losslessly.
- **Borrowed `PathView` (`ref struct`) + owned `Path` + `PathLike`.** Reading or joining paths for an
  OS call rarely needs a heap allocation. `PathView` is a zero-copy `ref struct impl Copy`, while
  `Path` owns an `OsString`, and `PathLike` lets `fs::read_file("a.txt")`, `fs::read_file(&path)`,
  and `fs::read_file(view)` all share one signature.
- **Explicit durability tiers (`write_file`, `write_atomic`, `write_atomic_durable`).** Truncating
  a file in place (`write_file`) risks half-written data if the process crashes. `write_atomic`
  creates an exclusive sibling temp file and renames it atomically so readers see old or new bytes,
  never a mix, without paying `fsync` latency. `write_atomic_durable` adds `File.sync_all()`,
  write-through rename, and `fs::sync_dir` on the parent directory for power-cut durability.
- **No implicit shell in `std::process::Command`.** `Command.new(prog)` executes `prog` directly
  with an explicit `args` list rather than passing a single command string through `/bin/sh` or
  `cmd.exe`, eliminating shell-injection bugs by construction.

## Coming from C / C++ / Rust

| Task | C | C++ (`<filesystem>`) | Rust | Agni (`std::env` / `path` / `fs`) |
|---|---|---|---|---|
| Program args / env | `argc`/`argv`, `getenv` | `argc`/`argv`, `std::getenv` | `env::args_os`, `env::var_os` | `env::args()`, `env::var_os()` / `var_str()` |
| Borrowed vs owned path | `const char*` / `char[]` | `std::filesystem::path` (always owns) | `Path` (borrowed) / `PathBuf` (owned) | `PathView` (borrowed `ref struct`) / `Path` (owned) |
| Lexical normalize | manual | `path.lexically_normal()` | manual / crate | `PathView.normalize()` |
| Exclusive create | `open(..., O_CREAT\|O_EXCL)` | none standard | `OpenOptions::create_new(true)` | `OpenOptions { create_new: true, write: true, .. }` |
| Atomic / durable write | manual temp + `rename` + `fsync` | manual | `tempfile` crate | `fs::write_atomic` / `fs::write_atomic_durable` |
| Child process | `fork` + `execve` / `CreateProcessW` | none in C++20 | `std::process::Command` | `std::process::Command` (no shell) |
| Error model | `errno` / `GetLastError()` | `std::filesystem::filesystem_error` / `error_code` | `io::Result<T>` | `T fails io::IoError` |

## Arguments, environment, current directory: `std::env`

`env::args()` returns the command-line arguments, the program name first, as an
`ArrayList<ffi::OsString>`. `env::var_os(name)` returns a variable's value or `null` when it is unset
(`var` is a keyword); set but empty is an empty `OsString`. `env::current_dir()` returns the working
directory. Both fail with an `io::IoError`; a NUL byte in a name is `invalid_input`. A name with `=` past
its first byte names no variable and is always unset (C `getenv("A=B")` would find part of variable
`A`).

```agni run expect-exit=0
module io::environment;

import std::env;
import std::ffi::OsString;

fn main(): i32 {
    let args = env::args();
    if (args.len() == 0) {
        return 1;
    }
    match env::var_os("CRUX_MANUAL_SURELY_UNSET") {
        ok(value) => {
            if let v = move value {
                return 2;
            }
        },
        err(e) => {
            return 3;
        },
    }
    match env::current_dir() {
        ok(dir) => {
            if (dir.is_empty()) {
                return 4;
            }
            return 0;
        },
        err(e) => {
            return 5;
        },
    }
}
```

An `OsString` keeps what the operating system gave, byte for byte: raw bytes on Linux and macOS, WTF-8
on Windows (UTF-8, plus a three-byte form for an unpaired UTF-16 surrogate), so nothing is lost or
replaced. `as_bytes()` gives the bytes; `to_str()` gives a `StringView` only when they are well-formed
UTF-8 and fails with the first bad sequence otherwise; `to_string_lossy()` copies with U+FFFD for each bad
sequence.

On Windows std splits the command line (`GetCommandLineW`) itself with the rules of shell32
`CommandLineToArgvW`: spaces and tabs separate arguments outside double quotes; `2n` backslashes before a
quote give `n` backslashes, `2n + 1` give `n` and a literal quote; other backslashes are literal. On Linux
and macOS the arguments are `argv` as the program received it; the startup code keeps it only for programs
that import `std::env`, so others pay nothing.

## Paths: `std::path`

A `PathView` borrows path bytes; a `Path` owns them (an `OsString` inside). Build a view from text,
`PathView.new("src/main.agni")` (or `.posix(..)` / `.windows(..)` for a fixed style), from OS bytes,
`PathView.from_bytes(os_string.as_bytes())`, or from a `Path`, `path.view()`. Each borrows its input; no
copy. Functions that take a path (`join`, `push`, `fs::read_file`, `File.open`, ..) accept any
`PathLike`: a `StringView`, `PathView` or `Path`, or a reference to one, so `dir.join("lib.agni")`,
`fs::exists("out")` and `fs::exists(&path)` need no wrapper. Everything in `std::path` is lexical: no call reaches the file system.

The rules follow Rust's `std::path`. `next_component` walks prefix, root, a leading `.`, then names and
`..` (repeated separators and inner `.` skipped); `parent()`, `file_name()`, `extension()` and
`file_stem()` return `null` when there is none; `join` / `push` replace the path when the other one is
absolute. `normalize()` drops `.`, removes `name/..` pairs and writes the style's own separator; it does
not look at symlinks, so `a/link/..` may name another place than `a`.

```agni run expect-exit=0
module io::paths;

import std::path::Path;
import std::path::PathView;

fn main(): i32 {
    let p = PathView::posix("src/fmt/main.agni");
    if let ext = p.extension() {
        if (ext.len() != 4) { // "agni"
            return 1;
        }
    }
    if let parent = p.parent() {
        let joined = parent.join("lib.agni");
        if (joined.len() != 16) { // src/fmt/lib.agni
            return 2;
        }
    }
    let n = PathView::posix("a/./b/../c/").normalize();
    if (n.len() != 3) { // a/c
        return 3;
    }
    let w = PathView::windows("C:\\work\\x.txt");
    if (!w.is_absolute() || PathView::windows("\\work").is_absolute()) {
        return 4;
    }
    return 0;
}
```

A path's style is the target's (`/` on Linux and macOS; `\` and `/` on Windows) unless built with
`PathView.posix`, `PathView.windows` or `PathView.with_style`. Windows paths know the drive (`C:`), UNC
(`\\server\share`), device (`\\.\name`) and verbatim (`\\?\..`) prefixes; in a verbatim path only `\`
separates and `.` / `..` are plain names. `C:a` and `\a` are relative on Windows (they depend on the
current drive or directory).

## Files: `std::fs`

`File.open(path)` opens for reading, `File.create(path)` creates or truncates for writing, and
`File.open_with(path, &options)` takes an `OpenOptions` (`read`, `write`, `append`, `truncate`, `create`,
`create_new`). A `File` is an `io::Read` and `io::Write`; the handle closes when the `File` is dropped.

Use `fs::read_file(path)` for an owned `ArrayList<u8>` or `fs::read_file_in(path, allocator)`
to choose its allocator. Both read until EOF and release partial data on error. A short read
can precede more data. If the file might exceed a size limit, open a `File` and bound each
read. A metadata size can change while the file is open. Use `fs::read_to_string(path)` for
UTF-8 text. Invalid input produces `invalid_data`.

Choose a write helper based on what readers should see after failure.

| Operation | Effect |
| --- | --- |
| `fs::write_file(path, bytes)` | Creates or truncates in place. A failure can leave partial output. |
| `fs::write_atomic(path, bytes)` | Replaces the destination with a complete file. A crash may still lose the change. |
| `fs::write_atomic_durable(path, bytes)` | Also synchronizes storage. If directory synchronization fails after replacement, readers may already see the new file. |

Check the destination before retrying an uncertain replacement. Use `fs::remove_file(path)`
to delete a file.

```agni run expect-exit=0
module io::files;

import std::fs;
import std::io;
import std::memory::AllocRef;
import std::path::PathView;

fn run(): i32 fails io::IoError {
    let path = PathView::new("manual-fs-demo.txt");
    try fs::write_atomic(path, "old".bytes());
    try fs::write_atomic(path, "new text".bytes());
    let data = try fs::read_file(path);
    try fs::remove_file(path);
    match (fs::read_file(path)) {
        ok(gone) => {
            return ok(1);
        },
        err(e) => {
            match (e.kind) {
                .not_found => {},
                _ => {
                    return ok(2);
                },
            }
        },
    }
    if (data.len() != 8) {
        return ok(3);
    }
    return ok(0);
}

fn main(): i32 {
    match run() {
        ok(code) => {
            return code;
        },
        err(e) => {
            return 10;
        },
    }
}
```

`write_atomic` writes a new file beside the target (`.<name>.<random>.tmp`, created exclusively so an
existing file or symlink of that name is never followed), then renames it over the target, so a reader
sees the old or the new content, never a mix; on any failure the temporary file is removed and the old
file stays. It does not flush to disk: after a power cut the new content may be missing, never half
written. When crash durability is required, use `fs::write_atomic_durable(path, bytes)`, which
flushes the temporary file via `File.sync_all()`, renames it over the target (with write-through on
Windows), and calls `fs::sync_dir` on the parent directory (on POSIX, `open(O_DIRECTORY)` +
`fsync(2)`; on Windows, validates that the directory exists and is a directory). When a file is already there, the new one gets its permissions before any byte is written,
through the open handle (best effort: a file system that refuses the change keeps the defaults):
POSIX mode bits 0777 (a private 0600 file stays 0600, a script keeps +x;
setuid / setgid / sticky are dropped), Windows hidden / system / archive / not-indexed attributes. Not
carried over: owner and group, a Windows ACL set on the file itself (the new file inherits the
directory's), and read-only (a read-only file cannot be replaced: `permission_denied`). `write_file` is
not atomic.

A NUL byte inside a path fails `invalid_input` before any OS call (the OS would read a shorter path). On
Windows a path of 248 bytes or more is passed in the verbatim `\\?\` form (an absolute one after
`normalize`, a relative one after `GetFullPathNameW`), so long paths work without the process-wide
long-path setting. Handles are never inherited by child
processes. File errors carry the kinds `not_found`, `already_exists`, `permission_denied`,
`is_a_directory`, `not_a_directory`, `directory_not_empty`, `storage_full`, `read_only_filesystem`,
`invalid_filename`, `busy` and `device_error` (the device failed a read or write), plus the OS number in
`code`.

## Directories and metadata

`fs::metadata(path)` gives a `Metadata`: `kind` (`file`, `directory`, `symlink`, `other`), `size` and the
raw modification time (`modified_sec` / `modified_nsec` since the Unix epoch). It follows symlinks;
`fs::symlink_metadata` describes a link itself (on Windows junctions count as symlinks too).
`fs::exists(path)` is false only for `not_found`; any other failure stays an error, so "cannot tell" never
reads as "missing". Its answer can be stale by the time you act on it: to create a file only when it is
missing, open it with `create_new`.

`fs::create_dir` makes one directory; `fs::create_dir_all` makes every missing parent too and succeeds
when the directory is already there, also when another process creates it at the same moment.
`fs::remove_dir` removes an empty directory. `fs::read_dir(path)` returns an `ArrayList<DirEntry>`
(`name` as an `OsString`, `kind` not following symlinks), without `.` and `..`, in the order the OS gives.

```agni run expect-exit=0
module io::dirs;

import std::fs;
import std::io;
import std::path::PathView;

fn run(): i32 fails io::IoError {
    let top = PathView::new("manual-dirs-demo");
    let deep = PathView::new("manual-dirs-demo/a/b");
    try fs::create_dir_all(deep);
    try fs::create_dir_all(deep); // already there: fine
    try fs::write_file("manual-dirs-demo/a/note.txt", "hi".bytes());
    let info = try fs::metadata("manual-dirs-demo/a/note.txt");
    if (!info.is_file() || info.size != 2) {
        return ok(1);
    }
    let entries = try fs::read_dir("manual-dirs-demo/a");
    if (entries.len() != 2) {
        return ok(2);
    }
    try fs::remove_file("manual-dirs-demo/a/note.txt");
    try fs::remove_dir(deep);
    try fs::remove_dir("manual-dirs-demo/a");
    try fs::remove_dir(top);
    if (try fs::exists(top)) {
        return ok(3);
    }
    return ok(0);
}

fn main(): i32 {
    match run() {
        ok(code) => {
            return code;
        },
        err(e) => {
            return 10;
        },
    }
}
```

`fs::canonical(path)` is the absolute path with every symlink and junction resolved (realpath /
`GetFinalPathNameByHandleW`); the path must exist. Windows answers in verbatim form (`\\?\C:\..`); std
drops the prefix when the plain form names the same file (D849: drive or UNC path under 260 bytes, no
reserved device name like `CON` or `nul.txt`, no name ending in `.` or a space), else keeps it. The
answer describes the moment of the call; it is no access check, since a symlink can change right after.
`fs::absolute(path)` only joins to the current directory, without resolving symlinks (Windows:
`GetFullPathNameW`, which also folds `..`; POSIX keeps `..`, Rust's rule).

## Child processes

`std::process::Command` describes a child process. Building the command
does not start it. Call `start()` to obtain a child handle or an I/O error.

```agni compile
module io::child_program;

import std::io;
import std::process::Child;
import std::process::Command;

fn launch(): Child fails io::IoError {
    return Command::new("sample").start();
}

fn main() {}
```

For simple capture, `Command.output()` starts the child with null input,
drains standard output and standard error concurrently and returns both byte
arrays and the exit status. Use `start()` when you need the child handle.

```agni compile
module io::collect_child;

import std::io;
import std::process::Command;
import std::process::Output;

fn capture(): Output fails io::IoError {
    var child = try Command::new("sample")
        .stdin(.piped)
        .stdout(.piped)
        .stderr(.piped)
        .start();
    return child.wait_with_output();
}

fn main() {}
```

`Child.wait_with_output()` closes owned piped input to signal EOF. It leaves
inherited or null input as configured. It then drains both output pipes
concurrently and waits. Use `wait_with_output_in(allocator)` to choose the
allocator for both byte arrays.

Both output pipes must still belong to the child handle. Taking any pipe,
including stdin, makes collection unavailable even after dropping the taken
stream. With only one captured output, or after collection, the operation
also returns `invalid_input` before changing ownership or blocking.

On a drain error, both output pipes close and the child handle remains
available. Use `wait()` to reap the child when it exits. The direct
`Command.output()` path does not return a handle on failure. Neither path
automatically kills a child on a drain error.

Ordinary `wait()` returns the cached status on repeated calls. It leaves
stdin and the output pipes alone. If managing streams manually, close the
input writer and drain all piped outputs before waiting. A child may
otherwise block waiting for EOF or space in a full pipe.

## Directory authority, allocation budgets, and bounded child processes

For confined filesystem access, combine `fs::Root` and `fs::TempDir` (`std::fs::root`, re-exported
by `std::fs` and `std::fs::temp`) with bounded reads and `std::memory::budget::{Budget, Budgeted}`:

- **`fs::Root`** represents a capability handle to one directory tree. Every path method
  (`open_dir`, `open_file`, `open_file_with`, `create_new`, `read_file_limited`, `metadata`,
  `read_dir`, `create_dir`, `remove_file`, `rename`, `write_atomic`, `write_atomic_durable`)
  rejects absolute paths, drive/UNC prefixes, `..`, NUL bytes, and Windows alternate data streams
  before any OS call, then resolves relative components strictly through the owned OS directory
  handle (Linux `openat2` with `RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS` / `RESOLVE_IN_ROOT` and
  `ENOSYS` fallback to component-by-component `openat(..., O_NOFOLLOW)`; non-Linux POSIX
  `openat(..., O_NOFOLLOW)`; Windows handle-relative `NtCreateFile(..., FILE_OPEN_REPARSE_POINT)`).
- **`fs::TempDir` / `fs::TempFile`** create exclusive CSPRNG-named entries via `new()` or
  `new_in(&root)`. `TempDir.as_root()` borrows its owning `Root` capability; `close()` recursively
  removes contents without following symlinks or junctions and reports cleanup errors explicitly
  (drop cleans up best-effort).
- **`memory::Budget` / `memory::Budgeted`** enforce a shared, thread-safe byte cap across any
  container constructed with `::using(budget.allocator(AllocRef::heap()))`. Track live usage via
  `live_bytes()`, `peak_bytes()`, `remaining_bytes()`, and `denied_count()`. Accounting covers only
  requested `layout.size()` bytes through `Budgeted` `alloc`/`realloc`/`free`; allocator metadata,
  alignment slack, `AtomicShared` control blocks, and native C allocations sit outside budget
  accounting.

For child process output limits and non-blocking file work:

- **`process::CaptureLimits`** caps stdout, stderr, and combined bytes via
  `CaptureLimits::new(max_stdout, max_stderr)` (plus `.with_max_total_bytes`, `.with_overflow`,
  `.with_kill_grace`). Pass it to `Command.output_with(&ctx, limits)`, `output_with_in`, or
  `Child.wait_with_output_limited` to receive a `CapturedOutput`. For OS-enforced process limits
  (`process::ResourceLimits`), Windows Job Objects enforce `kill_on_drop`, `max_memory_bytes`, and
  `max_active_processes` (while `max_cpu_secs` and `max_open_files` fail closed with
  `ErrorKind::unsupported`); POSIX enforces `kill_on_drop` and fails the remaining limits closed
  with `ErrorKind::unsupported` before spawn.
- **`fs::AsyncFile`** (`std::fs::async_file`) runs file opens, reads, writes, syncs, and metadata
  queries on an explicit `std::task::blocking::Pool`. Every operation transfers owned
  `ArrayList<u8>` buffers to the worker and returns them on completion, so dropping or cancelling an
  operation never invalidates memory referenced by an OS call. `AsyncWriteError` distinguishes
  pre-submit cancellation from indeterminate post-submit progress (`indeterminate: bool`).

```agni run expect-exit=0
module os::authority_budget_demo;

import std::collection::ArrayList;
import std::context::Context;
import std::env;
import std::fs;
import std::fs::async_file::AsyncFile;
import std::io;
import std::memory::AllocRef;
import std::memory::budget::Budget;
import std::path::PathView;
import std::process::CaptureLimits;
import std::process::Command;

fn main() fails io::IoError {
    if (env::args().len() > 1) {
        return ok();
    }

    // Anchor #1: Root + write_atomic + read_file_limited + TempDir + Budget.
    var td = try fs::TempDir::new();
    let root = td.as_root();
    try root.write_atomic("config.toml", "workers = 4\n".bytes());
    let cfg = try root.read_file_limited("config.toml", 64);
    if (cfg.len() != 12) {
        try (move td).close();
        return err(io::IoError { kind: .other, code: 0 });
    }

    let budget = Budget::new(32);
    var scoped = ArrayList<u8>::using(budget.allocator(AllocRef::heap()));
    match scoped.try_reserve(16) {
        ok() => {},
        err(_) => {
            try (move td).close();
            return err(io::IoError { kind: .out_of_memory, code: 0 });
        },
    }
    match scoped.try_reserve(64) {
        ok() => {
            try (move td).close();
            return err(io::IoError { kind: .other, code: 0 });
        },
        err(_) => {},
    }
    if (budget.denied_count() != 1 || budget.live_bytes() > 32) {
        try (move td).close();
        return err(io::IoError { kind: .other, code: 0 });
    }

    // S12: Bounded child output capture using this executable as a harmless child.
    let exe = try env::current_exe();
    let limits = CaptureLimits::new(1024, 1024).with_max_total_bytes(1024);
    let captured = try Command::new(PathView::from_bytes(exe.as_bytes()))
        .arg("--child-noop")
        .output_with(&Context::none(), limits);
    if (!captured.status.success()) {
        try (move td).close();
        return err(io::IoError { kind: .other, code: 0 });
    }

    try (move td).close();
    return ok();
}
```

## Waiting on OS objects: `std::os`

`os::WaitHandle` owns one waitable OS object: a Win32 `HANDLE` (event, waitable timer, process,
thread, a swapchain's frame-latency object) or a POSIX file descriptor (eventfd, pipe, timerfd,
socket). `unsafe WaitHandle.from_raw(raw)` takes ownership of a handle C code made (`usize` on
Windows, the `i32` descriptor on POSIX); `as_raw()` lends it back. `wait(timeout)` blocks until the
object is signalled (a descriptor: ready to read) or the timeout runs out, and says which as a
`WaitResult`; `wait_forever()` has no timeout. Timeouts round up to whole milliseconds. Dropping the
handle closes it.

```agni run expect-exit=0
module os::wait;

import std::os::WaitHandle;
import std::os::WaitResult;
import std::time::Duration;

@target::os("windows")
extern C fn CreateEventW(attributes: c_size, manual: c_int, initial: c_int, name: c_size): c_size;
@target::os("linux")
extern C fn eventfd(initial: c_uint, flags: c_int): c_int;

// A fresh, unsignalled event; the handle owns it.
@target::os("windows")
fn new_event(): WaitHandle {
    unsafe {
        return WaitHandle::from_raw(CreateEventW(0, 1, 0, 0));
    }
}

@target::os("linux")
fn new_event(): WaitHandle {
    unsafe {
        return WaitHandle::from_raw(eventfd(0, 0));
    }
}

fn main(): i32 {
    let event = new_event();
    match event.wait(Duration::from_millis(10)) {
        ok(result) => {
            if (result == WaitResult::timeout) {
                return 0;
            }
            return 1;
        },
        err(e) => {
            return 2;
        },
    }
}
```

## Standard output next to C code

`print` / `println` collect output in one 8 KiB buffer when standard output is a file or a pipe
([chapter 20](20-io.md)): a reader of the pipe gets it in 8 KiB blocks, not line by line, until the
program flushes or ends. C's `printf` / `putchar` in the same program keep their own, separate buffer,
so the order between the two is not kept. Flush at each hand-off: `io::stdout().flush()` before C code
prints, C `fflush(stdout)` before Agni prints again. A hard crash (killed, aborted, a fault outside a
panic) loses whatever is still in either buffer; a panic, `process::exit` and the end of `main` write
the Agni buffer out first.

```agni run expect-output
module os::handoff;

import std::io;

fn main() fails io::IoError {
    try io::print("before the C call, ");
    var out = io::stdout();
    try out.flush(); // C code may print from here on
    try io::println("after it");
    return ok();
}
```

```output
before the C call, after it
```

## Counter-intuitive behavior and watch-outs

1. **`PathView` is a `ref struct` — it cannot outlive its backing string (`E0207` / `E0204`).** Because
   `PathView` borrows the bytes of a `StringView`, `Path`, or `Slice<u8>`, you cannot store it in
   an ordinary owned `struct` (`E0207`) or return a `PathView` borrowing a local `String`. Convert
   with `Path.from_view(view)` when ownership is needed:

```agni expect-error=E0207
module os::pathview_in_struct;

import std::path::PathView;

struct Config {
    root: PathView;
}

fn main() {}
```

2. **`OpenOptions.new()` starts with *every* permission set to `false`.** Passing `OpenOptions.new()`
   unchanged to `File.open_with`, or setting `truncate: true` without `write: true`, or combining
   `truncate: true` with `append: true`, or setting `create`/`create_new` without `write`/`append`,
   all fail immediately with `ErrorKind.invalid_input` (`code: 0`) before any OS syscall. Set
   `regular_only: true` when untrusted paths could name a FIFO, device, or directory: on POSIX,
   `std::fs` opens with `O_NONBLOCK` until the regular-file check passes so opening a named pipe
   never hangs the caller.

3. **`fs::exists` returns `bool fails io::IoError`, and its answer can go stale.** Only
   `not_found` maps to `ok(false)`; `permission_denied` or an invalid path returns `err(e)` so
   access errors are never disguised as missing files. Never use `if (!try fs::exists(p))` followed
   by `File.create(p)` for locking or exclusive creation (classic TOCTOU race); use
   `OpenOptions` with `create_new: true` and `write: true`:

```agni run expect-exit=0
module os::exclusive_create;

import std::fs;
import std::fs::File;
import std::fs::OpenOptions;
import std::io;

fn main() fails io::IoError {
    let p = "manual-exclusive-demo.lock";
    var opts = OpenOptions::new();
    opts.write = true;
    opts.create_new = true;
    {
        var f = try File::open_with(p, &opts);
        try io::write_all(&mut f, "pid".bytes());
    }
    match File::open_with(p, &opts) {
        ok(_) => {
            try fs::remove_file(p);
            return err(io::IoError { kind: .other, code: 0 });
        },
        err(e) => {
            match e.kind {
                .already_exists => {},
                _ => {
                    try fs::remove_file(p);
                    return err(e);
                },
            }
        },
    }
    try fs::remove_file(p);
    return ok();
}
```

4. **Windows drive-relative paths, verbatim `\\?\` rules, and read-only replacement.**
   - `PathView.windows("C:a").is_absolute()` and `PathView.windows("\\work").is_absolute()` are
     both `false` because they depend on the current directory of a drive or the current drive.
   - Inside a verbatim path (`\\?\...`), `/` is **not** a separator and `.` / `..` are treated as
     ordinary directory names.
   - `fs::write_atomic` cannot replace a file marked read-only on Windows (`permission_denied`), and
     it copies POSIX `0777` mode bits (dropping setuid/setgid/sticky) while leaving owner/group and
     per-file Windows ACLs uncopied.

5. **`Command.new` does not search `PATH` implicitly on Windows edge cases and blocks batch/quote smuggling.**
   `Command.new(prog)` runs `prog` literally (with explicit `Command.find_in_path` / OS resolution
   helpers when needed). On Windows, `std::process::command` rejects `"` in the program path, `:`
   outside the `C:` drive prefix, and trailing space/dot obfuscations, requiring `.exe` or `.com`
   targets (preventing `cmd.exe` argument-smuggling pitfalls like CVE-2024-24576).

6. **`fs::File` has no destructor flush error and `io::read_to_end` / `fs::copy` keep partial progress.**
   Closing a `File` on drop closes the OS handle cleanly, and `File.flush()` is a no-op (use
   `File.sync_data()` or `File.sync_all()` to force OS page-cache writes to disk). `fs::copy(from, to)`
   fails `invalid_input` if `from` and `to` resolve to the same canonical file, preventing silent
   self-truncation.
