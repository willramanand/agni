#include "sema/passes/Declare.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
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
#include "sema/ImportedSymbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/CSymbols.hpp"
#include "sema/passes/ConformanceDeclarations.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/LanguageItems.hpp"
#include "sema/passes/MarkerDeclarations.hpp"
#include "sema/passes/Units.hpp"
#include "sema/types/Aliases.hpp"
#include "sema/types/EnumBacking.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "TypedWalk.hpp"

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
            TypedWalk::WalkReachStmtImpl(*parent.m_Body, k_Bind,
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
            "agni_fn_" + unit.m_Module.m_Name + '$' + (f.m_ConformanceQualifier ? QualifiedMemberName(f) : f.m_Name);
    }
    for (auto& c : unit.m_Module.m_Constants)
    {
        c.m_LinkName = "agni_const_" + unit.m_Module.m_Name + '$' + c.m_Name;
    }
    for (auto& g : unit.m_Module.m_Globals)
    {
        if (g.m_IsStatic)
        {
            g.m_LinkName = "agni_static_" + unit.m_Module.m_Name + '$' + g.m_Name; // H4.3
        }
    }
}

auto FindVisibleAliasSafe(Program& program, Unit& unit, const std::string& name) -> std::optional<VisibleAlias>
{
    const auto k_Selected = FindModuleMember(program, unit, name);
    if (!k_Selected && name.find('.') != std::string::npos)
    {
        return std::nullopt;
    }
    const Module* target = k_Selected ? k_Selected->first : &unit.m_Module;
    const std::string& member = k_Selected ? k_Selected->second : name;
    if (target->m_AliasIndex)
    {
        return FindVisibleAlias(program, unit, name);
    }
    // An imported unit may not have run DeclareItems yet while units[0] declares.
    for (const auto& alias : target->m_Aliases)
    {
        if (alias.m_Name == member)
        {
            if (target != &unit.m_Module && !alias.m_PublicSymbol)
            {
                return std::nullopt;
            }
            return VisibleAlias{OwnerUnit(program, *target), alias};
        }
    }
    return std::nullopt;
}
auto IsBackingTypeTarget(Program& program, Unit& unit, const Type& written) -> bool
{
    const Type* cur = &written;
    Unit* curUnit = &unit;
    for (int depth = 0; depth < 64; ++depth)
    {
        if (cur->m_Form != Type::Form::Named || cur->m_Args)
        {
            return false;
        }
        if (IsBackingInteger(*cur))
        {
            return true;
        }
        const auto k_Alias = FindVisibleAliasSafe(program, *curUnit, cur->m_Name.Str());
        if (!k_Alias || !k_Alias->m_Alias.m_Generics.empty())
        {
            return false;
        }
        cur = &k_Alias->m_Alias.m_Target;
        curUnit = &k_Alias->m_Owner;
    }
    return false;
}
auto IsBuiltinMarkerTarget(Program& program, Unit& unit, const Type& written) -> bool
{
    if (written.m_Form != Type::Form::Named || written.m_Args)
    {
        return false;
    }
    const std::string k_Path = written.m_Name.Str();
    if (k_Path != "Share" && k_Path != "Transfer" && k_Path != "ReloadSafe" && k_Path != "Copy" && k_Path != "Plain" &&
        k_Path != "NoDrop" && k_Path != "Owned")
    {
        return false;
    }
    return !HasScopeItem(unit, k_Path) && !FindVisibleAliasSafe(program, unit, k_Path);
}
void ResolveEnumColonTargets(Program& program, Unit& unit, DeclarationRecovery& recovery)
{
    auto& source = *unit.m_Source;
    for (size_t ei = 0; ei < unit.m_Module.m_Enumerations.size(); ++ei)
    {
        auto& e = unit.m_Module.m_Enumerations[ei];
        if (!e.m_ColonSingleTarget.HasValue())
        {
            continue;
        }
        const Type k_Target = *e.m_ColonSingleTarget;
        const Span k_Span = e.m_ColonSingleSpan;
        e.m_ColonSingleTarget = std::nullopt;
        e.m_ColonSingleSpan = {};
        recovery.Check(source, e,
                       [&]() -> SemaBailKind
                       {
                           const bool k_IsBacking = IsBackingTypeTarget(program, unit, k_Target);
                           const bool k_IsInterface = k_Target.m_Form == Type::Form::Named &&
                                                      (FindWrittenInterface(program, unit, k_Target) != nullptr ||
                                                       IsBuiltinMarkerTarget(program, unit, k_Target));
                           const std::string k_TargetText =
                               k_Target.m_Form == Type::Form::Named ? k_Target.m_Name.Str() : DisplayType(k_Target);
                           if (k_IsBacking && k_IsInterface)
                           {
                               return FailNonThrowing(source, "E0102",
                                                      "ambiguous enum header target '" + k_TargetText +
                                                          "' matches both an integer backing type and an interface; "
                                                          "qualify the name or write `enum " +
                                                          e.m_Name + ": <int> impl <Interface>`",
                                                      k_Span);
                           }
                           if (k_IsBacking)
                           {
                               e.m_ReprType = k_Target;
                               e.m_ReprSpan = k_Span;
                               return SemaBailKind::None;
                           }
                           if (k_IsInterface)
                           {
                               ConformanceDecl c;
                               c.m_Owner = ei;
                               c.m_OwnerEnumeration = true;
                               c.m_Target = Type{e.m_Name};
                               c.m_TargetSpan = e.m_Span;
                               c.m_Statement = false;
                               c.m_TargetConditions = e.m_TargetConditions;
                               c.m_InterfaceType = k_Target;
                               c.m_InterfaceSpan = k_Span;
                               c.m_Span = k_Span;
                               unit.m_Module.m_Conformances.push_back(std::move(c));
                               return SemaBailKind::None;
                           }
                           return FailNonThrowing(source, "E0102",
                                                  "expected integer backing type or interface in enum header, found '" +
                                                      k_TargetText + "'",
                                                  k_Span);
                       });
    }
}
auto HasTypeDeclInModule(const Module& mod, const std::string& name) -> bool
{
    const auto k_Named = [&](const auto& item)
    {
        return item.m_Name == name;
    };
    return std::ranges::any_of(mod.m_Structures, k_Named) || std::ranges::any_of(mod.m_Enumerations, k_Named) ||
           std::ranges::any_of(mod.m_Aliases, k_Named);
}
auto IsVisibleOwnerType(Program& program, const Unit& unit, const std::string& owner) -> bool
{
    if (const auto k_Dot = owner.rfind('.'); k_Dot != std::string::npos)
    {
        auto [home, typeName] = ExactMember(program, unit, owner.substr(0, k_Dot), owner.substr(k_Dot + 1));
        return home != nullptr && HasTypeDeclInModule(*home, typeName);
    }
    if (HasTypeDeclInModule(unit.m_Module, owner) || IsImportedType(unit, owner) || unit.m_BuiltinTypes.contains(owner))
    {
        return true;
    }
    const Type k_T{owner};
    return k_T.Numeric() || k_T.Character() || owner == "bool" || owner == "StringView" || owner == "str" ||
           owner == "Option" || owner == "Result" || owner == "Slice" || owner == "SliceMut";
}
struct ColonPathSplit
{
    bool m_Ambiguous = false;
    bool m_Cand1 = false;
    std::vector<std::pair<std::string, std::string>> m_Cand2Matches;
    std::optional<std::string> m_Owner;
    std::optional<std::string> m_Interface;
};
auto SplitColonPath(Program& program, Unit& unit, const std::string& path) -> ColonPathSplit
{
    ColonPathSplit result;
    std::vector<std::string> segs;
    size_t pos = 0;
    while (pos <= path.size())
    {
        const auto k_Next = path.find('.', pos);
        if (k_Next == std::string::npos)
        {
            segs.push_back(path.substr(pos));
            break;
        }
        segs.push_back(path.substr(pos, k_Next - pos));
        pos = k_Next + 1;
    }
    if (segs.size() < 2)
    {
        return result;
    }
    // Candidate 1: foreign/module-qualified owner (`mod::Type.member` / `mod::Type::member`).
    const auto k_ModSplit = path.rfind('.');
    auto [cand1Home, cand1Type] = ExactMember(program, unit, path.substr(0, k_ModSplit), segs.back());
    result.m_Cand1 = cand1Home != nullptr && HasTypeDeclInModule(*cand1Home, cand1Type);
    // Candidate 2: owner type + interface qualifier (`Type::Iface.member`, `Type::mod::Iface.member`, ...).
    for (size_t split = 1; split < segs.size(); ++split)
    {
        std::string owner;
        for (size_t i = 0; i < split; ++i)
        {
            owner += (i ? "." : "") + segs[i];
        }
        std::string iface;
        for (size_t i = split; i < segs.size(); ++i)
        {
            iface += (i > split ? "." : "") + segs[i];
        }
        if (IsVisibleOwnerType(program, unit, owner) && FindWrittenInterface(program, unit, Type{iface}) != nullptr)
        {
            result.m_Cand2Matches.emplace_back(std::move(owner), std::move(iface));
        }
    }
    if ((result.m_Cand1 && !result.m_Cand2Matches.empty()) || result.m_Cand2Matches.size() > 1)
    {
        result.m_Ambiguous = true;
    }
    else if (!result.m_Cand2Matches.empty())
    {
        result.m_Owner = result.m_Cand2Matches.front().first;
        result.m_Interface = result.m_Cand2Matches.front().second;
    }
    return result;
}
auto FormatAmbiguousColonError(const std::string& path, const std::string& memberName, const ColonPathSplit& split)
    -> std::string
{
    if (split.m_Cand1 && !split.m_Cand2Matches.empty())
    {
        return "ambiguous qualified member '" + path + "." + memberName + "': matches both module-qualified type '" +
               path + "' and type '" + split.m_Cand2Matches.front().first + "' with interface '" +
               split.m_Cand2Matches.front().second + "'; add an alias or write explicit qualification";
    }
    return "ambiguous qualified member '" + path + "." + memberName + "': matches both '" +
           split.m_Cand2Matches[0].first + "::" + split.m_Cand2Matches[0].second + "' and '" +
           split.m_Cand2Matches[1].first + "::" + split.m_Cand2Matches[1].second +
           "'; add an alias or write explicit qualification";
}
void ResolveAmbiguousColonQualifiers(Program& program, Unit& unit, DeclarationRecovery& recovery)
{
    auto& source = *unit.m_Source;
    for (auto& f : unit.m_Module.m_Functions)
    {
        if (!f.m_AmbiguousColonQualifier)
        {
            continue;
        }
        f.m_AmbiguousColonQualifier = false;
        if (f.m_ConformanceQualifier && f.m_ReceiverPath && f.m_ReceiverPath->m_Name.Find('.') != std::string::npos &&
            f.m_ConformanceQualifier->m_Form == Type::Form::Named)
        {
            const auto k_LastDot = f.m_Name.rfind('.');
            if (k_LastDot == std::string::npos)
            {
                continue;
            }
            const std::string k_MemberName = f.m_Name.substr(k_LastDot + 1);
            const std::string k_FullPath =
                f.m_ReceiverPath->m_Name.Str() + '.' + f.m_ConformanceQualifier->m_Name.Str();
            const ColonPathSplit k_Split = SplitColonPath(program, unit, k_FullPath);
            if (k_Split.m_Ambiguous)
            {
                recovery.Check(source, f,
                               [&]() -> SemaBailKind
                               {
                                   return FailNonThrowing(source, "E0102",
                                                          FormatAmbiguousColonError(k_FullPath, k_MemberName, k_Split),
                                                          f.m_Span);
                               });
                continue;
            }
            if (k_Split.m_Owner && k_Split.m_Interface)
            {
                f.m_ReceiverPath = Type{*k_Split.m_Owner};
                f.m_ConformanceQualifier->m_Name = TypeName{*k_Split.m_Interface};
                f.m_Name = *k_Split.m_Owner + '.' + k_MemberName;
            }
            continue;
        }
        if (f.m_ConformanceQualifier || !f.m_ReceiverPath)
        {
            continue;
        }
        const std::string k_Path = f.m_ReceiverPath->m_Name.Str();
        const auto k_LastDot = f.m_Name.rfind('.');
        if (k_LastDot == std::string::npos)
        {
            continue;
        }
        const std::string k_MemberName = f.m_Name.substr(k_LastDot + 1);
        const ColonPathSplit k_Split = SplitColonPath(program, unit, k_Path);
        if (k_Split.m_Ambiguous)
        {
            recovery.Check(source, f,
                           [&]() -> SemaBailKind
                           {
                               return FailNonThrowing(
                                   source, "E0102", FormatAmbiguousColonError(k_Path, k_MemberName, k_Split), f.m_Span);
                           });
            continue;
        }
        if (k_Split.m_Owner && k_Split.m_Interface)
        {
            f.m_ConformanceQualifier = Type{*k_Split.m_Interface};
            f.m_ReceiverPath = Type{*k_Split.m_Owner};
            f.m_Name = *k_Split.m_Owner + '.' + k_MemberName;
        }
    }
    if (unit.m_Module.m_LanguageMode == LanguageMode::Beta2026)
    {
        for (auto& d : unit.m_Module.m_AssociatedDefinitions)
        {
            if (d.m_Poisoned || d.m_Statement || d.m_Owner.m_Form != Type::Form::Named ||
                d.m_Owner.m_Name.Find('.') == std::string::npos)
            {
                continue;
            }
            if (d.m_Interface)
            {
                if (d.m_Interface->m_Form != Type::Form::Named)
                {
                    continue;
                }
                const std::string k_FullPath = d.m_Owner.m_Name.Str() + '.' + d.m_Interface->m_Name.Str();
                const ColonPathSplit k_Split = SplitColonPath(program, unit, k_FullPath);
                if (k_Split.m_Ambiguous)
                {
                    recovery.Check(source, d,
                                   [&]() -> SemaBailKind
                                   {
                                       return FailNonThrowing(source, "E0102",
                                                              FormatAmbiguousColonError(k_FullPath, d.m_Name, k_Split),
                                                              d.m_Span);
                                   });
                    continue;
                }
                if (k_Split.m_Owner && k_Split.m_Interface)
                {
                    d.m_Owner = Type{*k_Split.m_Owner};
                    d.m_Interface->m_Name = TypeName{*k_Split.m_Interface};
                }
                continue;
            }
            const std::string k_Path = d.m_Owner.m_Name.Str();
            const ColonPathSplit k_Split = SplitColonPath(program, unit, k_Path);
            if (k_Split.m_Ambiguous)
            {
                recovery.Check(source, d,
                               [&]() -> SemaBailKind
                               {
                                   return FailNonThrowing(
                                       source, "E0102", FormatAmbiguousColonError(k_Path, d.m_Name, k_Split), d.m_Span);
                               });
                continue;
            }
            if (k_Split.m_Owner && k_Split.m_Interface)
            {
                Type iface{*k_Split.m_Interface};
                if (d.m_Owner.m_Args)
                {
                    iface.m_Args = std::move(d.m_Owner.m_Args);
                    d.m_Owner.m_Args.reset();
                }
                d.m_Owner = Type{*k_Split.m_Owner};
                d.m_Interface = std::move(iface);
            }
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
        ResolveEnumColonTargets(program, *unit, recovery);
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
        ResolveAmbiguousColonQualifiers(program, *unit, recovery);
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
