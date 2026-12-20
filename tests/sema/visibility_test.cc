#include "sema/visibility.h"

#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "checked_module.h"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_context.h"
#include "sema/context.h"
#include "sema/member_lookup.h"
#include "sema/types/language_types.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;

void TestVisibility() {
  Program program;
  program.units.push_back(testing::ParseModule("", "caller", false));
  program.units.push_back(testing::ParseModule("", "defs", false));
  auto& caller = *program.units.front();
  auto& owner = *program.units.back();
  caller.package_id = "client";
  owner.package_id = "library";
  Module::list(owner.module.pkg_only, "item", {});
  Field field;
  field.package_only = true;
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
    RequireVisibleMember(program, caller, owner.module, "item", "defs.item",
                         {0, 4});
    const bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    return stopped;
  };
  Require(hidden() && worker_source.m_Diagnostics.back().m_Code == "E0111" &&
              worker_source.m_Diagnostics.back().m_Message.find("pub(pkg)") !=
                  std::string::npos &&
              caller.source->m_Diagnostics.empty(),
          "foreign package access did not diagnose in worker buffer");
  caller.package_id = owner.package_id;
  Require(!hidden() && !PackageHidden(program, caller, field, "defs"),
          "same package lost access");
  caller.package_id = "client";
  owner.module.add_std_only("item", {});
  Require(hidden() && worker_source.m_Diagnostics.back().m_Message.find(
                          "pub(std)") != std::string::npos,
          "std restriction lost priority");
  owner.shipped_std = true;
  caller.shipped_std = true;
  Require(!hidden() && !PackageHidden(program, caller, field, "defs"),
          "shipped modules lost shared package identity");
}

void TestInterfaceLookup() {
  Program program;
  program.units.push_back(testing::ParseModule("", "demo", false));
  auto& unit = *program.units.front();
  auto& iface = unit.module.interfaces.emplace_back();
  iface.name = "I";
  iface.module_name = "demo";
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
  iface.generics.emplace_back();
  ClearThreadBail();
  ReferenceInterface(program, unit, spelled, {0, 1});
  const bool rejected = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(rejected && unit.source->m_Diagnostics.back().m_Code == "E0901" &&
              FindWrittenInterface(program, unit, spelled) == &iface,
          "registration and dynamic dispatch policies were conflated");
  const auto early_lookup = FindConstant(unit.module, "missing");
  Require(!early_lookup.has_value(),
          "lookup silently accepted an uninitialized constant index");
}

void TestLiteralRole() {
  Program program;
  Structure view;
  view.type = Type{"demo.StringView"};
  program.lang_structs[static_cast<size_t>(LangItem::StringView)] = &view;
  Source source;
  source.m_Text = "x";
  ClearThreadBail();
  StringViewType(program, source, {0, 1});
  const bool rejected = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(rejected && source.m_Diagnostics.at(0).m_Code == "E0801",
          "accepted declaration with the wrong literal role");
  view.type.traits = std::make_shared<TypeTraits>();
  view.type.traits->literal = LiteralRole::Text;
  Require(StringViewType(program, source, {0, 1}).string_view(),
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
