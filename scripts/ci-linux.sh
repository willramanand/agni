#!/usr/bin/env bash
# Linux Release build and one Fast shard (x86_64 or aarch64), bootstrap/extended lanes,
# or the independent C++ quality gate.
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
mode=${2:-fast}
case "$mode" in
  fast|bootstrap|extended|--quality) ;;
  *) echo 'Usage: ci-linux.sh shard-0|shard-1|release|VERSION [fast|bootstrap|extended|--quality]' >&2; exit 2 ;;
esac

host_arch=$(uname -m)
case "$host_arch" in
  x86_64)
    arch_label="x64"
    llvm_arch="X64"
    ;;
  aarch64|arm64)
    host_arch="aarch64"
    arch_label="arm64"
    llvm_arch="ARM64"
    ;;
  *)
    echo "Unsupported Linux host architecture: $host_arch" >&2
    exit 2
    ;;
esac

pin=$(python3 -IB "$repo/scripts/host_toolchain.py" Linux "${1:-}")
read -r version digest shard <<< "$pin"
if [[ "$host_arch" == "aarch64" ]]; then
  arm_digest=$(python3 -IB - "$repo/cmake/HostToolchains.json" "$version" <<'PY'
import json, pathlib, sys
pins = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
entry = pins.get("versions", {}).get(sys.argv[2], {})
print(entry.get("linux_arm64_sha256", ""))
PY
)
  digest="${AGNI_CI_LLVM_SHA256:-$arm_digest}"
  if [[ ! "$digest" =~ ^[0-9a-f]{64}$ ]]; then
    echo "Missing pinned SHA256 for LLVM $version Linux ARM64 (set AGNI_CI_LLVM_SHA256 or linux_arm64_sha256 in HostToolchains.json)" >&2
    exit 2
  fi
fi

if [[ "$host_arch" == "aarch64" && ( "$mode" == "bootstrap" || "$mode" == "extended" ) ]]; then
  pwsh=$(command -v pwsh || true)
else
  pwsh=$(command -v pwsh) || { echo 'PowerShell 7 is required for the gate tests' >&2; exit 1; }
fi
work=$(mktemp -d "${RUNNER_TEMP:-/tmp}/agni-ci-${arch_label}.XXXXXXXX")
echo "Linux ${arch_label} (${host_arch}) Release, Clang $version, $mode in $work"
cd "$work"

# A local archive directory permits a repeat without another download. Always
# check the digest of the local copy and never execute a downloaded installer.
fetch() {
  local name=$1 url=$2 hash=$3
  if [[ -n "${AGNI_CI_DOWNLOADS:-}" ]]; then
    cp -- "$AGNI_CI_DOWNLOADS/$name" "$name"
  else
    curl --fail --silent --show-error --location --proto '=https' --proto-redir '=https' \
      --retry 2 --max-time 600 --output "$name" "$url"
  fi
  echo "$hash  $name" | sha256sum --check -
}

# Verify CTest inventory (-N): fail on zero discovery or missing required IDs.
check_ctest_inventory() {
  local build_dir=$1
  local required_csv=${AGNI_REQUIRED_TEST_IDS:-}
  python3 -IB - "$build_dir" "$required_csv" <<'PY'
import pathlib, re, subprocess, sys

build_dir = sys.argv[1]
required = [x.strip() for x in sys.argv[2].split(",") if x.strip()]
proc = subprocess.run(
    ["ctest", "--test-dir", build_dir, "-N"],
    capture_output=True, text=True, check=True,
)
names = []
for line in proc.stdout.splitlines():
    m = re.match(r"^\s*Test\s+#\d+:\s+(\S+)\s*$", line)
    if m:
        names.append(m.group(1))
total_match = re.search(r"Total Tests:\s+(\d+)", proc.stdout)
total = int(total_match.group(1)) if total_match else len(names)
if total == 0 or not names:
    raise SystemExit("CTest inventory check failed: zero tests discovered")
if len(names) != len(set(names)):
    raise SystemExit("CTest inventory check failed: duplicate test IDs discovered")
name_set = set(names)
missing = sorted(r for r in required if r not in name_set)
if missing:
    raise SystemExit(f"CTest inventory check failed: missing required IDs: {missing}")
print(f"CTest inventory OK: {total} tests discovered", flush=True)
PY
}

