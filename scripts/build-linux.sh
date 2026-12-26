#!/usr/bin/env bash
set -euo pipefail
repo_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
usage='Usage: build-linux.sh [--sanitize|--tsan|--fuzz] [--pgo-generate DIR|--pgo-use FILE] [--host-lto] [--skip-tests] [Debug|Release]'
variant=""
configuration="Debug"
run_tests=1
pgo_mode="OFF"
pgo_dir=""
pgo_profile=""
host_lto="OFF"
while [[ $# -gt 0 ]]; do
  argument="$1"
  case "$argument" in
    --sanitize) variant="asan" ;;
    --tsan) variant="tsan" ;;
    --fuzz) variant="fuzz" ;;
    --pgo-generate)
      if [[ $# -lt 2 || -z "$2" || "$2" == -* ]]; then printf '%s\n' "$usage" >&2; exit 2; fi
      if [[ "$pgo_mode" != "OFF" ]]; then printf '%s\n' 'build-linux: --pgo-generate and --pgo-use are mutually exclusive' >&2; exit 2; fi
      pgo_mode="GENERATE"
      pgo_dir="$2"
      shift
      ;;
    --pgo-use)
      if [[ $# -lt 2 || -z "$2" || "$2" == -* ]]; then printf '%s\n' "$usage" >&2; exit 2; fi
      if [[ "$pgo_mode" != "OFF" ]]; then printf '%s\n' 'build-linux: --pgo-generate and --pgo-use are mutually exclusive' >&2; exit 2; fi
      pgo_mode="USE"
      pgo_profile="$2"
      shift
      ;;
    --host-lto) host_lto="THIN" ;;
    --skip-tests) run_tests=0 ;;
    Debug|Release) configuration="$argument" ;;
    *) printf '%s\n' "$usage" >&2; exit 2 ;;
  esac
  shift
done
case "$configuration" in
  Debug) build_dir="$repo_dir/build-linux" ;;
  Release) build_dir="$repo_dir/build-linux-release" ;;
esac
options=(-DAGNI_HOST_PGO_MODE="$pgo_mode" -DAGNI_HOST_LTO="$host_lto")
if [[ "$pgo_mode" == "GENERATE" ]]; then
  options+=(-DAGNI_HOST_PGO_DIR="$pgo_dir")
elif [[ "$pgo_mode" == "USE" ]]; then
  options+=(-DAGNI_HOST_PGO_PROFILE="$pgo_profile")
fi
case "$variant" in
  # ASan + UBSan over the compiler and its unit tests; ctest runs the whole suite under them.
  asan) build_dir="$repo_dir/build-linux-asan"; options+=(-DAGNI_SANITIZE=ON) ;;
  # ThreadSanitizer (P1c 13, G10): the whole suite, races in the parallel codegen pool fail it
  # (a report makes the process exit 66).
  tsan) build_dir="$repo_dir/build-linux-tsan"; options+=(-DAGNI_SANITIZE_THREAD=ON) ;;
  # libFuzzer harnesses (bin: agni-fuzz-<stage>); no tests, fuzz runs are started by hand.
  fuzz) build_dir="$repo_dir/build-linux-fuzz"; options+=(-DAGNI_FUZZ=ON -DBUILD_TESTING=OFF) ;;
esac
if [[ -n "$variant" && "$configuration" == "Release" ]]; then
  build_dir="$build_dir-release"
fi
cxx="${AGNI_CXX:-/usr/bin/clang++-23}"
clang="${AGNI_CLANG:-/usr/bin/clang-23}"
llvm_version="${AGNI_LLVM_VERSION:-}"
if [[ -z "$llvm_version" ]]; then
  llvm_version=$(python3 -I -c 'import json,sys;print(json.load(sys.stdin)["local"]["Linux"])' \
    < "$repo_dir/cmake/HostToolchains.json")
fi
nproc_val="$(nproc 2>/dev/null || echo 4)"
default_jobs=$(( nproc_val > 16 ? 16 : nproc_val ))
jobs="${AGNI_BUILD_JOBS:-$default_jobs}"
cmake -S "$repo_dir" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE="$configuration" \
  -DCMAKE_CXX_COMPILER="$cxx" \
  -DAGNI_CLANG="$clang" \
  -DAGNI_LLVM_VERSION="$llvm_version" \
  "${options[@]}"
cmake --build "$build_dir" --parallel "$jobs"
if [[ "$variant" != "fuzz" && "$run_tests" == 1 ]]; then
  # The std examples and integration tests link the staged libraries beside agni.
  export AGNI_BUILD_JOBS="$jobs"
  AGNI_CLANG="$clang" python3 -I "$repo_dir/scripts/stage_vendors.py" "$build_dir" --fetch
  # D292: gdb / cdb cases (label debugger-ext) run in their own gate (gates.ps1 G11), not here.
  # perf-target: a known-red perf goal (frontend-scaling until a2b), run on demand with `ctest -L perf-target`.
  if [[ "$variant" == "tsan" ]]; then
    ctest_jobs="${AGNI_CTEST_JOBS:-1}"
  else
    ctest_jobs="${AGNI_CTEST_JOBS:-$default_jobs}"
  fi
  ctest --test-dir "$build_dir" -j "$ctest_jobs" -LE 'debugger-ext|perf-target' --output-on-failure
fi
# Second TSan check: a report printed by a test that tolerates stderr noise (exit 0) must still fail G10.
if [[ "$variant" == "tsan" && "$run_tests" == 1 ]]; then
  # No log = nothing was checked (ctest wrote elsewhere or ran nothing): fail, never pass silently.
  if [[ ! -f "$build_dir/Testing/Temporary/LastTest.log" ]]; then
    printf '%s\n' "build-linux: no ctest log at $build_dir/Testing/Temporary/LastTest.log to check for ThreadSanitizer reports" >&2
    exit 1
  fi
  if grep -q 'WARNING: ThreadSanitizer' "$build_dir/Testing/Temporary/LastTest.log"; then
    printf '%s\n' 'build-linux: ThreadSanitizer reported in the ctest log' >&2
    exit 1
  fi
fi
