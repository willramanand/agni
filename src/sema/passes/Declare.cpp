#include "sema/passes/Declare.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "base/StringHash.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Owner.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/CSymbols.hpp"
#include "sema/passes/ConformanceDeclarations.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/LanguageItems.hpp"
#include "sema/passes/MarkerDeclarations.hpp"
#include "sema/passes/Units.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "typed_walk.hpp"

namespace Agni
{

namespace
{
// One module namespace survives through conformance statement preparation.
// The caller keeps the unit's arena active until both stages complete.
class UnitDeclarations
{
public:
    UnitDeclarations(Program& program, Unit& unit, DeclarationRecovery& recovery)
        : m_Program(program), m_Unit(unit), m_Recovery(recovery)
    {
    }
    void DeclareItems();
    void DeclareFunctions(LexicalBinders& lexicalBinders, CSymbolTable& symbols);

private:
    [[nodiscard]]
    auto DeclareName(const std::string& name, Span span, bool placeholder) -> SemaBailKind;
    Program& m_Program;
    Unit& m_Unit;
    DeclarationRecovery& m_Recovery;
    // A parser placeholder yields to the first real declaration (D227).
    std::map<std::string, bool> m_Names;
};

void RegisterHydratedSymbols(Unit& unit, CSymbolTable& symbols, DeclarationRecovery& recovery)
{
    auto& source = *unit.m_Source;
    for (size_t fi = 0; fi < unit.m_Module.m_Functions.size(); ++fi)
    {
        const auto& f = unit.m_Module.m_Functions[fi];
        if (f.m_CAbi == Function::CAbi::Extern || f.m_CAbi == Function::CAbi::Export)
        {
            const auto k_Outcome = RecoverNonThrowing(source,
                                                      [&]() -> SemaBailKind
                                                      {
                                                          return symbols.RegisterHydratedFunction(unit, fi);
                                                      });
            if (k_Outcome.m_Bail != SemaBailKind::None)
            {
                recovery.Stop(k_Outcome.m_Bail);
                return;
            }
        }
    }
    for (const auto& g : unit.m_Module.m_Globals)
    {
        if (g.m_CExtern && !g.m_LinkName.empty())
        {
            const auto k_Outcome = RecoverNonThrowing(source,
                                                      [&]() -> SemaBailKind
                                                      {
                                                          return symbols.RegisterGlobal(unit, g);
                                                      });
            if (k_Outcome.m_Bail != SemaBailKind::None)
            {
                recovery.Stop(k_Outcome.m_Bail);
                return;
            }
        }
    }
}
auto UnitDeclarations::DeclareName(const std::string& name, Span span, bool placeholder) -> SemaBailKind
{
    auto& source = *m_Unit.m_Source;
    const bool k_Reserved =
        Type{name}.Bits() || name == "void" || name == "Result" || name == "Slice" || name == "SliceMut";
    if (!k_Reserved)
    {
        auto [found, fresh] = m_Names.try_emplace(name, placeholder);
        if (fresh)
        {
            return SemaBailKind::None;
        }
        // A clash with a placeholder is a cascade of its syntax error: the
        // placeholder yields silently, a real declaration takes the name over.
        if (placeholder)
        {
            return SemaBailKind::Poisoned;
        }
        if (found->second)
        {
            found->second = false;
            return SemaBailKind::None;
        }
    }
    return FailNonThrowing(source, "E0101", "duplicate or reserved declaration name '" + name + "'", span);
}
void UnitDeclarations::DeclareItems()
{
    auto& unit = m_Unit;
    auto& program = m_Program;
    auto& source = *unit.m_Source;
    for (const auto& import : unit.m_Module.m_Imports)
    {
        const auto k_Outcome = RecoverNonThrowing(source,
                                                  [&]() -> SemaBailKind
                                                  {
                                                      return DeclareName(import.m_Alias, import.m_Span, false);
                                                  });
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            m_Recovery.Stop(k_Outcome.m_Bail);
            return;
        }
    }
    for (auto& structure : unit.m_Module.m_Structures)
    {
        m_Recovery.Enter(
            source, structure,
            [&]() -> SemaBailKind
            {
                if (const auto k_Bail = DeclareName(structure.m_Name, structure.m_Span, structure.m_Placeholder);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                structure.m_ModuleName = unit.m_Module.m_Name;
                structure.m_Type = Type{unit.m_Module.m_Name + "." + structure.m_Name};
                structure.m_Type.m_Traits = std::make_shared<TypeTraits>();
                for (const auto k_Id : {LangItem::StringView, LangItem::CStr, LangItem::WStr})
                {
                    if (program.IsLangItem(k_Id, &structure))
                    {
                        structure.m_Type.m_Traits->m_Literal = LangItemSpec(k_Id).m_Literal;
                    }
                }
                structure.m_Type.m_Traits->m_NeverDrops = program.IsLangItem(LangItem::Uninit, &structure);
                structure.m_Type.m_Traits->m_InteriorRoot = program.IsLangItem(LangItem::InteriorMut, &structure);
                structure.m_Type.m_Traits->m_Borrows = structure.m_RefStruct;
                structure.m_Type.m_Traits->m_LinearRoot = structure.m_Linear;
                structure.m_Type.m_Traits->m_Linear = structure.m_Linear;
                structure.m_Type.m_Traits->m_Copyable = !structure.m_Linear;
                (*program.m_Structures)[structure.m_Type.m_Name] = &structure;
                if (DeclareTypeGenerics(unit, structure.m_Generics))
                {
                    structure.m_GenericUnit = &unit;
                    structure.m_WrittenFields.clear();
                    for (const auto& field : structure.m_Fields)
                    {
                        structure.m_WrittenFields.push_back(field.m_Type);
                    }
                }
                return SemaBailKind::None;
            });
    }
    for (auto& enumeration : unit.m_Module.m_Enumerations)
    {
        m_Recovery.Enter(source, enumeration,
                         [&]() -> SemaBailKind
                         {
                             if (const auto k_Bail =
                                     DeclareName(enumeration.m_Name, enumeration.m_Span, enumeration.m_Placeholder);
                                 k_Bail != SemaBailKind::None)
                             {
                                 return k_Bail;
                             }
                             enumeration.m_ModuleName = unit.m_Module.m_Name;
                             enumeration.m_Type = Type{unit.m_Module.m_Name + '.' + enumeration.m_Name};
                             enumeration.m_Type.m_Traits = std::make_shared<TypeTraits>();
                             enumeration.m_Type.m_Traits->m_Enumeration = true;
                             // R4-13 (D948): a `ref enum` holds its payloads' loans (ref struct
                             // rules).
                             enumeration.m_Type.m_Traits->m_Borrows = enumeration.m_RefEnum;
                             enumeration.m_Type.m_Traits->m_LinearRoot = enumeration.m_Linear;
                             enumeration.m_Type.m_Traits->m_Linear = enumeration.m_Linear;
                             enumeration.m_Type.m_Traits->m_Copyable = !enumeration.m_Linear;
                             (*program.m_Enumerations)[enumeration.m_Type.m_Name] = &enumeration;
                             if (DeclareTypeGenerics(unit, enumeration.m_Generics))
                             {
                                 enumeration.m_GenericUnit = &unit;
                                 enumeration.m_WrittenFields.clear();
                                 for (const auto& variant : enumeration.m_Variants)
                                 {
                                     auto& types = enumeration.m_WrittenFields.emplace_back();
                                     for (const auto& field : variant.m_Fields)
                                     {
                                         types.push_back(field.m_Type);
                                     }
                                 }
                             }
                             return SemaBailKind::None;
                         });
    }
    auto& module = unit.m_Module;
    // An `extern C let / var` shares the module item namespace (a function or
    // constant of the same name is E0101); bind_foreign binds the scope entry
    // later.
    for (auto& global : module.m_Globals)
    {
        if (global.m_CExtern || global.m_IsStatic)
        {
            const auto k_Outcome = RecoverNonThrowing(source,
                                                      [&]() -> SemaBailKind
                                                      {
                                                          return DeclareName(global.m_Name, global.m_Span, false);
                                                      });
            if (k_Outcome.m_Bail != SemaBailKind::None)
            {
                m_Recovery.Stop(k_Outcome.m_Bail);
                return;
            }
        }
    }
    module.m_ConstantIndex = std::make_unique<StringUnorderedMap<size_t>>();
    module.m_AliasIndex = std::make_unique<StringUnorderedMap<size_t>>();
    module.m_ConstantIndex->reserve(module.m_Constants.size());
    module.m_AliasIndex->reserve(module.m_Aliases.size());
    for (size_t i = 0; i < module.m_Constants.size(); ++i)
    {
        m_Recovery.Enter(source, module.m_Constants[i],
                         [&]() -> SemaBailKind
                         {
                             if (const auto k_Bail =
                                     DeclareName(module.m_Constants[i].m_Name, module.m_Constants[i].m_Span,
                                                 module.m_Constants[i].m_Placeholder);
                                 k_Bail != SemaBailKind::None)
                             {
                                 return k_Bail;
                             }
                             (*module.m_ConstantIndex)[module.m_Constants[i].m_Name] = i;
                             return SemaBailKind::None;
                         });
    }
    for (size_t i = 0; i < module.m_Aliases.size(); ++i)
    {
        m_Recovery.Enter(source, module.m_Aliases[i],
                         [&]() -> SemaBailKind
                         {
                             if (const auto k_Bail = DeclareName(module.m_Aliases[i].m_Name, module.m_Aliases[i].m_Span,
                                                                 module.m_Aliases[i].m_Placeholder);
                                 k_Bail != SemaBailKind::None)
                             {
                                 return k_Bail;
                             }
                             (*module.m_AliasIndex)[module.m_Aliases[i].m_Name] = i;
                             DeclareTypeGenerics(unit, module.m_Aliases[i].m_Generics, false);
                             return SemaBailKind::None;
                         });
    }
    for (auto& interface : unit.m_Module.m_Interfaces)
    {
        m_Recovery.Enter(
            source, interface,
            [&]() -> SemaBailKind
            {
                if (const auto k_Bail = DeclareName(interface.m_Name, interface.m_Span, interface.m_Placeholder);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                interface.m_ModuleName = unit.m_Module.m_Name;
                // c2 slice 4 (D571): unbounded type parameters, substituted per impl.
                std::set<std::string> parameters;
                for (const auto& g : interface.m_Generics)
                {
                    if (g.m_ConstType || !g.m_Bounds.empty())
                    {
                        return FailNonThrowing(source, "E0901",
                                               "const parameters and bounds on interface parameters "
                                               "are not checked yet",
                                               g.m_Span);
                    }
                    if (g.m_Name == "Self" || !parameters.insert(g.m_Name).second)
                    {
                        return FailNonThrowing(source, "E0101", "duplicate type parameter '" + g.m_Name + "'",
                                               g.m_Span);
                    }
                }
                std::set<std::string> members;
                for (const auto& r : interface.m_Requirements)
                {
                    if (!r.m_Body)
                    {
                        RefuseMemberGenerics(source, r.m_Generics, "interface requirements");
                    }
                    else if (!r.m_Generics.empty())
                    {
                        std::set<std::string> rparams;
                        for (const auto& g : r.m_Generics)
                        {
                            if (g.m_ConstType)
                            {
                                return FailNonThrowing(source, "E0901",
                                                       "const parameters on interface default methods are "
                                                       "not checked yet",
                                                       g.m_Span);
                            }
                            if (g.m_Name == "Self" || parameters.contains(g.m_Name) || !rparams.insert(g.m_Name).second)
                            {
                                return FailNonThrowing(source, "E0101", "duplicate type parameter '" + g.m_Name + "'",
                                                       g.m_Span);
                            }
                        }
                    }
                    if (!members.insert(r.m_Name).second)
                    {
                        return FailNonThrowing(source, "E0101", "duplicate interface member '" + r.m_Name + "'",
                                               r.m_Span);
                    }
                }
                for (const auto& a : interface.m_Types)
                {
                    if (!members.insert(a.m_Name).second)
                    {
                        return FailNonThrowing(source, "E0101", "duplicate interface member '" + a.m_Name + "'",
                                               a.m_Span);
                    }
                }
                return SemaBailKind::None;
            });
    }
}
void UnitDeclarations::DeclareFunctions(LexicalBinders& lexicalBinders, CSymbolTable& symbols)
{
    auto& unit = m_Unit;
    auto& program = m_Program;
    auto& source = *unit.m_Source;
    // A method's generic binders are complete after the ordinary and
    // conformance-statement declaration passes. Delay lifted signatures
    // until then. The parser's synthetic literal name survives AST replay.
    std::map<std::string, Function*, std::less<>> lifted;
    // Statement methods after inherent ones: a clash names the statement (D566).
    for (auto& f : unit.m_Module.m_Functions)
    {
        if (f.m_ConformanceStatement)
        {
            continue;
        }
        if (f.m_ConformanceQualifier && f.m_ReceiverPath->m_Name.Str().find('.') == std::string::npos)
        {
            // IS1 A6 (D701): `fn Vec3.Mul<f32>.mul` on a local type declares under
            // name + qualifier; check_conformances links it to the conformance.
            m_Recovery.Enter(source, f,
                             [&]() -> SemaBailKind
                             {
                                 if (!FindWrittenInterface(program, unit, *f.m_ConformanceQualifier))
                                 {
                                     return FailNonThrowing(source, "E0003",
                                                            "'" + DisplayType(*f.m_ConformanceQualifier) +
                                                                "' is not an interface; a member is 'fn Type.member' "
                                                                "or 'fn Type.Interface<A>.member'",
                                                            f.m_Span);
                                 }
                                 if (const auto k_Bail = DeclareName(QualifiedMemberName(f), f.m_Span, f.m_Placeholder);
                                     k_Bail != SemaBailKind::None)
                                 {
                                     return k_Bail;
                                 }
                                 AdoptOwnerGenerics(program, unit, f, &source);
                                 DeclareGenerics(unit, f);
                                 return SemaBailKind::None;
                             });
            continue;
        }
        if (f.m_ReceiverPath)
        {
            m_Recovery.Enter(source, f,
                             [&]() -> SemaBailKind
                             {
                                 if (f.m_ConformanceQualifier)
                                 {
                                     // IS1 A6 slice 3 (D721): no statement reads like the qualifier.
                                     return FailNonThrowing(source, "E0413",
                                                            "'" + QualifiedMemberName(f) +
                                                                "' is not a requirement of a conformance of " +
                                                                f.m_ReceiverPath->m_Name.Str() +
                                                                " (qualifier names no conformance statement here)",
                                                            f.m_Span);
                                 }
                                 // D707: legal only where a statement names the type (A3); with none,
                                 // the pre-IS1 message.
                                 return FailNonThrowing(source, "E0003",
                                                        "define functions inside their module; members use "
                                                        "'Type.member'",
                                                        f.m_Span);
                             });
            continue;
        }
        m_Recovery.Enter(source, f,
                         [&]() -> SemaBailKind
                         {
                             if (const auto k_Bail = DeclareName(f.m_Name, f.m_Span, f.m_Placeholder);
                                 k_Bail != SemaBailKind::None)
                             {
                                 return k_Bail;
                             }
                             AdoptOwnerGenerics(program, unit, f, &source);
                             if (f.m_Closure && !f.m_Generics.empty())
                             {
                                 lifted.emplace(f.m_Name, &f);
                             }
                             else
                             {
                                 DeclareGenerics(unit, f);
                             }
                             return SemaBailKind::None;
                         });
    }
    for (auto& f : unit.m_Module.m_Functions)
    {
        if (!f.m_ConformanceStatement)
        {
            continue;
        }
        m_Recovery.Enter(source, f,
                         [&]() -> SemaBailKind
                         {
                             // IS1 A6 slice 3: a statement's qualified member keys by its qualifier.
                             const auto k_Key = f.m_ConformanceQualifier ? QualifiedMemberName(f) : f.m_Name;
                             if (m_Names.contains(k_Key))
                             {
                                 return FailNonThrowing(source, "E0416",
                                                        "method '" + k_Key +
                                                            "' is already defined for this type (inherent or by "
                                                            "another conformance); interfaces sharing a method "
                                                            "name need "
                                                            "distinct methods or an adapter type",
                                                        f.m_Span);
                             }
                             if (const auto k_Bail = DeclareName(k_Key, f.m_Span, f.m_Placeholder);
                                 k_Bail != SemaBailKind::None)
                             {
                                 return k_Bail;
                             }
                             RefuseMemberGenerics(source, f.m_Generics, "conformance methods");
                             // D479: a method of a statement for Holder takes Holder's params like `fn
                             // Holder.m`.
                             AdoptOwnerGenerics(program, unit, f, &source);
                             if (f.m_OwnerGenerics)
                             {
                                 DeclareGenerics(unit, f);
                             }
                             return SemaBailKind::None;
                         });
    }
    if (!lifted.empty())
    {
        // Follow the literal references in each method, including nested
        // literals. Span overlap in synthetic bodies does not imply ownership.
        std::vector<Function*> pending;
        for (auto& f : unit.m_Module.m_Functions)
        {
            if (!f.m_Generics.empty() && f.m_Body && !f.m_Closure && !f.m_Poisoned)
            {
                pending.push_back(&f);
            }
        }
        while (!pending.empty() && !lifted.empty())
        {
            auto& parent = *pending.back();
            pending.pop_back();
            const auto k_Bind = [&](const Expr& e)
            {
                if (e.m_Kind != Expr::Kind::Name || !e.m_Text.starts_with("$closure"))
                {
                    return;
                }
                const auto k_It = lifted.find(e.m_Text);
                if (k_It == lifted.end())
                {
                    return;
                }
                auto& literal = *k_It->second;
                lifted.erase(k_It);
                // Copy before resolve_bounds, after declare_generics. This
                // keeps scoped type identity, owner then method argument
                // order, linear restrictions and any extra member bounds.
                lexicalBinders.try_emplace(&parent);
                lexicalBinders.try_emplace(&literal).first->second.m_Parent = &parent;
                literal.m_Generics = parent.m_Generics;
                if (literal.m_Body)
                {
                    pending.push_back(&literal);
                }
            };
            typed_walk::walk_reach_stmt_impl(*parent.m_Body, k_Bind,
                                             [](const Type&)
                                             {
                                             });
        }
        for (const auto& [k_Name, k_Literal] : lifted)
        {
            m_Recovery.Enter(source, *k_Literal,
                             [&]
                             {
                                 DeclareGenerics(unit, *k_Literal);
                             });
        }
    }
    for (auto& f : unit.m_Module.m_Functions)
    {
        if (f.m_CAbi == Function::CAbi::Local)
        {
            // H6.1: the body form is an Agni fn (mangled below); only its convention
            // is foreign, so it takes no C symbol and no generics yet (H9.3d thunks).
            m_Recovery.Check(source, f,
                             [&]() -> SemaBailKind
                             {
                                 return CSymbolTable::CheckLocalAbi(unit, f);
                             });
        }
        else if (f.m_CAbi == Function::CAbi::Export && !f.m_Generics.empty())
        {
            m_Recovery.Check(source, f,
                             [&]() -> SemaBailKind
                             {
                                 return CSymbolTable::CheckGenericExport(unit, f);
                             });
        }
        else if (f.m_CAbi != Function::CAbi::None)
        {
            // R6a.1 (spec 14): the declared name is the linker name, unprefixed;
            // R6a.8: `@link::name("sym")` names it instead.
            f.m_LinkName = CSymbolTable::LinkName(f.m_Annotations, f.m_Name);
            m_Recovery.Check(source, f,
                             [&]() -> SemaBailKind
                             {
                                 return symbols.RegisterFunction(unit, f);
                             });
            continue;
        }
        f.m_LinkName =
            "crux_fn_" + unit.m_Module.m_Name + '$' + (f.m_ConformanceQualifier ? QualifiedMemberName(f) : f.m_Name);
    }
    for (auto& c : unit.m_Module.m_Constants)
    {
        c.m_LinkName = "crux_const_" + unit.m_Module.m_Name + '$' + c.m_Name;
    }
    for (auto& g : unit.m_Module.m_Globals)
    {
        if (g.m_IsStatic)
        {
            g.m_LinkName = "crux_static_" + unit.m_Module.m_Name + '$' + g.m_Name; // H4.3
        }
    }
}

} // namespace
void DeclareProgram(Program& program, const PhaseUnits& phaseUnits, DeclarationRecovery& recovery,
                    LexicalBinders& lexicalBinders, CSymbolTable& cSymbols)
{
    BindLanguageItems(program, recovery);
    if (recovery.Stopped())
    {
        return;
    }
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        if (phaseUnits.RootOnly() && index != 0)
        {
            continue;
        }
        const auto& unit = program.m_Units[index];
        // Phase 8A: register hydrated `shipped_std` units' C symbols in exact
        // `0..N-1` index order so `units[0]` registers first and `E0611` first/twin
        // ordering matches full check.
        if (phaseUnits.HasHydrated() && unit->m_SnapshotHydrated)
        {
            RegisterHydratedSymbols(*unit, cSymbols, recovery);
            if (recovery.Stopped())
            {
                return;
            }
            continue;
        }
        const ScopedUnitVisit k_Visiting(program, unit.get());
        UnitDeclarations declarations(program, *unit, recovery);
        declarations.DeclareItems();
        if (recovery.Stopped())
        {
            return;
        }
        // IS1 A8 (D727): written owner args (`fn Holder<T>.m`) -> E0419 before
        // members bind.
        if (const auto k_Bail = RejectExplicitOwnerArgs(program, *unit); k_Bail != SemaBailKind::None)
        {
            recovery.Stop(k_Bail);
            return;
        }
        // IS1 A3: statements `T impl I;` (with their `fn T.m` / `type T.Name`) join
        // the impl machinery before the methods declare; lists and other `type
        // T.Name` are check_conformances' (A2).
        RegisterMarkerOverrides(*unit, recovery);
        if (recovery.Stopped())
        {
            return;
        }
        BindConformanceStatements(program, *unit, recovery);
        if (recovery.Stopped())
        {
            return;
        }
        declarations.DeclareFunctions(lexicalBinders, cSymbols);
        if (recovery.Stopped())
        {
            return;
        }
    }
}
} // namespace Agni
