#include "sema/passes/GlobalSignatures.hpp"

#include <exception>
#include <iostream>
#include <vector>

#include "checked_module.h"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/binding_scopes.h"
#include "sema/body/symbols.h"
#include "sema/passes/SignatureBounds.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{
namespace
{
using testing::Require;
void CheckForeignRecovery()
{
    const auto k_Program = testing::CheckModule("extern C let bad:bool; extern C let count:i32; static N:i32=2;", true);
    const auto& unit = *k_Program.units.front();
    const auto& globals = unit.module.globals;
    Require(unit.source->m_Diagnostics.front().m_Code == "E0609" && globals.at(0).poisoned && !globals.at(1).poisoned &&
                globals.at(1).link_name == "count" && globals.at(1).type.name == "i32" && globals.at(2).unit == 0 &&
                globals.at(2).type.name == "i32",
            "foreign storage failure prevented later signatures");
}
void CheckImportOwnership()
{
    auto program = testing::CheckModule("pub static N:i32=2; pub static M:u32=3;");
    auto& globals = program.units.front()->module.globals;
    globals.at(1).poisoned = true;
    auto& unit = *program.units.emplace_back(testing::ParseModule("", "consumer", false));
    unit.imported_symbols["alias"] = {Unit::ImportedSymbol::Static, 0, "N", {1, 2}, {3, 4}};
    unit.imported_symbols["failed"] = {Unit::ImportedSymbol::Static, 0, "M", {1, 2}, {5, 6}};
    unit.imported_symbols["other"] = {Unit::ImportedSymbol::Constant, 0, "N", {1, 2}, {7, 8}};
    BindingScopes scopes;
    BodySymbols symbols(program, unit, *unit.source, scopes);
    BindImportedStatics(program, unit, symbols);
    Require(scopes.ModuleScope().size() == 1 && scopes.ModuleScope().at("alias").type.name == "i32" &&
                symbols.GlobalFor(0) == &globals.at(0) && unit.source->m_Diagnostics.empty(),
            "static import lost its defining declaration or bound a poisoned or "
            "unrelated symbol");
}
void CheckBoundQueueLifetime()
{
    auto program = testing::CheckModule("type Identity<T> = T; struct Box<T>{value:T;}");
    auto& unit = *program.units.front();
    program.instance_bound_checks.emplace_back("missing", &unit, Span{1, 2});
    BeginSignatureBounds(program);
    Require(!program.instance_bounds_ready && program.instance_bound_checks.empty(),
            "bound check leaked across signature passes");
    program.instance_bound_checks.emplace_back("failed", &unit, Span{1, 2});
    program.alias_bound_checks.emplace_back(&unit.module.aliases.front(), std::vector<Type>{Type{"i32"}}, &unit,
                                            Span{2, 3});
    ResolvePendingSignatureBounds(program);
    Require(program.instance_bounds_ready && program.instance_bound_checks.empty() &&
                program.alias_bound_checks.empty() && unit.source->m_Diagnostics.empty(),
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
