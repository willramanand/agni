# One harness per frontend stage. With AGNI_FUZZ these are libFuzzer binaries; otherwise a
# replay main runs them over examples/ as a portable crash regression (fuzz-replay-*).
set(CRUX_FUZZ_STAGES lexer parser checker borrow formatter borrowdiff)
set(CRUX_FUZZ_STAGE_INDEX 0)
foreach(stage IN LISTS CRUX_FUZZ_STAGES)
  add_executable(crux-fuzz-${stage} tests/fuzz/FuzzFrontendTests.cpp)
  target_link_libraries(crux-fuzz-${stage} PRIVATE crux_frontend)
  target_compile_definitions(crux-fuzz-${stage} PRIVATE CRUX_FUZZ_STAGE=${CRUX_FUZZ_STAGE_INDEX})
  target_compile_options(crux-fuzz-${stage} PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(AGNI_FUZZ)
    target_compile_definitions(crux-fuzz-${stage} PRIVATE CRUX_LIBFUZZER)
    target_link_options(crux-fuzz-${stage} PRIVATE -fsanitize=fuzzer)
  elseif(BUILD_TESTING)
    add_test(NAME fuzz-replay-${stage} COMMAND crux-fuzz-${stage} "${CMAKE_CURRENT_SOURCE_DIR}/examples"
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/regressions"
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/text"
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/r4")
    set_tests_properties(fuzz-replay-${stage} PROPERTIES LABELS fast)
  endif()
  math(EXPR CRUX_FUZZ_STAGE_INDEX "${CRUX_FUZZ_STAGE_INDEX} + 1")
endforeach()
if(BUILD_TESTING AND NOT AGNI_FUZZ)
  # sp6j (D424): the borrow differential sees a sparse-only fault (E9000 on every accepted body).
  add_test(NAME fuzz-borrowdiff-fault COMMAND crux-fuzz-borrowdiff "${CMAKE_CURRENT_SOURCE_DIR}/examples")
  set_tests_properties(fuzz-borrowdiff-fault PROPERTIES LABELS fast
    ENVIRONMENT AGNI_INTERNAL_BORROW_SPARSE_FAULT=1
    PASS_REGULAR_EXPRESSION "borrow differential: sparse != dense oracle")
endif()
# Build cache manifest parser (P1c 14c): the manifest is untrusted input from the cache dir.
add_executable(crux-fuzz-manifest tests/fuzz/FuzzManifestTests.cpp)
target_link_libraries(crux-fuzz-manifest PRIVATE crux_frontend)
target_compile_options(crux-fuzz-manifest PRIVATE -Wall -Wextra -Wconversion -Wshadow)
if(AGNI_FUZZ)
  target_compile_definitions(crux-fuzz-manifest PRIVATE CRUX_LIBFUZZER)
  target_link_options(crux-fuzz-manifest PRIVATE -fsanitize=fuzzer)
elseif(BUILD_TESTING)
  add_test(NAME fuzz-replay-manifest COMMAND crux-fuzz-manifest
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/manifest")
  set_tests_properties(fuzz-replay-manifest PROPERTIES LABELS fast)
endif()
# Module summary reader (P2 b4 slice 2): the summary + size sidecar are untrusted cache input.
add_executable(crux-fuzz-summary tests/fuzz/FuzzSummaryTests.cpp)
target_link_libraries(crux-fuzz-summary PRIVATE crux_frontend)
target_compile_options(crux-fuzz-summary PRIVATE -Wall -Wextra -Wconversion -Wshadow)
if(AGNI_FUZZ)
  target_compile_definitions(crux-fuzz-summary PRIVATE CRUX_LIBFUZZER)
  target_link_options(crux-fuzz-summary PRIVATE -fsanitize=fuzzer)
elseif(BUILD_TESTING)
  add_test(NAME fuzz-replay-summary COMMAND crux-fuzz-summary
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/summary")
  set_tests_properties(fuzz-replay-summary PROPERTIES LABELS fast)
endif()
# UTF-8 scalar operations (R2 phase end): src/Utf8.h vs an independent Table 3-7 walk; every
# source file and char literal goes through it.
add_executable(crux-fuzz-utf8 tests/fuzz/FuzzUtf8Tests.cpp)
target_link_libraries(crux-fuzz-utf8 PRIVATE crux_frontend)
target_compile_options(crux-fuzz-utf8 PRIVATE -Wall -Wextra -Wconversion -Wshadow)
if(AGNI_FUZZ)
  target_compile_definitions(crux-fuzz-utf8 PRIVATE CRUX_LIBFUZZER)
  target_link_options(crux-fuzz-utf8 PRIVATE -fsanitize=fuzzer)
elseif(BUILD_TESTING)
  add_test(NAME fuzz-replay-utf8 COMMAND crux-fuzz-utf8
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/utf8")
  set_tests_properties(fuzz-replay-utf8 PROPERTIES LABELS fast)
endif()
# Panic-trace log parser (H1.6b): logs, images and symbolizer output fed to `agni symbolize`.
add_executable(crux-fuzz-symbolize tests/fuzz/FuzzSymbolizeTests.cpp src/cli/SymbolizeSupport.cpp)
target_link_libraries(crux-fuzz-symbolize PRIVATE crux_tool)
target_compile_options(crux-fuzz-symbolize PRIVATE -Wall -Wextra -Wconversion -Wshadow)
if(AGNI_FUZZ)
  target_compile_definitions(crux-fuzz-symbolize PRIVATE CRUX_LIBFUZZER)
  target_link_options(crux-fuzz-symbolize PRIVATE -fsanitize=fuzzer)
elseif(BUILD_TESTING)
  add_test(NAME fuzz-replay-symbolize COMMAND crux-fuzz-symbolize
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/h1")
  set_tests_properties(fuzz-replay-symbolize PROPERTIES LABELS fast)
endif()
# Project metadata (HX1.7): agni.toml, agni.lock, agni-fmt.toml and the source plan.
add_executable(crux-fuzz-config tests/fuzz/FuzzConfigTests.cpp)
target_link_libraries(crux-fuzz-config PRIVATE crux_tool)
target_compile_options(crux-fuzz-config PRIVATE -Wall -Wextra -Wconversion -Wshadow)
if(AGNI_FUZZ)
  target_compile_definitions(crux-fuzz-config PRIVATE CRUX_LIBFUZZER)
  target_link_options(crux-fuzz-config PRIVATE -fsanitize=fuzzer)
elseif(BUILD_TESTING)
  add_test(NAME fuzz-replay-config COMMAND crux-fuzz-config
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/toml"
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/config")
  set_tests_properties(fuzz-replay-config PROPERTIES LABELS fast)
endif()
# Language server sessions (history.md#editor-tooling-r3 R3c.8): raw framed streams and decoded edit /
# request sequences; the replay runs the committed corpus.
add_executable(crux-fuzz-lsp tests/fuzz/FuzzLspTests.cpp)
target_link_libraries(crux-fuzz-lsp PRIVATE agni_lsp)
target_compile_options(crux-fuzz-lsp PRIVATE -Wall -Wextra -Wconversion -Wshadow)
if(AGNI_FUZZ)
  target_compile_definitions(crux-fuzz-lsp PRIVATE CRUX_LIBFUZZER)
  target_link_options(crux-fuzz-lsp PRIVATE -fsanitize=fuzzer)
else()
  add_test(NAME fuzz-replay-lsp COMMAND crux-fuzz-lsp "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/lsp")
  set_tests_properties(fuzz-replay-lsp PROPERTIES LABELS fast TIMEOUT 300)
endif()
if(BUILD_TESTING AND NOT AGNI_FUZZ)
  # Harness self-test: a formatter self-check failure (F0001) must fail the replay.
  add_executable(crux-fuzz-formatter-inject tests/fuzz/FuzzFrontendTests.cpp)
  target_link_libraries(crux-fuzz-formatter-inject PRIVATE crux_frontend)
  target_compile_definitions(crux-fuzz-formatter-inject PRIVATE CRUX_FUZZ_STAGE=4
                             CRUX_FUZZ_INJECT_F0001)
  add_test(NAME fuzz-formatter-self-check COMMAND crux-fuzz-formatter-inject
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/regressions")
  set_tests_properties(fuzz-formatter-self-check PROPERTIES LABELS fast
                       PASS_REGULAR_EXPRESSION "formatter self-check failed: injected"
                       # Printed only when the replay ran to the end instead of failing.
                       FAIL_REGULAR_EXPRESSION "replayed [0-9]+ inputs")
endif()
