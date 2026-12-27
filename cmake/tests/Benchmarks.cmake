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
add_test(NAME host-lease COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_host_lease.py"
  "${CMAKE_CURRENT_BINARY_DIR}/test-host-lease-work")
# P2 a2: harness children (agni fmt) die with the harness (orphans from a killed G2).
add_test(NAME job-guard COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_job_guard.py")
add_test(NAME check-cpp-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_check_cpp.py"
  "${CMAKE_CURRENT_BINARY_DIR}/test-check-cpp-work")
# T2 (D-T2.2, D-T2.3): ctest shard selection covers every test / manual chapter exactly once.
add_test(NAME ctest-shards COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctest_shard.py")
set_tests_properties(ctest-shards PROPERTIES LABELS fast TIMEOUT 60)
add_test(NAME bench-units COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bench_units.py")
add_test(NAME bench-incremental-harness COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/everyday/test_incremental.py")
set_tests_properties(bench-incremental-harness PROPERTIES LABELS fast TIMEOUT 60)
# gates.ps1 ext4 mirror (T1.2, D90): content compare + delete guard (containment, no symlinks, build*/ kept).
add_test(NAME wsl-mirror COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wsl_mirror.py")
# C batch 13: a relative WORK arg never lands in the caller's CWD (tests/work_dir.py).
add_test(NAME features-inventory COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_features.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-features-work")
set_tests_properties(features-inventory PROPERTIES LABELS fast TIMEOUT 600)
if(NOT AGNI_LIBCLANG_LIBRARY)
  set_tests_properties(features-inventory PROPERTIES ENVIRONMENT "AGNI_TEST_NO_LIBCLANG=1")
endif()
add_test(NAME work-dirs COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_work_dirs.py")
set_tests_properties(work-dirs PROPERTIES LABELS fast TIMEOUT 300)
# gates.ps1 Get-TimeoutScale + host_timing.py scale_for_busy (G2 load flake, D337); only where pwsh is.
find_program(AGNI_PWSH NAMES pwsh)
if(AGNI_PWSH)
  add_test(NAME gates-timeout-scale COMMAND "${AGNI_PWSH}" -NoProfile -File
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gates_timeout_scale.ps1" "${Python3_EXECUTABLE}")
  set_tests_properties(gates-timeout-scale PROPERTIES LABELS fast TIMEOUT 60)
  # T2 (D-T2.5): heavy-gate slots serialize two holders, a bounded wait ends CONTENDED, a killed holder frees.
  add_test(NAME heavy-gate-lock COMMAND "${AGNI_PWSH}" -NoProfile -File
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_heavy_gate_lock.ps1" "${CMAKE_CURRENT_BINARY_DIR}/test-heavy-gate-lock-work")
  set_tests_properties(heavy-gate-lock PROPERTIES LABELS fast TIMEOUT 180)
endif()
# benchmark_runtime.py struct_step: the kernel loop must call step once per iteration (live
# -O2 build + an inlined mutant that must fail).
add_test(NAME runtime-struct-step COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_runtime_struct_step.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-runtime-struct-step-work")
# Build benchmark end to end at 10k, one sample, O0 (the Debug agni as both A and B): every
# scenario, every available twin, exits checked. Minutes, so not "fast".
add_test(NAME bench-builds COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/benchmark_builds.py"
  --agni "$<TARGET_FILE:agni>" --baseline-agni "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/test-bench-work"
  --out "${CMAKE_CURRENT_BINARY_DIR}/test-bench-work/result.json" --label test --sizes 10k --opts O0 --samples 1
  --clang "${AGNI_CLANG}" "--ninja=${AGNI_BENCH_NINJA}" "--cargo=$<$<BOOL:${AGNI_BENCH_CARGO}>:${AGNI_BENCH_CARGO}>"
  "--go=$<$<BOOL:${AGNI_BENCH_GO}>:${AGNI_BENCH_GO}>" "--c3c=$<$<BOOL:${AGNI_BENCH_C3C}>:${AGNI_BENCH_C3C}>"
  "--include=${AGNI_GEN_TEST_INCLUDE}" "--lib=${AGNI_GEN_TEST_LIB}" --check
  --lease "${CMAKE_CURRENT_BINARY_DIR}/test-bench-work/host-lease.json" --lease-owner ctest)
# Perf counter gate (fast-builds step 3): exact `--timings` counters of the 10k project (cold,
# no-op, one-body) vs benchmarks/perf-gate/expected.json, ~5 s Debug. Label perf-gate:
# .githooks/pre-push runs it after the core smoke set (C++ tier). The timed A/B part is not a ctest
# (phase ends / by hand: scripts/perf_gate.py --timed).
add_test(NAME perf-gate COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/perf_gate.py"
  --agni "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/perf-gate-work")
set_tests_properties(perf-gate PROPERTIES LABELS perf-gate)
# Differential incremental-build fuzz (P1c 16): the committed regressions, then 10 seeded
# sequences on a small generated project, incremental vs clean after every op. The 500-sequence
# 10k run is a phase-end job (scripts/incremental_fuzz.py, log under tests/fuzz/incremental/).
add_test(NAME incremental-fuzz-smoke COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/incremental_fuzz.py"
  --agni "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/incremental-fuzz-work"
  --replay "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/incremental/regressions.json"
  --sequences 10 --max-ops 4 --lines 1500 --modules 5 --flags --reexport --static --conform --annotations)
set_tests_properties(incremental-fuzz-smoke PROPERTIES LABELS fast)
# Replay semantics with a stubbed build: a regression replays under its recorded max_ops and ops.
add_test(NAME incremental-fuzz-replay COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_incremental_fuzz.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/incremental-fuzz-replay-work")
set_tests_properties(incremental-fuzz-replay PROPERTIES LABELS fast)
# The gate's own tests: drift / corrupt fixtures, slow-hook parse, slowed candidate (timed, no
# lease), clean counter pass. ~1 min. The timed A/A pass + seeded 10% slowdown (~5 min) is always
# skipped here; perf-gate-timed (label perf-timed) runs it only with AGNI_TIMED_TESTS=1 (phase
# ends). Exact CPU time, paired: no host lease, any load (D194).
add_test(NAME perf-gate-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_gate.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-perf-gate-work")
set_tests_properties(perf-gate-tests PROPERTIES ENVIRONMENT AGNI_TIMED_TESTS=0)
add_test(NAME perf-gate-timed COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_gate.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-perf-gate-timed-work" EndToEnd.test_timed_gate_passes_clean)
set_tests_properties(perf-gate-timed PROPERTIES LABELS perf-timed
  SKIP_REGULAR_EXPRESSION "skipped 'AGNI_TIMED_TESTS=1 not set")
# Perf architecture tracks 1-4: single-binary test harness, fast-x64 coverage, daemon RAM cache, sig-only + ThinLTO cache.
add_test(NAME perf-single-binary-test COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_single_binary_test.py")
set_tests_properties(perf-single-binary-test PROPERTIES LABELS fast ENVIRONMENT "AGNI_BIN=$<TARGET_FILE:agni>")
add_test(NAME perf-fast-x64 COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_fast_x64.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-perf-fast-x64-work")
set_tests_properties(perf-fast-x64 PROPERTIES LABELS fast)
add_test(NAME perf-daemon-warm COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_daemon_warm.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(perf-daemon-warm PROPERTIES LABELS fast)
add_test(NAME perf-incremental-sig COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_incremental_sig.py")
set_tests_properties(perf-incremental-sig PROPERTIES LABELS fast ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME p02-incremental-check COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p02_incremental_check.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p02-incremental-check-work")
set_tests_properties(p02-incremental-check PROPERTIES LABELS fast)
add_test(NAME p03-fn-reuse COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p03_fn_reuse.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p03-fn-reuse-work")
set_tests_properties(p03-fn-reuse PROPERTIES LABELS fast)
add_test(NAME p04-daemon-budgets COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p04_daemon_budgets.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p04-daemon-budgets-work")
set_tests_properties(p04-daemon-budgets PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME p05-generics-partition COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p05_generics_partition.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p05-generics-partition-work")
set_tests_properties(p05-generics-partition PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME p06-dep-snapshots COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p06_dep_snapshots.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p06-dep-snapshots-work")
set_tests_properties(p06-dep-snapshots PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME p07-lowering-ir-quality COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p07_lowering_ir_quality.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p07-lowering-ir-quality-work")
set_tests_properties(p07-lowering-ir-quality PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME p08-safe-codegen-opt COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p08_safe_codegen_opt.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p08-safe-codegen-opt-work")
set_tests_properties(p08-safe-codegen-opt PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME p09-pgo-and-lto COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p09_pgo_and_lto.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p09-pgo-and-lto-work")
set_tests_properties(p09-pgo-and-lto PROPERTIES LABELS fast TIMEOUT 300)
# P10 cooperative admission budget & parallel scalability tests.
add_executable(agni-admission-budget-tests tests/concurrency/AdmissionBudgetTests.cpp)
target_link_libraries(agni-admission-budget-tests PRIVATE agni_concurrency Threads::Threads)
agni_host_core(agni-admission-budget-tests)
add_test(NAME admission-budget-tests COMMAND agni-admission-budget-tests)
set_tests_properties(admission-budget-tests PROPERTIES LABELS fast)
add_test(NAME p10-parallel-scalability COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p10_parallel_scalability.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p10-parallel-scalability-work")
set_tests_properties(p10-parallel-scalability PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME p11-rollout-qualification COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p11_rollout_qualification.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-p11-rollout-qualification-work")
set_tests_properties(p11-rollout-qualification PROPERTIES LABELS fast TIMEOUT 300)
# Test-Perf P00-P02 verification suites.
add_test(NAME tp00-inventory COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp00_inventory.py")
set_tests_properties(tp00-inventory PROPERTIES LABELS fast TIMEOUT 120 ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME tp01-scheduling COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp01_scheduling.py")
set_tests_properties(tp01-scheduling PROPERTIES LABELS fast TIMEOUT 120 ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME tp02-corpus-runners COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp02_corpus_runners.py")
set_tests_properties(tp02-corpus-runners PROPERTIES LABELS fast TIMEOUT 180 ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME tp03-in-process COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp03_in_process.py")
set_tests_properties(tp03-in-process PROPERTIES LABELS fast TIMEOUT 120 ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME tp04-workers COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp04_workers.py")
set_tests_properties(tp04-workers PROPERTIES LABELS fast TIMEOUT 180 ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME tp05-fixtures COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp05_fixtures.py")
set_tests_properties(tp05-fixtures PROPERTIES LABELS fast TIMEOUT 120)
add_test(NAME tp06-impact COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp06_impact.py")
set_tests_properties(tp06-impact PROPERTIES LABELS fast TIMEOUT 120)
add_test(NAME tp07-verdict-cache COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp07_verdict_cache.py")
set_tests_properties(tp07-verdict-cache PROPERTIES LABELS fast TIMEOUT 120)
add_test(NAME tp08-incremental-test COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp08_incremental_test.py")
set_tests_properties(tp08-incremental-test PROPERTIES LABELS fast TIMEOUT 180 ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME tp09-cli-watch COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp09_cli_watch.py")
set_tests_properties(tp09-cli-watch PROPERTIES LABELS fast TIMEOUT 180 ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME tp10-ci-aggregate COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp10_ci.py")
set_tests_properties(tp10-ci-aggregate PROPERTIES LABELS fast TIMEOUT 120)
add_test(NAME tp11-qualification COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tp11_qualification.py")
set_tests_properties(tp11-qualification PROPERTIES LABELS fast TIMEOUT 120 ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
