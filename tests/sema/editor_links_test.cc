#include "sema/body/editor_links.h"

#include <cstddef>
#include <exception>
#include <iostream>
#include <string>
#include <utility>

#include "analysis/ResolutionIndex.hpp"
#include "checked_module.h"
#include "language/LangItems.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/binding_scopes.h"
#include "sema/body/declaration_owner.h"
#include "sema/body/symbols.h"
#include "sema/context.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestDeclarationOwner() {
  Program program;
  program.units.push_back(testing::ParseModule("fn f(){}", "first", false));
  program.units.push_back(testing::ParseModule("fn f(){}", "second", false));
  auto& first = *program.units.front();
  auto& second = *program.units.back();
  auto& function = second.module.functions.front();
  auto& constant = first.module.constants.emplace_back();
  Function outside;
  outside.name = function.name;
  Require(FindDeclarationOwner(program, function) == &second &&
              FindDeclarationOwner(program, constant) == &first &&
              !FindDeclarationOwner(program, outside),
          "unindexed lookup confused separate declarations");
  const CheckIndex index(program);
  Require(FindDeclarationOwner(program, function) == &second &&
              FindDeclarationOwner(program, constant) == &first &&
              !FindDeclarationOwner(program, outside),
          "indexed lookup changed declaration identity");
}
void TestSourceLinks() {
  ResolutionIndex index;
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  Source source;
  source.m_Text = "root root.leaf Pair<Item<u8>>.make()";
  source.m_Path = "edit.agni";
  BindingScopes scopes;
  BodySymbols symbols(program, unit, source, scopes);
  EditorLinks links(program, unit, source, scopes, symbols);
  Expr root;
  root.text = "root";
  root.span = {5, 14};
  links.IndexName(root);
  Require(index.references.empty(), "ordinary checking generated a use site");
  program.resolutions = &index;
  scopes.Push();
  symbols.Bind("root", Type{"u32"}, false, {0, 4});
  Require(
      scopes.HasLocalRoot("root.leaf") && !scopes.HasLocalRoot("roots.leaf"),
      "wrong root lookup");
  links.IndexName(root);
  Require(index.references.size() == 2 &&
              index.references.back().file == source.m_Path &&
              index.references.back().span.m_Start == 5 &&
              index.references.back().span.m_End == 9 &&
              index.references.back().declaration.m_Start == 0,
          "expanded path linked the wrong local token");
  const auto at = links.OnTypeMember({15, source.m_Text.size()}, "make");
  Require(at.m_Start == source.m_Text.find("make") && at.m_End == at.m_Start + 4 &&
              links.OnTypeMember({15, source.m_Text.size()}, "mak").m_End == 0,
          "nested generic method path matched the wrong token");
  scopes.Pop();
  Require(!scopes.HasLocalRoot("root.leaf"),
          "popped local leaked into path lookup");
}
void TestDerefLink() {
  ResolutionIndex index;
  auto program = testing::CheckModule("fn method(){}");
  auto& unit = *program.units.front();
  Source source;
  source.m_Text = "x.method()";
  source.m_Path = "edit.agni";
  BindingScopes scopes;
  BodySymbols symbols(program, unit, source, scopes);
  EditorLinks links(program, unit, source, scopes, symbols);
  program.resolutions = &index;
  Interface read;
  read.name = "Read";
  Interface write;
  write.name = "Write";
  program.lang_interfaces[static_cast<size_t>(LangItem::Deref)] = &read;
  program.lang_interfaces[static_cast<size_t>(LangItem::DerefMut)] = &write;
  Expr use;
  use.text = "method";
  use.span = {0, source.m_Text.size()};
  auto receiver = make_expr();
  receiver->span = {0, 1};
  receiver->type = Type{"u32"};
  auto call = make_expr();
  call->text = "deref";
  auto* hop = call.get();
  receiver->args.push_back(std::move(call));
  links.RecordSyntheticCall(hop);
  links.RecordDeref(*receiver, hop, Type{"i32"});
  use.args.push_back(std::move(receiver));
  Function bound;
  const auto& method = unit.module.functions.front();
  links.RecordRequirement(&bound, &unit, &method);
  links.IndexCall(*hop, method, false);
  Require(index.references.empty(), "synthetic dereference recorded a call");
  links.IndexCall(use, bound, true);
  Require(index.references.size() == 1 &&
              index.references[0].target == unit.source->m_Path &&
              index.references[0].span.m_Start == 2 &&
              index.references[0].deref_note.find("Read::deref") !=
                  std::string::npos,
          "bound method lost its target or implicit deref chain");
  hop->text = "deref_mut";
  links.RefreshDerefNotes(hop);
  Require(index.references[0].deref_note.find("Write::deref_mut") !=
              std::string::npos,
          "mutability upgrade left stale hover text");
  index.references.clear();
  links.RefreshDerefNotes(hop);
  Require(index.references.empty(),
          "discarded reference restored during refresh");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestDeclarationOwner();
    Agni::TestSourceLinks();
    Agni::TestDerefLink();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
