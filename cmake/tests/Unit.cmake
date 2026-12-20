add_executable(agni-calling-convention-tests tests/host/CallingConventionTests.cpp)
target_link_libraries(agni-calling-convention-tests PRIVATE agni_abi)
add_test(NAME calling-convention COMMAND agni-calling-convention-tests)
set_tests_properties(calling-convention PROPERTIES LABELS fast)

add_executable(agni-host-profile-tests tests/host/HostProfileTests.cpp)
set_target_properties(agni-host-profile-tests PROPERTIES
  CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni-host-profile-tests PRIVATE
  -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow -Wswitch-enum -Werror)
add_test(NAME host-profile COMMAND agni-host-profile-tests)
set_tests_properties(host-profile PROPERTIES LABELS fast)

add_executable(agni-semantic-options-tests tests/diagnostics/semantic_options_test.cc)
target_link_libraries(agni-semantic-options-tests PRIVATE agni_diagnostic_options agni_platform)
target_compile_options(agni-semantic-options-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME semantic-options COMMAND agni-semantic-options-tests)
set_tests_properties(semantic-options PROPERTIES LABELS fast)

add_executable(agni-cache-location-tests tests/platform/cache_location_test.cc)
target_link_libraries(agni-cache-location-tests PRIVATE agni_platform)
target_compile_options(agni-cache-location-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME platform-cache-location COMMAND agni-cache-location-tests)
set_tests_properties(platform-cache-location PROPERTIES LABELS fast)

add_executable(agni-input-limits-tests tests/platform/input_limits_test.cc)
target_link_libraries(agni-input-limits-tests PRIVATE agni_platform)
target_compile_options(agni-input-limits-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME input-limits COMMAND agni-input-limits-tests)
set_tests_properties(input-limits PROPERTIES LABELS fast)

add_executable(agni-package-resolution-tests tests/package/resolution_test.cc)
target_link_libraries(agni-package-resolution-tests PRIVATE agni_package)
target_compile_options(agni-package-resolution-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME package-resolution COMMAND agni-package-resolution-tests
  "${CMAKE_CURRENT_BINARY_DIR}/test-package-resolution")
set_tests_properties(package-resolution PROPERTIES LABELS fast)

add_executable(agni-cgu-artifacts-tests tests/driver/cgu_artifacts_test.cc)
target_link_libraries(agni-cgu-artifacts-tests PRIVATE agni_base)
target_compile_options(agni-cgu-artifacts-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME cgu-artifacts COMMAND agni-cgu-artifacts-tests)
set_tests_properties(cgu-artifacts PROPERTIES LABELS fast)

add_executable(agni-link-staging-tests
  tests/driver/link_staging_test.cc src/driver/link_staging.cc)
target_link_libraries(agni-link-staging-tests PRIVATE agni_platform)
target_compile_options(agni-link-staging-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME link-staging COMMAND agni-link-staging-tests
  "${CMAKE_CURRENT_BINARY_DIR}/test-link-staging")
set_tests_properties(link-staging PROPERTIES LABELS fast)

add_executable(agni-request-scope-tests
  tests/driver/request_scope_test.cc src/driver/request_scope.cc)
target_link_libraries(agni-request-scope-tests PRIVATE agni_platform)
target_compile_options(agni-request-scope-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME request-scope COMMAND agni-request-scope-tests
  "${CMAKE_CURRENT_BINARY_DIR}/test-request-scope")
set_tests_properties(request-scope PROPERTIES LABELS fast)

add_executable(agni-summary-retry-tests tests/driver/summary_retry_test.cc)
target_include_directories(agni-summary-retry-tests PRIVATE src)
target_compile_options(agni-summary-retry-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME summary-retry COMMAND agni-summary-retry-tests)
set_tests_properties(summary-retry PROPERTIES LABELS fast)

add_executable(agni-model-tests tests/model/model_lifetime_test.cc)
target_link_libraries(agni-model-tests PRIVATE crux_frontend)
target_compile_options(agni-model-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME model-lifetime COMMAND agni-model-tests)
set_tests_properties(model-lifetime PROPERTIES LABELS fast)

add_executable(agni-command-route-tests tests/cli/command_route_test.cc)
target_link_libraries(agni-command-route-tests PRIVATE agni_cli_route)
target_compile_options(agni-command-route-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME command-route COMMAND agni-command-route-tests)
set_tests_properties(command-route PROPERTIES LABELS fast)