# Reject any skipped test not explicitly listed in AGNI_APPROVED_SKIPS.
check_unapproved_skips() {
  local log_file=$1
  local approved_csv=${AGNI_APPROVED_SKIPS:-}
  python3 -IB - "$log_file" "$approved_csv" <<'PY'
import pathlib, re, sys

text = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
approved = {x.strip() for x in sys.argv[2].split(",") if x.strip()}
skipped = set()
for line in text.splitlines():
    # Match CTest summary lines such as: "12/158 Test #12: editor-grammars ...***Skipped   0.01 sec"
    m = re.search(r"Test\s+#\d+:\s+(\S+)\s+.*\*\*\*Skipped\b", line)
    if m:
        skipped.add(m.group(1))
    # Match indented skip list lines under "The following tests did not run:" / "Skipped:"
    m2 = re.match(r"^\s+\d+\s+-\s+(\S+)\s+\(Skipped\)\s*$", line)
    if m2:
        skipped.add(m2.group(1))
unapproved = sorted(skipped - approved)
if unapproved:
    raise SystemExit(f"Unapproved skipped tests detected: {unapproved}")
if skipped:
    print(f"Approved skips observed: {sorted(skipped)}", flush=True)
PY
}

bundle="LLVM-$version-Linux-${llvm_arch}"
if [[ "$mode" == --quality ]]; then
  mkdir -p build/.cmake/api/v1/query
  touch build/.cmake/api/v1/query/codemodel-v2
fi

toolchain_cache="${AGNI_CI_TOOLCHAIN_CACHE:-}"
toolchain_key="${host_arch}-${version}-${digest}-${mode}-cov-dap"
toolchain_root=""
if [[ -n "$toolchain_cache" ]] \
  && [[ -f "$toolchain_cache/.ready" ]] \
  && [[ "$(< "$toolchain_cache/.ready")" == "$toolchain_key" ]] \
  && [[ -f "$toolchain_cache/$bundle/lib/libLLVM-23.so" ]] \
  && [[ -x "$toolchain_cache/$bundle/bin/llvm-cov" ]] \
  && [[ -x "$toolchain_cache/python/bin/python3" ]]; then
  toolchain_root="$toolchain_cache"
  echo "Reusing cached LLVM and Python toolchain ($toolchain_key) from $toolchain_cache"
