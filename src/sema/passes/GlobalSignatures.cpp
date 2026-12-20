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
#include "sema/body/Symbols.hpp"
#include "sema/generics/InstanceBorrows.hpp"
#include "sema/passes/CSignatures.hpp"
#include "sema/passes/CSymbols.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/types/Resolve.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
// H4.3 (spec 12 rule 8): a static's type; Share and the initializer are checked
// with the module's bodies (Checker::static_value), once traits settle.
auto ResolveStatic(Program& program, Unit& unit, GlobalDeclaration& g, size_t index) -> SemaBailKind
{
    const DeprecatedSuppressGuard k_DepGuard(FindDeprecation(g.m_Annotations).has_value());
    g.m_Unit = index;
    g.m_Type = ResolveType(program, unit, *g.m_Annotation, g.m_Span);
    if (HasThreadBail())
    {
        return CurrentThreadBail();
    }
    if (g.m_Type.ContainsRefStruct())
    {
        auto d = DiagnosticRules::error(*unit.m_Source, DiagnosticRules::storage_static_ref_struct, g.m_Span,
                                        "a ref struct cannot be stored in a static" +
                                            BorrowedInstanceNote(program, g.m_Type),
                                        "declare-static", "Store an owned value and borrow it locally when needed.");
        if (d.m_Facts)
        {
            d.m_Facts->m_Place = g.m_Name;
        }
        return RecordStop(*unit.m_Source, std::move(d));
    }
    if (g.m_Type.ContainsBorrow())
    {
        auto d = DiagnosticRules::error(*unit.m_Source, DiagnosticRules::storage_static_borrow, g.m_Span,
                                        "borrowed references cannot be stored in a static", "declare-static",
                                        "Store an owned value and borrow it locally when needed.");
        if (d.m_Facts)
        {
            d.m_Facts->m_Place = g.m_Name;
        }
        return RecordStop(*unit.m_Source, std::move(d));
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
    const DeprecatedSuppressGuard k_DepGuard(FindDeprecation(g.m_Annotations).has_value());
    g.m_LinkName = CSymbolTable::LinkName(g.m_Annotations, g.m_Name);
    if (const auto k_Bail = cSymbols.RegisterGlobal(unit, g); k_Bail != SemaBailKind::None)
    {
        return k_Bail;
    }
    const Type& spelled = *g.m_Annotation;
    g.m_Type = ResolveType(program, unit, spelled, g.m_Span);
    if (HasThreadBail())
    {
        return CurrentThreadBail();
    }
    if (!CStorageFits(program, unit, g.m_Type, spelled))
    {
        if (g.m_Type.IsTupleType())
        {
            return FailNonThrowing(*unit.m_Source, "E0609",
                                   "tuple type '" + DisplayType(g.m_Type) + "' cannot be C storage; use a `c struct`",
                                   g.m_Span);
        }
        return FailNonThrowing(*unit.m_Source, "E0609",
                               "type '" + DisplayWithAlias(program, g.m_Type) +
                                   "' cannot be the type of C storage; use C scalars (`c_int`, "
                                   "..), `c_bool`, raw pointers, c enum / c struct / c union or "
                                   "fixed arrays of them",
                               g.m_Span);
    }
    for (const auto& annotation : g.m_Annotations)
    {
        g.m_Dllimport = g.m_Dllimport || (annotation.m_Space == "link" && annotation.m_Name == "dllimport");
    }
    return SemaBailKind::None;
}
} // namespace
void ResolveGlobalSignatures(Program& program, Unit& unit, size_t index, DeclarationRecovery& recovery,
                             CSymbolTable& cSymbols, BodySymbols& symbols)
{
    for (auto& global : unit.m_Module.m_Globals)
    {
        if (global.m_CExtern)
        {
            recovery.Check(*unit.m_Source, global,
                           [&]() -> SemaBailKind
                           {
                               if (const auto k_Bail = ResolveForeignStorage(program, cSymbols, unit, global);
                                   k_Bail != SemaBailKind::None)
                               {
                                   return k_Bail;
                               }
                               symbols.BindForeign(global);
                               return SemaBailKind::None;
                           });
        }
        if (global.m_IsStatic)
        {
            recovery.Check(*unit.m_Source, global,
                           [&]() -> SemaBailKind
                           {
                               if (const auto k_Bail = ResolveStatic(program, unit, global, index);
                                   k_Bail != SemaBailKind::None)
                               {
                                   return k_Bail;
                               }
                               symbols.BindStatic(global, global.m_Name, global.m_Span);
                               return SemaBailKind::None;
                           });
        }
    }
}
auto BindImportedStatics(const Program& program, const Unit& unit, BodySymbols& symbols) -> SemaBailKind
{
    for (const auto& [k_Name, k_Symbol] : unit.m_ImportedSymbols)
    {
        if (k_Symbol.m_Kind != Unit::ImportedSymbol::Kind::Static)
        {
            continue;
        }
        for (const auto& global : program.m_Units[k_Symbol.m_Unit]->m_Module.m_Globals)
        {
            if (global.m_IsStatic && global.m_Name == k_Symbol.m_Name && !global.m_Poisoned)
            {
                const auto k_Outcome = RecoverNonThrowing(*unit.m_Source,
                                                          [&]
                                                          {
                                                              symbols.BindStatic(global, k_Name, k_Symbol.m_ImportSpan);
                                                          });
                if (k_Outcome.m_Bail != SemaBailKind::None)
                {
                    return k_Outcome.m_Bail;
                }
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
