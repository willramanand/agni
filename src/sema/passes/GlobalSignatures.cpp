#include "sema/passes/GlobalSignatures.hpp"

#include <cstddef>
#include <string>

#include "diagnostic_rules.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/symbols.h"
#include "sema/generics/instance_borrows.h"
#include "sema/passes/c_signatures.h"
#include "sema/passes/c_symbols.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/types/resolve.h"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
// H4.3 (spec 12 rule 8): a static's type; Share and the initializer are checked
// with the module's bodies (Checker::static_value), once traits settle.
auto ResolveStatic(Program& program, Unit& unit, GlobalDeclaration& g, size_t index) -> SemaBailKind
{
    const DeprecatedSuppressGuard dep_guard(FindDeprecation(g.annotations).has_value());
    g.unit = index;
    g.type = ResolveType(program, unit, *g.annotation, g.span);
    if (HasThreadBail())
    {
        return CurrentThreadBail();
    }
    if (g.type.contains_ref_struct())
    {
        auto d = diagnostic_rules::error(*unit.source, diagnostic_rules::storage_static_ref_struct, g.span,
                                         "a ref struct cannot be stored in a static" +
                                             BorrowedInstanceNote(program, g.type),
                                         "declare-static", "Store an owned value and borrow it locally when needed.");
        d.m_Facts->m_Place = g.name;
        return RecordStop(*unit.source, std::move(d));
    }
    else if (g.type.contains_borrow())
    {
        auto d = diagnostic_rules::error(*unit.source, diagnostic_rules::storage_static_borrow, g.span,
                                         "borrowed references cannot be stored in a static", "declare-static",
                                         "Store an owned value and borrow it locally when needed.");
        d.m_Facts->m_Place = g.name;
        return RecordStop(*unit.source, std::move(d));
    }
    return SemaBailKind::None;
}
// R6a.7 slice 4 (spec 14 Foreign storage): an `extern C let / var` names a C
// object of a C-compatible type: a C scalar (not native `bool`), raw / C fn /
// nullable pointer, c enum, a sized `c struct` / `c union`, `i128` / `u128`, or
// a fixed array of those (E0609). Its name is the C symbol (E0603 / E0611 as
// for functions).
auto ResolveForeignStorage(Program& program, CSymbolTable& cSymbols, Unit& unit, GlobalDeclaration& g) -> SemaBailKind
{
    const DeprecatedSuppressGuard dep_guard(FindDeprecation(g.annotations).has_value());
    g.link_name = CSymbolTable::LinkName(g.annotations, g.name);
    if (const auto bail = cSymbols.RegisterGlobal(unit, g); bail != SemaBailKind::None)
    {
        return bail;
    }
    const Type& spelled = *g.annotation;
    g.type = ResolveType(program, unit, spelled, g.span);
    if (HasThreadBail())
    {
        return CurrentThreadBail();
    }
    if (!CStorageFits(program, unit, g.type, spelled))
    {
        if (g.type.is_tuple_type())
        {
            return FailNonThrowing(
                *unit.source, "E0609",
                "tuple type '" + display_type(g.type) + "' cannot be C storage; use a `c struct`", g.span);
        }
        return FailNonThrowing(*unit.source, "E0609",
                               "type '" + DisplayWithAlias(program, g.type) +
                                   "' cannot be the type of C storage; use C scalars (`c_int`, "
                                   "..), `c_bool`, raw pointers, c enum / c struct / c union or "
                                   "fixed arrays of them",
                               g.span);
    }
    for (const auto& annotation : g.annotations)
    {
        g.dllimport = g.dllimport || (annotation.space == "link" && annotation.name == "dllimport");
    }
    return SemaBailKind::None;
}
} // namespace
void ResolveGlobalSignatures(Program& program, Unit& unit, size_t index, DeclarationRecovery& recovery,
                             CSymbolTable& cSymbols, BodySymbols& symbols)
{
    for (auto& global : unit.module.globals)
    {
        if (global.c_extern)
        {
            recovery.Check(*unit.source, global,
                           [&]() -> SemaBailKind
                           {
                               if (const auto bail = ResolveForeignStorage(program, cSymbols, unit, global);
                                   bail != SemaBailKind::None)
                               {
                                   return bail;
                               }
                               symbols.BindForeign(global);
                               return SemaBailKind::None;
                           });
        }
        if (global.is_static)
        {
            recovery.Check(*unit.source, global,
                           [&]() -> SemaBailKind
                           {
                               if (const auto bail = ResolveStatic(program, unit, global, index);
                                   bail != SemaBailKind::None)
                               {
                                   return bail;
                               }
                               symbols.BindStatic(global, global.name, global.span);
                               return SemaBailKind::None;
                           });
        }
    }
}
auto BindImportedStatics(const Program& program, const Unit& unit, BodySymbols& symbols) -> SemaBailKind
{
    for (const auto& [name, symbol] : unit.imported_symbols)
    {
        if (symbol.kind != Unit::ImportedSymbol::Static)
        {
            continue;
        }
        for (const auto& global : program.units[symbol.unit]->module.globals)
        {
            if (global.is_static && global.name == symbol.name && !global.poisoned)
            {
                const auto outcome = RecoverNonThrowing(*unit.source,
                                                        [&]
                                                        {
                                                            symbols.BindStatic(global, name, symbol.import_span);
                                                        });
                if (outcome.bail != SemaBailKind::None)
                {
                    return outcome.bail;
                }
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
