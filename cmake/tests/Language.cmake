# Frontend/backend probe executables used by subsystem integration tests.
add_executable(agni-decl-only-std-probe tests/probes/DeclOnlyStdTests.cpp)
target_link_libraries(agni-decl-only-std-probe PRIVATE agni_frontend agni_codegen agni_noop)
agni_host_core(agni-decl-only-std-probe)

add_executable(agni-pinning-probe tests/probes/PinningTests.cpp)
target_link_libraries(agni-pinning-probe PRIVATE agni_frontend agni_codegen agni_noop)
agni_host_core(agni-pinning-probe)

add_executable(agni-body-result-probe tests/probes/BodyResultTests.cpp)
target_link_libraries(agni-body-result-probe PRIVATE agni_frontend)
agni_host_core(agni-body-result-probe)

add_executable(agni-pkg-snapshot-probe tests/probes/PkgSnapshotTests.cpp)
target_link_libraries(agni-pkg-snapshot-probe PRIVATE agni_frontend agni_codegen agni_noop)
agni_host_core(agni-pkg-snapshot-probe)

# Declarative .agni UI tests (check/lint diagnostics via persistent zero-LLVM worker).
add_test(NAME ui-tests COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/agni_test.py"
  "$<TARGET_FILE:agni>"
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui"
  --worker "$<TARGET_FILE:agni-test-worker>")
set_tests_properties(ui-tests PROPERTIES LABELS fast TIMEOUT 180)

# Declarative .agni compile-and-run tests (sharded across 2 parallel CTest jobs).
foreach(shard RANGE 1)
  add_test(NAME run-tests-${shard} COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/agni_test.py"
    "$<TARGET_FILE:agni>"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/run"
    --shard "${shard}/2")
  set_tests_properties(run-tests-${shard} PROPERTIES LABELS fast TIMEOUT 300)
endforeach()

