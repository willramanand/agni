#include <cstddef>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "analysis/Recheck.hpp"
#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::CheckModule;
using testing::Require;

constexpr std::string_view kScope =
    R"(@runtime::lang_item("scope_entry") pub fn scope<T,U>(x:i32) {})";
void TestRoles() {
  const auto caller = CheckModule(
      R"(@runtime::lang_item("Caller") pub struct Caller { pub x:i32; })",
      false, "std::source", true);
  Require(caller.LangStruct(LangItem::Caller) ==
              &caller.m_Units[0]->m_Module.m_Structures.at(0),
          "nominal lang item has the wrong address");
  const auto reflect =
      CheckModule(R"(@runtime::lang_item("ReflectInfo") pub fn info<T>() {})",
                  false, "std::reflect", true);
  Require(reflect.ReflectRole(reflect.m_Units[0]->m_Module.m_Functions.at(0)) ==
              ReflectRole::Query,
          "reflection role not bound");
  const auto arch = CheckModule("@runtime::builtin pub fn has_feature(): bool;",
                                false, "std::arch", true);
  Require(arch.BuiltinFamily(arch.m_Units[0]->m_Module.m_Functions.at(0)) ==
              BuiltinFamily::Arch,
          "builtin family not bound");
  const auto contract = CheckModule(kScope, false, "std::thread", true);
  Require(contract.ContractRole(contract.m_Units[0]->m_Module.m_Functions.at(0)) ==
              ContractRole::ScopeEntry,
          "contract role not bound");
}
void Reject(std::string_view module_name, bool shipped, std::string_view body,
            std::string_view code, std::string_view message, size_t start,
            size_t end) {
  const auto program = CheckModule(body, true, module_name, shipped);
  const auto& error = program.m_Units[0]->m_Source->m_Diagnostics.at(0);
  Require(error.m_Code == code && error.m_Message == message &&
              error.m_Span.m_Start == start && error.m_Span.m_End == end,
          "declaration diagnostic changed");
}
void TestRootReplacement() {
  auto program = CheckModule(kScope, false, "std::thread", true);
  auto fresh = testing::ParseModule(kScope, "std::thread", true);
  ForgetRootChecking(program);
  // Keep the old declarations alive to rule out address reuse and let the
  // role query distinguish the retired function from its replacement.
  const auto retired = std::exchange(program.m_Units[0], std::move(fresh));
  bool needs_full = false;
  ClearThreadBail();
  RecheckRoot(program, false, needs_full);
  if (HasThreadBail() || !program.m_Units[0]->m_Source->m_Diagnostics.empty()) {
    ClearThreadBail();
    throw std::runtime_error("unchanged contract rejected on root replacement");
  }
  Require(!needs_full && program.m_Units[0]->m_Source->m_Diagnostics.empty(),
          "contract replacement required a fallback");
  Require(program.ContractRole(retired->m_Module.m_Functions.at(0)) ==
                  ContractRole::None &&
              program.ContractRole(program.m_Units[0]->m_Module.m_Functions.at(0)) ==
                  ContractRole::ScopeEntry,
          "contract role still references the retired root");
}
void TestRejections() {
  Reject("std::source", true, R"(pub struct Caller { pub x:i32; })", "E0801",
         "missing @runtime::lang_item on Caller", 20, 52);
  Reject("fake", true,
         R"(@runtime::lang_item("Caller") pub struct Caller { pub x:i32; })",
         "E0801", "lang item 'Caller' is the `struct Caller` of std::source",
         13, 42);
  Reject("fake", false,
         R"(@runtime::lang_item("Caller") pub struct Caller { pub x:i32; })",
         "E0801", "@runtime::lang_item requires a declaration in shipped std",
         13, 42);
  Reject("std::source", true,
         R"(@runtime::lang_item("Caller") pub struct Caller<T> { pub x:T; })",
         "E0801", "lang item 'Caller' is the `struct Caller` of std::source",
         20, 49);
  Reject("std::arch", true, R"(@runtime::builtin pub fn bogus(): bool;)",
         "E0801", "unknown runtime builtin 'bogus' in std::arch", 18, 57);
  Reject("std::reflect", true,
         R"(@runtime::lang_item("ReflectInfo") pub fn info() {})", "E0801",
         "lang item 'ReflectInfo' is the `fn info` of std::reflect", 21, 55);
  Reject("std::thread", true,
         R"(@runtime::lang_item("scope_entry") pub fn scope<T,U>() {})",
         "E0801", "lang item 'scope_entry' is the `fn scope` of std::thread",
         20, 54);
  Reject(
      "std::thread", true,
      R"(@runtime::lang_item("scope_entry") pub fn scope<T,U>(x:i32) {} @runtime::lang_item("scope_entry") pub fn scope<T,U>(x:i32) {})",
      "E0801", "duplicate lang item 'scope_entry'", 83, 117);
  Reject("test", false, R"(struct A {} fn A() {})", "E0101",
         "duplicate or reserved declaration name 'A'", 25, 34);
  Reject("test", false, R"(type Result = i32;)", "E0101",
         "duplicate or reserved declaration name 'Result'", 13, 31);
}
}  // namespace
}  // namespace Agni

int main() {
  try {
    Agni::TestRoles();
    Agni::TestRejections();
    Agni::TestRootReplacement();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
