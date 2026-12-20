#include "sema/Visibility.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/Context.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/types/LanguageTypes.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;

void TestVisibility() {
  Program program;
  program.m_Units.push_back(testing::ParseModule("", "caller", false));
  program.m_Units.push_back(testing::ParseModule("", "defs", false));
  auto& caller = *program.m_Units.front();
  auto& owner = *program.m_Units.back();
  caller.m_PackageId = "client";
  owner.m_PackageId = "library";
  Module::List(owner.m_Module.m_PkgOnly, "item", {});
  Field field;
  field.m_PackageOnly = true;
  Require(PackageHidden(program, caller, field, "defs") &&
              !PackageHidden(program, owner, field, "defs") &&
              !PackageHidden(program, caller, field, "missing"),
          "package field visibility changed");
  const CheckIndex index(program);
  Require(PackageHidden(program, caller, field, "defs"),
          "indexed field lookup forgot the declaring unit");
  Source worker_source;
  worker_source.m_Text = "item";
  BodyCheckContext context;
  context.unit = &caller;
  context.task_source = &worker_source;
  context.program = &program;
  const ScopedWorkerContext worker(context);
  auto hidden = [&]() {
    ClearThreadBail();
    RequireVisibleMember(program, caller, owner.m_Module, "item", "defs.item",
                         {0, 4});
    const bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    return stopped;
  };
  Require(hidden() && worker_source.m_Diagnostics.back().m_Code == "E0111" &&
              worker_source.m_Diagnostics.back().m_Message.find("pub(pkg)") !=
                  std::string::npos &&
              caller.m_Source->m_Diagnostics.empty(),
          "foreign package access did not diagnose in worker buffer");
  caller.m_PackageId = owner.m_PackageId;
  Require(!hidden() && !PackageHidden(program, caller, field, "defs"),
          "same package lost access");
  caller.m_PackageId = "client";
  owner.m_Module.AddStdOnly("item", {});
  Require(hidden() && worker_source.m_Diagnostics.back().m_Message.find(
                          "pub(std)") != std::string::npos,
          "std restriction lost priority");
  owner.m_ShippedStd = true;
  caller.m_ShippedStd = true;
  Require(!hidden() && !PackageHidden(program, caller, field, "defs"),
          "shipped modules lost shared package identity");
}

void TestInterfaceLookup() {
  Program program;
  program.m_Units.push_back(testing::ParseModule("", "demo", false));
  auto& unit = *program.m_Units.front();
  auto& iface = unit.m_Module.m_Interfaces.emplace_back();
  iface.m_Name = "I";
  iface.m_ModuleName = "demo";
  const Type spelled{"I"};
  const Type qualified{"demo.I"};
  Require(FindWrittenInterface(program, unit, spelled) == &iface &&
              ReferenceInterface(program, unit, spelled, {}) == &iface &&
              InterfaceOf(program, qualified) == &iface,
          "reference lookup chose a different interface");
  const CheckIndex index(program);
  Require(InterfaceOf(program, qualified) == &iface &&
              !InterfaceOf(program, spelled),
          "interface referent did not require a module");
  iface.m_Generics.emplace_back();
  ClearThreadBail();
  ReferenceInterface(program, unit, spelled, {0, 1});
  const bool rejected = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(rejected && unit.m_Source->m_Diagnostics.back().m_Code == "E0901" &&
              FindWrittenInterface(program, unit, spelled) == &iface,
          "registration and dynamic dispatch policies were conflated");
  const auto early_lookup = FindConstant(unit.m_Module, "missing");
  Require(!early_lookup.has_value(),
          "lookup silently accepted an uninitialized constant index");
}

void TestLiteralRole() {
  Program program;
  Structure view;
  view.m_Type = Type{"demo.StringView"};
  program.m_LangStructs[static_cast<size_t>(LangItem::StringView)] = &view;
  Source source;
  source.m_Text = "x";
  ClearThreadBail();
  StringViewType(program, source, {0, 1});
  const bool rejected = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(rejected && source.m_Diagnostics.at(0).m_Code == "E0801",
          "accepted declaration with the wrong literal role");
  view.m_Type.m_Traits = std::make_shared<TypeTraits>();
  view.m_Type.m_Traits->m_Literal = LiteralRole::Text;
  Require(StringViewType(program, source, {0, 1}).StringView(),
          "valid text role was rejected");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestVisibility();
    Agni::TestInterfaceLookup();
    Agni::TestLiteralRole();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