add_test(NAME project-dispatch COMMAND "${Python3_EXECUTABLE}" -IB
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_project_dispatch.py" "$<TARGET_FILE:agni>")
set_tests_properties(project-dispatch PROPERTIES LABELS fast)

# Value records have no frontend, backend or hashing library dependencies.
add_executable(agni-digest-tests tests/base/digest_test.cc)
target_link_libraries(agni-digest-tests PRIVATE agni_base)
target_compile_options(agni-digest-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME digest-equality COMMAND agni-digest-tests)
set_tests_properties(digest-equality PROPERTIES LABELS fast)

add_executable(agni-cache-record-tests
  tests/platform/file_stat_test.cc
  tests/model/surface_hash_test.cc
  tests/source/input_probe_test.cc)
target_include_directories(agni-cache-record-tests PRIVATE src)
target_compile_options(agni-cache-record-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME cache-records COMMAND agni-cache-record-tests)
set_tests_properties(cache-records PROPERTIES LABELS fast)

# Replay stored input probes independently of the compiler and build cache.
add_executable(agni-filesystem-probe-tests
  tests/source/filesystem_probe_test.cc src/source/filesystem_probe.cc)
target_link_libraries(agni-filesystem-probe-tests PRIVATE agni_platform agni_cache_hash)
target_compile_options(agni-filesystem-probe-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME filesystem-probes COMMAND agni-filesystem-probe-tests
  "${CMAKE_CURRENT_BINARY_DIR}/filesystem-probes")
set_tests_properties(filesystem-probes PROPERTIES LABELS fast)

# Exercise both record ABIs on every host without the checker or backend.
add_executable(agni-record-layout-tests
  tests/ir/record_layout_test.cc)
target_link_libraries(agni-record-layout-tests PRIVATE agni_ir)
target_compile_options(agni-record-layout-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME record-layout COMMAND agni-record-layout-tests)
set_tests_properties(record-layout PROPERTIES LABELS fast)

# Compile each record header as the first include in its own translation unit.
add_executable(agni-source-record-tests
  tests/source/span_test.cc
  tests/diagnostics/diagnostic_test.cc
  tests/source/source_file_test.cc)
target_link_libraries(agni-source-record-tests PRIVATE crux_frontend)
target_compile_options(agni-source-record-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME source-records COMMAND agni-source-record-tests)
set_tests_properties(source-records PROPERTIES LABELS fast)

add_executable(agni-cancellation-tests
  tests/base/cancellation_test.cc tests/base/string_hash_test.cc)
target_link_libraries(agni-cancellation-tests PRIVATE agni_base)
target_compile_options(agni-cancellation-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME cancellation COMMAND agni-cancellation-tests)
set_tests_properties(cancellation PROPERTIES LABELS fast)

add_executable(agni-interner-tests tests/base/interner_test.cc)
target_link_libraries(agni-interner-tests PRIVATE agni_base)
target_compile_options(agni-interner-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME interner COMMAND agni-interner-tests)
set_tests_properties(interner PROPERTIES LABELS fast)

add_executable(agni-json-tests tests/protocol/json_test.cc)
target_link_libraries(agni-json-tests PRIVATE agni_protocol)
target_compile_options(agni-json-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME protocol-json COMMAND agni-json-tests)
set_tests_properties(protocol-json PROPERTIES LABELS fast)

add_executable(crux-type-tests tests/syntax/type_parser_test.cc src/source/source_file.cc src/syntax/literals.cc src/support/fingerprint.cc src/source/shipped_std.cc src/diagnostics/report.cc src/diagnostics/recovery.cc src/modules/package_spelling.cc src/source/package_spelling.cc src/model/type.cc src/model/wide_constant.cc src/diagnostic_render.cpp src/diagnostic_index.cpp src/progress.cpp src/syntax/parser.cc src/syntax/parser_cursor.cc src/syntax/annotation_parser.cc src/syntax/declarations.cc src/syntax/types.cc src/syntax/expressions.cc src/syntax/statements.cc src/syntax/lexer.cc src/syntax/entry.cc src/syntax/annotations.cc src/target.cpp src/syntax/selection.cc)
target_sources(crux-type-tests PRIVATE tests/syntax/parser_test.cc
  src/syntax/path_spans.cc tests/syntax/path_spans_test.cc
  tests/syntax/annotations_test.cc tests/base/depth_limits_test.cc)
target_include_directories(crux-type-tests PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(crux-type-tests PRIVATE agni_abi agni_protocol agni_diagnostic_options agni_base agni_platform Threads::Threads
  agni_ast_arena agni_stack agni_cache_hash)
target_compile_options(crux-type-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
if(WIN32)
  target_link_options(crux-type-tests PRIVATE "LINKER:/STACK:8388608")
  target_link_libraries(crux-type-tests PRIVATE "${CRUX_BUILTINS}")
endif()
add_test(NAME type-parser COMMAND crux-type-tests)
add_executable(veyl-symbol-tests tests/veyl_symbols.cpp)
target_link_libraries(veyl-symbol-tests PRIVATE agni_veyl_symbols)
if(WIN32)
  target_link_libraries(veyl-symbol-tests PRIVATE "${CRUX_BUILTINS}")
endif()
add_test(NAME veyl-symbols COMMAND veyl-symbol-tests "${CMAKE_CURRENT_BINARY_DIR}/veyl-symbol-work")
set_tests_properties(veyl-symbols PROPERTIES LABELS fast)
add_executable(crux-capability-tests tests/capability_graph.cpp)
target_link_libraries(crux-capability-tests PRIVATE crux_frontend)
target_compile_options(crux-capability-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME capability-graph COMMAND crux-capability-tests)
set_tests_properties(capability-graph PROPERTIES LABELS fast)
add_test(NAME late-capabilities COMMAND "${Python3_EXECUTABLE}" -I
         "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_late_capabilities.py" "$<TARGET_FILE:agni>")
set_tests_properties(late-capabilities PROPERTIES LABELS fast TIMEOUT 300)
add_executable(crux-doc-tests tests/doc_comment.cpp src/lsp/docs.cc)
target_link_libraries(crux-doc-tests PRIVATE agni_doc)
target_compile_options(crux-doc-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME doc-comment COMMAND crux-doc-tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/doc/basic.agni")
add_executable(crux-resolution-tests tests/resolution_spans.cpp)
target_link_libraries(crux-resolution-tests PRIVATE crux_frontend)
target_compile_options(crux-resolution-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME resolution-spans COMMAND crux-resolution-tests)
add_executable(crux-doc-markdown-tests tests/doc_markdown.cpp)
target_link_libraries(crux-doc-markdown-tests PRIVATE agni_doc)
target_compile_options(crux-doc-markdown-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME doc-markdown COMMAND crux-doc-markdown-tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/doc/markdown_cases.json")
add_executable(crux-utf8-tests tests/utf8.cpp)
target_include_directories(crux-utf8-tests PRIVATE src)
target_compile_options(crux-utf8-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME utf8-core COMMAND crux-utf8-tests)
add_executable(crux-borrow-regions-tests tests/borrow/sparse_test.cc)
target_include_directories(crux-borrow-regions-tests PRIVATE src)
target_compile_options(crux-borrow-regions-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME borrow-regions COMMAND crux-borrow-regions-tests)
add_executable(crux-lsp-index-tests tests/lsp_interval_index.cpp src/lsp/interval_index.cc)
target_include_directories(crux-lsp-index-tests PRIVATE src)
target_compile_options(crux-lsp-index-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME lsp-interval-index COMMAND crux-lsp-index-tests)
add_executable(crux-lsp-reviewed-edit-tests tests/lsp_reviewed_edit.cpp)
target_link_libraries(crux-lsp-reviewed-edit-tests PRIVATE crux_frontend)
target_compile_options(crux-lsp-reviewed-edit-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME lsp-reviewed-edit COMMAND crux-lsp-reviewed-edit-tests)
set_tests_properties(lsp-reviewed-edit PROPERTIES LABELS fast)
add_executable(crux-utf8-probe tests/utf8_probe.cpp)
target_include_directories(crux-utf8-probe PRIVATE src)
target_compile_options(crux-utf8-probe PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME utf8-oracle COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_utf8.py" "$<TARGET_FILE:crux-utf8-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-utf8-work")
# S1 slice 1 (history.md#crux-fmt-s1): Agni formatter lexer (tools/fmt-cx) vs the C++ token stream.
add_executable(crux-lex-probe tests/syntax/lex_probe_test.cc)
target_link_libraries(crux-lex-probe PRIVATE crux_frontend)
target_compile_options(crux-lex-probe PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME fmt-cx-lexer COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" "$<TARGET_FILE:agni>" "$<TARGET_FILE:crux-lex-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-work")
# T2 (D-T2.2): PROCESSORS 4 = ctest -j weight for a test with its own pool; the pools keep their own sizes
# (fmt-cx: all CPUs, borrow-model / borrow-diff: 8 / 4): capping fmt-cx at 4 workers made G2 slower.
set_tests_properties(fmt-cx-lexer PROPERTIES LABELS fast PROCESSORS 4)
# S1 slice 3: Agni formatter layout parser (declarations) vs the C++ SyntaxLayout roles.
add_test(NAME fmt-cx-layout COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" --layout "$<TARGET_FILE:agni>" "$<TARGET_FILE:crux-lex-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-layout-work")
set_tests_properties(fmt-cx-layout PROPERTIES LABELS fast PROCESSORS 4)
# S1 slices 5-8: `fmt-cx` output bytes vs `agni fmt` (corpus x option sets), CLI behavior, and the
# seeded fuzz differential over the crux-fuzz-formatter seeds.
add_test(NAME fmt-cx-render COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" --render "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-render-work")
set_tests_properties(fmt-cx-render PROPERTIES LABELS fast PROCESSORS 4)
add_test(NAME fmt-cx-cli COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" --cli "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-cli-work")
set_tests_properties(fmt-cx-cli PROPERTIES LABELS fast)
add_test(NAME fmt-cx-fuzz COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" --fuzz "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-fuzz-work")
set_tests_properties(fmt-cx-fuzz PROPERTIES LABELS fast PROCESSORS 4)
# D-C263: run the integrated formatter from the staged single-tool installation.
set(agni_stage_args)
if(AGNI_LLVM_LIBRARY AND AGNI_LIBCLANG_LIBRARY AND (WIN32 OR CRUX_SELECTED_LLD))
  list(APPEND agni_stage_args --native)
endif()
add_test(NAME stage-install COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/stage_install.py" "${CMAKE_COMMAND}" "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/test-stage-install" --config "$<CONFIG>" ${agni_stage_args})
set_tests_properties(stage-install PROPERTIES LABELS fast)
if(agni_stage_args)
  set_property(TEST stage-install PROPERTY ENVIRONMENT
    "AGNI_LLVM_LIBRARY=${AGNI_LLVM_LIBRARY}" "AGNI_LIBCLANG=${AGNI_LIBCLANG_LIBRARY}" "AGNI_CLANG=${AGNI_CLANG}")
  if(CRUX_SELECTED_LLD)
    set_property(TEST stage-install APPEND PROPERTY ENVIRONMENT "AGNI_LLD=${CRUX_SELECTED_LLD}")
  endif()
  foreach(tool IN ITEMS AGNI_LLVM_AR AGNI_LLVM_SYMBOLIZER)
    if(${tool})
      set_property(TEST stage-install APPEND PROPERTY ENVIRONMENT "${tool}=${${tool}}")
    endif()
  endforeach()
endif()
# L4: @build::embed accepts, package-escape refusals, cache invalidation (history.md#core-ergonomics section 4).
add_test(NAME embed COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_embed.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-embed-work")
set_tests_properties(embed PROPERTIES LABELS fast)
add_executable(crux-target-tests tests/target_model.cpp)
target_link_libraries(crux-target-tests PRIVATE crux_noop)
target_compile_options(crux-target-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME target-model COMMAND crux-target-tests)
# Cancellation polls in recover() and the loader (D212, R3c.1 carry).
add_executable(crux-cancel-tests tests/analysis_cancel.cpp)
target_link_libraries(crux-cancel-tests PRIVATE crux_frontend)
target_compile_options(crux-cancel-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME analysis-cancel COMMAND crux-cancel-tests)
add_executable(crux-arena-interner-tests tests/arena_interner.cpp)
target_link_libraries(crux-arena-interner-tests PRIVATE crux_frontend)
target_compile_options(crux-arena-interner-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME arena-interner COMMAND crux-arena-interner-tests)
set_tests_properties(arena-interner PROPERTIES LABELS fast)
# H7.5 slice 4 review: every generated std::arch row well formed, malformed rows refuse.
add_executable(crux-arch-table-tests tests/arch_table.cpp)
target_link_libraries(crux-arch-table-tests PRIVATE crux_frontend)
target_compile_options(crux-arch-table-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME arch-table COMMAND crux-arch-table-tests)
add_executable(agni-surface-tests tests/sema/surface_test.cc)
target_link_libraries(agni-surface-tests PRIVATE crux_frontend)
target_compile_options(agni-surface-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME interface-surface COMMAND agni-surface-tests)
set_tests_properties(interface-surface PROPERTIES LABELS fast)

add_executable(agni-declaration-index-tests tests/sema/declaration_index_test.cc)
target_link_libraries(agni-declaration-index-tests PRIVATE crux_frontend)
target_compile_options(agni-declaration-index-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME declaration-index COMMAND agni-declaration-index-tests)
set_tests_properties(declaration-index PROPERTIES LABELS fast)

add_executable(agni-signatures-tests tests/sema/signatures_test.cc)
target_link_libraries(agni-signatures-tests PRIVATE crux_frontend)
target_compile_options(agni-signatures-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME declaration-signatures COMMAND agni-signatures-tests)
set_tests_properties(declaration-signatures PROPERTIES LABELS fast)

add_executable(agni-phase-units-tests tests/sema/units_test.cc)
target_link_libraries(agni-phase-units-tests PRIVATE crux_frontend)
target_compile_options(agni-phase-units-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME phase-units COMMAND agni-phase-units-tests)
set_tests_properties(phase-units PROPERTIES LABELS fast)

add_executable(agni-pass-reporting-tests tests/analysis/PassReportingTests.cpp)
target_link_libraries(agni-pass-reporting-tests PRIVATE crux_frontend)
target_compile_options(agni-pass-reporting-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME pass-reporting COMMAND agni-pass-reporting-tests)
set_tests_properties(pass-reporting PROPERTIES LABELS fast)

add_executable(agni-recheck-tests tests/sema/incremental_test.cc)
target_link_libraries(agni-recheck-tests PRIVATE crux_frontend)
target_compile_options(agni-recheck-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME incremental-recheck COMMAND agni-recheck-tests)
set_tests_properties(incremental-recheck PROPERTIES LABELS fast)

add_executable(agni-closure-tests tests/sema/closures_test.cc)
target_link_libraries(agni-closure-tests PRIVATE crux_frontend)
target_compile_options(agni-closure-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME closure-captures COMMAND agni-closure-tests)
set_tests_properties(closure-captures PROPERTIES LABELS fast)

add_executable(agni-number-tests tests/sema/numeric_literals_test.cc)
target_link_libraries(agni-number-tests PRIVATE crux_frontend)
target_compile_options(agni-number-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME numeric-literals COMMAND agni-number-tests)
set_tests_properties(numeric-literals PROPERTIES LABELS fast)

add_executable(agni-intrinsic-tests tests/sema/intrinsic_methods_test.cc)
target_link_libraries(agni-intrinsic-tests PRIVATE crux_frontend)
target_compile_options(agni-intrinsic-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME intrinsic-methods COMMAND agni-intrinsic-tests)
set_tests_properties(intrinsic-methods PROPERTIES LABELS fast)

add_executable(agni-declaration-recovery-tests tests/sema/declaration_recovery_test.cc)
target_link_libraries(agni-declaration-recovery-tests PRIVATE crux_frontend)
target_compile_options(agni-declaration-recovery-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME declaration-recovery COMMAND agni-declaration-recovery-tests)
set_tests_properties(declaration-recovery PROPERTIES LABELS fast)

add_executable(agni-layout-tests tests/sema/layouts_test.cc)
target_link_libraries(agni-layout-tests PRIVATE crux_frontend)
target_compile_options(agni-layout-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME checker-layouts COMMAND agni-layout-tests)
set_tests_properties(checker-layouts PROPERTIES LABELS fast)

add_executable(agni-annotation-declaration-tests tests/sema/annotation_declarations_test.cc)
target_link_libraries(agni-annotation-declaration-tests PRIVATE crux_frontend)
target_compile_options(agni-annotation-declaration-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME annotation-declarations COMMAND agni-annotation-declaration-tests)
set_tests_properties(annotation-declarations PROPERTIES LABELS fast)

add_executable(agni-c-abi-type-tests tests/sema/c_abi_test.cc)
target_link_libraries(agni-c-abi-type-tests PRIVATE crux_frontend)
target_compile_options(agni-c-abi-type-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME c-abi-types COMMAND agni-c-abi-type-tests)
set_tests_properties(c-abi-types PROPERTIES LABELS fast)

add_executable(agni-declaration-tests tests/sema/declarations_test.cc)
target_link_libraries(agni-declaration-tests PRIVATE crux_frontend)
target_compile_options(agni-declaration-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME checker-declarations COMMAND agni-declaration-tests)
set_tests_properties(checker-declarations PROPERTIES LABELS fast)

add_executable(agni-conformance-declaration-tests tests/sema/conformance_declarations_test.cc)
target_link_libraries(agni-conformance-declaration-tests PRIVATE crux_frontend)
target_compile_options(agni-conformance-declaration-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME conformance-declarations COMMAND agni-conformance-declaration-tests)
set_tests_properties(conformance-declarations PROPERTIES LABELS fast)

add_executable(agni-body-effect-tests tests/sema/effects_test.cc)
target_link_libraries(agni-body-effect-tests PRIVATE crux_frontend)
target_compile_options(agni-body-effect-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME body-effects COMMAND agni-body-effect-tests)
set_tests_properties(body-effects PROPERTIES LABELS fast)

add_executable(agni-worker-context-tests tests/sema/worker_context_test.cc)
target_link_libraries(agni-worker-context-tests PRIVATE crux_frontend)
target_compile_options(agni-worker-context-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME worker-context COMMAND agni-worker-context-tests)
set_tests_properties(worker-context PROPERTIES LABELS fast)

add_executable(agni-effect-replay-tests tests/sema/replay_test.cc)
target_link_libraries(agni-effect-replay-tests PRIVATE crux_frontend)
target_compile_options(agni-effect-replay-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME effect-replay COMMAND agni-effect-replay-tests)
set_tests_properties(effect-replay PROPERTIES LABELS fast)

add_executable(agni-body-prefix-tests tests/sema/body_prefix_test.cc)
target_link_libraries(agni-body-prefix-tests PRIVATE crux_frontend)
target_compile_options(agni-body-prefix-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME body-prefix-serial COMMAND agni-body-prefix-tests)
set_tests_properties(body-prefix-serial PROPERTIES
    ENVIRONMENT "AGNI_FRONTEND_THREADS=1;AGNI_PARALLEL_BODIES=on" LABELS fast)
add_test(NAME body-prefix-parallel COMMAND agni-body-prefix-tests)
set_tests_properties(body-prefix-parallel PROPERTIES
    ENVIRONMENT "AGNI_FRONTEND_THREADS=2;AGNI_PARALLEL_BODIES=on" LABELS fast)

add_executable(agni-body-schedule-tests tests/sema/body_schedule_test.cc)
target_link_libraries(agni-body-schedule-tests PRIVATE crux_frontend)
target_compile_options(agni-body-schedule-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME body-schedule COMMAND agni-body-schedule-tests)
set_tests_properties(body-schedule PROPERTIES LABELS fast)

add_executable(agni-body-materialize-tests tests/sema/materialize_test.cc)
target_link_libraries(agni-body-materialize-tests PRIVATE crux_frontend)
target_compile_options(agni-body-materialize-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME body-materialize COMMAND agni-body-materialize-tests)
set_tests_properties(body-materialize PROPERTIES LABELS fast)

add_executable(agni-worker-outcome-tests tests/sema/worker_outcome_test.cc)
target_link_libraries(agni-worker-outcome-tests PRIVATE crux_frontend)
target_compile_options(agni-worker-outcome-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME worker-outcome COMMAND agni-worker-outcome-tests)
set_tests_properties(worker-outcome PROPERTIES LABELS fast)

add_executable(agni-wave-diagnostics-tests tests/sema/wave_diagnostics_test.cc)
target_link_libraries(agni-wave-diagnostics-tests PRIVATE crux_frontend)
target_compile_options(agni-wave-diagnostics-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME wave-diagnostics COMMAND agni-wave-diagnostics-tests)
set_tests_properties(wave-diagnostics PROPERTIES LABELS fast)

add_executable(agni-type-facts-tests tests/sema/type_facts_test.cc)
target_link_libraries(agni-type-facts-tests PRIVATE crux_frontend)
target_compile_options(agni-type-facts-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME type-facts COMMAND agni-type-facts-tests)
set_tests_properties(type-facts PROPERTIES LABELS fast)

add_executable(agni-instance-traits-tests tests/sema/instance_traits_test.cc)
target_link_libraries(agni-instance-traits-tests PRIVATE crux_frontend)
target_compile_options(agni-instance-traits-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME instance-traits COMMAND agni-instance-traits-tests)
set_tests_properties(instance-traits PROPERTIES LABELS fast)

add_executable(agni-result-shape-tests tests/sema/result_shape_test.cc)
target_link_libraries(agni-result-shape-tests PRIVATE crux_frontend)
target_compile_options(agni-result-shape-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME result-shape COMMAND agni-result-shape-tests)
set_tests_properties(result-shape PROPERTIES LABELS fast)

add_executable(agni-generic-instantiation-tests tests/sema/instantiate_test.cc)
target_link_libraries(agni-generic-instantiation-tests PRIVATE crux_frontend)
target_compile_options(agni-generic-instantiation-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME generic-instantiation COMMAND agni-generic-instantiation-tests)
set_tests_properties(generic-instantiation PROPERTIES LABELS fast)

add_executable(agni-bound-diagnostics-tests tests/sema/bound_diagnostics_test.cc)
target_link_libraries(agni-bound-diagnostics-tests PRIVATE crux_frontend)
target_compile_options(agni-bound-diagnostics-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME bound-diagnostics COMMAND agni-bound-diagnostics-tests)
set_tests_properties(bound-diagnostics PROPERTIES LABELS fast)

add_executable(agni-bound-conformance-tests tests/sema/conformance_test.cc)
target_link_libraries(agni-bound-conformance-tests PRIVATE crux_frontend)
target_compile_options(agni-bound-conformance-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME bound-conformance COMMAND agni-bound-conformance-tests)
set_tests_properties(bound-conformance PROPERTIES LABELS fast)

add_executable(agni-closure-context-tests tests/sema/closure_context_test.cc)
target_link_libraries(agni-closure-context-tests PRIVATE crux_frontend)
target_compile_options(agni-closure-context-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME closure-context COMMAND agni-closure-context-tests)
set_tests_properties(closure-context PROPERTIES LABELS fast)

add_executable(agni-pattern-coverage-tests tests/sema/exhaustiveness_test.cc)
target_link_libraries(agni-pattern-coverage-tests PRIVATE crux_frontend)
target_compile_options(agni-pattern-coverage-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME pattern-coverage COMMAND agni-pattern-coverage-tests)
set_tests_properties(pattern-coverage PROPERTIES LABELS fast)

add_executable(agni-closure-scope-tests tests/sema/closure_scope_test.cc)
target_link_libraries(agni-closure-scope-tests PRIVATE crux_frontend)
target_compile_options(agni-closure-scope-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME closure-scope COMMAND agni-closure-scope-tests)
set_tests_properties(closure-scope PROPERTIES LABELS fast)

add_executable(agni-match-intervals-tests tests/sema/match_intervals_test.cc)
target_link_libraries(agni-match-intervals-tests PRIVATE crux_frontend)
target_compile_options(agni-match-intervals-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME match-intervals COMMAND agni-match-intervals-tests)
set_tests_properties(match-intervals PROPERTIES LABELS fast)

add_executable(agni-destructure-tests tests/sema/destructure_test.cc)
target_link_libraries(agni-destructure-tests PRIVATE crux_frontend)
target_compile_options(agni-destructure-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME destructure COMMAND agni-destructure-tests)
set_tests_properties(destructure PROPERTIES LABELS fast)

add_executable(agni-body-symbols-tests tests/sema/symbols_test.cc)
target_link_libraries(agni-body-symbols-tests PRIVATE crux_frontend)
target_compile_options(agni-body-symbols-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME body-symbols COMMAND agni-body-symbols-tests)
set_tests_properties(body-symbols PROPERTIES LABELS fast)

add_executable(agni-completion-probes-tests tests/sema/completion_test.cc)
target_link_libraries(agni-completion-probes-tests PRIVATE crux_frontend)
target_compile_options(agni-completion-probes-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME completion-probes COMMAND agni-completion-probes-tests)
set_tests_properties(completion-probes PROPERTIES LABELS fast)

add_executable(agni-editor-links-tests tests/sema/editor_links_test.cc)
target_link_libraries(agni-editor-links-tests PRIVATE crux_frontend)
target_compile_options(agni-editor-links-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME editor-links COMMAND agni-editor-links-tests)
set_tests_properties(editor-links PROPERTIES LABELS fast)

add_executable(agni-deprecation-tests tests/sema/deprecation_test.cc)
target_link_libraries(agni-deprecation-tests PRIVATE crux_frontend)
target_compile_options(agni-deprecation-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME deprecation COMMAND agni-deprecation-tests)
set_tests_properties(deprecation PROPERTIES LABELS fast)

add_executable(agni-generic-bounds-tests tests/sema/bounds_test.cc)
target_link_libraries(agni-generic-bounds-tests PRIVATE crux_frontend)
target_compile_options(agni-generic-bounds-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME generic-bounds COMMAND agni-generic-bounds-tests)
set_tests_properties(generic-bounds PROPERTIES LABELS fast)

add_executable(agni-alias-resolution-tests tests/sema/resolve_alias_test.cc)
target_link_libraries(agni-alias-resolution-tests PRIVATE crux_frontend)
target_compile_options(agni-alias-resolution-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME alias-resolution COMMAND agni-alias-resolution-tests)
set_tests_properties(alias-resolution PROPERTIES LABELS fast)

add_executable(agni-type-parameters-tests tests/sema/type_parameters_test.cc)
target_link_libraries(agni-type-parameters-tests PRIVATE crux_frontend)
target_compile_options(agni-type-parameters-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME type-parameters COMMAND agni-type-parameters-tests)
set_tests_properties(type-parameters PROPERTIES LABELS fast)

add_executable(agni-member-visibility-tests tests/sema/visibility_test.cc)
target_link_libraries(agni-member-visibility-tests PRIVATE crux_frontend)
target_compile_options(agni-member-visibility-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME member-visibility COMMAND agni-member-visibility-tests)
set_tests_properties(member-visibility PROPERTIES LABELS fast)

add_executable(agni-lookup-diagnostics-tests tests/sema/lookup_diagnostics_test.cc)
target_link_libraries(agni-lookup-diagnostics-tests PRIVATE crux_frontend)
target_compile_options(agni-lookup-diagnostics-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME lookup-diagnostics COMMAND agni-lookup-diagnostics-tests)
set_tests_properties(lookup-diagnostics PROPERTIES LABELS fast)

add_executable(agni-length-folding-tests tests/sema/length_folding_test.cc)
target_link_libraries(agni-length-folding-tests PRIVATE crux_frontend)
target_compile_options(agni-length-folding-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME length-folding COMMAND agni-length-folding-tests)
set_tests_properties(length-folding PROPERTIES LABELS fast)

add_executable(agni-type-resolution-tests tests/sema/resolve_test.cc)
target_link_libraries(agni-type-resolution-tests PRIVATE crux_frontend)
target_compile_options(agni-type-resolution-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME type-resolution COMMAND agni-type-resolution-tests)
set_tests_properties(type-resolution PROPERTIES LABELS fast)

add_executable(agni-type-projections-tests tests/sema/AssociatedTypesTests.cpp)
target_link_libraries(agni-type-projections-tests PRIVATE crux_frontend)
target_compile_options(agni-type-projections-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME type-projections COMMAND agni-type-projections-tests)
set_tests_properties(type-projections PROPERTIES LABELS fast)

add_executable(agni-concrete-calls-tests tests/sema/ConcreteCallsTests.cpp)
target_link_libraries(agni-concrete-calls-tests PRIVATE crux_frontend)
target_compile_options(agni-concrete-calls-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME concrete-calls COMMAND agni-concrete-calls-tests)
set_tests_properties(concrete-calls PROPERTIES LABELS fast)

add_executable(agni-interface-requirements-tests tests/sema/RequirementsTests.cpp)
target_link_libraries(agni-interface-requirements-tests PRIVATE crux_frontend)
target_compile_options(agni-interface-requirements-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME interface-requirements COMMAND agni-interface-requirements-tests)
set_tests_properties(interface-requirements PROPERTIES LABELS fast)

add_library(agni_x64_fixtures OBJECT tests/backend/x64/object_fixtures_test.cc)
target_link_libraries(agni_x64_fixtures PRIVATE agni_fast_x64)
target_compile_options(agni_x64_fixtures PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_executable(agni-fast-x64-tests tests/backend/x64/backend_test.cc)
target_link_libraries(agni-fast-x64-tests PRIVATE agni_x64_fixtures agni_fast_x64)
target_compile_options(agni-fast-x64-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME fast-x64-contract COMMAND agni-fast-x64-tests)
set_tests_properties(fast-x64-contract PROPERTIES LABELS fast)

# BLAKE3 vectors, streaming, cache secret, deep interface hash (fast-builds P1c 14a).
add_executable(agni-link-tests tests/link/link_contract_test.cc)
target_link_libraries(agni-link-tests PRIVATE agni_link)
target_compile_options(agni-link-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME native-link-contract COMMAND agni-link-tests "${CMAKE_CURRENT_BINARY_DIR}/test-native-link-contract")
set_tests_properties(native-link-contract PROPERTIES LABELS fast)

add_executable(crux-hash-tests tests/hash.cpp)
target_link_libraries(crux-hash-tests PRIVATE agni_cache_key agni_link agni_x64_fixtures agni_fast_x64 crux_frontend crux_codegen crux_noop)
if(WIN32)
  target_link_libraries(crux-hash-tests PRIVATE advapi32)
endif()
target_compile_options(crux-hash-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME hash COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hash.py"
  "$<TARGET_FILE:crux-hash-tests>" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/test-hash-work")
add_executable(agni-cache-wire-tests tests/cache/record_wire_test.cc)
target_link_libraries(agni-cache-wire-tests PRIVATE crux_frontend crux_noop)
target_compile_options(agni-cache-wire-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME cache-record-wire COMMAND agni-cache-wire-tests)

add_executable(agni-summary-tests tests/cache/summary_test.cc)
target_link_libraries(agni-summary-tests PRIVATE crux_frontend crux_noop)
target_compile_options(agni-summary-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME summary-body-skips COMMAND agni-summary-tests)
set_tests_properties(summary-body-skips PROPERTIES LABELS fast)

add_executable(agni-frame-layout-tests tests/sema/FrameLayoutTests.cpp)
target_link_libraries(agni-frame-layout-tests PRIVATE crux_frontend)
target_compile_options(agni-frame-layout-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME frame-layout COMMAND agni-frame-layout-tests)
set_tests_properties(frame-layout PROPERTIES LABELS fast)

add_executable(agni-array-passing-tests tests/ir/ArrayPassingTests.cpp)
target_link_libraries(agni-array-passing-tests PRIVATE crux_frontend)
target_compile_options(agni-array-passing-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME ir-array-passing COMMAND agni-array-passing-tests)
set_tests_properties(ir-array-passing PROPERTIES LABELS fast)

add_executable(agni-reflection-tests tests/ir/reflection_test.cc)
target_link_libraries(agni-reflection-tests PRIVATE crux_frontend)
target_compile_options(agni-reflection-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME ir-reflection COMMAND agni-reflection-tests)
set_tests_properties(ir-reflection PROPERTIES LABELS fast)

add_executable(agni-ir-identity-tests tests/ir/identity_test.cc)
target_link_libraries(agni-ir-identity-tests PRIVATE crux_frontend)
target_compile_options(agni-ir-identity-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME ir-identities COMMAND agni-ir-identity-tests)
set_tests_properties(ir-identities PROPERTIES LABELS fast)

add_executable(agni-operand-text-tests tests/ir/operand_text_test.cc)
target_link_libraries(agni-operand-text-tests PRIVATE agni_ir)
target_compile_options(agni-operand-text-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME ir-operand-text COMMAND agni-operand-text-tests)
set_tests_properties(ir-operand-text PROPERTIES LABELS fast)

add_executable(agni-cross-unit-tests tests/partition/cross_unit_test.cc)
target_link_libraries(agni-cross-unit-tests PRIVATE agni_partition_policy)
target_compile_options(agni-cross-unit-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME partition-cross-unit COMMAND agni-cross-unit-tests)
set_tests_properties(partition-cross-unit PROPERTIES LABELS fast)

add_executable(agni-memo-template-tests tests/partition/memo_template_test.cc)
target_link_libraries(agni-memo-template-tests PRIVATE agni_partition)
target_compile_options(agni-memo-template-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME partition-memo-template COMMAND agni-memo-template-tests)
set_tests_properties(partition-memo-template PROPERTIES LABELS fast)

add_executable(agni-instance-origin-tests tests/partition/instance_origins_test.cc)
target_link_libraries(agni-instance-origin-tests PRIVATE agni_partition)
target_compile_options(agni-instance-origin-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME partition-instance-origins COMMAND agni-instance-origin-tests)
set_tests_properties(partition-instance-origins PROPERTIES LABELS fast)

add_executable(agni-panic-graph-tests tests/partition/panic_graph_test.cc)
target_link_libraries(agni-panic-graph-tests PRIVATE agni_partition)
target_compile_options(agni-panic-graph-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME panic-graph COMMAND agni-panic-graph-tests)
set_tests_properties(panic-graph PROPERTIES LABELS fast)

add_executable(agni-verdict-dependency-tests tests/partition/verdict_test.cc)
target_link_libraries(agni-verdict-dependency-tests PRIVATE agni_partition)
target_compile_options(agni-verdict-dependency-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME verdict-dependencies COMMAND agni-verdict-dependency-tests)
set_tests_properties(verdict-dependencies PROPERTIES LABELS fast)

add_executable(agni-stdlib-eligibility-tests tests/cache/stdlib_eligibility_test.cc)
target_link_libraries(agni-stdlib-eligibility-tests PRIVATE crux_codegen)
target_compile_options(agni-stdlib-eligibility-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME stdlib-cache-eligibility COMMAND agni-stdlib-eligibility-tests)
set_tests_properties(stdlib-cache-eligibility PROPERTIES LABELS fast)

add_executable(agni-daemon-cache-tests tests/daemon/warm_program_test.cc)
target_link_libraries(agni-daemon-cache-tests PRIVATE crux_frontend crux_noop)
target_compile_options(agni-daemon-cache-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME daemon-cache-requests COMMAND agni-daemon-cache-tests)
set_tests_properties(daemon-cache-requests PROPERTIES LABELS fast)

add_executable(agni-program-tables-tests tests/cache/program_tables_test.cc)
target_link_libraries(agni-program-tables-tests PRIVATE agni_snapshot_format)
target_compile_options(agni-program-tables-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME snapshot-program-tables COMMAND agni-program-tables-tests)

add_executable(agni-module-load-tests tests/modules/load_test.cc)
target_link_libraries(agni-module-load-tests PRIVATE crux_frontend crux_noop)
target_compile_options(agni-module-load-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME module-load COMMAND agni-module-load-tests)

add_executable(agni-embedded-inputs-tests tests/modules/EmbeddedInputsTests.cpp)
target_link_libraries(agni-embedded-inputs-tests PRIVATE crux_frontend crux_noop)
target_compile_options(agni-embedded-inputs-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME embedded-inputs COMMAND agni-embedded-inputs-tests)

add_executable(agni-import-candidates-tests tests/modules/ImportCandidatesTests.cpp)
target_link_libraries(agni-import-candidates-tests PRIVATE crux_frontend)
target_compile_options(agni-import-candidates-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME import-candidates COMMAND agni-import-candidates-tests)

add_executable(agni-snapshot-format-tests tests/cache/snapshot_format_test.cc)
target_link_libraries(agni-snapshot-format-tests PRIVATE crux_frontend crux_noop)
target_compile_options(agni-snapshot-format-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME snapshot-format COMMAND agni-snapshot-format-tests)

add_executable(agni-syntax-codec-wire-tests tests/cache/syntax_codec_wire_test.cc)
target_link_libraries(agni-syntax-codec-wire-tests PRIVATE agni_syntax_codec)
if(WIN32)
  target_link_options(agni-panic-graph-tests PRIVATE "LINKER:/STACK:8388608")
  target_link_options(agni-verdict-dependency-tests PRIVATE "LINKER:/STACK:8388608")
  target_link_options(agni-stdlib-eligibility-tests PRIVATE "LINKER:/STACK:8388608")
  target_link_options(agni-summary-tests PRIVATE "LINKER:/STACK:8388608")
  target_link_options(agni-daemon-cache-tests PRIVATE "LINKER:/STACK:8388608")
  target_link_options(agni-program-tables-tests PRIVATE "LINKER:/STACK:8388608")
  target_link_options(agni-syntax-codec-wire-tests PRIVATE "LINKER:/STACK:8388608")
  target_link_libraries(agni-syntax-codec-wire-tests PRIVATE "${CRUX_BUILTINS}")
endif()
target_compile_options(agni-syntax-codec-wire-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME syntax-codec-wire COMMAND agni-syntax-codec-wire-tests)

add_executable(crux-ast-codec-tests tests/cache/ast_codec_test.cc
  tests/cache/parsed_module_equivalence_test.cc)
target_link_libraries(crux-ast-codec-tests PRIVATE crux_frontend crux_noop)
target_compile_options(crux-ast-codec-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
# target.cpp datalayouts vs clang, IrTypes sizes vs LLVM under each (fast-builds step 6).
add_executable(crux-layout-probe tests/layout_probe.cpp)
target_link_libraries(crux-layout-probe PRIVATE crux_frontend)
target_compile_options(crux-layout-probe PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME layout-vs-llvm COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_layout.py"
  "$<TARGET_FILE:crux-layout-probe>" "${AGNI_CLANG}" "${CMAKE_CURRENT_BINARY_DIR}/test-layout-work")
# GE.0 game-dev ergonomics corpus (docs/history.md#game-ergonomics): Agni fixtures build + run,
# natural.cx still fails with its recorded code, C twins syntax-checked.
add_test(NAME ergonomics-corpus COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ergonomics.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-ergonomics-work" "${AGNI_CLANG}")
set_tests_properties(ergonomics-corpus PROPERTIES LABELS fast)
# L-DX.10 checks the language review scenarios without executing their programs.
add_test(NAME ergonomics-scenarios COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_scenarios.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-scenarios-work")
set_tests_properties(ergonomics-scenarios PROPERTIES LABELS fast)
add_test(NAME ergonomics-s09-lowering COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_scenarios.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-s09-work" --lower-s09)
set_tests_properties(ergonomics-s09-lowering PROPERTIES LABELS fast)
# R4d d5 dogfood (docs/history.md#r4-foundations d5): history.md#generics-borrowing paper code
# as programs, each built O0 + O2, run, stdout checked against tests/r4_paper/<name>.expected.
add_test(NAME r4-paper COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_r4_paper.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-r4-paper-work")
set_tests_properties(r4-paper PROPERTIES LABELS fast)
# H1.1 debug info (tests/test_debugger.py): code equal none vs lines, remap, lldb in fast;
# gdb / cdb under label debugger-ext (D292: gates.ps1 G11, excluded from G3 / G4; missing = FAIL).
get_filename_component(CRUX_DEBUG_LLVM_BIN "${AGNI_CLANG}" DIRECTORY)
find_program(AGNI_LLDB NAMES lldb-23 lldb HINTS "${CRUX_DEBUG_LLVM_BIN}")
foreach(mode code remap corpus names lldb lldb-vars lldb-enums lldb-arrays lldb-async lldb-formatters natvis)
  add_test(NAME debug-info-${mode} COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_debugger.py"
    "$<TARGET_FILE:agni>" "${CRUX_DEBUG_LLVM_BIN}" "${CMAKE_CURRENT_BINARY_DIR}/test-debug-${mode}" ${mode} "${AGNI_LLDB}")
  set_tests_properties(debug-info-${mode} PROPERTIES LABELS fast TIMEOUT 300)
endforeach()
if(WIN32)
  add_test(NAME debug-info-pdb COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_debugger.py"
    "$<TARGET_FILE:agni>" "${CRUX_DEBUG_LLVM_BIN}" "${CMAKE_CURRENT_BINARY_DIR}/test-debug-pdb" pdb)
  set_tests_properties(debug-info-pdb PROPERTIES LABELS fast TIMEOUT 300)
  find_program(CRUX_CDB NAMES cdb HINTS "C:/Program Files (x86)/Windows Kits/10/Debuggers/x64")
  set(CRUX_EXT_DEBUGGER cdb)
  set(CRUX_EXT_DEBUGGER_PATH "${CRUX_CDB}")
else()
  find_program(CRUX_GDB NAMES gdb)
  set(CRUX_EXT_DEBUGGER gdb)
  set(CRUX_EXT_DEBUGGER_PATH "${CRUX_GDB}")
endif()
add_test(NAME aggregate-lifetimes COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_aggregate_lifetimes.py" "$<TARGET_FILE:agni>")
set_tests_properties(aggregate-lifetimes PROPERTIES LABELS fast TIMEOUT 300)
# H1.5 slices 5a (Windows) + 5b (Linux): --sanitize=address (D84 report, D510 PATH DLL, D509
# slot, D508 errors). The ASan report symbolizes with the llvm-symbolizer path baked into the
# ASan runtime variants (D514; empty argument = none baked).
add_test(NAME sanitize-address COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_sanitizers.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-sanitize-address" "${CRUX_BAKED_SYMBOLIZER}")
set_tests_properties(sanitize-address PROPERTIES LABELS fast TIMEOUT 300)
# R8.2 (D-R8.11): --sanitize=thread on Linux (race reported, std thread + atomics clean, 10 s
# stress, WORK/STOP ends it early); E0816 where the host has no TSan runtime.
add_test(NAME sanitize-thread COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tsan.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-sanitize-thread")
set_tests_properties(sanitize-thread PROPERTIES LABELS fast TIMEOUT 300)
# H1.5 slice 5d: fuzzer sets (D81 sancov, D83 shim, D516 target key; libFuzzer runs N).
add_test(NAME sanitize-fuzzer COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fuzzer.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-sanitize-fuzzer")
set_tests_properties(sanitize-fuzzer PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME debug-info-${CRUX_EXT_DEBUGGER} COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_debugger.py"
  "$<TARGET_FILE:agni>" "${CRUX_DEBUG_LLVM_BIN}" "${CMAKE_CURRENT_BINARY_DIR}/test-debug-ext" ${CRUX_EXT_DEBUGGER} "${CRUX_EXT_DEBUGGER_PATH}")
set_tests_properties(debug-info-${CRUX_EXT_DEBUGGER} PROPERTIES LABELS debugger-ext TIMEOUT 300)
add_executable(crux-ir-failure-tests tests/ir_failure.cpp)
target_link_libraries(crux-ir-failure-tests PRIVATE crux_frontend)
target_compile_options(crux-ir-failure-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME ir-failure COMMAND crux-ir-failure-tests "${CMAKE_CURRENT_BINARY_DIR}/test-ir-failure")
add_executable(agni-lowering-tests tests/lowering/LoweringTests.cpp)
target_link_libraries(agni-lowering-tests PRIVATE agni_lowering)
target_compile_options(agni-lowering-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME lowering-unit COMMAND agni-lowering-tests)

add_executable(crux-ir-builder-tests tests/ir/builder_test.cc)
target_link_libraries(crux-ir-builder-tests PRIVATE agni_ir)
target_compile_options(crux-ir-builder-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME ir-builder COMMAND crux-ir-builder-tests)
add_executable(agni-worker-contract-tests tests/base/concurrency/worker_contract_test.cc)
target_link_libraries(agni-worker-contract-tests PRIVATE agni_concurrency)
target_compile_options(agni-worker-contract-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME worker-contract COMMAND "${Python3_EXECUTABLE}" -IB
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_worker_contract.py" "$<TARGET_FILE:agni-worker-contract-tests>")
set_tests_properties(worker-contract PROPERTIES LABELS fast TIMEOUT 120)

add_executable(agni-llvm-ownership-tests tests/backend/llvm/ownership_test.cc)
target_include_directories(agni-llvm-ownership-tests PRIVATE src)
target_include_directories(agni-llvm-ownership-tests SYSTEM PRIVATE third_party/llvm/include)
target_compile_options(agni-llvm-ownership-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME llvm-ownership COMMAND agni-llvm-ownership-tests)
set_tests_properties(llvm-ownership PROPERTIES LABELS fast)

add_executable(agni-llvm-sink-resources-tests tests/backend/llvm/sink_resources_test.cc)
target_link_libraries(agni-llvm-sink-resources-tests PRIVATE agni_llvm)
target_include_directories(agni-llvm-sink-resources-tests SYSTEM PRIVATE third_party/llvm/include)
target_compile_options(agni-llvm-sink-resources-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME llvm-sink-resources COMMAND agni-llvm-sink-resources-tests)
set_tests_properties(llvm-sink-resources PROPERTIES LABELS fast)

add_executable(agni-llvm-emission-tests tests/backend/llvm/emission_test.cc)
target_link_libraries(agni-llvm-emission-tests PRIVATE agni_llvm)
target_include_directories(agni-llvm-emission-tests SYSTEM PRIVATE third_party/llvm/include)
target_compile_options(agni-llvm-emission-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME llvm-emission COMMAND agni-llvm-emission-tests)
set_tests_properties(llvm-emission PROPERTIES LABELS fast)

add_executable(crux-llvm-smoke tests/llvm_smoke.cpp)
target_link_libraries(crux-llvm-smoke PRIVATE agni_link agni_llvm)
target_include_directories(crux-llvm-smoke SYSTEM PRIVATE third_party/llvm/include)
target_compile_options(crux-llvm-smoke PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME llvm-smoke COMMAND crux-llvm-smoke)
# TextSink vs LlvmSink per op group, and the D22 sink_mismatch normalisation (P1b 10a-2).
add_executable(crux-llvm-sink-tests tests/llvm_sink.cpp)
target_link_libraries(crux-llvm-sink-tests PRIVATE agni_llvm)
target_include_directories(crux-llvm-sink-tests SYSTEM PRIVATE third_party/llvm/include)
target_compile_options(crux-llvm-sink-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME llvm-sink COMMAND crux-llvm-sink-tests)
add_executable(agni-platform-tests tests/platform/files_test.cc)
target_link_libraries(agni-platform-tests PRIVATE agni_platform)
target_compile_options(agni-platform-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME platform-files COMMAND agni-platform-tests "${CMAKE_CURRENT_BINARY_DIR}/platform-files-work")
set_tests_properties(platform-files PROPERTIES LABELS fast TIMEOUT 60 ENVIRONMENT "AGNI_PLATFORM_TEST=example")

add_executable(crux-capture-tests tests/process_capture.cpp)
target_link_libraries(crux-capture-tests PRIVATE agni_platform)
target_compile_options(crux-capture-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME process-capture COMMAND crux-capture-tests)
if(WIN32 AND NOT AGNI_FUZZ)
  # Each executable running frontend code reserves the 8 MiB main stack (src/stack.hpp).
  set(CRUX_STACK_CHECKED agni_bootstrap agni crux-fuzz-formatter-inject crux-type-tests crux-target-tests
      agni-summary-tests agni-panic-graph-tests agni-verdict-dependency-tests agni-stdlib-eligibility-tests agni-daemon-cache-tests agni-program-tables-tests agni-snapshot-format-tests
      agni-syntax-codec-wire-tests crux-ast-codec-tests crux-ir-failure-tests agni-lowering-tests crux-ir-builder-tests crux-llvm-smoke crux-llvm-sink-tests crux-layout-probe)
  foreach(stage IN LISTS CRUX_FUZZ_STAGES)
    list(APPEND CRUX_STACK_CHECKED crux-fuzz-${stage})
  endforeach()
  list(TRANSFORM CRUX_STACK_CHECKED REPLACE "(.+)" "$<TARGET_FILE:\\1>")
  add_test(NAME stack-reserve COMMAND "${Python3_EXECUTABLE}"
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_stack_reserve.py" ${CRUX_STACK_CHECKED})
  set_tests_properties(stack-reserve PROPERTIES LABELS fast)
endif()
add_test(NAME lowering-escapes COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_lowering_escapes.py" "${CMAKE_CURRENT_SOURCE_DIR}/src/lowering")
add_test(NAME lowering-escapes-selftest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lowering_escapes.py")
add_test(NAME cpp-source-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cpp_source.py")
add_test(NAME arch-generator-schema COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_arch_generator.py")
add_test(NAME compiler-graph-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler_graph.py")
set_tests_properties(lowering-escapes-selftest cpp-source-tests arch-generator-schema compiler-graph-tests PROPERTIES LABELS fast)
