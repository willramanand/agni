# project-tool and lsp run as ctest shards (tests/ctest_shard.py, CRUX_TEST_SHARD=i/n): together every
# test exactly once, in parallel under ctest -j (history.md#gate-speed-t1 ### 8).
set(CRUX_FAST_SHARDS "")
foreach(shard RANGE 2)
  add_test(NAME project-tool-${shard} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_project.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-project-work-${shard}")
  # TIMEOUT = fixed outer bound for a true hang; inner waits scale with host load (tests/host_timing.py).
  # CRUX_TEST_SANITIZERS: the sets the link capture configured (capabilities must match).
  # AGNI_CLANG: vendor_c.find_tool finds llvm-nm next to it (Linux ships only llvm-nm-23 on PATH).
  list(JOIN CRUX_HOST_SANITIZERS " " crux_test_sanitizers)
  # These tests also copy agni away from the build tree. A relocated binary
  # needs the same explicit native tools as the staged installation.
  set_tests_properties(project-tool-${shard} PROPERTIES TIMEOUT 600
    ENVIRONMENT "CRUX_TEST_SHARD=${shard}/3;CRUX_TEST_SANITIZERS=${crux_test_sanitizers}")
  if(agni_stage_args)
    get_property(project_native_tools TEST stage-install PROPERTY ENVIRONMENT)
    set_property(TEST project-tool-${shard} APPEND PROPERTY ENVIRONMENT ${project_native_tools})
  else()
    set_property(TEST project-tool-${shard} APPEND PROPERTY ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG}")
  endif()
  list(APPEND CRUX_FAST_SHARDS project-tool-${shard})
endforeach()
add_test(NAME formatter COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_formatter.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-formatter-work")
foreach(shard RANGE 3)
  add_test(NAME lsp-${shard} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-work-${shard}")
  set_tests_properties(lsp-${shard} PROPERTIES TIMEOUT 300 ENVIRONMENT CRUX_TEST_SHARD=${shard}/4)
  list(APPEND CRUX_FAST_SHARDS lsp-${shard})
endforeach()
# C bench 8: the real bounds.hpp semantic token cap (200000), ~10 s Debug -> full tier only.
add_test(NAME lsp-semantic-cap COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-semantic-cap-work"
  LspTests.test_semantic_tokens_cut_at_the_real_cap)
set_tests_properties(lsp-semantic-cap PROPERTIES LABELS slow TIMEOUT 300 ENVIRONMENT CRUX_SLOW_TESTS=1
                     FAIL_REGULAR_EXPRESSION "skipped")
# C bench 8b: rename over the real max_rename_edits cap (100001 sites), ~8 s Debug -> full tier.
add_test(NAME lsp-rename-cap COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-rename-cap-work"
  LspTests.test_rename_over_the_edit_cap_is_refused_whole)
set_tests_properties(lsp-rename-cap PROPERTIES LABELS slow TIMEOUT 300 ENVIRONMENT CRUX_SLOW_TESTS=1
                     FAIL_REGULAR_EXPRESSION "skipped")
add_test(NAME lsp-bench COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp_bench.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-bench-work")
set_tests_properties(lsp-bench PROPERTIES TIMEOUT 300)
# Root recheck equivalence (R3c.2, D241-D244): seeded edit sequences, each edit's analysis
# equal to a fresh full one; non-import edits recheck one unit. Fast tier: 50 sequences (plus the
# fixed bounded / cancelled cases); lsp-incremental-full (not "fast": G3 full ctest, phase ends)
# runs the full 300 (history.md#gate-speed-t1 ### 8).
add_test(NAME lsp-incremental COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp_incremental.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-incremental-work" --sequences 50)
set_tests_properties(lsp-incremental PROPERTIES TIMEOUT 300)
add_test(NAME lsp-incremental-full COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp_incremental.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-incremental-full-work" --sequences 300)
set_tests_properties(lsp-incremental-full PROPERTIES TIMEOUT 600)
# Editor grammars (Tree-sitter + TextMate) parse the syntax corpus without ERROR nodes (R3 D219).
# Missing npm dependencies (`npm ci` in editors/tree-sitter-agni and editors/vscode) make the
# script exit 77: CTest reports a skip (unvalidated), never a pass.
add_test(NAME editor-grammars COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-editor-grammars.py" --vscode --skip-if-unavailable)
set_tests_properties(editor-grammars PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
# Zed extension.toml grammar / language-server names match the language configs and the
# Tree-sitter grammar name (R3b.7b; stdlib only, so it never skips).
add_test(NAME editor-manifests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_editor_manifests.py")
set_tests_properties(editor-manifests PROPERTIES LABELS fast)
add_test(NAME agni-migration COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_agni_migration.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-agni-migration-work")
set_tests_properties(agni-migration PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME migrate-fixit COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_migrate_fixit.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-migrate-fixit-work")
set_tests_properties(migrate-fixit PROPERTIES LABELS fast TIMEOUT 180)
