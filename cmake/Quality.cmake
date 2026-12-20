add_test(NAME compiler-layers COMMAND "${Python3_EXECUTABLE}" -IB
  "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_compiler_layers.py")
add_test(NAME compiler-layer-tests COMMAND "${Python3_EXECUTABLE}" -IB
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler_layers.py")
set_tests_properties(compiler-layers compiler-layer-tests PROPERTIES LABELS fast)

add_custom_target(format-check COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_cpp.py" --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --format-only VERBATIM)
# Resolve generated includes through the build graph before launching Clang.
add_custom_target(quality-inputs DEPENDS ${CRUX_BUILD_ID_HEADERS} "${CRUX_RUNTIME_INC}" "${CRUX_NATVIS_INC}")
add_dependencies(quality-inputs agni_formatter_objects)
foreach(gate IN ITEMS tidy quality)
  set(gate_args)
  if(gate STREQUAL "tidy")
    list(APPEND gate_args --tidy-only)
  endif()
  add_custom_target(${gate}
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_cpp.py"
      --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --config "$<CONFIG>"
      --coverage-report "${CMAKE_CURRENT_BINARY_DIR}/${gate}-coverage-$<CONFIG>.json"
      ${gate_args} VERBATIM)
  add_dependencies(${gate} quality-inputs)
endforeach()

# The migration profile is isolated from the root policy. These checks require
# matching LLVM extras, which ordinary build/test-only machines need not have.
add_custom_target(host-standard
  COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_host_standard.py"
    --build-dir "${CMAKE_CURRENT_BINARY_DIR}"
  COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_host_standard.py"
    --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --config "$<CONFIG>"
    --report "${CMAKE_CURRENT_BINARY_DIR}/host-coverage-$<CONFIG>.json"
  COMMAND "$<TARGET_FILE:agni-host-profile-tests>"
  COMMAND "$<TARGET_FILE:agni-calling-convention-tests>"
  COMMAND "$<TARGET_FILE:agni-count-tests>"
  COMMAND "$<TARGET_FILE:agni-json-escape-tests>"
  COMMAND "$<TARGET_FILE:agni-borrow-options-core-tests>"
  COMMAND "$<TARGET_FILE:agni-markdown-recovery-tests>"
  COMMAND "$<TARGET_FILE:agni-json-tests>"
  DEPENDS agni-host-profile-tests agni-calling-convention-tests agni-count-tests agni-json-escape-tests
    agni-borrow-options-core-tests agni-markdown-recovery-tests agni-json-tests
  VERBATIM)
add_custom_target(cpp-style
  COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cpp_style.py"
    --build-dir "${CMAKE_CURRENT_BINARY_DIR}"
  COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_cpp_style.py"
    --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --config "$<CONFIG>"
    --coverage-report "${CMAKE_CURRENT_BINARY_DIR}/style-coverage-$<CONFIG>.json"
  VERBATIM)
add_dependencies(cpp-style host-standard)
add_dependencies(quality host-standard)