# Subsystem integration suites (tests/integration/).
foreach(shard RANGE 1)
  add_test(NAME integration-incremental-${shard} COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/test_incremental_cache.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-integration-incremental-${shard}")
  set_tests_properties(integration-incremental-${shard} PROPERTIES LABELS fast TIMEOUT 420
    ENVIRONMENT "AGNI_TEST_SHARD=${shard}/2")

  add_test(NAME integration-codegen-${shard} COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/test_codegen_and_daemon.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-integration-codegen-${shard}")
  set_tests_properties(integration-codegen-${shard} PROPERTIES LABELS fast TIMEOUT 420
    ENVIRONMENT "AGNI_TEST_SHARD=${shard}/2")

  add_test(NAME integration-async-${shard} COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/test_async.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-integration-async-${shard}")
  set_tests_properties(integration-async-${shard} PROPERTIES LABELS fast TIMEOUT 420
    ENVIRONMENT "AGNI_TEST_SHARD=${shard}/2")

  add_test(NAME integration-language-${shard} COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/test_language_regressions.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-integration-language-${shard}")
  set_tests_properties(integration-language-${shard} PROPERTIES LABELS fast TIMEOUT 420
    ENVIRONMENT "AGNI_TEST_SHARD=${shard}/2")
endforeach()

set(AGNI_INTEGRATION_SUITES
  "query-engine|test_query_engine.py|300"
  "lint-policy|test_lint_and_policy.py|360"
  "oo-migration|test_oo_and_migration.py|300"
  "borrow-ownership|test_borrow_and_ownership.py|360"
  "closures-syntax|test_closures_and_syntax.py|360"
  "modules-stdlib|test_modules_and_stdlib.py|360"
  "net-crypto|test_stdlib_net_and_crypto.py|360"
  "io-os|test_stdlib_io_and_os.py|300"
  "c-import-interop|test_c_import_and_interop.py|360"
  "cli-registry|test_cli_and_registry.py|300"
  "docs-tooling|test_docs_and_tooling.py|300"
  "perf-scripts|test_perf_scripts.py|360"
)
foreach(entry IN LISTS AGNI_INTEGRATION_SUITES)
  string(REPLACE "|" ";" _parts "${entry}")
  list(GET _parts 0 _name)
  list(GET _parts 1 _file)
  list(GET _parts 2 _timeout)
  add_test(NAME "integration-${_name}" COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/${_file}"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-integration-${_name}")
  set_tests_properties("integration-${_name}" PROPERTIES LABELS fast TIMEOUT ${_timeout})
endforeach()

add_test(NAME integration-test-infra COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/test_test_infra.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-integration-test-infra")
set_tests_properties(integration-test-infra PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")

foreach(fr_suite IN ITEMS
  fr933_pub_const_cache
  fr929_seq51_parallel_surfaces
  fr928_and_e0002
  fr930_text_match_alternatives
  fr931_optional_try
  perf_compare
  i02_build_reuse
  i03_affected_tests
  i04_property
  i05_sim
  i06_range_simd
  i07_access_policy
  i08_verify
  i09_public_demos)
  string(REPLACE "_" "-" _fr_name "${fr_suite}")
  add_test(NAME "${_fr_name}" COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_${fr_suite}.py")
  set_tests_properties("${_fr_name}" PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BIN=$<TARGET_FILE:agni>")
endforeach()

# Specialized CLI, payload, vendor, and package consumer tests.
add_test(NAME file-request COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_file_request.py"
  "$<TARGET_FILE:agni>" "$<TARGET_FILE:agni_bootstrap>")
set_tests_properties(file-request PROPERTIES LABELS fast TIMEOUT 120)

add_test(NAME veyl-project COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_veyl_project.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(veyl-project PROPERTIES LABELS integration TIMEOUT 600 SKIP_RETURN_CODE 77)

add_test(NAME cimport-vendor-bindings COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_cimport_vendor_bindings.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(cimport-vendor-bindings PROPERTIES LABELS fast TIMEOUT 300)

foreach(suite IN ITEMS check_help check_diagnostics check_graph_warnings)
  string(REPLACE "_" "-" test_name "${suite}")
  add_test(NAME "agni-${test_name}" COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/${suite}.py" "$<TARGET_FILE:agni>")
  set_tests_properties("agni-${test_name}" PROPERTIES LABELS fast TIMEOUT 300)
endforeach()

if(WIN32)
  set(terminal_test test_terminal_console.py)
else()
  set(terminal_test test_terminal_pty.py)
endif()
add_test(NAME agni-terminal COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/${terminal_test}" "$<TARGET_FILE:agni>")
set_tests_properties(agni-terminal PROPERTIES LABELS fast TIMEOUT 180)

add_test(NAME agni-release-payload COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_release_payload.py")
set_tests_properties(agni-release-payload PROPERTIES LABELS fast TIMEOUT 180)

add_test(NAME agni-install-payload COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_install_payload.py")
set_tests_properties(agni-install-payload PROPERTIES LABELS fast TIMEOUT 180)

add_test(NAME std-policy COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_std_policy.py" "$<TARGET_FILE:agni>")
set_tests_properties(std-policy PROPERTIES LABELS slow TIMEOUT 1800 RUN_SERIAL TRUE)

add_test(NAME package-consumers COMMAND "${CMAKE_COMMAND}" -E env AGNI_TEST_NO_LOCALDB=1
  "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-package-consumers-work"
  CompilerTests.test_package_benchmark_builds CompilerTests.test_sql_live_fixture_builds
  CompilerTests.test_std_sql_prepared_cursor_pool_savepoint CompilerTests.test_std_sql_tx_failure_semantics
  CompilerTests.test_std_sql_exec_args CompilerTests.test_std_sql_connection_not_share
  CompilerTests.test_std_sql_pool_lifecycle_and_recovery CompilerTests.test_std_sql_query_args_and_transaction_closure
  CompilerTests.test_std_sql_odbc_localdb_tx CompilerTests.test_std_sql_odbc_localdb_unicode_cache
  CompilerTests.test_std_sql_odbc_localdb_error_model CompilerTests.test_std_sql_odbc_localdb_row_ref)
set_tests_properties(package-consumers PROPERTIES LABELS fast TIMEOUT 1200)
