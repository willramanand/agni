add_executable(crux-runtime-embed-tests tests/RuntimeEmbedTests.cpp)
target_link_libraries(crux-runtime-embed-tests PRIVATE crux_runtime crux_frontend)
target_compile_options(crux-runtime-embed-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME runtime-embed COMMAND crux-runtime-embed-tests)
add_test(NAME build-id COMMAND "${CMAKE_COMMAND}"
         "-DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_id.cmake"
         "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/test-build-id"
         -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/build_id_test.cmake")
if(CMAKE_GENERATOR STREQUAL "Ninja")
  add_test(NAME build-id-inputs COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_build_identity.py" "${CMAKE_MAKE_PROGRAM}"
    "${CMAKE_CURRENT_BINARY_DIR}" "$<IF:$<VERSION_LESS:${CMAKE_VERSION},3.29>,legacy,modern>")
  set_tests_properties(build-id-inputs PROPERTIES LABELS fast)
endif()
add_test(NAME find-libclang COMMAND "${CMAKE_COMMAND}"
         "-DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/scripts/find_libclang.cmake"
         "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/test-find-libclang"
         -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/find_libclang_test.cmake")
