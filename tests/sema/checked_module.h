#ifndef AGNI_TESTS_SEMA_CHECKED_MODULE_H_
#define AGNI_TESTS_SEMA_CHECKED_MODULE_H_

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/check_program.h"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace Agni {

namespace testing {
inline void Require(bool value, const char* message) {
  if (!value) {
    throw std::runtime_error(message);
  }
}

inline std::unique_ptr<Unit> ParseModule(std::string_view body,
                                         std::string_view module_name,
                                         bool shipped_std) {
  auto parsed = std::make_unique<Unit>();
  auto& unit = *parsed;
  unit.m_ShippedStd = shipped_std;
  unit.m_Storage = std::make_unique<Source>();
  unit.m_Source = unit.m_Storage.get();
  unit.m_Source->m_Path = std::string(module_name) + ".agni";
  unit.m_Source->m_Text =
      "module " + std::string(module_name) + "; " + std::string(body);
  const auto tokens = Lex(*unit.m_Source);
  unit.m_Module = Parse(*unit.m_Source, tokens);
  Require(unit.m_Source->m_Diagnostics.empty(), "fixture failed to parse");
  return parsed;
}
inline Program CheckModule(std::string_view body, bool expect_error = false,
                           std::string_view module_name = "test",
                           bool shipped_std = false) {
  Program program;
  program.m_Units.push_back(ParseModule(body, module_name, shipped_std));
  program.m_Order = {0};
  auto& unit = *program.m_Units[0];
  ClearThreadBail();
  check(program, false);
  const bool stopped = !unit.m_Source->m_Diagnostics.empty();
  ClearThreadBail();
  Require(stopped == expect_error &&
              unit.m_Source->m_Diagnostics.size() == (expect_error ? 1u : 0u),
          "unexpected diagnostic count");
  return program;
}

inline const Expr& Returned(const Program& program) {
  return *program.m_Units[0]->m_Module.m_Functions.at(0).m_Body->m_Statements.at(0)->m_Expr;
}

}  // namespace testing

}  // namespace Agni

#endif  // AGNI_TESTS_SEMA_CHECKED_MODULE_H_