else
  extra=()
  if [[ "$mode" == --quality ]]; then
    extra=("$bundle/bin/clang-format" "$bundle/bin/clang-tidy")
  fi
  fetch "llvm-${arch_label}-${version}.tar.zst" \
    "https://github.com/llvm/llvm-project/releases/download/llvmorg-$version/$bundle.tar.zst" "$digest"
  zstd -dc --long=30 "llvm-${arch_label}-${version}.tar.zst" | tar -xf - --wildcards \
    "${extra[@]}" \
    "$bundle"/bin/{clang,clang++,clang-23,ld.lld,lld} \
    "$bundle"/bin/lldb* \
    "$bundle"/bin/llvm-{ar,ranlib,nm,config,symbolizer,dwarfdump,objdump,objcopy,readobj,profdata,cov} \
    "$bundle"/lib/{'libLLVM*.a','libPolly*.a','libclang.so*','liblldb.so*','python3.14/*','clang/*'}
  bin="$work/$bundle/bin"
  lib="$work/$bundle/lib"
  # The runtime benchmark also looks for Ubuntu's versioned tool beside clang.
  ln -s llvm-objdump "$bin/llvm-objdump-23"

  # The releases ship static LLVM components. Produce the shared library agni
  # opens by absolute path. Keep the C entry points, but omit standalone drivers
  # that would register duplicate command line options when the library loads.
  "$bin/llvm-config" --link-static --libnames > components
  read -r -a libraries < components
  "$bin/clang++" -fuse-ld=lld -shared -Wl,-z,defs \
    -Wl,--whole-archive "${libraries[@]/#/$lib/}" -Wl,--no-whole-archive \
    -lrt -ldl -lm -l:libz.so.1 -l:libzstd.so.1 -l:libxml2.so.2 -o "$lib/libLLVM-23.so"

  # LLDB's embedded interpreter requires 3.14. Isolate it from the system Python
  # that runs CTest and the vendor recipes.
  if [[ "$host_arch" == "x86_64" ]]; then
    py_url="${AGNI_CI_PYTHON_URL:-https://github.com/actions/python-versions/releases/download/3.14.11-48195171397/python-3.14.11-linux-24.04-x64.tar.gz}"
    py_hash="${AGNI_CI_PYTHON_SHA256:-ded22299dc644bb22b77e27ab224515d19b8488b8bae5693b1504c1fe0926636}"
  else
    py_url="${AGNI_CI_PYTHON_URL:-https://github.com/actions/python-versions/releases/download/3.14.11-48195171397/python-3.14.11-linux-24.04-arm64.tar.gz}"
    py_hash="${AGNI_CI_PYTHON_SHA256:-f6f26630891d5a650add41f63b3a080bfae99a60c178c564cedc2d6440081f5e}"
    if [[ -z "$py_url" || ! "$py_hash" =~ ^[0-9a-f]{64}$ ]]; then
      echo "Missing pinned Python 3.14 archive URL/SHA256 for Linux ARM64 (set AGNI_CI_PYTHON_URL and AGNI_CI_PYTHON_SHA256)" >&2
      exit 2
    fi
  fi
  fetch "python-${arch_label}.tar.gz" "$py_url" "$py_hash"
  mkdir python
  tar -xzf "python-${arch_label}.tar.gz" -C python
  toolchain_root="$work"

  if [[ -n "$toolchain_cache" ]]; then
    mkdir -p "$toolchain_cache"
    rm -rf "$toolchain_cache/.ready" "$toolchain_cache/.ready.tmp" \
      "$toolchain_cache/$bundle.tmp" "$toolchain_cache/python.tmp"
    cp -a "$work/$bundle" "$toolchain_cache/$bundle.tmp"
    cp -a "$work/python" "$toolchain_cache/python.tmp"
    rm -rf "$toolchain_cache/$bundle" "$toolchain_cache/python"
    mv "$toolchain_cache/$bundle.tmp" "$toolchain_cache/$bundle"
    mv "$toolchain_cache/python.tmp" "$toolchain_cache/python"
    printf '%s\n' "$toolchain_key" > "$toolchain_cache/.ready.tmp"
    mv "$toolchain_cache/.ready.tmp" "$toolchain_cache/.ready"
  fi
fi

bin="$toolchain_root/$bundle/bin"
lib="$toolchain_root/$bundle/lib"
py_home="$toolchain_root/python"
export PATH="$bin:$PATH"
{
  echo '#!/usr/bin/env bash'
  printf 'export PYTHONHOME=%q LD_LIBRARY_PATH=%q\n' "$py_home" "$py_home/lib"
  printf "exec %q \"\$@\"\n" "$bin/lldb"
} > "$work/lldb"
chmod +x "$work/lldb"
"$work/lldb" -b -o "script import lldb,sys;print(sys.version)" -o quit
export AGNI_LLDB="$work/lldb"
if [[ -x "$bin/lldb-dap" ]]; then
  {
    echo '#!/usr/bin/env bash'
    printf 'export PYTHONHOME=%q LD_LIBRARY_PATH=%q\n' "$py_home" "$py_home/lib"
    printf "exec %q \"\$@\"\n" "$bin/lldb-dap"
  } > "$work/lldb-dap"
  chmod +x "$work/lldb-dap"
  export AGNI_LLDB_DAP="$work/lldb-dap"
