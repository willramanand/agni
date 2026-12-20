#ifndef AGNI_TESTS_SEMA_CHECKED_MODULE_H_
#define AGNI_TESTS_SEMA_CHECKED_MODULE_H_

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "diagnostics/stop.h"
#include "model/ast.h"
#include "model/program.h"
#include "model/unit.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

namespace crux {

namespace testing {
inline void Require(bool value, const char* message) {
  if (!value) {
    throw std::runtime_error(message);
  }
}

inline Program CheckModule(std::string_view body, bool expect_error = false,
                           std::string_view module_name = "test") {
  Program program;
  auto& unit = *program.units.emplace_back(std::make_unique<Unit>());
  unit.storage = std::make_unique<Source>();
  unit.source = unit.storage.get();
  unit.source->path = std::string(module_name) + ".agni";
  unit.source->text =
      "module " + std::string(module_name) + "; " + std::string(body);
  program.order = {0};
  const auto tokens = lex(*unit.source);
  unit.module = parse(*unit.source, tokens);
  Require(unit.source->diagnostics.empty(), "fixture failed to parse");
  bool stopped = false;
  try {
    check(program, false);
  } catch (const Stop&) {
    stopped = true;
  }
  Require(stopped == expect_error &&
              unit.source->diagnostics.size() == (expect_error ? 1u : 0u),
          "unexpected diagnostic count");
  return program;
}

inline const Expr& Returned(const Program& program) {
  return *program.units[0]->module.functions.at(0).body->statements.at(0)->expr;
}

}  // namespace testing

}  // namespace crux

#endif  // AGNI_TESTS_SEMA_CHECKED_MODULE_H_
