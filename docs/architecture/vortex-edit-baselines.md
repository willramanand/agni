# Synthetic Vortex edit baselines (L4.1)

> Status — historical. Reviewed at `89336185a`.

On 2026-12-12 both edit profiles still did about 98% of the cold
borrow work. The daemon served every request but never reused a checked
program on either measured edit. The default development profile had the
lower median for both Linux edits and the Windows one-body edit. The
resident profile had the lower median for the Windows new-instance edit.

## Wall time

Each cell below gives all three samples in milliseconds. We timed Release
tools from `e52dec6f8` building O0 projects. Windows 11 used Clang 23.1.1.
Ubuntu under WSL2 used Clang 23.1.6 and the Linux filesystem. Both ran
on the same i9-13900K with 32 logical processors, one group at a time.

| Platform | Edit | Development | Resident | Lower median |
| --- | --- | --- | --- | --- |
| Windows x64 | One body | 3,606 / 3,457 / 3,489 | 3,713 / 3,510 / 3,452 | Development 3,489 |
| Windows x64 | New instance | 3,512 / 3,482 / 3,470 | 3,382 / 3,414 / 3,325 | Resident 3,382 |
| Linux x64 | One body | 2,813 / 2,722 / 3,116 | 5,581 / 3,491 / 3,295 | Development 2,813 |
| Linux x64 | New instance | 3,087 / 2,776 / 4,226 | 3,773 / 3,413 / 3,319 | Development 3,087 |

These are baselines for two configurations. The profiles differ in
both debug information and daemon use. The small sample and the spread
on Linux limit conclusions about their relative performance.

## Compiler work

Separate diagnostic runs on both systems and both profiles gave the
same work counts below. The cold build did 21,025,908 units of borrow
work. The first edit had no module summary hits. The later new-instance
edit reused one summary. Both hydrated the standard library snapshot.
Every new-instance edit added one user specialization and both restores
returned to 5,812 user and 13 standard library specializations.

| Work on the edit | One body | New instance |
| --- | ---: | ---: |
| Borrow work | 20,598,896 (97.97%) | 20,586,981 (97.91%) |
| Bodies checked, all user | 87,061 | 87,060 |
| Borrow runs, all user | 87,061 | 87,060 |
| Instance requests, user / std | 12,936 / 7,523 | 12,938 / 7,523 |
| Instances created, user / std | 5,812 / 13 | 5,813 / 13 |
| Partition keys computed, user / std | 1,565 / 5 | 1,565 / 5 |
| Code generation units built / reused | 16 / 1,554 | 17 / 1,553 |
| Tainted user modules / functions | 1,500 / 39,533 | 1,500 / 39,534 |

The benchmark reported `rebuilt=1` throughout. This counts output cache
entries whose list of code generation unit keys changed. The compiler
reports the actual units it rebuilt in `cgus_built`. The [work counts](compiler-work-counts.md)
and [summary metrics](summary-metrics.md) explain the other fields.

The first edit streamed all reused object bytes. The new-instance edit
found 1,553 cached digests and streamed zero bytes. Since the stat cache
has a [two-second guard](object-validation-counters.md), the order of edits
matters when comparing these reads.

| Platform | Profile | Reused bytes on one body | Reused bytes on new instance |
| --- | --- | ---: | ---: |
| Windows | Development | 79,034,284 | 78,750,968 |
| Windows | Resident | 68,668,294 | 68,500,980 |
| Linux | Development | 91,312,344 | 91,055,120 |
| Linux | Resident | 82,720,968 | 82,525,912 |

## Reproduction

Configure a fresh Ninja build directory for each host. On Windows use
an x64 Visual Studio developer shell and set `CMAKE_CXX_COMPILER` to
the LLVM 23.1.1 `clang++.exe`. On Ubuntu use the versioned compiler
paths shown here.

```text
cmake -S . -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release
  -DCMAKE_CXX_COMPILER=/usr/bin/clang++-23 -DCMAKE_C_COMPILER=/usr/bin/clang-23
  -DCRUX_CLANG=/usr/bin/clang-23 -DCRUX_LLVM_VERSION=23.1.6
cmake --build <build> -j3 --target cruxc crux
```

Use the Release build of `crux` with its matching `cruxc`. Run the
following command from the source tree with a fresh work directory and
a private directory in `CLYNX_STD_CACHE` for each pass. Seed 1 generates
1,500 modules across 12 packages and 772,801 lines. The benchmark checks
each exit against its evaluator, restores the source and builds the base
again after each edit.

```text
python -I scripts/benchmark_builds.py --shape vortex --tools crux --opts O0
  --crux <release-crux> --work <work> --out <report.json>
  --scenarios one-body,new-instance --samples 3 --wait-idle 12 --max-wait 90
  --check --crux-arg=--debug=<level>
```

For development set `CLYNX_DAEMON=off` and use `full`. For the resident
profile set `CLYNX_DAEMON=1`, use `none`, give the server a unique
`CLYNX_DAEMON_ID` and set `CLYNX_DAEMON_MAX_RSS_MIB=8192`. Start
`cruxc --daemon-serve` separately before the resident run so the Windows
benchmark job cannot terminate it between requests. Repeat each profile
with `--samples 1 --crux-counters` for the work counts. The server handled
13 requests per timed pass and five per diagnostic pass including the
warm-up and restores. Each measured edit reported `daemon_program_hit=0`.

A local wrapper logged timestamps and the warm-up and restore counters.
The stock idle check treats any live compiler as a competitor. The wrapper
excluded only the server it started after matching its PID, executable
path and server argument. The harness checked host load before samples,
including Windows load under WSL, and flagged no contention in any of the
eight passes. A separate Windows watcher sampled build tools every 800 ms.
Two observations lacked a compiler path within 41 ms of a Windows development
build ending, once on warm-up and once on the final new-instance edit.
The watcher saw no identified outside build. Sampling can miss brief overlap.
