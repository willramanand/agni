# A few end-to-end compiles (codegen, link, run, diagnostics, cache) for the pre-push subset.
# CONFIGURATIONS Fast keeps it out of a plain ctest run (conformance already covers these);
# only `ctest -C Fast -L fast` (scripts/gates.ps1 G2) runs it.
# T2 (D-T2.3): 3 shards (AGNI_TEST_SHARD=i/n over the listed names, each once; G2 pole was 150 s).
set(AGNI_SMOKE_SHARDS "")
foreach(shard RANGE 2)
add_test(NAME conformance-smoke-${shard} CONFIGURATIONS Fast COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-smoke-work-${shard}"
  CompilerTests.test_scalar_programs CompilerTests.test_negative_cases CompilerTests.test_doc_checks CompilerTests.test_doc_json CompilerTests.test_runtime_checks
  CompilerTests.test_grouped_failure_contracts CompilerTests.test_doc_interface_signatures CompilerTests.test_std_decoder_mask_and_decimal_writer
  CompilerTests.test_local_module_execution CompilerTests.test_cache_invalidation
  CompilerTests.test_aggregate_copy_semantics CompilerTests.test_aggregate_branch_values
  CompilerTests.test_aggregate_ir_gate CompilerTests.test_aggregate_scratch_reuse
  CompilerTests.test_borrow_work_counter CompilerTests.test_std_sources_check_as_root
  CompilerTests.test_std_arraylist_differential CompilerTests.test_std_string_lossy_differential
  CompilerTests.test_wide_simd_abi_across_target_features CompilerTests.test_simd_static_call_if_match_inference
  CompilerTests.test_result_void_map_err_and_combinators)
# R5.4b / R5.5b: the ArrayList (10^5 sequences) and String lossy (10^6 inputs) differentials
# run in full in the conformance run, fewer here.
set_tests_properties(conformance-smoke-${shard} PROPERTIES ENVIRONMENT
  "AGNI_ARRAYLIST_SEQUENCES=2000;AGNI_LOSSY_INPUTS=5000;AGNI_TEST_SHARD=${shard}/3")
list(APPEND AGNI_SMOKE_SHARDS conformance-smoke-${shard})
endforeach()
# D115 / D466: the generic instance tests again with every instance rechecked (substitution
# complete + borrow check of the substituted body).
add_test(NAME generic-recheck COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-generic-recheck-work"
  CompilerTests.test_generic_instances_lowered CompilerTests.test_generic_instances_cleanup
  CompilerTests.test_generic_instance_foreign_impl CompilerTests.test_generic_instance_cache
  CompilerTests.test_generic_instance_impl_bound)
