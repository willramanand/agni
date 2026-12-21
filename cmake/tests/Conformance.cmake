# T2 (history.md#gate-speed-t1 `### T2`, D-T2.2): the suite runs as ctest shards (CRUX_TEST_SHARD=i/n, every test
# exactly once), each with CRUX_SUITE_SHARD_JOBS workers and PROCESSORS to match, so `ctest -j` packs them
# beside the other tests instead of one 8-worker test that holds every slot (G3 was 576 s + 951 s serial).
set(CRUX_SUITE_SHARD_JOBS 2)
# Outer hang bound only (each test keeps its own SCALE-d guard): 1500 s default killed conformance-5 at
# 1504 s on a 100%-busy host, 2 workers (D-T2.8). The old one-test suite had 8 workers under the same 1500.
set(CRUX_SUITE_SHARD_TIMEOUT 3000)
# Full suites report every failure (no stop at the first failing worker); the fast smoke keeps failfast.
foreach(shard RANGE 5)
  add_test(NAME conformance-${shard} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-work-${shard}")
  set_tests_properties(conformance-${shard} PROPERTIES PROCESSORS ${CRUX_SUITE_SHARD_JOBS} TIMEOUT ${CRUX_SUITE_SHARD_TIMEOUT}
    ENVIRONMENT "CRUX_TEST_NO_FAILFAST=1;CRUX_TEST_SHARD=${shard}/6;CRUX_TEST_JOBS=${CRUX_SUITE_SHARD_JOBS}")
endforeach()
# Programmer's manual doc-tests (docs/history.md#manual): every ```crux block in docs/manual/*.md is
# checked / run with this build tree's agni, so a chapter that drifts from the compiler fails here. The
# self-test shows the runner reports a drifted block (fixtures in tests/manual_fixtures).
# T2 (D-T2.3): 4 chapter shards (CRUX_TEST_SHARD=i/n, every chapter once; G2 long pole was 235 s).
foreach(shard RANGE 3)
  add_test(NAME manual-doctest-${shard} COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_manual.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-manual-work-${shard}")
  set_tests_properties(manual-doctest-${shard} PROPERTIES LABELS fast ENVIRONMENT CRUX_TEST_SHARD=${shard}/4)
endforeach()
add_test(NAME manual-doctest-selftest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_manual_selftest.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-manual-selftest-work")
set_tests_properties(manual-doctest-selftest PROPERTIES LABELS fast)
# AX (D-C250): the agent cheat sheet docs/agents/agni-for-agents.md runs through the same runner.
add_test(NAME agents-doctest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_manual.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-agents-work" --docs "${CMAKE_CURRENT_SOURCE_DIR}/docs/agents")
set_tests_properties(agents-doctest PROPERTIES LABELS fast)
# Relative Markdown links + backticked docs/ paths resolve; docs/archive/ exempt (history.md#docs-consolidation).
add_test(NAME doc-links COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_doc_links.py" "${CMAKE_CURRENT_SOURCE_DIR}")
set_tests_properties(doc-links PROPERTIES LABELS fast)
add_test(NAME doc-links-selftest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_doc_links.py" "${CMAKE_CURRENT_BINARY_DIR}/test-doc-links-work")
set_tests_properties(doc-links-selftest PROPERTIES LABELS fast)
# Source archives have no Git objects. History verification is an optional authoring check.
add_test(NAME doc-rationale COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_rationale.py")
add_test(NAME doc-rationale-selftest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_rationale.py")
set_tests_properties(doc-rationale doc-rationale-selftest PROPERTIES LABELS fast)
# The registry feeds the compiler, language server and manual chapter 13.
add_test(NAME diagnostic-registry COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_diagnostic_registry.py")
set_tests_properties(diagnostic-registry PROPERTIES LABELS fast)
add_test(NAME diagnostics-a7 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_diagnostics_a7.py" "$<TARGET_FILE:agni>")
set_tests_properties(diagnostics-a7 PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME diagnostics-parity COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_diagnostic_parity.py" "$<TARGET_FILE:agni>")
set_tests_properties(diagnostics-parity PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME lang-item-inventory COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lang_item_inventory.py")
set_tests_properties(lang-item-inventory PROPERTIES LABELS fast)
add_test(NAME diagnostic-index COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_explain.py" "$<TARGET_FILE:agni>")
set_tests_properties(diagnostic-index PROPERTIES LABELS fast)
# L0.4: lexer / parser fixtures (tests/syntax_fixtures/) against their recorded diagnostics.
add_test(NAME syntax-fixtures COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_syntax_fixtures.py" "$<TARGET_FILE:agni>")
set_tests_properties(syntax-fixtures PROPERTIES LABELS fast)
# AX (D-C250): docs/std-index.md (every `pub` std item) in sync with stdlib/.
add_test(NAME std-index COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_std_index.py" --check)
add_test(NAME std-index-imports COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gen_std_index.py")
set_tests_properties(std-index std-index-imports PROPERTIES LABELS fast)
# H1 debug-info unit checks: remap_path (D294).
add_executable(crux-debug-unit-tests tests/DebugUnitTests.cpp)
target_link_libraries(crux-debug-unit-tests PRIVATE agni_lowering)
target_compile_options(crux-debug-unit-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME debug-unit COMMAND crux-debug-unit-tests)
set_tests_properties(debug-unit PROPERTIES LABELS fast)
add_executable(crux-diagnostic-index-tests tests/DiagnosticIndexTests.cpp)
target_link_libraries(crux-diagnostic-index-tests PRIVATE crux_frontend)
target_compile_options(crux-diagnostic-index-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME diagnostic-index-links COMMAND crux-diagnostic-index-tests)
set_tests_properties(diagnostic-index-links PROPERTIES LABELS fast)
# Static manual site (scripts/build_manual.py): builds to a temp dir, every chapter page exists, no dangling links.
add_test(NAME manual-site COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_manual_site.py")
set_tests_properties(manual-site PROPERTIES LABELS fast)
# Differential fuzz of src/doc/markdown.cc vs scripts/build_manual.py (seeded, D334): a short
# fixed-count smoke in the fast tier, a time-capped run (different seed) in the slow tier. The smoke
# fails when a loaded host lets fewer than 100 cases run before its deadline; the slow run prints its count.
add_test(NAME doc-markdown-diff-smoke COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/doc_markdown_diff.py" "$<TARGET_FILE:crux-doc-markdown-tests>" --cases 500 --seconds 30 --min-cases 100)
set_tests_properties(doc-markdown-diff-smoke PROPERTIES LABELS fast)
add_test(NAME doc-markdown-diff COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/doc_markdown_diff.py" "$<TARGET_FILE:crux-doc-markdown-tests>" --seconds 20 --seed 7)
set_tests_properties(doc-markdown-diff PROPERTIES LABELS slow TIMEOUT 180)
# API doc site (docs/history.md#crux-doc step 6): pages exist, parse, no dangling link.
add_test(NAME doc-site COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_doc_site.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-doc-site-work")
set_tests_properties(doc-site PROPERTIES LABELS fast)
# std docs (history.md#crux-doc step 8): `agni doc` on the std tree (doc errors fail) + its @examples run.
add_test(NAME doc-examples-std COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_doc_examples_std.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-doc-examples-std-work")
set_tests_properties(doc-examples-std PROPERTIES LABELS fast)
# The suite again with every IR build also lowered through the LlvmSink and compared with the
# TextSink text (fast-builds P1b 10b, D22): a disagreement fails the build with E9000. Full, not
# fast; a standing gate after the in-process switch too.
# T2 (D-T2.2): 8 shards like conformance-*.
foreach(shard RANGE 7)
  add_test(NAME ir-sink-equivalence-${shard} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-sink-work-${shard}")
  set_tests_properties(ir-sink-equivalence-${shard} PROPERTIES LABELS sink PROCESSORS ${CRUX_SUITE_SHARD_JOBS}
    TIMEOUT ${CRUX_SUITE_SHARD_TIMEOUT} ENVIRONMENT "AGNI_INTERNAL_SINK_CHECK=1;CRUX_TEST_NO_FAILFAST=1;CRUX_TEST_SHARD=${shard}/8;CRUX_TEST_JOBS=${CRUX_SUITE_SHARD_JOBS}")
endforeach()
# Borrow-checker loops needing 261+ fixpoint rounds (two minutes in Debug): its own test so
# it runs beside conformance instead of lengthening it, and stays out of the fast subset.
add_test(NAME loop-rounds COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-loop-rounds-work"
  CompilerTests.test_loop_rounds_above_old_cap)
set_tests_properties(loop-rounds PROPERTIES LABELS slow ENVIRONMENT CRUX_SLOW_TESTS=1
                     FAIL_REGULAR_EXPRESSION "skipped")
# P2 a2: one-body rebuild CPU 100k -> 1M <= 11x (the 0.3.13 -> 0.4 frontend creep was superlinear).
add_test(NAME frontend-scaling COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_frontend_scaling.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-frontend-scaling-work")
# Label perf-target, not slow: known red (~16x, D-P2.14) until a2b, so G3 / G4 / G10 exclude it; a2b moves it
# back to slow once it passes. Run it with `ctest -L perf-target`.
set_tests_properties(frontend-scaling PROPERTIES LABELS perf-target TIMEOUT 3600)
# D106 linear gate at S1 sizes (the fast tier runs test_borrow_scaling at small n), plus the
# D449 1 MB ceiling refusal (the fast tier pins the ceiling at 266 KB).
add_test(NAME borrow-scaling COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-scaling-work"
  CompilerTests.test_borrow_scaling_slow CompilerTests.test_borrow_work_ceiling_slow)
set_tests_properties(borrow-scaling PROPERTIES LABELS slow ENVIRONMENT CRUX_SLOW_TESTS=1
                     FAIL_REGULAR_EXPRESSION "skipped")
# Conformance runs with AGNI_STD_CACHE=off; this lane reruns the std thread / jobs / sync tests
# against one shared std cache, so all but the first build hydrate std from `std.cxmod` (generic
# closure envs in std generics broke only there). CRUX_TEST_EXPECT_STD_SNAPSHOT makes every
# build prove a snapshot hit (tests/test_compiler.py invoke); the STRICT switch fails a publish
# that drops a std instance. G5.0: std async fns are in the snapshot too, so the async tests
# here lower hydrated std operation types / polls. ~3.5 min serial.
add_test(NAME std-snapshot-threads COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-std-snapshot-work"
  CompilerTests.test_std_thread_start CompilerTests.test_std_thread_scope CompilerTests.test_std_thread_builder
  CompilerTests.test_std_thread_panic_serialized CompilerTests.test_std_jobs_scope CompilerTests.test_std_sync
  CompilerTests.test_std_sync_rwlock_and_once CompilerTests.test_async_local_executor
  CompilerTests.test_async_await_generic_operation_instance CompilerTests.test_async_generic_fn
  CompilerTests.test_net_async_tcp_connect_cancel)
set_tests_properties(std-snapshot-threads PROPERTIES TIMEOUT 600 ENVIRONMENT
  "AGNI_STD_CACHE=${CMAKE_CURRENT_BINARY_DIR}/test-std-snapshot-work/std-cache;AGNI_STD_SNAPSHOT=on;CRUX_TEST_EXPECT_STD_SNAPSHOT=1;AGNI_INTERNAL_STD_SNAPSHOT_STRICT=1;CRUX_TEST_NO_FAILFAST=1")
