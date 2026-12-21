#!/usr/bin/env bash
# Linux x64 Release build and one Fast shard, or the independent C++ quality gate.
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
mode=${2:-fast}
case "$mode" in
  fast|--quality) ;;
  *) echo 'Usage: ci-linux.sh shard-0|shard-1|release|VERSION [--quality]' >&2; exit 2 ;;
esac
pin=$(python3 -IB "$repo/scripts/host_toolchain.py" Linux "${1:-}")
read -r version digest shard <<< "$pin"
pwsh=$(command -v pwsh) || { echo 'PowerShell 7 is required for the gate tests' >&2; exit 1; }
work=$(mktemp -d "${RUNNER_TEMP:-/tmp}/agni-ci.XXXXXXXX")
echo "Linux x64 Release, Clang $version, $mode in $work"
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

bundle="LLVM-$version-Linux-X64"
extra=()
if [[ "$mode" == --quality ]]; then
  extra=("$bundle/bin/clang-format" "$bundle/bin/clang-tidy")
  mkdir -p build/.cmake/api/v1/query
  touch build/.cmake/api/v1/query/codemodel-v2
fi
fetch "llvm-$version.tar.zst" \
  "https://github.com/llvm/llvm-project/releases/download/llvmorg-$version/$bundle.tar.zst" "$digest"
zstd -dc --long=30 "llvm-$version.tar.zst" | tar -xf - --wildcards \
  "${extra[@]}" \
  "$bundle"/bin/{clang,clang++,clang-23,ld.lld,lld,lldb,lldb-server,lldb-argdumper} \
  "$bundle"/bin/llvm-{ar,ranlib,nm,config,symbolizer,dwarfdump,objdump,objcopy,readobj} \
  "$bundle"/lib/{'libLLVM*.a','libPolly*.a','libclang.so*','liblldb.so*','python3.14/*','clang/*'}
bin="$work/$bundle/bin"
lib="$work/$bundle/lib"
export PATH="$bin:$PATH"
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
fetch python.tar.gz \
  'https://github.com/actions/python-versions/releases/download/3.14.11-48195171397/python-3.14.11-linux-24.04-x64.tar.gz' \
  ded22299dc644bb22b77e27ab224515d19b8488b8bae5693b1504c1fe0926636
mkdir python
tar -xzf python.tar.gz -C python
{
  echo '#!/usr/bin/env bash'
  printf 'export PYTHONHOME=%q LD_LIBRARY_PATH=%q\n' "$work/python" "$work/python/lib"
  printf "exec %q \"\$@\"\n" "$bin/lldb"
} > "$work/lldb"
chmod +x "$work/lldb"
"$work/lldb" -b -o "script import lldb,sys;print(sys.version)" -o quit

export AGNI_CLANG="$bin/clang" AGNI_CXX="$bin/clang++" AGNI_LLVM_VERSION="$version"
export AGNI_LLVM_AR="$bin/llvm-ar" AGNI_LLVM_NM="$bin/llvm-nm"
ci_jobs=$(nproc 2>/dev/null || echo 2)
(( ci_jobs > 4 )) && ci_jobs=4
export AGNI_BUILD_JOBS="${AGNI_BUILD_JOBS:-$ci_jobs}" AGNI_TIDY_JOBS="${AGNI_TIDY_JOBS:-$ci_jobs}" AGNI_VENDOR_CACHE="$work/build/vendor-cache"
cmake -S "$repo" -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DAGNI_PWSH="$pwsh" \
  -DCMAKE_CXX_COMPILER="$AGNI_CXX" -DAGNI_CLANG="$AGNI_CLANG" -DAGNI_LLVM_VERSION="$version" \
  -DAGNI_LLVM_AR="$AGNI_LLVM_AR" -DAGNI_LLVM_NM="$AGNI_LLVM_NM" \
  -DAGNI_LLD="$bin/ld.lld" -DAGNI_LLDB="$work/lldb" -DAGNI_LLVM_SYMBOLIZER="$bin/llvm-symbolizer" \
  -DAGNI_LLVM_LIBRARY="$lib/libLLVM-23.so" -DAGNI_LIBCLANG_LIBRARY="$lib/libclang.so"
if [[ "$mode" == --quality ]]; then
  python3 -IB "$repo/scripts/check_compiler_graph.py" --build-dir build --config Release \
    --report build/compiler-graph.json
  python3 -IB "$repo/tests/test_compiler_graph.py"
  python3 -IB "$repo/tests/test_compiler_layers.py"
  python3 -IB "$repo/scripts/check_compiler_layers.py"
  ctest --test-dir build -R '^(check-cpp-tests|lowering-escapes|lowering-escapes-selftest|cpp-source-tests)$' \
    --no-tests=error --output-on-failure
  cmake --build build --target host-standard
  cmake --build build --parallel "$AGNI_BUILD_JOBS"
  python3 -IB "$repo/scripts/check_compiler_layers.py" --build-dir build --config Release \
    --report build/compiler-layers.json
  cmake --build build --parallel "$AGNI_BUILD_JOBS" --target quality
  exit 0
fi
cmake --build build --parallel "$AGNI_BUILD_JOBS"
python3 -I "$repo/scripts/stage_vendors.py" "$work/build" --fetch
python3 -IB "$repo/scripts/test_site_examples.py" "$work/build/agni"
python3 -IB "$repo/scripts/test_release_plan.py"
python3 -I "$repo/scripts/ci_linux_fast.py" "$work/build" "$shard"
if [[ "$shard" == 1 ]]; then
  ctest --test-dir "$work/build" -R '^std-policy$' --no-tests=error --output-on-failure
fi
# Check the exact counters against the original upstream LLVM reference.
ctest --test-dir "$work/build" -R '^perf-gate$' --no-tests=error --output-on-failure