fi

export AGNI_CLANG="$bin/clang" AGNI_CXX="$bin/clang++" AGNI_LLVM_VERSION="$version"
export AGNI_LLVM_AR="$bin/llvm-ar" AGNI_LLVM_NM="$bin/llvm-nm"
export AGNI_LLVM_COV="$bin/llvm-cov" AGNI_LLVM_PROFDATA="$bin/llvm-profdata"
ci_jobs=$(nproc 2>/dev/null || echo 2)
(( ci_jobs > 4 )) && ci_jobs=4
export AGNI_BUILD_JOBS="${AGNI_BUILD_JOBS:-$ci_jobs}" AGNI_TIDY_JOBS="${AGNI_TIDY_JOBS:-$ci_jobs}" AGNI_VENDOR_CACHE="$work/build/vendor-cache"

cmake_launcher=()
if [[ "$mode" != --quality ]] && command -v ccache >/dev/null 2>&1; then
  cmake_launcher=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
fi
print_ccache_stats() {
  if [[ "$mode" != --quality ]] && command -v ccache >/dev/null 2>&1; then
    ccache -s || true
  fi
}

cmake_pwsh=()
if [[ -n "$pwsh" ]]; then
  cmake_pwsh=(-DAGNI_PWSH="$pwsh")
fi
cmake -S "$repo" -B build -G Ninja -DCMAKE_BUILD_TYPE=Release "${cmake_pwsh[@]}" \
  "${cmake_launcher[@]}" \
  -DCMAKE_CXX_COMPILER="$AGNI_CXX" -DAGNI_CLANG="$AGNI_CLANG" -DAGNI_LLVM_VERSION="$version" \
  -DAGNI_LLVM_AR="$AGNI_LLVM_AR" -DAGNI_LLVM_NM="$AGNI_LLVM_NM" \
  -DAGNI_LLD="$bin/ld.lld" -DAGNI_LLDB="$work/lldb" -DAGNI_LLVM_SYMBOLIZER="$bin/llvm-symbolizer" \
  -DAGNI_LLVM_LIBRARY="$lib/libLLVM-23.so" -DAGNI_LIBCLANG_LIBRARY="$lib/libclang.so"

