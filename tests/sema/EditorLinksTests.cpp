#include "sema/body/EditorLinks.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <string>
#include <utility>

#include "analysis/ResolutionIndex.hpp"
#include "CheckedModule.hpp"
#include "language/LangItems.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/DeclarationOwner.hpp"
#include "sema/body/Symbols.hpp"
#include "sema/Context.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestDeclarationOwner()
{
    Program program;
    program.m_Units.push_back(Testing::ParseModule("fn f(){}", "first", false));
    program.m_Units.push_back(Testing::ParseModule("fn f(){}", "second", false));
    auto& first = *program.m_Units.front();
    auto& second = *program.m_Units.back();
    const auto& function = second.m_Module.m_Functions.front();
    const auto& constant = first.m_Module.m_Constants.emplace_back();
    Function outside;
    outside.m_Name = function.m_Name;
    Require(FindDeclarationOwner(program, function) == &second && FindDeclarationOwner(program, constant) == &first &&
                !FindDeclarationOwner(program, outside),
            "unindexed lookup confused separate declarations");
    const CheckIndex k_Index(program);
    Require(FindDeclarationOwner(program, function) == &second && FindDeclarationOwner(program, constant) == &first &&
                !FindDeclarationOwner(program, outside),
            "indexed lookup changed declaration identity");
}
void TestSourceLinks()
{
    ResolutionIndex index;
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    Source source;
    source.m_Text = "root root.leaf Pair<Item<u8>>.make()";
    source.m_Path = "edit.agni";
    BindingScopes scopes;
    BodySymbols symbols(program, unit, source, scopes);
    EditorLinks links(program, unit, source, scopes, symbols);
    Expr root;
    root.m_Text = "root";
    root.m_Span = {5, 14};
    links.IndexName(root);
    Require(index.m_References.empty(), "ordinary checking generated a use site");
    program.m_Resolutions = &index;
    scopes.Push();
    symbols.Bind("root", Type{"u32"}, false, {0, 4});
    Require(scopes.HasLocalRoot("root.leaf") && !scopes.HasLocalRoot("roots.leaf"), "wrong root lookup");
    links.IndexName(root);
    Require(index.m_References.size() == 2 && index.m_References.back().m_File == source.m_Path &&
                index.m_References.back().m_Span.m_Start == 5 && index.m_References.back().m_Span.m_End == 9 &&
                index.m_References.back().m_Declaration.m_Start == 0,
            "expanded path linked the wrong local token");
    const auto k_At = links.OnTypeMember({15, source.m_Text.size()}, "make");
    Require(k_At.m_Start == source.m_Text.find("make") && k_At.m_End == k_At.m_Start + 4 &&
                links.OnTypeMember({15, source.m_Text.size()}, "mak").m_End == 0,
            "nested generic method path matched the wrong token");
    scopes.Pop();
    Require(!scopes.HasLocalRoot("root.leaf"), "popped local leaked into path lookup");
}
void TestDerefLink()
{
    ResolutionIndex index;
    auto program = Testing::CheckModule("fn method(){}");
    auto& unit = *program.m_Units.front();
    Source source;
    source.m_Text = "x.method()";
    source.m_Path = "edit.agni";
    BindingScopes scopes;
    const BodySymbols k_Symbols(program, unit, source, scopes);
    EditorLinks links(program, unit, source, scopes, k_Symbols);
    program.m_Resolutions = &index;
    Interface read;
    read.m_Name = "Read";
    Interface write;
    write.m_Name = "Write";
    program.m_LangInterfaces[static_cast<size_t>(LangItem::Deref)] = &read;
    program.m_LangInterfaces[static_cast<size_t>(LangItem::DerefMut)] = &write;
    Expr use;
    use.m_Text = "method";
    use.m_Span = {0, source.m_Text.size()};
    auto receiver = MakeExpr();
    receiver->m_Span = {0, 1};
    receiver->m_Type = Type{"u32"};
    auto call = MakeExpr();
    call->m_Text = "deref";
    auto* hop = call.Get();
    receiver->m_Args.push_back(std::move(call));
    links.RecordSyntheticCall(hop);
    links.RecordDeref(*receiver, hop, Type{"i32"});
    use.m_Args.push_back(std::move(receiver));
    const Function k_Bound;
    const auto& method = unit.m_Module.m_Functions.front();
    links.RecordRequirement(&k_Bound, &unit, &method);
    links.IndexCall(*hop, method, false);
    Require(index.m_References.empty(), "synthetic dereference recorded a call");
    links.IndexCall(use, k_Bound, true);
    Require(index.m_References.size() == 1 && index.m_References[0].m_Target == unit.m_Source->m_Path &&
                index.m_References[0].m_Span.m_Start == 2 &&
                index.m_References[0].m_DerefNote.find("Read::deref") != std::string::npos,
            "bound method lost its target or implicit deref chain");
    hop->m_Text = "deref_mut";
    links.RefreshDerefNotes(hop);
    Require(index.m_References[0].m_DerefNote.find("Write::deref_mut") != std::string::npos,
            "mutability upgrade left stale hover text");
    index.m_References.clear();
    links.RefreshDerefNotes(hop);
    Require(index.m_References.empty(), "discarded reference restored during refresh");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestDeclarationOwner();
        Agni::TestSourceLinks();
        Agni::TestDerefLink();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
