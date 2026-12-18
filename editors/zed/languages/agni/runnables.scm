; Run button beside the free `fn main` (D265); tasks.json offers `agni run` / `agni test` for the tag.
(
  (function_declaration
    !receiver
    name: (identifier) @run @_name
    (#eq? @_name "main")) @_agni-main
  (#set! tag agni-main)
)

; L3: a run button beside each `test "name"`; the task runs `agni test <name>` (D-C227).
(
  (test_declaration
    "test" @run
    name: (string_literal (string_content) @agni_test_name)) @_agni-test
  (#set! tag agni-test)
)