if [[ "$mode" == --quality ]]; then
  quality_shard="${AGNI_QUALITY_SHARD:-}"
  shard_kind="all"
  shard_spec=""
  shard_index=""
  if [[ "$quality_shard" == "host" ]]; then
    shard_kind="host"
  elif [[ "$quality_shard" =~ ^host-standard:([0-9]+)/([0-9]+)$ ]]; then
    shard_kind="host-standard"
    shard_index=$((10#${BASH_REMATCH[1]}))
    shard_total=$((10#${BASH_REMATCH[2]}))
    shard_spec="${shard_index}/${shard_total}"
    if (( shard_total == 0 || shard_index >= shard_total )); then
      echo "Invalid AGNI_QUALITY_SHARD: $quality_shard (require 0 <= INDEX < TOTAL)" >&2
      exit 2
    fi
  elif [[ -n "$quality_shard" ]]; then
    if [[ ! "$quality_shard" =~ ^([0-9]+)/([0-9]+)$ ]]; then
      echo "Invalid AGNI_QUALITY_SHARD: $quality_shard (expected host, host-standard:INDEX/TOTAL, or INDEX/TOTAL)" >&2
      exit 2
    fi
    shard_kind="tidy"
    shard_index=$((10#${BASH_REMATCH[1]}))
    shard_total=$((10#${BASH_REMATCH[2]}))
    shard_spec="${shard_index}/${shard_total}"
    if (( shard_total == 0 || shard_index >= shard_total )); then
      echo "Invalid AGNI_QUALITY_SHARD: $quality_shard (require 0 <= INDEX < TOTAL)" >&2
      exit 2
    fi
  fi

  if [[ "$shard_kind" == "all" || "$shard_kind" == "host" ]]; then
    python3 -IB "$repo/scripts/check_compiler_graph.py" --build-dir build --config Release \
      --report build/compiler-graph.json
    python3 -IB "$repo/tests/test_compiler_graph.py"
    python3 -IB "$repo/tests/test_compiler_layers.py"
    python3 -IB "$repo/scripts/check_compiler_layers.py"
    ctest --test-dir build -R '^(check-cpp-tests|lowering-escapes|lowering-escapes-selftest|cpp-source-tests)$' \
      --no-tests=error --output-on-failure
    if [[ "$shard_kind" == "all" ]]; then
      cmake --build build --parallel "$AGNI_BUILD_JOBS" --target quality-inputs
      host_args=(
        --build-dir build
        --config Release
        --report build/host-coverage-Release.json
      )
      if [[ -n "${AGNI_TIDY_CHANGED_SINCE:-}" ]]; then
        host_args+=(--changed-since "$AGNI_TIDY_CHANGED_SINCE")
      fi
      python3 -IB "$repo/scripts/check_host_standard.py" "${host_args[@]}"
    fi
    cmake --build build --parallel "$AGNI_BUILD_JOBS"
    python3 -IB "$repo/scripts/check_compiler_layers.py" --build-dir build --config Release \
      --report build/compiler-layers.json
    check_cpp_args=(
      --build-dir build
      --config Release
      --coverage-report build/quality-coverage-Release.json
    )
    if [[ "$shard_kind" == "host" ]]; then
      check_cpp_args+=(--format-only)
    elif [[ -n "${AGNI_TIDY_CHANGED_SINCE:-}" ]]; then
      check_cpp_args+=(--changed-since "$AGNI_TIDY_CHANGED_SINCE")
    fi
    python3 -IB "$repo/scripts/check_cpp.py" "${check_cpp_args[@]}"
  elif [[ "$shard_kind" == "host-standard" ]]; then
    cmake --build build --parallel "$AGNI_BUILD_JOBS" --target quality-inputs
    host_args=(
      --build-dir build
      --config Release
      --shard "$shard_spec"
      --report "build/host-coverage-Release-shard-${shard_index}.json"
    )
    if [[ -n "${AGNI_TIDY_CHANGED_SINCE:-}" ]]; then
      host_args+=(--changed-since "$AGNI_TIDY_CHANGED_SINCE")
    fi
    python3 -IB "$repo/scripts/check_host_standard.py" "${host_args[@]}"
  else
    cmake --build build --parallel "$AGNI_BUILD_JOBS" --target quality-inputs
    check_cpp_args=(
      --build-dir build
      --config Release
      --tidy-only
      --shard "$shard_spec"
      --coverage-report "build/quality-coverage-Release-shard-${shard_index}.json"
    )
    if [[ -n "${AGNI_TIDY_CHANGED_SINCE:-}" ]]; then
      check_cpp_args+=(--changed-since "$AGNI_TIDY_CHANGED_SINCE")
    fi
    python3 -IB "$repo/scripts/check_cpp.py" "${check_cpp_args[@]}"
  fi
  exit 0
fi

if [[ "$mode" == bootstrap ]]; then
  cmake --build build --parallel "$AGNI_BUILD_JOBS" --target \
    agni agni-target-tests agni-target-plan-tests agni-runtime-embed-tests agni-c-abi-type-tests agni-c-abi-probe
  print_ccache_stats
  check_ctest_inventory "$work/build"
  ctest --test-dir "$work/build" -R '^(target-model|target-plan|runtime-embed|c-abi-types|c-abi-ir|std-policy)$' \
    --no-tests=error --output-on-failure 2>&1 | tee "$work/ctest-bootstrap.log"
  check_unapproved_skips "$work/ctest-bootstrap.log"
  exit 0
fi

cmake --build build --parallel "$AGNI_BUILD_JOBS"
print_ccache_stats
check_ctest_inventory "$work/build"

vendor_stage_cache="${AGNI_VENDOR_STAGE_CACHE:-}"
used_cached_vendor_stage=0
if [[ -n "$vendor_stage_cache" ]] && [[ -d "$vendor_stage_cache/vendor-stage" ]] && [[ -d "$vendor_stage_cache/vendor-cache" ]]; then
  if python3 -I - "$repo/scripts" "$vendor_stage_cache/vendor-stage" <<'PY'
import pathlib
import sys

sys.path.insert(0, sys.argv[1])
import stage_vendors

stage = pathlib.Path(sys.argv[2])
stage_vendors.check_stage(stage)
present = {p.name for p in stage.iterdir()}
expected = set(stage_vendors.LIBRARIES)
if present != expected:
    raise SystemExit(f"incomplete vendor stage: missing {sorted(expected - present)}")
PY
  then
    echo "Reusing cached vendor-stage and vendor-cache from $vendor_stage_cache"
    cp -a "$vendor_stage_cache/vendor-stage" "$work/build/vendor-stage"
    cp -a "$vendor_stage_cache/vendor-cache" "$work/build/vendor-cache"
    used_cached_vendor_stage=1
  else
    echo "Cached vendor-stage invalid; rebuilding" >&2
    rm -rf "$vendor_stage_cache/vendor-stage" "$vendor_stage_cache/vendor-cache"
  fi
fi
if (( used_cached_vendor_stage == 0 )); then
  python3 -I "$repo/scripts/stage_vendors.py" "$work/build" --fetch
  if [[ -n "$vendor_stage_cache" ]]; then
    mkdir -p "$vendor_stage_cache"
    rm -rf "$vendor_stage_cache/vendor-stage.tmp" "$vendor_stage_cache/vendor-stage" \
      "$vendor_stage_cache/vendor-cache.tmp" "$vendor_stage_cache/vendor-cache"
    cp -a "$work/build/vendor-stage" "$vendor_stage_cache/vendor-stage.tmp"
    cp -a "$work/build/vendor-cache" "$vendor_stage_cache/vendor-cache.tmp"
    mv "$vendor_stage_cache/vendor-stage.tmp" "$vendor_stage_cache/vendor-stage"
    mv "$vendor_stage_cache/vendor-cache.tmp" "$vendor_stage_cache/vendor-cache"
  fi
fi

python3 -IB "$repo/scripts/test_site_examples.py" "$work/build/agni"
python3 -IB "$repo/scripts/test_release_plan.py"
if [[ "$mode" == extended ]]; then
  ctest --test-dir "$work/build" -C Release -L '^fast$' -j "$(nproc)" --no-tests=error --output-on-failure \
    2>&1 | tee "$work/ctest-extended.log"
  check_unapproved_skips "$work/ctest-extended.log"
  ctest --test-dir "$work/build" -R '^(std-policy|perf-gate)$' --no-tests=error --output-on-failure \
    2>&1 | tee "$work/ctest-gates.log"
  check_unapproved_skips "$work/ctest-gates.log"
  exit 0
fi
python3 -I "$repo/scripts/ci_linux_fast.py" "$work/build" "$shard" 2>&1 | tee "$work/ctest-fast.log"
check_unapproved_skips "$work/ctest-fast.log"
if [[ "$shard" == 1 ]]; then
  ctest --test-dir "$work/build" -R '^std-policy$' --no-tests=error --output-on-failure \
    2>&1 | tee "$work/ctest-policy.log"
  check_unapproved_skips "$work/ctest-policy.log"
fi
# Check the exact counters against the original upstream LLVM reference.
ctest --test-dir "$work/build" -R '^perf-gate$' --no-tests=error --output-on-failure \
  2>&1 | tee "$work/ctest-perf.log"
check_unapproved_skips "$work/ctest-perf.log"
