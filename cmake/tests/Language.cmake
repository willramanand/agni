add_test(NAME file-request COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_file_request.py"
  "$<TARGET_FILE:agni>" "$<TARGET_FILE:agni_bootstrap>")
set_tests_properties(file-request PROPERTIES LABELS fast TIMEOUT 120)
add_test(NAME lc4a-containers COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc4a_containers.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(lc4a-containers PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME stringview-eq COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_stringview_eq.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(stringview-eq PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l4-5-manifest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_5_manifest.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l4-5-manifest-work")
set_tests_properties(l4-5-manifest PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l4-6-sqluuid-snapshot COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_6_sqluuid_snapshot.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l4-6-sqluuid-snapshot-work")
set_tests_properties(l4-6-sqluuid-snapshot PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l4-7-xpkg-inline COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_7_xpkg_inline.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l4-7-xpkg-inline-work")
set_tests_properties(l4-7-xpkg-inline PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME veyl-model-export COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_veyl_export.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(veyl-model-export PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME veyl-sdk-free COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_veyl_sdk_free.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(veyl-sdk-free PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME veyl-project COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_veyl_project.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(veyl-project PROPERTIES LABELS integration TIMEOUT 600 SKIP_RETURN_CODE 77)
add_test(NAME l0-4-daemon-ast COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l0_4_daemon_ast.py"
  "$<TARGET_FILE:agni-ast-codec-tests>" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l0-4-daemon-ast-work")
set_tests_properties(l0-4-daemon-ast PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l5-0-comdat COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_0_comdat.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l5-0-comdat-work")
set_tests_properties(l5-0-comdat PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l10-2-block-on COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_2_block_on.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l10-2-block-on PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l10-6a-combinators COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_6a_combinators.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l10-6a-combinators PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l5-1b-link-demand COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_1b_link_demand.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l5-1b-link-demand-work")
set_tests_properties(l5-1b-link-demand PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME ld035-bufwriter COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ld035_bufwriter.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(ld035-bufwriter PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l10-1-async-diag COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_1_async_diag.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l10-1-async-diag-work")
set_tests_properties(l10-1-async-diag PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l9-3-backend-matrix COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l9_3_backend_matrix.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l9-3-backend-matrix-work")
set_tests_properties(l9-3-backend-matrix PROPERTIES LABELS fast TIMEOUT 240)
add_test(NAME lc3-lc6 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc3_lc6.py")
set_tests_properties(lc3-lc6 PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
add_test(NAME l7-12-surface COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_12_surface.py")
set_tests_properties(l7-12-surface PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
add_test(NAME l1-4-emit-deps COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l1_4_emit_deps.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l1-4-emit-deps-work")
set_tests_properties(l1-4-emit-deps PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME ld033-error-trace COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ld033_error_trace.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-ld033-error-trace-work")
set_tests_properties(ld033-error-trace PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l5-4-contract-cards COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_4_contract_cards.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l5-4-contract-cards PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l8-2-discard-lint COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l8_2_discard_lint.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l8-2-discard-lint-work")
set_tests_properties(l8-2-discard-lint PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l8-1-papercuts COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l8_1_papercuts.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l8-1-papercuts PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME l4-2-effect-replay COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_2_effect_replay.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l4-2-effect-replay-work")
set_tests_properties(l4-2-effect-replay PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l5-1a-import-hygiene COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_1a_import_hygiene.py")
set_tests_properties(l5-1a-import-hygiene PROPERTIES LABELS fast TIMEOUT 180
  ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
add_test(NAME l5-2-export-index COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_2_export_index.py")
set_tests_properties(l5-2-export-index PROPERTIES LABELS fast TIMEOUT 240
  ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
add_executable(agni-decl-only-std-probe tests/probes/DeclOnlyStdTests.cpp)
target_link_libraries(agni-decl-only-std-probe PRIVATE agni_frontend agni_codegen agni_noop)
agni_host_core(agni-decl-only-std-probe)
add_test(NAME l5-3-decl-only-std COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_3_decl_only_std.py")
set_tests_properties(l5-3-decl-only-std PROPERTIES LABELS fast TIMEOUT 240
  ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>;AGNI_FRONTEND_PROBE=$<TARGET_FILE:agni-decl-only-std-probe>")
add_test(NAME l7-6-cleanup-hovers COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_6_cleanup_and_hovers.py")
set_tests_properties(l7-6-cleanup-hovers PROPERTIES LABELS fast TIMEOUT 240
  ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
add_test(NAME l10-3-task-cx COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_3_task_cx.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l10-3-task-cx PROPERTIES LABELS fast TIMEOUT 240)
add_test(NAME l10-7-cancellation COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_7_cancellation.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l10-7-cancellation PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l10-6c-group-local COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_6c_group_local.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l10-6c-group-local PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l10-9-not-across-await COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_9_not_across_await.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l10-9-not-across-await PROPERTIES LABELS fast TIMEOUT 240)
add_test(NAME ld039-borrowed-errors COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ld039_borrowed_errors.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(ld039-borrowed-errors PROPERTIES LABELS fast TIMEOUT 240)
add_test(NAME l10-11-runtime COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_11_runtime.py")
set_tests_properties(l10-11-runtime PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
add_test(NAME l7-3-closure-typing COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_3_closure_typing.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l7-3-closure-typing PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l7-4-l7-7-fnonce-defer COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_4_l7_7_fnonce_defer.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l7-4-l7-7-fnonce-defer PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l7-5-result-adapters COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_5_result_adapters.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l7-5-result-adapters PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l5-6-consolidation COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_6_consolidation.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l5-6-consolidation PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME lc4-safety-lint COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc4_safety_lint.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(lc4-safety-lint PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l7-8-l7-11-ldx4 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_8_l7_11_ldx4.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l7-8-l7-11-ldx4 PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME specialization-plan COMMAND "${Python3_EXECUTABLE}" -IB
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_specialization_plan.py" "$<TARGET_FILE:agni>")
set_tests_properties(specialization-plan PROPERTIES LABELS fast TIMEOUT 420)
add_test(NAME l4-2b-partition-memo COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_2b_partition_memo.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l4-2b-partition-memo PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l-own-7-from-lint COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_7_from_lint.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l-own-7-from-lint PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l7-10-callable-hygiene COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_10_callable_hygiene.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l7-10-callable-hygiene PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l5-5-naming COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_5_naming.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l5-5-naming PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l4-3-instance-verdict-cache COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_3_instance_verdict_cache.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l4-3-instance-verdict-cache PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME lc7-d-bucket COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc7_d_bucket.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(lc7-d-bucket PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME lc8-interior-mut COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc8_interior_mut.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(lc8-interior-mut PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l-own-7-union-default COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_7_union_default.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l-own-7-union-default PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l10-5-async-borrow-defer COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_5_async_borrow_defer.py")
set_tests_properties(l10-5-async-borrow-defer PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
add_test(NAME l10-4-pin-parser COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_4_pin_parser.py")
set_tests_properties(l10-4-pin-parser PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
add_executable(agni-pinning-probe tests/probes/PinningTests.cpp)
target_link_libraries(agni-pinning-probe PRIVATE agni_frontend agni_codegen agni_noop)
agni_host_core(agni-pinning-probe)
add_test(NAME l10-4-pinning-matrix COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_4_pinning_matrix.py")
set_tests_properties(l10-4-pinning-matrix PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>;AGNI_FRONTEND_PROBE=$<TARGET_FILE:agni-pinning-probe>")
add_test(NAME l10-8-defer-await COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_8_defer_await.py")
set_tests_properties(l10-8-defer-await PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
add_test(NAME lc5-sealed-contracts COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc5_sealed_contracts.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(lc5-sealed-contracts PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l-dx-7-l7-2-stdlib COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_dx_7_l7_2_stdlib.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l-dx-7-l7-2-stdlib PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l5-7-driver-decoupling COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_7_driver_decoupling.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l5-7-driver-decoupling PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME lc7-const-constructors COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc7_const_constructors.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(lc7-const-constructors PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l-dx-3-derived-ops COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_dx_3_derived_ops.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l-dx-3-derived-ops PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l-dx-6-own-interface-any COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_dx_6_own_interface_any.py")
set_tests_properties(l-dx-6-own-interface-any PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
add_test(NAME l10-6b-async-let COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_6b_async_let.py")
set_tests_properties(l10-6b-async-let PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
add_test(NAME l7-9-ffi-callback COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_9_ffi_callback.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l7-9-ffi-callback PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l7-10-callable-fails COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_10_callable_fails.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l7-10-callable-fails PROPERTIES LABELS fast TIMEOUT 300)
add_executable(agni-body-result-probe tests/probes/BodyResultTests.cpp)
target_link_libraries(agni-body-result-probe PRIVATE agni_frontend)
agni_host_core(agni-body-result-probe)
add_test(NAME l4-10-body-result COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_10_body_result.py")
set_tests_properties(l4-10-body-result PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>;AGNI_FRONTEND_PROBE=$<TARGET_FILE:agni-body-result-probe>")
add_executable(agni-pkg-snapshot-probe tests/probes/PkgSnapshotTests.cpp)
target_link_libraries(agni-pkg-snapshot-probe PRIVATE agni_frontend agni_codegen agni_noop)
agni_host_core(agni-pkg-snapshot-probe)
add_test(NAME l4-9-pkg-snapshot COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_9_pkg_snapshot.py")
set_tests_properties(l4-9-pkg-snapshot PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>;AGNI_FRONTEND_PROBE=$<TARGET_FILE:agni-pkg-snapshot-probe>")
add_test(NAME l10-8-tls-close-notify COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_8_tls_close_notify.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l10-8-tls-close-notify PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l10-10-parser COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_10_parser.py")
set_tests_properties(l10-10-parser PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
add_test(NAME l10-10-async-ergonomics COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_10_async_ergonomics.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l10-10-async-ergonomics PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l4-4-split-surface COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_4_split_surface.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l4-4-split-surface PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l-own-8-receiver-view COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_8_receiver_view.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l-own-8-receiver-view PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l-own-5-borrowedness COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_5_borrowedness.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l-own-5-borrowedness PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l-own-6-borrowed-generics COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_6_borrowed_generics.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l-own-6-borrowed-generics PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l-dx-7-exclusive-for COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_dx_7_exclusive_for.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l-dx-7-exclusive-for PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME l7-2-deref COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_2_deref.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(l7-2-deref PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME g0-14-16-2-6-std COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g0_14_g0_16_g2_6_std.py")
set_tests_properties(g0-14-16-2-6-std PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
add_test(NAME g2-7-data-formats COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g2_7_data_formats.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(g2-7-data-formats PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME g5-1-http-core COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g5_1_http_core.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(g5-1-http-core PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME g5-1-async-server COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g5_1_async_server.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(g5-1-async-server PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME g0-3-c-import COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g0_3_c_import.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(g0-3-c-import PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME g0-3-c-import-project COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g0_3_c_import_project.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(g0-3-c-import-project PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME g0-3-vendor-bindings COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g0_3_vendor_bindings.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(g0-3-vendor-bindings PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME registry-cli COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_registry_cli.py")
set_tests_properties(registry-cli PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
add_test(NAME registry-caching-hardening COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_registry_caching_and_hardening.py")
set_tests_properties(registry-caching-hardening PROPERTIES LABELS fast TIMEOUT 300
  ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
# Exercise the shipped command, including the native console or pseudoterminal.
foreach(suite IN ITEMS check_help check_diagnostics check_graph_warnings test_source_resolution)
  add_test(NAME agni-${suite} COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/${suite}.py" "$<TARGET_FILE:agni>")
  set_tests_properties(agni-${suite} PROPERTIES LABELS fast TIMEOUT 300)
endforeach()
if(WIN32)
  set(terminal_test test_terminal_console.py)
else()
  set(terminal_test test_terminal_pty.py)
endif()
add_test(NAME agni-terminal COMMAND "${Python3_EXECUTABLE}" -I
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/${terminal_test}" "$<TARGET_FILE:agni>")
set_tests_properties(agni-terminal PROPERTIES LABELS fast TIMEOUT 180)
foreach(suite IN ITEMS test_release_payload test_install_payload)
  add_test(NAME agni-${suite} COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/${suite}.py")
  set_tests_properties(agni-${suite} PROPERTIES LABELS fast TIMEOUT 180)
endforeach()
add_test(NAME agni-upgrade COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_upgrade.py" "$<TARGET_FILE:agni>")
set_tests_properties(agni-upgrade PROPERTIES LABELS fast TIMEOUT 120)
add_test(NAME p1-deferred-static-assert COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p1_deferred_static_assert.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(p1-deferred-static-assert PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME fable-std-ergonomics COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_std_ergonomics.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(fable-std-ergonomics PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME fable-std-clone COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_std_clone.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(fable-std-clone PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME fable-std-display COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_std_display.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(fable-std-display PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME fable-lang-ergonomics-1 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_lang_ergonomics_1.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(fable-lang-ergonomics-1 PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME g0-compiler-batch2-bugs COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler_batch2_bugs.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(g0-compiler-batch2-bugs PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME fable-lang-ergonomics-3 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_lang_ergonomics_3.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(fable-lang-ergonomics-3 PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME as03-dead-surface COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_as03_dead_surface.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as03-work")
set_tests_properties(as03-dead-surface PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME as04-lint-and-fix COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_as04_lint_and_fix.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as04-work")
set_tests_properties(as04-lint-and-fix PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME lint-restrictions COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lint_restrictions.py" "$<TARGET_FILE:agni>")
add_test(NAME project-policy COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_project_policy.py" "$<TARGET_FILE:agni>")
add_test(NAME lint-idioms COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lint_idioms.py" "$<TARGET_FILE:agni>")
add_test(NAME first-party-audit COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_first_party_audit.py")
set_tests_properties(first-party-audit PROPERTIES LABELS fast)
add_test(NAME first-party COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_first_party.py" "$<TARGET_FILE:agni>")
set_tests_properties(lint-restrictions project-policy lint-idioms first-party PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME std-policy COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_std_policy.py" "$<TARGET_FILE:agni>")
set_tests_properties(std-policy PROPERTIES LABELS slow TIMEOUT 1800 RUN_SERIAL TRUE)
add_test(NAME std-qpack-static COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_std_qpack_static.py" "$<TARGET_FILE:agni>")
set_tests_properties(std-qpack-static PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME as06-package-consumers COMMAND "${CMAKE_COMMAND}" -E env AGNI_TEST_NO_LOCALDB=1
  "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as06-work"
  CompilerTests.test_package_benchmark_builds CompilerTests.test_sql_live_fixture_builds
  CompilerTests.test_std_sql_prepared_cursor_pool_savepoint CompilerTests.test_std_sql_tx_failure_semantics
  CompilerTests.test_std_sql_exec_args CompilerTests.test_std_sql_connection_not_share
  CompilerTests.test_std_sql_pool_lifecycle_and_recovery CompilerTests.test_std_sql_query_args_and_transaction_closure
  CompilerTests.test_std_sql_odbc_localdb_tx CompilerTests.test_std_sql_odbc_localdb_unicode_cache
  CompilerTests.test_std_sql_odbc_localdb_error_model CompilerTests.test_std_sql_odbc_localdb_row_ref)
set_tests_properties(as06-package-consumers PROPERTIES LABELS fast TIMEOUT 1200)
add_test(NAME as07-empty-slice COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_as07_empty_slice.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as07-work")
set_tests_properties(as07-empty-slice PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME as11-params-regression COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_as11_params_regression.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as11-work")
set_tests_properties(as11-params-regression PROPERTIES LABELS fast TIMEOUT 300)
add_test(NAME oo-stage-b COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_oo_stage_b.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-oo-stage-b-work")
set_tests_properties(oo-stage-b PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME oo-stage-c COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_oo_stage_c.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-oo-stage-c-work")
set_tests_properties(oo-stage-c PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME oo-stage-d COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_oo_stage_d.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-oo-stage-d-work")
set_tests_properties(oo-stage-d PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME oo-stage-e COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_oo_stage_e.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-oo-stage-e-work")
set_tests_properties(oo-stage-e PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME oo-stage-f COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_oo_stage_f.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-oo-stage-f-work")
set_tests_properties(oo-stage-f PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME oo-stage-f1 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_oo_stage_f1.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-oo-stage-f1-work")
set_tests_properties(oo-stage-f1 PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME oo-stage-g COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_oo_stage_g.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-oo-stage-g-work")
set_tests_properties(oo-stage-g PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME kiln-compiler-items COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_kiln_compiler_items.py"
  "$<TARGET_FILE:agni>")
set_tests_properties(kiln-compiler-items PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME kiln-defaults-contextual COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_kiln_defaults_contextual.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-kiln-defaults-contextual-work")
set_tests_properties(kiln-defaults-contextual PROPERTIES LABELS fast TIMEOUT 180)
add_test(NAME release-closure-inline COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_release_closure_inline.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-release-closure-inline-work")
set_tests_properties(release-closure-inline PROPERTIES LABELS fast TIMEOUT 180)
foreach(suite IN ITEMS
    kiln_batch2_p1
    kiln_batch2_p1_const_test
    kiln_batch2_p2
    kiln_batch2_doc
    kiln_batch2_stdlib
    kiln_batch2_p3_closures
    kiln_batch2_p3_generics
    kiln_batch2_p3_borrows
    kiln_batch2_p3_syntax_const
    kiln_batch3_codegen_simd
    kiln_batch3_sema_syntax
    kiln_batch3_borrows
    kiln_batch3_stdlib
    kiln_batch4_llvm_fmt
    kiln_batch4_sema
    kiln_batch4_lint
    kiln_batch5
    kiln_batch6
    kiln_batch6_set_a
    kiln_batch6_eq
    kiln_batch6_guard
    kiln_batch6_update
    kiln_batch6_text_match
    kiln_batch6_share
    kiln_batch6_const
    kiln_batch6_borrow
    kiln_batch6_integration
    kiln_batch7_loan_drop
    kiln_batch7_calls
    kiln_batch7_iflet
    pqc_primitives
    pqc_tls_http
    pqc_x509_tls_auth
    roadmap_m1_s01_bounded_io
    roadmap_m1_s02_root_temp
    roadmap_m1_s03_budget
    roadmap_m2_s04_protected_secret
    roadmap_m2_s05_mtls_revocation
    roadmap_m2_s06_keys_pass_aead
    roadmap_m2_s07_rsa_ecdsa
    roadmap_m3_s08_http_stream
    roadmap_m3_s09_vectored
    roadmap_m3_s10_net_dns_udp
    roadmap_m3_s11_concurrency
    roadmap_m3_s12_process_async_file
    roadmap_m4_s13_formats
    roadmap_m4_s14_collections
    roadmap_m4_s15_text_time_path
    roadmap_m4_s16_diag_test)
  string(REPLACE "_" "-" test_name "${suite}")
  add_test(NAME "${test_name}" COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_${suite}.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties("${test_name}" PROPERTIES LABELS fast TIMEOUT 300)
endforeach()
add_test(NAME git-private-auth COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_git_private_auth.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-git-private-auth-work")
set_tests_properties(git-private-auth PROPERTIES LABELS fast TIMEOUT 180)
