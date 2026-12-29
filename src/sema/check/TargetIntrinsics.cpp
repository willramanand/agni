#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

// H9.2b (D-C69), L-7 slice 2: true when `t` can be a `load_table` / `resolve_table` table: a
// `reflect c struct` whose fields are all `pub` (std::dylib walks its std::reflect descriptor,
// which lists only pub fields) and each one pointer word (an `extern C fn` pointer, a raw
// pointer or the null-niche optional of either) at its natural place. Else false and `why`
// says which field (E0872 text).
auto Agni::SymbolTableShape(const Program& program, const Type& t, std::string& why) -> bool
{
    const auto k_Found =
        t.m_Form == Type::Form::Named ? program.m_Structures->find(t.m_Name) : program.m_Structures->end();
    if (k_Found == program.m_Structures->end() || !k_Found->second->m_CLayout || k_Found->second->m_CUnion ||
        !k_Found->second->m_Reflect)
    {
        why = "type " + DisplayDiagnosticType(program, t) +
              " cannot be a symbol table: it must be a `reflect c struct` of `pub` "
              "`extern C fn(..)` pointers and raw pointers";
        return false;
    }
    const auto& structure = *k_Found->second;
    if (structure.m_Fields.empty())
    {
        why = "symbol table " + DisplayDiagnosticType(program, t) + " has no fields to resolve";
        return false;
    }
    // Word i must sit at i * pointer size: a `@layout::packed` cap below one word or a field's
    // `@layout::align` / `@layout::bits` would move it.
    const std::uint64_t k_Word = program.m_Target ? program.m_Target->m_PointerBits / 8 : sizeof(void*);
    if (const auto k_Cap = Layout::PackedCap(structure.m_Annotations); k_Cap != 0 && k_Cap < k_Word)
    {
        why = "symbol table " + DisplayDiagnosticType(program, t) +
              " is packed below one pointer word: its fields would not sit at one pointer each";
        return false;
    }
    for (const auto& field : structure.m_Fields)
    {
        const Type& type = field.m_Type;
        for (const auto& a : field.m_Annotations)
        {
            if (a.m_Space == "layout" && (a.m_Name == "align" || a.m_Name == "bits"))
            {
                why = "field '" + field.m_Name + "' of symbol table " + DisplayDiagnosticType(program, t) +
                      " carries `@layout::" + a.m_Name +
                      "`: a table field is exactly one pointer word at its natural place";
                return false;
            }
        }
        const bool k_Optional = type.m_Form == Type::Form::Optional && type.m_Element &&
                                (type.m_Element->CFnPointer() || type.m_Element->Pointer());
        if (!k_Optional && !type.CFnPointer() && !type.Pointer())
        {
            why = "field '" + field.m_Name + "' of symbol table " + DisplayDiagnosticType(program, t) + " has type " +
                  DisplayDiagnosticType(program, type) +
                  ": a table holds only `extern C fn(..)` pointers, raw pointers (`T*` / "
                  "`const T*`) and their optionals";
            return false;
        }
        if (!field.m_PublicSymbol)
        {
            why = "field '" + field.m_Name + "' of symbol table " + DisplayDiagnosticType(program, t) +
                  " is not `pub`: the table is filled from its reflect descriptor, which lists "
                  "only pub fields";
            return false;
        }
    }
    return true;
}
auto Agni::CloneConstantExpr(const Expr& e, Span span) -> Agni::E
{
    auto c = MakeExpr();
    c->m_Span = span;
    c->m_Type = e.m_Type;
    c->m_Constant = e.m_Constant;
    c->m_FloatingConstant = e.m_FloatingConstant;
    if (e.m_Constant || e.m_FloatingConstant)
    {
        c->m_Kind = e.m_Kind == Expr::Kind::Boolean ? Expr::Kind::Boolean
                    : e.m_FloatingConstant          ? Expr::Kind::Float
                                                    : Expr::Kind::Integer;
        c->m_Literal = e.m_Literal == Expr::Literal::Char || e.m_Literal == Expr::Literal::Byte ? e.m_Literal
                                                                                                : Expr::Literal::Number;
        c->m_Text = e.m_Text;
        return c;
    }
    c->m_Kind = e.m_Kind;
    c->m_Text = e.m_Text;
    if (e.m_Kind == Expr::Kind::Variant || (e.m_Kind == Expr::Kind::Name && e.m_Symbol >= 0))
    {
        c->m_Symbol = e.m_Symbol;
    }
    c->m_CastType = e.m_CastType;
    c->m_Literal = e.m_Literal;
    c->m_Count = e.m_Count;
    c->m_UpdateBase = e.m_UpdateBase ? CloneConstantExpr(*e.m_UpdateBase, span) : E{};
    c->m_UpdateBaseSpan = e.m_UpdateBaseSpan;
    c->m_TreeDepth = e.m_TreeDepth;
    c->m_RestDefaults = e.m_RestDefaults;
    c->m_ModuleSegments = e.m_ModuleSegments;
    c->m_TypeLevelPath = e.m_TypeLevelPath;
    c->m_TypeArgs = e.m_TypeArgs;
    c->m_OwnerTypeArgs = e.m_OwnerTypeArgs;
    c->m_TypeArgsOnType = e.m_TypeArgsOnType;
    c->m_LinkName = e.m_LinkName;
    c->m_FieldNames = e.m_FieldNames;
    c->m_FieldIndices = e.m_FieldIndices;
    for (const auto& arg : e.m_Args)
    {
        c->m_Args.push_back(CloneConstantExpr(*arg, span));
    }
    return c;
}
namespace Agni
{

namespace
{
void RecordRuleFailure(Checker& checker, Source& source, DiagnosticRules::Rule rule, Span span, std::string message,
                       std::string operation, std::string note, std::string place = {},
                       std::initializer_list<DiagnosticRules::LocalOrigin> origins = {})
{
    auto diagnostic =
        DiagnosticRules::Error(source, rule, span, std::move(message), std::move(operation), std::move(note));
    if (diagnostic.m_Facts)
    {
        auto& facts = *diagnostic.m_Facts;
        facts.m_Place = std::move(place);
        for (const auto& item : origins)
        {
            if (item.m_Span.m_Start < item.m_Span.m_End && item.m_Span.m_End <= source.m_Text.size())
            {
                facts.m_Origin.push_back({item.m_Role, source.Locate(item.m_Span), item.m_Message});
            }
        }
    }
    checker.RecordStop(source, std::move(diagnostic));
}
} // namespace
// L4: the type of `@build::embed(...)`: a shared view of static bytes.
auto EmbedBytesType() -> Type
{
    return Type::Compose(Type::Form::SharedReference, Type::Array(Type{"u8"}, Type::k_Unsized));
}
// L4: the type of `@build::embed_dir(...)`: `Slice<(StringView, Slice<u8>)>`.
auto EmbedDirType(Program& program, Unit& unit, Span span) -> Type
{
    Source* src = ActiveUnitSource(unit);
    if (!src)
    {
        return {};
    }
    const Type k_Sv = StringViewType(program, *src, span);
    if (HasThreadBail())
    {
        return {};
    }
    const Type k_Bytes = EmbedBytesType();
    const Type k_Pair =
        program.m_Navigating ? Type::Tuple({k_Sv, k_Bytes}) : MakeTuple(program, &unit, {k_Sv, k_Bytes}, span);
    if (HasThreadBail())
    {
        return {};
    }
    return Type::Compose(Type::Form::SharedReference, Type::Array(k_Pair, Type::k_Unsized));
}
auto RawViewPointerRoot(const Expr& pointer) -> const Expr*
{
    const Expr* p = &pointer;
    while (p->m_Kind == Expr::Kind::PointerMethod && p->m_Type.Pointer() && !p->m_Args.empty() &&
           p->m_Args[0]->m_Type.Pointer())
    {
        p = p->m_Args[0].Get();
    }
    if (p == &pointer || !p->m_IsPlace)
    {
        return nullptr;
    }
    for (const Expr* q = p; q; q = q->m_Kind == Expr::Kind::Member ? q->m_Args[0].Get() : nullptr)
    {
        if (q->m_Kind == Expr::Kind::Name)
        {
            return q->m_Symbol >= 0 ? p : nullptr;
        }
        if (q->m_Kind != Expr::Kind::Member || q->m_Args.empty())
        {
            return nullptr;
        }
    }
    return nullptr;
}
auto HasThreadMarker(const Program& program, const Type& type, ThreadMarker marker) -> bool
{
    return MarkerType(program, type, marker == ThreadMarker::Share);
}
// R4b b7 (D745): whether place `e` is reached through a shared reference (`self.m` with
// `self: &M`): a `&mut` field read there grants no write access (`&` of `&mut` is shared).
auto ThroughShared(const Expr& e) -> bool
{
    for (const Expr* at = &e; at->m_IsPlace && !at->m_Args.empty();)
    {
        if (at->m_Kind == Expr::Kind::Dereference)
        {
            return at->m_Args[0]->m_Type.m_Form == Type::Form::SharedReference;
        }
        if (at->m_Kind != Expr::Kind::Member && at->m_Kind != Expr::Kind::Index)
        {
            return false;
        }
        at = at->m_Args[0].Get();
    }
    return false;
}
auto IsMetaRecord(const Program& program, const Type& type) -> bool
{
    if (type.m_Form == Type::Form::Parameter)
    {
        if (const auto* params = ActiveTypeParameters(program))
        {
            for (const auto& p : *params)
            {
                if (p.m_Name == type.m_Name && !p.m_ConstType)
                {
                    return p.m_RecordBound;
                }
            }
        }
        return false;
    }
    if (type.m_Form != Type::Form::Named || !program.m_Structures)
    {
        return false;
    }
    const auto k_Found = program.m_Structures->find(type.m_Name);
    if (k_Found == program.m_Structures->end())
    {
        return false;
    }
    const auto& st = *k_Found->second;
    return !st.m_CUnion && !st.m_Distinct && !st.m_COpaque && !st.m_CEnum && !st.m_Closure;
}
auto IsMetaEnum(const Program& program, const Type& type) -> bool
{
    if (type.m_Form == Type::Form::Parameter)
    {
        if (const auto* params = ActiveTypeParameters(program))
        {
            for (const auto& p : *params)
            {
                if (p.m_Name == type.m_Name && !p.m_ConstType)
                {
                    return p.m_EnumBound;
                }
            }
        }
        return false;
    }
    return program.IsConcreteEnum(type);
}
auto MetaFieldsAllOptIn(const Structure& structure) -> bool
{
    for (const auto& a : structure.m_Annotations)
    {
        if (a.m_Space == "meta" && a.m_Name == "fields" && a.m_Text && *a.m_Text == "all")
        {
            return true;
        }
    }
    return false;
}
auto MetaFieldVisible(const Structure& structure, const Field& field, const std::string& siteModule) -> bool
{
    return field.m_PublicSymbol || structure.m_ModuleName == siteModule || MetaFieldsAllOptIn(structure);
}
auto MetaCollectMethods(const Program& program, const Structure& structure, const std::string& siteModule)
    -> std::vector<MetaMethodEntry>
{
    const Structure& owner = structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
    std::vector<MetaMethodEntry> out;
    for (size_t ui = 0; ui < program.m_Units.size(); ++ui)
    {
        const auto& unitPtr = program.m_Units[ui];
        if (!unitPtr)
        {
            continue;
        }
        const std::string& unitMod = unitPtr->m_Module.m_Name;
        for (const auto& f : unitPtr->m_Module.m_Functions)
        {
            if (!f.m_MethodType || *f.m_MethodType != owner.m_Type)
            {
                continue;
            }
            if (!f.m_DestructorTarget.empty() || f.m_Poisoned || f.m_Instance || f.m_ConformanceStatement ||
                f.m_ConformanceQualifier || f.m_BoundInterface || f.m_DynInterface || f.m_AsyncBody || f.m_Builtin ||
                f.m_CAbi != Function::CAbi::None || f.m_Test || f.m_Bench)
            {
                continue;
            }
            if (f.m_Generics.size() != f.m_OwnerGenerics)
            {
                continue;
            }
            if (!f.m_PublicSymbol && unitMod != siteModule)
            {
                continue;
            }
            const auto k_Dot = f.m_Name.rfind('.');
            std::string shortName = k_Dot == std::string::npos ? f.m_Name : f.m_Name.substr(k_Dot + 1);
            out.push_back({&f, ui, std::move(shortName)});
        }
    }
    return out;
}
auto MetaHasHidden(const Program& program, const Type& type, const std::string& siteModule) -> bool
{
    if (type.m_Form != Type::Form::Named || !program.m_Structures)
    {
        return false;
    }
    const auto k_Found = program.m_Structures->find(type.m_Name);
    if (k_Found == program.m_Structures->end())
    {
        return false;
    }
    for (const auto& field : k_Found->second->m_Fields)
    {
        if (!MetaFieldVisible(*k_Found->second, field, siteModule))
        {
            return true;
        }
    }
    return false;
}
auto MetaFieldOffset(const Program& program, const Type& type, size_t fieldIndex) -> uint64_t
{
    Lowering::IrTypes types;
    std::set<std::string> open;
    const auto k_Laid = CheckedIrShape(types, program, type, open);
    if (!k_Laid)
    {
        return 0;
    }
    const auto k_Offset = Lowering::FieldOffset(types, *k_Laid, {fieldIndex});
    if (!k_Offset)
    {
        std::fprintf(stderr, "internal error: %.*s\n", static_cast<int>(types.Error().size()), types.Error().data());
        std::fflush(stderr);
        std::abort();
    }
    return *k_Offset;
}
auto MetaVariantFieldOffset(const Program& program, const Type& type, size_t variantIndex, size_t fieldIndex)
    -> uint64_t
{
    Lowering::IrTypes types;
    std::set<std::string> open;
    const auto k_Laid = CheckedIrShape(types, program, type, open);
    if (!k_Laid)
    {
        return 0;
    }
    const auto k_Offset = Lowering::FieldOffset(types, *k_Laid, {variantIndex + 1, fieldIndex});
    if (!k_Offset)
    {
        std::fprintf(stderr, "internal error: %.*s\n", static_cast<int>(types.Error().size()), types.Error().data());
        std::fflush(stderr);
        std::abort();
    }
    return *k_Offset;
}
auto ConstForBoundMiss(Program& program, const GenericParam& param, const Type& fieldType) -> std::string
{
    const std::string k_Shown = DisplayDiagnosticType(program, fieldType);
    if (param.m_CopyBound && !fieldType.Copyable())
    {
        return "type " + k_Shown + " does not implement Copy";
    }
    if (param.m_PlainBound && !PlainType(program, fieldType))
    {
        return "type " + k_Shown + " does not implement Plain";
    }
    if (param.m_ShareBound && !MarkerType(program, fieldType, true))
    {
        return "type " + k_Shown + " does not implement Share";
    }
    if (param.m_TransferBound && !MarkerType(program, fieldType, false))
    {
        return "type " + k_Shown + " does not implement Transfer";
    }
    if (param.m_ReloadSafeBound && !MarkerType(program, fieldType, MarkerKind::ReloadSafe))
    {
        return "type " + k_Shown + " does not implement ReloadSafe";
    }
    if (param.m_RecordBound && !IsMetaRecord(program, fieldType))
    {
        return "type " + k_Shown + " does not implement meta::Record";
    }
    if (param.m_EnumBound && !IsMetaEnum(program, fieldType))
    {
        return "type " + k_Shown + " does not implement meta::Enum";
    }
    if (!param.m_Linear && HoldsLinearParameter(program, fieldType))
    {
        return "type " + k_Shown + " is linear, which '" + param.m_Name + "' does not admit";
    }
    if (param.m_OwnedBound)
    {
        const GenericParam* declared =
            fieldType.m_Form == Type::Form::Parameter ? ScopeTypeParameter(program, fieldType) : nullptr;
        if (!SatisfiesOwned(fieldType, declared))
        {
            return "type " + k_Shown + " does not implement Owned";
        }
    }
    if (!param.m_Ref && !param.m_FnSignature && StoresBorrow(fieldType))
    {
        return "type " + k_Shown + " holds a borrow, which '" + param.m_Name + "' does not admit (write `<ref " +
               param.m_Name + ": ...>`)";
    }
    for (size_t j = 0; j < param.m_Interfaces.size(); ++j)
    {
        const auto* interface = param.m_Interfaces[j].second;
        const auto& written = j < param.m_InterfaceArgs.size() ? param.m_InterfaceArgs[j] : std::vector<Type>{};
        if (!SatisfiesBound(program, fieldType, interface, written))
        {
            return "type " + k_Shown + " does not implement " + BoundDisplay(program, interface, written);
        }
        if (OutputIsSelf(program, interface))
        {
            GenericParam one = param;
            one.m_Interfaces = {param.m_Interfaces[j]};
            one.m_InterfaceArgs.clear();
            if (j < param.m_InterfaceArgs.size())
            {
                one.m_InterfaceArgs.push_back(param.m_InterfaceArgs[j]);
            }
            const auto k_Output = ProjectAssociated(program, one, fieldType, ProjectionType(param.m_Type, "Output"));
            if (k_Output.m_Form != Type::Form::Parameter && k_Output != fieldType)
            {
                std::string why = "type " + k_Shown;
                why.append(" has ").append(BoundDisplay(program, interface, written));
                why.append(".Output = ").append(DisplayDiagnosticType(program, k_Output));
                why.append(" (expected ").append(k_Shown).append(")");
                return why;
            }
        }
    }
    return {};
}

// Expression diagnostics and local hover text can refer to inferred closure
// and operation types even when no generic bound is involved. Keep that
// context here; reflection and annotation values use the plain spelling.
auto Checker::DisplayType(const Type& type) const -> std::string
{
    return DisplayDiagnosticType(m_Program, type);
}
auto Checker::Display(const Type& type) const -> std::string
{
    return DisplayWithAlias(m_Program, type);
}
auto Checker::ReexportHomes() -> const std::vector<Module*>&
{
    if (!m_CachedReexportHomesReady)
    {
        m_CachedReexportHomes.push_back(&m_Module);
        const auto k_AddUnique = [&](Module* m)
        {
            if (std::ranges::find(m_CachedReexportHomes, m) == m_CachedReexportHomes.end())
            {
                m_CachedReexportHomes.push_back(m);
            }
        };
        for (const auto& [k_Alias, k_Index] : m_Unit.m_Imports)
        {
            k_AddUnique(&m_Program.m_Units[k_Index]->m_Module);
            for (const auto& [k_SymName, k_Sym] : m_Program.m_Units[k_Index]->m_ImportedSymbols)
            {
                if (k_Sym.m_Reexported)
                {
                    k_AddUnique(&m_Program.m_Units[k_Sym.m_Unit]->m_Module);
                }
            }
        }
        for (const auto& [k_SymName, k_Sym] : m_Unit.m_ImportedSymbols)
        {
            k_AddUnique(&m_Program.m_Units[k_Sym.m_Unit]->m_Module);
        }
        m_CachedReexportHomesReady = true;
    }
    return m_CachedReexportHomes;
}
// D1106: a `pub(pkg)` method whose module belongs to another package than this unit's.
auto Checker::ForeignPackageOnly(const Function& f, const Module& home) const -> bool
{
    if (!f.m_PackageOnly)
    {
        return false;
    }
    const auto* owner = FindDeclaringUnit(m_Program, home);
    return owner && !SamePackage(*owner, m_Unit);
}

// D1105: a method found in `home` through a module import counts that import as used
// (W0922), though the source may never spell its name.
void Checker::NoteImportUse(const Module* home)
{
    if (auto* ctx = g_ActiveBodyCtx)
    {
        if (home && home != &m_Module &&
            std::ranges::find(ctx->m_ImplicitImportUses, home) == ctx->m_ImplicitImportUses.end())
        {
            ctx->m_ImplicitImportUses.push_back(home);
        }
        return;
    }
    if (home && home != &m_Module &&
        std::ranges::find(m_Unit.m_ImplicitImportUses, home) == m_Unit.m_ImplicitImportUses.end())
    {
        m_Unit.m_ImplicitImportUses.push_back(home);
    }
}
void Checker::NoteConstModuleUse(const Module* home)
{
    if (!home || home == &m_Module)
    {
        return;
    }
    if (auto* ctx = g_ActiveBodyCtx)
    {
        if (std::ranges::find(ctx->m_ConsumedConstModules, home) == ctx->m_ConsumedConstModules.end())
        {
            ctx->m_ConsumedConstModules.push_back(home);
        }
        return;
    }
    if (std::ranges::find(m_Unit.m_ConsumedConstModules, home) == m_Unit.m_ConsumedConstModules.end())
    {
        m_Unit.m_ConsumedConstModules.push_back(home);
    }
}
auto Checker::Symbols() -> BodySymbols&
{
    return m_Symbols;
}
void Checker::ReplayConcreteGenericCall(const Function* fn, std::vector<Type> args, Unit* useUnit, Span callSpan)
{
    if (!m_Program.m_Navigating && fn && !fn->m_Builtin)
    {
        m_ConcreteGenericCalls.push_back({fn, std::move(args), useUnit, callSpan});
    }
}
auto Checker::DefaultSelfHits() const -> const std::vector<std::pair<const Function*, std::string>>&
{
    return m_DefaultSelfEquatedHits;
}
auto Checker::DefaultInterfaceSelfParams(const Unit& u, const Function& fn) -> std::unordered_set<std::string>
{
    std::unordered_set<std::string> names;
    for (const auto& iface : u.m_Module.m_Interfaces)
    {
        for (const auto& req : iface.m_Requirements)
        {
            if (req.m_DefaultTemplate == &fn)
            {
                for (const auto& gp : iface.m_Generics)
                {
                    if (gp.m_DefaultType && gp.m_DefaultType->m_Name == "Self")
                    {
                        names.insert(gp.m_Name);
                    }
                }
                return names;
            }
        }
    }
    return names;
}
auto Checker::DefaultSelfTypesMatch(const Type& a, const Type& b, const std::unordered_set<std::string>& selfEqParams,
                                    std::vector<std::string>* matchedParams) -> bool
{
    if (selfEqParams.empty())
    {
        return false;
    }
    if (a == b)
    {
        return true;
    }
    if (a.m_Form == Type::Form::Parameter && b.m_Form == Type::Form::Parameter)
    {
        if (a.m_Name == "Self" && selfEqParams.contains(b.m_Name.Str()))
        {
            if (matchedParams)
            {
                matchedParams->push_back(b.m_Name.Str());
            }
            return true;
        }
        if (b.m_Name == "Self" && selfEqParams.contains(a.m_Name.Str()))
        {
            if (matchedParams)
            {
                matchedParams->push_back(a.m_Name.Str());
            }
            return true;
        }
        return false;
    }
    if (a.m_Form != b.m_Form || a.m_Length != b.m_Length)
    {
        return false;
    }
    if ((a.m_Form == Type::Form::Named || a.m_Form == Type::Form::Parameter) && a.m_Name != b.m_Name)
    {
        return false;
    }
    if ((a.m_Element != nullptr) != (b.m_Element != nullptr) ||
        (a.m_Element && !DefaultSelfTypesMatch(*a.m_Element, *b.m_Element, selfEqParams, matchedParams)))
    {
        return false;
    }
    if ((a.m_Error != nullptr) != (b.m_Error != nullptr) ||
        (a.m_Error && !DefaultSelfTypesMatch(*a.m_Error, *b.m_Error, selfEqParams, matchedParams)))
    {
        return false;
    }
    if ((a.m_Args != nullptr) != (b.m_Args != nullptr))
    {
        return false;
    }
    if (a.m_Args)
    {
        if (a.m_Args->size() != b.m_Args->size())
        {
            return false;
        }
        for (size_t i = 0; i < a.m_Args->size(); ++i)
        {
            if (!DefaultSelfTypesMatch((*a.m_Args)[i].m_Type, (*b.m_Args)[i].m_Type, selfEqParams, matchedParams))
            {
                return false;
            }
        }
    }
    if ((a.m_Params != nullptr) != (b.m_Params != nullptr))
    {
        return false;
    }
    if (a.m_Params)
    {
        if (a.m_Params->size() != b.m_Params->size())
        {
            return false;
        }
        for (size_t i = 0; i < a.m_Params->size(); ++i)
        {
            if (!DefaultSelfTypesMatch((*a.m_Params)[i], (*b.m_Params)[i], selfEqParams, matchedParams))
            {
                return false;
            }
        }
    }
    return true;
}
auto Checker::MatchDefaultSelfTypes(const Type& a, const Type& b) -> bool
{
    if (m_DefaultSelfEqParams.empty())
    {
        return false;
    }
    std::vector<std::string> matched;
    if (!DefaultSelfTypesMatch(a, b, m_DefaultSelfEqParams, &matched))
    {
        return false;
    }
    if (m_CurrentFunction)
    {
        for (auto& pname : matched)
        {
            m_DefaultSelfEquatedHits.emplace_back(m_CurrentFunction, std::move(pname));
        }
    }
    return true;
}
auto Checker::IsSelfRecordOk(const Type& t) -> bool
{
    if (m_CurrentFunction && m_CurrentFunction->m_DefaultBodyTemplate && t.m_Form == Type::Form::Parameter &&
        t.m_Name == "Self")
    {
        const_cast<Function*>(m_CurrentFunction)->m_DefaultNeedsRecord = true;
        return true;
    }
    return false;
}
auto Checker::IsSelfEnumOk(const Type& t) -> bool
{
    if (m_CurrentFunction && m_CurrentFunction->m_DefaultBodyTemplate && t.m_Form == Type::Form::Parameter &&
        t.m_Name == "Self")
    {
        const_cast<Function*>(m_CurrentFunction)->m_DefaultNeedsEnum = true;
        return true;
    }
    return false;
}
// The `extern C let / var` binding id at the root of place `e`, or -1.
auto Checker::ForeignRoot(const Expr& e) const -> int
{
    const Expr* root = &e;
    while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
           !root->m_Args[0]->m_Type.Reference())
    {
        root = root->m_Args[0].Get();
    }
    return root->m_Kind == Expr::Kind::Name && m_Symbols.IsForeign(root->m_Symbol) ? root->m_Symbol : -1;
}
// H7.4: E0802 for a `@codegen::target_feature` name the target's table lacks.
void Checker::TargetFeatureDeclaration(const Function& f)
{
    for (const auto& a : f.m_Annotations)
    {
        if (a.m_Space != "codegen" || a.m_Name != "target_feature" || !a.m_Text)
        {
            continue;
        }
        std::vector<std::string> names{*a.m_Text};
        names.insert(names.end(), a.m_MoreTexts.begin(), a.m_MoreTexts.end());
        for (const auto& name : names)
        {
            if (!KnownTargetFeature(*m_Program.m_Target, name))
            {
                FailNonthrowing(m_S, "E0802",
                                "@codegen::target_feature: unknown feature '" + name + "' for target " +
                                    std::string(m_Program.m_Target->m_Name) +
                                    " (names are LLVM's: `avx2`, `fma`, `neon`, ..)",
                                a.m_Span);
                return;
            }
        }
    }
    // A method meeting an interface requirement is reachable through `&dyn I` and bound
    // generics, whose calls name the requirement (no features): no guard could see it.
    // Refused like Rust's safe trait methods; the method calls a feature fn in a guard.
    const bool k_Meets = f.m_ConformanceStatement || f.m_ConformanceQualifier || !f.m_AlsoImplements.empty() ||
                         std::ranges::any_of(m_Program.m_ConformanceMethods,
                                             [&](const auto& entry)
                                             {
                                                 return entry.second.first == &f;
                                             });
    if (k_Meets)
    {
        FailNonthrowing(m_S, "E0851",
                        "@codegen::target_feature on '" + f.m_Name +
                            "', which meets an interface requirement: `&dyn` and bound-generic "
                            "calls cannot be guarded; note: keep the method plain and call a "
                            "@codegen::target_feature fn from it inside an `arch::has_feature` guard",
                        f.m_Span);
        return;
    }
}
// H7.4: E0851 unless every feature `f` needs is enabled here: an `unsafe { }` block, the
// enclosing fn's own features (with what they imply), a has_feature guard, or the profile.
auto Checker::EnabledTargetFeatures() const -> std::vector<std::string>
{
    std::vector<std::string> have;
    if (m_CurrentFunction)
    {
        have = TargetFeatureClosure(*m_Program.m_Target, m_CurrentFunction->m_TargetFeatures);
        const auto k_Inherited =
            TargetFeatureClosure(*m_Program.m_Target, m_CurrentFunction->m_InheritedTargetFeatures);
        have.insert(have.end(), k_Inherited.begin(), k_Inherited.end());
    }
    for (const auto& guard : m_FeatureGuards)
    {
        const auto k_Closure = TargetFeatureClosure(*m_Program.m_Target, guard);
        have.insert(have.end(), k_Closure.begin(), k_Closure.end());
    }
    return have;
}
// H7.4 slice 2: a closure literal checked here inherits what this context enables. Sound
// only because its body is checked right here at the literal (not when called), inside the
// same guards, so the set it records is the one the body was checked under.
void Checker::InheritTargetFeatures(Function& closure) const
{
    if (closure.m_Closure)
    {
        closure.m_InheritedTargetFeatures = EnabledTargetFeatures();
    }
}
void Checker::TargetFeatureUse(const Function& f, Span span, std::string_view use)
{
    TargetFeatureNeed(f.m_TargetFeatures, f.m_Name, span, use);
}
// H7.5: the E0851 rule for `features` (a fn's own list or a vendor intrinsic's tag).
void Checker::TargetFeatureNeed(const std::vector<std::string>& features, const std::string& callee, Span span,
                                std::string_view use)
{
    if (features.empty() || m_UnsafeDepth > 0)
    {
        return;
    }
    const auto k_Have = EnabledTargetFeatures();
    std::string missing;
    for (const auto& name : features)
    {
        if (std::ranges::find(k_Have, name) == k_Have.end() && !m_Program.m_Build.TargetFeature(name))
        {
            missing += (missing.empty() ? "" : ", ") + name;
        }
    }
    if (missing.empty())
    {
        return;
    }
    std::string guard;
    for (const auto& name : features)
    {
        guard += (guard.empty() ? "arch::has_feature(\"" : " && arch::has_feature(\"") + name + "\")";
    }
    FailNonthrowing(m_S, "E0851",
                    std::string(use) + " '" + callee + "' needs target features not enabled here (" + missing +
                        "); note: guard it with `if (" + guard +
                        ") { .. }`, call it from a fn with @codegen::target_feature of a superset, "
                        "raise the profile's `cpu` / `features`, or assert CPU support in "
                        "`unsafe { }`",
                    span);
}
// H7.4: the literal names a has_feature `&&` chain proves (empty when it is no such chain).
void Checker::FeatureGuardNames(const Expr& e, std::vector<std::string>& names)
{
    if (e.m_Kind == Expr::Kind::Binary && e.m_Text == "&&" && e.m_Args.size() == 2)
    {
        FeatureGuardNames(*e.m_Args[0], names);
        FeatureGuardNames(*e.m_Args[1], names);
    }
    else if (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "arch.has_feature")
    {
        names.push_back(e.m_Args[0]->m_Text);
    }
}
// H7.4 slice 2: the names a false condition proves: `!chain` gives the chain's names, and
// `a || b` false makes both false (their names joined). Anything else proves nothing.
void Checker::FeatureExitNames(const Expr& e, std::vector<std::string>& names)
{
    if (e.m_Kind == Expr::Kind::Binary && e.m_Text == "||" && e.m_Args.size() == 2)
    {
        FeatureExitNames(*e.m_Args[0], names);
        FeatureExitNames(*e.m_Args[1], names);
    }
    else if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "!" && e.m_Args.size() == 1)
    {
        FeatureGuardNames(*e.m_Args[0], names);
    }
}
auto Checker::FindVendorRow(const Expr& e) -> std::optional<Checker::VendorRow>
{
    if (!m_Program.m_CheckIndex || e.m_Kind != Expr::Kind::Call || e.m_TypeArgs || m_Scopes.HasLocalRoot(e.m_Text) ||
        m_Functions.contains(e.m_Text))
    {
        return {};
    }
    const auto k_Selected = FindModuleMember(m_Program, m_Unit, e.m_Text);
    if (!k_Selected || k_Selected->second.find('.') != std::string::npos)
    {
        return {};
    }
    for (size_t i = 0; i < k_ArchModules.size(); ++i)
    {
        if (m_Program.m_CheckIndex->Declarations().ArchOwner(i) != k_Selected->first)
        {
            continue;
        }
        // An actual function in an edited module is an ordinary declaration.
        for (const auto& f : k_Selected->first->m_Functions)
        {
            if (f.m_Name == k_Selected->second)
            {
                return {};
            }
        }
        if (const auto* row = FindArchIntrinsic(k_ArchModules[i].m_Arch, k_Selected->second))
        {
            return VendorRow{*k_Selected->first, *row};
        }
    }
    return {};
}
// A row's Agni spelling (`M128`, `const f32*`, `u32`, NEON `f32x4`) as a type.
auto Checker::VendorType(const Module& owner, std::string_view spelled, Span span) -> Type
{
    bool isConst = false;
    if (spelled.starts_with("const "))
    {
        isConst = true;
        spelled.remove_prefix(6);
    }
    const bool k_Pointer = spelled.ends_with('*');
    if (k_Pointer)
    {
        spelled.remove_suffix(1);
    }
    Type t{std::string(spelled)};
    if (spelled.starts_with('M'))
    {
        const auto k_Spec = std::find_if(k_ArchVectors.begin(), k_ArchVectors.end(),
                                         [&](const auto& v)
                                         {
                                             return v.m_Name == spelled;
                                         });
        const auto k_Decl = std::find_if(owner.m_Structures.begin(), owner.m_Structures.end(),
                                         [&](const auto& d)
                                         {
                                             return d.m_Name == spelled;
                                         });
        const auto k_Repr = k_Spec == k_ArchVectors.end() ? std::nullopt : SimdAlias(std::string(k_Spec->m_Repr));
        if (!k_Repr || k_Decl == owner.m_Structures.end() || !k_Decl->m_PublicSymbol || !k_Decl->m_Distinct ||
            k_Decl->m_Poisoned || k_Decl->m_Fields.size() != 1 ||
            k_Decl->m_Fields.front().m_Type != Type::SimdOf(CanonicalType(k_Repr->first), k_Repr->second))
        {
            FailNonthrowing(m_S, "E0801", "missing or invalid shipped vendor vector '" + std::string(spelled) + "'",
                            span);
            return Type{};
        }
        t = k_Decl->m_Type;
    }
    else if (const auto k_Alias = SimdAlias(std::string(spelled)))
    {
        t = Type::SimdOf(CanonicalType(k_Alias->first), k_Alias->second); // D-C394
    }
    return k_Pointer ? Type::Compose(isConst ? Type::Form::ConstPointer : Type::Form::Pointer, t) : t;
}
// H7.5 slice 4 (D-C395): an immediate operand (`_mm_shuffle_ps(a, b, 0x1B)`, NEON
// `vgetq_lane_s32(v, 3)`) is a constant expression of a value clang accepts, else E0852;
// lowering bakes it into a per-value thunk.
void Checker::VendorImmediate(const ArchIntrinsic& row, const std::string& name, size_t index, const Expr& arg)
{
    static constexpr Wide k_ImmLimit = static_cast<Wide>(1ULL << 40U);
    const bool k_Known = arg.m_Constant && *arg.m_Constant >= -k_ImmLimit && *arg.m_Constant <= k_ImmLimit;
    if (k_Known && ArchImmediateBody(row, static_cast<long long>(*arg.m_Constant)))
    {
        return;
    }
    FailNonthrowing(m_S, "E0852",
                    name + " argument " + std::to_string(index + 1) + " is an immediate: " +
                        (arg.m_Constant ? std::string("this value is not accepted")
                                        : std::string("it must be a constant expression")) +
                        " (accepted: " + ArchImmediateValues(row) + ")",
                    arg.m_Span);
}
auto Checker::VendorIntrinsic(E& e) -> bool
{
    const auto k_Selected = FindVendorRow(*e);
    if (!k_Selected)
    {
        return false;
    }
    const auto* row = &k_Selected->m_Row;
    const std::string k_Arch(row->m_Arch); // the vendor module, set per table
    const std::string k_Name = k_Arch + "::" + std::string(row->m_Name);
    if (std::string_view{m_Program.m_Target->m_Arch} != k_Arch)
    {
        FailNonthrowing(m_S, "E0802",
                        "std::arch::" + k_Name + " needs " + (k_Arch == "x86_64" ? "an x86-64" : "an AArch64") +
                            " target (this is " + std::string(m_Program.m_Target->m_Name) +
                            "); note: guard the module use with "
                            "a target condition",
                        e->m_Span);
        return true;
    }

    const auto k_Params = SplitArchList(row->m_Params);
    if (e->m_Args.size() != k_Params.size())
    {
        FailNonthrowing(m_S, "E0127",
                        k_Name + " takes " + std::to_string(k_Params.size()) + " argument(s) (" +
                            std::string(row->m_Params) + ")",
                        e->m_Span);
        return true;
    }
    bool pointerTaking = false;
    for (size_t i = 0; i < e->m_Args.size() && i < k_Params.size(); ++i)
    {
        const Type k_Want = VendorType(k_Selected->m_Owner, k_Params[i], e->m_Span);
        if (Aborted())
        {
            return true;
        }
        pointerTaking = pointerTaking || k_Want.Pointer();
        Expression(e->m_Args[i], k_Want);
        if (Aborted())
        {
            return true;
        }
        if (static_cast<int>(i) == row->m_Imm)
        {
            VendorImmediate(*row, k_Name, i, *e->m_Args[i]);
            if (Aborted())
            {
                return true;
            }
        }
    }
    if (pointerTaking && m_UnsafeDepth == 0)
    {
        RecordRuleFailure(*this, m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                          "call to pointer-taking vendor intrinsic '" + k_Name +
                              "' requires an `unsafe { }` block (the pointer must cover the bytes it "
                              "reads or writes)",
                          "unsafe-operation",
                          "Verify the operation's safety requirements before introducing an unsafe block.");
        return true;
    }
    std::vector<std::string> features;
    for (const auto k_Feature : SplitArchList(row->m_Features))
    {
        features.emplace_back(k_Feature);
    }
    TargetFeatureNeed(features, k_Name, e->m_Span, "call to");
    if (Aborted())
    {
        return true;
    }
    const Type k_ResultType = VendorType(k_Selected->m_Owner, row->m_Result, e->m_Span);
    if (Aborted())
    {
        return true;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "arch.vendor." + std::string(row->m_Name);
    e->m_Type = k_ResultType;
    e->m_IsPlace = false;
    return true;
}
// H7.8 (D-H7.11): `fast::sin(x)` through `std::math::fast`, a compiler builtin
// over `f32` / `Simd<f32, N>` (lowering/math_fast.cpp: inline polynomial IR, plain IEEE
// mul / add, no FMA, so a lane equals the scalar result bit for bit).
auto Checker::FindFastMathRole(const Expr& e) -> const FastMathRole*
{
    const auto* fastOwner = m_Program.m_CheckIndex ? m_Program.m_CheckIndex->Declarations().FastMathOwner() : nullptr;
    if (!fastOwner || e.m_Kind != Expr::Kind::Call || e.m_TypeArgs || m_Scopes.HasLocalRoot(e.m_Text) ||
        m_Functions.contains(e.m_Text))
    {
        return nullptr;
    }
    const auto k_Selected = FindModuleMember(m_Program, m_Unit, e.m_Text);
    if (!k_Selected || k_Selected->first != fastOwner)
    {
        return nullptr;
    }
    // A declaration in an editor overlay takes precedence over the table.
    for (const auto& f : k_Selected->first->m_Functions)
    {
        if (f.m_Name == k_Selected->second)
        {
            return nullptr;
        }
    }
    const auto k_Row = std::ranges::find(k_FastMathRoles, k_Selected->second, &FastMathRole::m_Name);
    return k_Row == k_FastMathRoles.end() ? nullptr : &*k_Row;
}
auto Checker::FastMathOperand(const Type& t) -> bool
{
    return t == Type{"f32"} || (t.Simd() && *t.m_Element == Type{"f32"});
}
// The operand type a fast call works in: the first argument's Simd<f32, N> hint, else f32
// (an unsuffixed literal is f32 here).
auto Checker::FastMathType(const E& e) -> Type
{
    if (!e->m_Args.empty())
    {
        const auto k_H = Hint(e->m_Args[0]);
        if (Aborted())
        {
            return Type{"f32"};
        }
        if (k_H && FastMathOperand(SimdReceiver(*k_H)))
        {
            return SimdReceiver(*k_H);
        }
    }
    return Type{"f32"};
}
auto Checker::FastMathCall(E& e) -> bool
{
    const auto* row = FindFastMathRole(*e);
    if (!row)
    {
        return false;
    }
    const size_t k_Arity = row->m_Arity;
    const std::string k_Op(row->m_Name);
    const Type k_T = FastMathType(e);
    if (Aborted())
    {
        return true;
    }
    if (e->m_Args.size() != k_Arity)
    {
        FailNonthrowing(m_S, "E0127",
                        "fast::" + k_Op + " takes " + (k_Arity == 1 ? "one" : "two") + " f32 / Simd<f32, N> argument" +
                            (k_Arity == 1 ? "" : "s of one type"),
                        e->m_Span);
        return true;
    }
    for (auto& arg : e->m_Args)
    {
        Expression(arg, k_T);
        if (Aborted())
        {
            return true;
        }
        Dereference(arg);
        if (Aborted())
        {
            return true;
        }
        if (!FastMathOperand(arg->m_Type) || !(arg->m_Type == k_T))
        {
            FailNonthrowing(m_S, "E0102",
                            "fast::" + k_Op + " expects " + DisplayType(k_T) + " (f32 or Simd<f32, N>), found " +
                                DisplayType(arg->m_Type),
                            arg->m_Span);
            return true;
        }
    }
    const Type k_ResultType = k_Op == "sin_cos" ? MakeTuple(m_Program, &m_Unit, {k_T, k_T}, e->m_Span) : k_T;
    if (Aborted())
    {
        return true;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Type = k_ResultType;
    e->m_CastType = k_T;
    e->m_IsPlace = false;
    e->m_Text = "fast." + k_Op;
    return true;
}
// H7.4 (spec 15 SIMD rule 8): `arch::has_feature("name")`, a literal name the target's table
// knows (E0802); lowering folds profile features and reads the detected word otherwise.
void Checker::HasFeatureCall(E& e)
{
    const bool k_WrongCount = e->m_TypeArgs || e->m_Args.size() != 1;
    if (k_WrongCount || e->m_Args[0]->m_Kind != Expr::Kind::Integer || e->m_Args[0]->m_Literal != Expr::Literal::Text)
    {
        FailNonthrowing(m_S, k_WrongCount ? "E0127" : "E0102",
                        "arch::has_feature takes one feature name text literal "
                        "(`arch::has_feature(\"avx2\")`)",
                        e->m_Span);
        return;
    }
    const auto& name = e->m_Args[0]->m_Text;
    if (!KnownTargetFeature(*m_Program.m_Target, name))
    {
        FailNonthrowing(m_S, "E0802",
                        "arch::has_feature: unknown feature '" + name + "' for target " +
                            std::string(m_Program.m_Target->m_Name) + " (names are LLVM's: `avx2`, `fma`, `neon`, ..)",
                        e->m_Args[0]->m_Span);
        return;
    }
    // A name the profile lacks and the runtime cannot detect would fold to false: refuse.
    if (!m_Program.m_Build.TargetFeature(name) && RuntimeFeatureBit(*m_Program.m_Target, name) < 0)
    {
        FailNonthrowing(m_S, "E0802",
                        "arch::has_feature: feature '" + name + "' cannot be detected at run time on " +
                            std::string(m_Program.m_Target->m_Name) +
                            "; note: enable it in the profile's `cpu` / `features` instead",
                        e->m_Args[0]->m_Span);
        return;
    }
    const Type k_Sv = StringViewType(m_Program, m_S, e->m_Span);
    if (Aborted())
    {
        return;
    }
    Expression(e->m_Args[0], k_Sv);
    if (Aborted())
    {
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "arch.has_feature";
    e->m_Type = Type{"bool"};
    e->m_IsPlace = false;
}
// D667: `let r = *p` copies the pointee out with no loan, like `p.read()` (D665): a value
// read of a raw-rooted place whose type holds a borrow is E0102; `&*p` (D662) and writes
// stay places. Generic instances re-check through `raw_value_read`.
void Checker::RawValueCheck(Expr& e)
{
    if (m_PlaceOperands.contains(&e))
    {
        return;
    }
    const Expr* root = &e;
    while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
           !root->m_Args[0]->m_Type.Reference())
    {
        root = root->m_Args[0].Get();
    }
    if (root->m_Kind != Expr::Kind::Dereference || !root->m_Args[0]->m_Type.Pointer())
    {
        return;
    }
    e.m_RawValueRead = true;
    if (StoresBorrow(e.m_Type))
    {
        FailNonthrowing(m_S, "E0102",
                        "`*p` copies `" + DisplayType(e.m_Type) +
                            "` out of raw memory with no lifetime; a pointee holding a borrow "
                            "cannot be read by value; reborrow a field with `&(*p).f` instead",
                        e.m_Span);
        return;
    }
}
// D110: `move local.f..` of a field that needs cleanup -> record its path for lowering's
// per-field drop flags. Whether the move is allowed is the borrow checker's call. In a
// generic fn a field of a parameter type may need cleanup in some instance: record it too
// (instances copy the paths; a flag whose field needs no cleanup there is never read).
void Checker::RecordPartialMove(const Expr& moved)
{
    if (!m_CurrentFunction || moved.m_Kind != Expr::Kind::Member ||
        !(moved.m_Type.NeedsCleanup() || TypeMentionsParameter(moved.m_Type)))
    {
        return;
    }
    std::vector<size_t> path;
    const Expr* at = &moved;
    for (; at->m_Kind == Expr::Kind::Member; at = at->m_Args[0].Get())
    {
        path.push_back(at->m_FieldIndices[0]);
    }
    if (at->m_Kind != Expr::Kind::Name && at->m_Kind != Expr::Kind::Temporary)
    {
        return;
    }
    if (at->m_Symbol < 0 || !at->m_LinkName.Empty())
    {
        return;
    }
    std::reverse(path.begin(), path.end());
    auto& moves = m_CurrentFunction->m_PartialMoves;
    std::pair<int, std::vector<size_t>> entry{at->m_Symbol, std::move(path)};
    const auto k_Place = std::lower_bound(moves.begin(), moves.end(), entry);
    if (k_Place == moves.end() || *k_Place != entry)
    {
        moves.insert(k_Place, std::move(entry));
    }
}
auto Checker::EnumNamed(const std::string& name, Span span, const std::shared_ptr<const TypeArguments>& args)
    -> Enumeration*
{
    Module* target = &m_Module;
    auto member = name;
    if (auto selected = FindModuleMember(m_Program, m_Unit, name))
    {
        target = selected->first;
        member = selected->second;
    }
    else if (name.find('.') != std::string::npos)
    {
        return nullptr;
    }
    if (FindAlias(*target, member))
    {
        // `Alias.variant` qualifies through the alias like any other type use; a generic
        // alias takes the path's args (`OptA<u8>.some`, D477).
        Type written{name};
        written.m_Args = args;
        const auto k_Type = ResolveType(m_Program, m_Unit, written, span);
        if (Aborted())
        {
            return nullptr;
        }
        const auto k_Aliased = m_Program.m_Enumerations->find(k_Type.m_Name);
        return k_Aliased == m_Program.m_Enumerations->end() ? nullptr : k_Aliased->second;
    }
    const auto k_Found = m_Program.m_Enumerations->find(target->m_Name + '.' + member);
    if (k_Found == m_Program.m_Enumerations->end())
    {
        return nullptr;
    }
    if (target != &m_Module && !k_Found->second->m_PublicSymbol)
    {
        RecordStop(m_S, DiagnosticRules::WithSubject(
                            m_S, "E0111", "enum '" + name + "' is private to module " + target->m_Name, span,
                            PrivateDeclaration{target->m_Name, k_Found->second->m_Name, k_Found->second->m_Span}));
        return nullptr;
    }
    RequireVisibleMember(m_Program, m_Unit, *target, member, name, span);
    if (Aborted())
    {
        return nullptr;
    }
    if (k_Found->second->m_Poisoned)
    {
        RecordPoisoned();
        return nullptr;
    }
    return k_Found->second;
}
auto Checker::VariantNamed(const std::string& name, Span span, ExpectedType expected, const Expr* path)
    -> std::optional<std::pair<Enumeration*, size_t>>
{
    const auto k_Dot = name.find_last_of('.');
    if (k_Dot == std::string::npos)
    {
        return {};
    }
    Enumeration* enumeration = nullptr;
    if (k_Dot == 0)
    {
        if (expected && expected->m_Traits && expected->m_Traits->m_Enumeration)
        {
            enumeration = m_Program.m_Enumerations->at(expected->m_Name);
        }
        if (!enumeration)
        {
            FailNonthrowing(m_S, "E0102", "a contextual enum variant requires an expected enum type", span);
            return std::nullopt;
        }
    }
    else
    {
        enumeration =
            EnumNamed(name.substr(0, k_Dot), span, path && path->m_TypeArgsOnType ? path->m_TypeArgs : nullptr);
        if (Aborted())
        {
            return std::nullopt;
        }
    }
    if (!enumeration)
    {
        return {};
    }
    if (!enumeration->m_Generics.empty())
    {
        // R4c c5 (D472): `Opt<u8>.some` names the instance; a bare `Opt.some` takes the
        // expected instance of the template (a let annotation, parameter, match scrutinee).
        if (path && path->m_TypeArgs && path->m_TypeArgsOnType)
        {
            Type written{name.substr(0, k_Dot)};
            written.m_Args = path->m_TypeArgs;
            const auto k_Instance = ResolveType(m_Program, m_Unit, written, span);
            if (Aborted())
            {
                return std::nullopt;
            }
            enumeration = m_Program.m_Enumerations->at(k_Instance.m_Name);
        }
        else if (const auto k_E =
                     expected ? m_Program.m_Enumerations->find(expected->m_Name) : m_Program.m_Enumerations->end();
                 k_E != m_Program.m_Enumerations->end() && k_E->second->m_InstanceOf == enumeration)
        {
            enumeration = k_E->second;
        }
        else
        {
            FailNonthrowing(m_S, "E0102",
                            "generic enum '" + name.substr(0, k_Dot) + "' needs type arguments here: write " +
                                name.substr(0, k_Dot) + "<..>." + name.substr(k_Dot + 1) + " or give an expected type",
                            span);
            return std::nullopt;
        }
    }
    const auto k_Tag = name.substr(k_Dot + 1);
    for (size_t i = 0; i < enumeration->m_Variants.size(); ++i)
    {
        const auto& variant = enumeration->m_Variants[i];
        if (variant.m_Name == k_Tag && variant.m_Inactive)
        {
            // H5.4b (D-H5.11): unresolved in this configuration; say what activates it.
            std::string message = "enum variant '";
            message.append(k_Tag).append("' is inactive in this configuration (needs");
            for (const auto& condition : variant.m_TargetConditions)
            {
                message.append(" ").append(TargetAnnotationText(condition));
            }
            message.append(")");
            FailNonthrowing(m_S, "E0100", message, span);
            return std::nullopt;
        }
        if (variant.m_Name == k_Tag)
        {
            return std::pair{enumeration, i};
        }
    }
    ProbeVariant(m_Program, m_Unit, *enumeration, k_Tag);
    FailNonthrowing(m_S, "E0100", "unknown enum variant '" + k_Tag + "'", span);
    return std::nullopt;
}
auto Checker::VariantField(const Enumeration& enumeration, size_t variant, const std::string& name, Span span)
    -> std::pair<const Field*, size_t>
{
    const auto& fields = enumeration.m_Variants[variant].m_Fields;
    for (size_t i = 0; i < fields.size(); ++i)
    {
        if (fields[i].m_Name == name)
        {
            if (!fields[i].m_PublicSymbol && enumeration.m_ModuleName != m_Module.m_Name)
            {
                FailNonthrowing(m_S, "E0111", "enum payload field '" + name + "' is private", span);
                return {nullptr, 0};
            }
            return {&fields[i], i};
        }
    }
    FailNonthrowing(m_S, "E0100", "unknown enum payload field '" + name + "'", span);
    return {nullptr, 0};
}
auto Checker::ValidateSubpatternValues(const Type& type, std::vector<MatchValuePattern>& values)
    -> std::vector<MatchArm::FieldTest::Range>
{
    if (!type.Integer() && !type.Character())
    {
        FailNonthrowing(m_S, "E0102", "literal and range patterns need an integer or char, found " + DisplayType(type),
                        values.front().m_Span);
        return {};
    }
    std::vector<MatchArm::FieldTest::Range> ranges;
    ranges.reserve(values.size());
    for (auto& pattern : values)
    {
        const auto k_Bound = [&](E& value) -> Wide
        {
            Expression(value, type);
            if (Aborted())
            {
                return Wide{0};
            }
            const Wide k_C = PatternConstant(m_Program, m_S, type, *value);
            if (Aborted())
            {
                return Wide{0};
            }
            return k_C;
        };
        const Wide k_Low = k_Bound(pattern.m_Low);
        if (Aborted())
        {
            return {};
        }
        const Wide k_High = pattern.m_High ? k_Bound(pattern.m_High) : k_Low;
        if (Aborted())
        {
            return {};
        }
        const auto k_Range = SubpatternRange(m_S, pattern, k_Low, k_High);
        if (Aborted())
        {
            return {};
        }
        ranges.push_back(k_Range);
    }
    return ranges;
}

} // namespace Agni
