add_executable(agni-borrow-options-tests tests/borrow/OptionsTests.cpp)
target_link_libraries(agni-borrow-options-tests PRIVATE agni_borrow_options agni_platform Threads::Threads)
target_compile_options(agni-borrow-options-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME borrow-options COMMAND agni-borrow-options-tests)
set_tests_properties(borrow-options PROPERTIES LABELS fast)

add_executable(agni-borrow-tests tests/borrow/CheckBorrowsTests.cpp)
target_link_libraries(agni-borrow-tests PRIVATE crux_frontend)
target_compile_options(agni-borrow-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_test(NAME borrow-contracts COMMAND agni-borrow-tests)
set_tests_properties(borrow-contracts PROPERTIES LABELS fast)

# Reference borrow model differential (history.md#r4-foundations R4a a2, D108): seeded core-subset
# programs, Python model vs `agni check`. unsound (compiler accepts, model rejects) = 0;
# imprecise / over-strict <= tests/borrow_model/baseline.json. Fast: 300 seeds; slow: 20k.
add_test(NAME borrow-model COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_borrow_model.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-model-work" --tier fast)
set_tests_properties(borrow-model PROPERTIES LABELS fast PROCESSORS 4)
# R4a+ sp1 harness (history.md#borrow-sparse): AGNI_INTERNAL_BORROW_LOG hook, tests/borrow_diff.py, borrow_shapes.py,
# scripts/borrow_bench.py.
add_test(NAME borrow-harness COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_borrow_harness.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-harness-work")
set_tests_properties(borrow-harness PROPERTIES LABELS fast)
# R4a+ sp6b (history.md#borrow-sparse): same binary, dense engine (AGNI_INTERNAL_BORROW_DENSE=1) vs the opt-in
# sp6 engine (the default since sp6j) over the borrow_diff corpora; any hard difference fails.
# Fast = the fast model tier; slow = the model's slow tier (like borrow-model-slow).
add_test(NAME borrow-diff COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/borrow_diff.py"
  --oracle "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-diff-work" --tier fast --jobs 4)
set_tests_properties(borrow-diff PROPERTIES LABELS fast TIMEOUT 1200 PROCESSORS 4)
add_test(NAME borrow-diff-slow COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/borrow_diff.py"
  --oracle "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-diff-slow-work" --tier slow --jobs 4)
set_tests_properties(borrow-diff-slow PROPERTIES LABELS slow TIMEOUT 3600 PROCESSORS 4)
add_test(NAME borrow-model-slow COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_borrow_model.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-model-slow-work" --tier slow)
set_tests_properties(borrow-model-slow PROPERTIES LABELS slow TIMEOUT 1800 PROCESSORS 4)