set_tests_properties(generic-recheck PROPERTIES ENVIRONMENT AGNI_INTERNAL_RECHECK_INSTANCES=1)
# "fast" = everything but the full conformance run; scripts/gates.ps1 G2 runs ctest -C Fast -L fast.
add_test(NAME query-inc1 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_query_inc1.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-query-inc1-work")
add_test(NAME query-inc2 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_query_inc2.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-query-inc2-work")
add_test(NAME query-inc3 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_query_inc3.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-query-inc3-work")
add_test(NAME query-q01-q10 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_query_q01_q10.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-query-q01-q10-work")
set_tests_properties(type-parser doc-comment resolution-spans doc-markdown utf8-core utf8-oracle target-model analysis-cancel arch-table hash layout-vs-llvm ir-failure ir-builder lowering-unit llvm-smoke llvm-sink process-capture lowering-escapes llvm-vendor compiler-rt-vendor llvm-libc-vendor core-math-vendor runtime-embed build-id find-libclang ${AGNI_FAST_SHARDS}
  formatter borrow-regions lsp-interval-index lsp-bench lsp-incremental editor-grammars ${AGNI_SMOKE_SHARDS} generic-recheck host-lease job-guard check-cpp-tests bench-units wsl-mirror runtime-struct-step query-inc1 query-inc2 query-inc3 query-q01-q10 PROPERTIES LABELS fast)
# Phase 3/4B harness isolation: default AGNI_STD_CACHE=off on every ctest so tests never read
# or pollute the user's global stdlib cache (tests exercising StdlibCache set an explicit
# scratch AGNI_STD_CACHE per subprocess). APPEND keeps each test's own ENVIRONMENT.
get_property(agni_all_tests DIRECTORY PROPERTY TESTS)
# std-snapshot-threads sets its own scratch AGNI_STD_CACHE (an appended =off would win).
set(agni_std_cache_off_tests ${agni_all_tests})
list(REMOVE_ITEM agni_std_cache_off_tests std-snapshot-threads)
set_property(TEST ${agni_std_cache_off_tests} APPEND PROPERTY ENVIRONMENT AGNI_STD_CACHE=off)
# D152: TSan runs every compile ~3-10x slower and unevenly by phase, so tests scale their absolute CPU-time
# bounds by this factor and gate scaling by work units instead of CPU ratios. Unset (= 1) in every other
# build: no bound moves outside the sanitizer build. APPEND keeps each test's own ENVIRONMENT.
if(AGNI_SANITIZE_THREAD)
  set_property(TEST ${agni_all_tests} APPEND PROPERTY ENVIRONMENT AGNI_SANITIZER_CPU_FACTOR=3)
endif()
# T2 (D-T2.7): ctest -j starts tests in descending COST. Its measured history (Testing/Temporary/
# CTestCostData.txt) is empty in every fresh worktree build, so without a hint the long suites start in
# test-number order and the tail of G3 is one long test running alone. Seconds from a contended -j 8 G3
# (history.md#gate-speed-t1 `### T2`); only the order matters, history replaces them after a full run.
set(agni_test_costs
  conformance-0 800 conformance-1 800 conformance-2 800 conformance-3 800 conformance-4 800 conformance-5 800
  ir-sink-equivalence-0 600 ir-sink-equivalence-1 600 ir-sink-equivalence-2 600 ir-sink-equivalence-3 600
  ir-sink-equivalence-4 600 ir-sink-equivalence-5 600 ir-sink-equivalence-6 600 ir-sink-equivalence-7 600
  borrow-diff-slow 870 gen-project 535 lsp-incremental-full 500 vendor-repro-net 430
  vendor-aws-lc-upstream 370 bench-builds 350 borrow-harness 270 fmt-layout 270 vendor-curl 265
  project-tool-2 230 borrow-model-slow 200 bind-c-sdk 185
  # G2 (fast) poles: the smoke shards finished last in a -j 8 G2 without hints.
  borrow-harness 150 c-struct-twins 120 conformance-smoke-0 120 conformance-smoke-1 120 conformance-smoke-2 120
  manual-doctest-0 100 manual-doctest-1 100 manual-doctest-2 100 manual-doctest-3 100 fmt-render 100)
while(agni_test_costs)
  list(POP_FRONT agni_test_costs agni_cost_name agni_cost_seconds)
  if(TEST ${agni_cost_name})
    set_tests_properties(${agni_cost_name} PROPERTIES COST ${agni_cost_seconds})
  endif()
endwhile()
# T2 (D-T2.9): tests whose check reads the machine itself run alone under ctest -j: litmus needs its
# threads on CPUs at once (IRIW >= 20000 rounds in its time box), borrow-scaling compares CPU of two
# sizes (6.56 > 6 with the small side at the 0.05 s floor), lsp-rename-cap waits on a 100000-edit rename.
# Each failed once in a -j 8 G3 beside the suite shards; alone (9 / 17 / 21 s serial) they keep the
# same checks.
foreach(agni_alone litmus borrow-scaling lsp-rename-cap)
  if(TEST ${agni_alone})
    set_tests_properties(${agni_alone} PROPERTIES RUN_SERIAL ON)
  endif()
endforeach()
