# Benchmark project generator (docs/history.md#fast-builds step 1): 10 builds, so not "fast".
# The C twin links with plain clang, so it gets the configured SDK paths ("|"-joined: a CMake
# list would split into separate arguments; prefixed so an empty value is never dropped) and
# passes without a vcvars shell.
string(REPLACE ";" "|" AGNI_GEN_TEST_INCLUDE "${AGNI_HOST_INCLUDE}")
string(REPLACE ";" "|" AGNI_GEN_TEST_LIB "${AGNI_HOST_LIB}")
# Reference twins (step 2): optional toolchains; a missing one is reported and skipped.
find_program(AGNI_BENCH_CARGO cargo)
find_program(AGNI_BENCH_GO go)
find_program(AGNI_BENCH_C3C c3c HINTS "C:/Program Files/c3")
set(AGNI_BENCH_NINJA "")
if(CMAKE_GENERATOR MATCHES "Ninja")
  set(AGNI_BENCH_NINJA "${CMAKE_MAKE_PROGRAM}")
endif()
set(AGNI_BENCH_TOOLS "ninja=${AGNI_BENCH_NINJA}" "cargo=$<$<BOOL:${AGNI_BENCH_CARGO}>:${AGNI_BENCH_CARGO}>"
  "go=$<$<BOOL:${AGNI_BENCH_GO}>:${AGNI_BENCH_GO}>" "c3c=$<$<BOOL:${AGNI_BENCH_C3C}>:${AGNI_BENCH_C3C}>")
add_test(NAME gen-project COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gen_project.py" "$<TARGET_FILE:agni>" "${AGNI_CLANG}" "${CMAKE_CURRENT_BINARY_DIR}/test-gen-work" "include=${AGNI_GEN_TEST_INCLUDE}" "lib=${AGNI_GEN_TEST_LIB}" ${AGNI_BENCH_TOOLS})
add_test(NAME check-cpp-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_check_cpp.py"
  "${CMAKE_CURRENT_BINARY_DIR}/test-check-cpp-work")
add_test(NAME bench-incremental-harness COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/everyday/test_incremental.py")
set_tests_properties(bench-incremental-harness PROPERTIES LABELS fast TIMEOUT 60)
add_test(NAME features-inventory COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_features.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-features-work")
set_tests_properties(features-inventory PROPERTIES LABELS fast TIMEOUT 600)
if(NOT AGNI_LIBCLANG_LIBRARY)
  set_tests_properties(features-inventory PROPERTIES ENVIRONMENT "AGNI_TEST_NO_LIBCLANG=1")
endif()
add_test(NAME work-dirs COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_work_dirs.py")
set_tests_properties(work-dirs PROPERTIES LABELS fast TIMEOUT 300)
# Timeout scaling and heavy-gate lock checks; only where pwsh is installed.
find_program(AGNI_PWSH NAMES pwsh)
if(AGNI_PWSH)
  add_test(NAME gates-timeout-scale COMMAND "${AGNI_PWSH}" -NoProfile -File
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gates_timeout_scale.ps1" "${Python3_EXECUTABLE}")
  set_tests_properties(gates-timeout-scale PROPERTIES LABELS fast TIMEOUT 60)
  add_test(NAME heavy-gate-lock COMMAND "${AGNI_PWSH}" -NoProfile -File
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_heavy_gate_lock.ps1" "${CMAKE_CURRENT_BINARY_DIR}/test-heavy-gate-lock-work")
  set_tests_properties(heavy-gate-lock PROPERTIES LABELS fast TIMEOUT 180)
endif()
# Build benchmark end to end at 10k, one sample, O0: every scenario, every available twin.
add_test(NAME bench-builds COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/benchmark_builds.py"
  --agni "$<TARGET_FILE:agni>" --baseline-agni "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/test-bench-work"
  --out "${CMAKE_CURRENT_BINARY_DIR}/test-bench-work/result.json" --label test --sizes 10k --opts O0 --samples 1
  --clang "${AGNI_CLANG}" "--ninja=${AGNI_BENCH_NINJA}" "--cargo=$<$<BOOL:${AGNI_BENCH_CARGO}>:${AGNI_BENCH_CARGO}>"
  "--go=$<$<BOOL:${AGNI_BENCH_GO}>:${AGNI_BENCH_GO}>" "--c3c=$<$<BOOL:${AGNI_BENCH_C3C}>:${AGNI_BENCH_C3C}>"
  "--include=${AGNI_GEN_TEST_INCLUDE}" "--lib=${AGNI_GEN_TEST_LIB}" --check
  --lease "${CMAKE_CURRENT_BINARY_DIR}/test-bench-work/host-lease.json" --lease-owner ctest)
# Perf counter gate: exact `--timings` counters of the 10k project vs benchmarks/perf-gate/expected.json.
add_test(NAME perf-gate COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/perf_gate.py"
  --agni "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/perf-gate-work")
set_tests_properties(perf-gate PROPERTIES LABELS perf-gate)
# Differential incremental-build fuzz smoke: committed regressions plus 10 seeded sequences.
add_test(NAME incremental-fuzz-smoke COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/incremental_fuzz.py"
  --agni "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/incremental-fuzz-work"
  --replay "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/incremental/regressions.json"
  --sequences 10 --max-ops 4 --lines 1500 --modules 5 --flags --reexport --static --conform --annotations)
set_tests_properties(incremental-fuzz-smoke PROPERTIES LABELS fast)
add_test(NAME perf-gate-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_gate.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-perf-gate-work")
set_tests_properties(perf-gate-tests PROPERTIES ENVIRONMENT AGNI_TIMED_TESTS=0)
add_test(NAME perf-gate-timed COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_gate.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-perf-gate-timed-work" EndToEnd.test_timed_gate_passes_clean)
set_tests_properties(perf-gate-timed PROPERTIES LABELS perf-timed
  SKIP_REGULAR_EXPRESSION "skipped 'AGNI_TIMED_TESTS=1 not set")
# Cooperative admission budget C++ unit tests.
add_executable(agni-admission-budget-tests tests/concurrency/AdmissionBudgetTests.cpp)
target_link_libraries(agni-admission-budget-tests PRIVATE agni_concurrency Threads::Threads)
agni_host_core(agni-admission-budget-tests)
add_test(NAME admission-budget-tests COMMAND agni-admission-budget-tests)
set_tests_properties(admission-budget-tests PROPERTIES LABELS fast)
