#include "sema/passes/GlobalSignatures.hpp"

#include <cstddef>
#include <string>

#include "diagnostic_rules.hpp"
#include "diagnostics/recovery.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/body/symbols.h"
#include "sema/generics/instance_borrows.h"
#include "sema/passes/c_signatures.h"
#include "sema/passes/c_symbols.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/types/resolve.h"
#include "source/source_file.h"

namespace crux
{

namespace
{
// H4.3 (spec 12 rule 8): a static's type; Share and the initializer are checked
// with the module's bodies (Checker::static_value), once traits settle.
void ResolveStatic(Program& program, Unit& unit, GlobalDeclaration& g, size_t index)
{
    const DeprecatedSuppressGuard dep_guard(FindDeprecation(g.annotations).has_value());
    g.unit = index;
    g.type = ResolveType(program, unit, *g.annotation, g.span);
    if (g.type.contains_ref_struct())
    {
        diagnostic_rules::fail(*unit.source, diagnostic_rules::storage_static_ref_struct, g.span,
                               "a ref struct cannot be stored in a static" + BorrowedInstanceNote(program, g.type),
                               "declare-static", "Store an owned value and borrow it locally when needed.", g.name);
    }
    else if (g.type.contains_borrow())
    {
        diagnostic_rules::fail(*unit.source, diagnostic_rules::storage_static_borrow, g.span,
                               "borrowed references cannot be stored in a static", "declare-static",
                               "Store an owned value and borrow it locally when needed.", g.name);
    }
}
// R6a.7 slice 4 (spec 14 Foreign storage): an `extern C let / var` names a C
// object of a C-compatible type: a C scalar (not native `bool`), raw / C fn /
// nullable pointer, c enum, a sized `c struct` / `c union`, `i128` / `u128`, or
// a fixed array of those (E0609). Its name is the C symbol (E0603 / E0611 as
// for functions).
void ResolveForeignStorage(Program& program, CSymbolTable& cSymbols, Unit& unit, GlobalDeclaration& g)
{
    const DeprecatedSuppressGuard dep_guard(FindDeprecation(g.annotations).has_value());
    g.link_name = CSymbolTable::LinkName(g.annotations, g.name);
    cSymbols.RegisterGlobal(unit, g);
    const Type& spelled = *g.annotation;
    g.type = ResolveType(program, unit, spelled, g.span);
    if (!CStorageFits(program, unit, g.type, spelled))
    {
        if (g.type.is_tuple_type())
        {
            unit.source->fail(
                "E0609", "tuple type '" + display_type(g.type) + "' cannot be C storage; use a `c struct`", g.span);
        }
        unit.source->fail("E0609",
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
                           [&]
                           {
                               ResolveForeignStorage(program, cSymbols, unit, global);
                               symbols.BindForeign(global);
                           });
        }
        if (global.is_static)
        {
            recovery.Check(*unit.source, global,
                           [&]
                           {
                               ResolveStatic(program, unit, global, index);
                               symbols.BindStatic(global, global.name, global.span);
                           });
        }
    }
}
void BindImportedStatics(const Program& program, const Unit& unit, BodySymbols& symbols)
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
                recover(*unit.source,
                        [&]
                        {
                            symbols.BindStatic(global, name, symbol.import_span);
                        });
            }
        }
    }
}

} // namespace crux
