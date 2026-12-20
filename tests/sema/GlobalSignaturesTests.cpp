#include "sema/passes/GlobalSignatures.hpp"

#include <exception>
#include <iostream>
#include <vector>

#include "CheckedModule.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/Symbols.hpp"
#include "sema/passes/SignatureBounds.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void CheckForeignRecovery()
{
    const auto k_Program = Testing::CheckModule("extern C let bad:bool; extern C let count:i32; static N:i32=2;", true);
    const auto& unit = *k_Program.m_Units.front();
    const auto& globals = unit.m_Module.m_Globals;
    Require(unit.m_Source->m_Diagnostics.front().m_Code == "E0609" && globals.at(0).m_Poisoned &&
                !globals.at(1).m_Poisoned && globals.at(1).m_LinkName == "count" &&
                globals.at(1).m_Type.m_Name == "i32" && globals.at(2).m_Unit == 0 &&
                globals.at(2).m_Type.m_Name == "i32",
            "foreign storage failure prevented later signatures");
}
void CheckImportOwnership()
{
    auto program = Testing::CheckModule("pub static N:i32=2; pub static M:u32=3;");
    auto& globals = program.m_Units.front()->m_Module.m_Globals;
    globals.at(1).m_Poisoned = true;
    auto& unit = *program.m_Units.emplace_back(Testing::ParseModule("", "consumer", false));
    unit.m_ImportedSymbols["alias"] = {Unit::ImportedSymbol::Kind::Static, 0, "N", {1, 2}, {3, 4}};
    unit.m_ImportedSymbols["failed"] = {Unit::ImportedSymbol::Kind::Static, 0, "M", {1, 2}, {5, 6}};
    unit.m_ImportedSymbols["other"] = {Unit::ImportedSymbol::Kind::Constant, 0, "N", {1, 2}, {7, 8}};
    BindingScopes scopes;
    BodySymbols symbols(program, unit, *unit.m_Source, scopes);
    BindImportedStatics(program, unit, symbols);
    Require(scopes.ModuleScope().size() == 1 && scopes.ModuleScope().at("alias").m_Type.m_Name == "i32" &&
                symbols.GlobalFor(0) == &globals.at(0) && unit.m_Source->m_Diagnostics.empty(),
            "static import lost its defining declaration or bound a poisoned or "
            "unrelated symbol");
}
void CheckBoundQueueLifetime()
{
    auto program = Testing::CheckModule("type Identity<T> = T; struct Box<T>{value:T;}");
    auto& unit = *program.m_Units.front();
    program.m_InstanceBoundChecks.emplace_back("missing", &unit, Span{1, 2});
    BeginSignatureBounds(program);
    Require(!program.m_InstanceBoundsReady && program.m_InstanceBoundChecks.empty(),
            "bound check leaked across signature passes");
    program.m_InstanceBoundChecks.emplace_back("failed", &unit, Span{1, 2});
    program.m_AliasBoundChecks.emplace_back(&unit.m_Module.m_Aliases.front(), std::vector<Type>{Type{"i32"}}, &unit,
                                            Span{2, 3});
    ResolvePendingSignatureBounds(program);
    Require(program.m_InstanceBoundsReady && program.m_InstanceBoundChecks.empty() &&
                program.m_AliasBoundChecks.empty() && unit.m_Source->m_Diagnostics.empty(),
            "pending checks did not drain after conformance registration");
}
} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::CheckForeignRecovery();
        Agni::CheckImportOwnership();
        Agni::CheckBoundQueueLifetime();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
