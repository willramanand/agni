#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CapabilityGraph.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/effects/Capture.hpp"
#include "sema/generics/InstanceBorrows.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SettleInstances.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/ArrayStorage.hpp"
#include "sema/types/Construction.hpp"
#include "sema/types/Resolve.hpp"
#include "sema/types/VoidResult.hpp"
#include "source/Span.hpp"
#include "Target.hpp"

namespace Agni
{

namespace
{
// While an instance's fields resolve, their storage checks wait (ResolveType).
class InstanceNesting
{
    Program& m_Program;

public:
    explicit InstanceNesting(Program& owner) : m_Program(owner)
    {
        ++ActiveInstanceNesting(m_Program);
    }
    InstanceNesting(const InstanceNesting&) = delete;
    auto operator=(const InstanceNesting&) -> InstanceNesting& = delete;
    ~InstanceNesting()
    {
        --ActiveInstanceNesting(m_Program);
    }
};

// D481: instance nesting depth bound (rustc's default recursion limit is 128,
// clang's template instantiation depth 1024); written code nests a handful,
// self-growth reaches it in < 1 s.
constexpr size_t k_GenericInstanceDepthLimit = 256;
// How deep a type nests instances through their args: a concrete instance its
// stored depth, composites their element's, everything else 0.
auto InstanceDepth(const Program& program, const Type& type) -> size_t
{
    size_t depth = 0;
    if (type.m_Element)
    {
        depth = InstanceDepth(program, *type.m_Element);
    }
    if (type.m_Error)
    {
        depth = std::max(depth, InstanceDepth(program, *type.m_Error));
    }
    if (type.m_Params)
    {
        for (const auto& p : *type.m_Params)
        {
            depth = std::max(depth, InstanceDepth(program, p));
        }
    }
    if (type.m_Form == Type::Form::Named)
    {
        if (const auto k_S = program.m_Structures->find(type.m_Name); k_S != program.m_Structures->end())
        {
            depth = std::max(depth, k_S->second->m_InstanceDepth);
        }
        else if (const auto k_E = program.m_Enumerations->find(type.m_Name); k_E != program.m_Enumerations->end())
        {
            depth = std::max(depth, k_E->second->m_InstanceDepth);
        }
    }
    return depth;
}

} // namespace
// The instance of a template for resolved arguments: found by name, else made
// (fields re-resolved from the template's written types with the parameters
// bound). UA: a generic type's instance carries its template's user annotations
// (type, fields, variants), so `@json::Skip` on a `Pair<T>` field holds for
// `Pair<i32>`. The field / variant lists match the template's one to one (made
// from them in order).
void CopyInstanceAnnotations(Structure& instance, const Structure& generic)
{
    instance.m_UserAnnotations = generic.m_UserAnnotations;
    for (size_t i = 0; i < instance.m_Fields.size() && i < generic.m_Fields.size(); ++i)
    {
        instance.m_Fields[i].m_UserAnnotations = generic.m_Fields[i].m_UserAnnotations;
    }
}
void CopyInstanceAnnotations(Enumeration& instance, const Enumeration& generic)
{
    instance.m_Annotations = generic.m_Annotations;
    instance.m_UserAnnotations = generic.m_UserAnnotations;
    for (size_t v = 0; v < instance.m_Variants.size() && v < generic.m_Variants.size(); ++v)
    {
        auto& variant = instance.m_Variants[v];
        const auto& from = generic.m_Variants[v];
        variant.m_UserAnnotations = from.m_UserAnnotations;
        for (size_t i = 0; i < variant.m_Fields.size() && i < from.m_Fields.size(); ++i)
        {
            variant.m_Fields[i].m_UserAnnotations = from.m_Fields[i].m_UserAnnotations;
        }
    }
}

// E0860 (spec 12 Atomics rule 2): why `value` has no lock-free `Atomic<T>` on
// the target, or empty. Checked where the instance is made, so `Atomic<f32>`
// cannot be formed (the unconditional Share / Transfer markers on Atomic<T> are
// sound because only scalars and raw pointers pass).
auto AtomicLockFree(const Program& program, const Type& value) -> std::string
{
    if (value.m_Form == Type::Form::Parameter)
    {
        return {}; // a generic body: each instance is checked where it is made
    }
    const std::string k_Name(value.m_Name.Str());
    const bool k_Flag = value.m_Form == Type::Form::Named && k_Name == "bool";
    const bool k_Wide = value.m_Form == Type::Form::Named && (k_Name == "u128" || k_Name == "i128");
    const std::string k_Target = program.m_Target->m_Name;
    if (k_Wide)
    {
        if (std::string_view(program.m_Target->m_Arch) == "x86_64")
        {
            return std::string(k_Name)
                .append(" atomics on ")
                .append(k_Target)
                .append(" need cx16 (cpu = \"x86-64-v2\"); use a Mutex or two 64-bit "
                        "atomics");
        }
    }
    else if (!value.Pointer() && !value.NullNiche() && !k_Flag && !value.Integer())
    {
        // H4.2c (D889): `T*?` is one pointer word (null niche), so `Atomic<T*?>` is
        // lock-free.
        return std::string("no lock-free atomic for `")
            .append(DisplayDiagnosticType(program, value))
            .append("` on ")
            .append(k_Target)
            .append(": Atomic<T> holds bool, u8-u64, i8-i64, usize, isize or a raw "
                    "pointer");
    }
    return {};
}
auto InstantiateType(Program& program, const Structure* structure, const Enumeration* enumeration,
                     std::vector<Type> args, Unit* use, Span useSpan) -> Type
{
    if (!structure && !enumeration)
    {
        return Type{};
    }
    const EffectCaptureScope k_FxScope(program);
    if (auto effect = k_FxScope.Recorder())
    {
        effect->TypeInstance(structure, enumeration, args);
    }
    const auto& generics = structure ? structure->m_Generics : enumeration->m_Generics;
    bool bounded = false;
    for (const auto& p : generics)
    {
        bounded = bounded || p.m_CopyBound || p.m_PlainBound || p.m_ShareBound || p.m_TransferBound ||
                  p.m_ReloadSafeBound || p.m_RecordBound || p.m_EnumBound || p.m_NoDropBound || p.m_OwnedBound ||
                  p.m_FnSignature.HasValue() || !p.m_Interfaces.empty();
    }
    bool deferBounds = false;
    if (use && !program.m_Navigating)
    {
        bool concrete = true;
        bool anyConcrete = false;
        for (const auto& a : args)
        {
            const bool k_Param = TypeMentionsParameter(a);
            concrete = concrete && !k_Param;
            anyConcrete = anyConcrete || !k_Param;
        }
        if (bounded && (!concrete || program.m_InstanceBoundsReady))
        {
            CheckInstanceBounds(program, generics, args, (structure ? structure->m_Name : enumeration->m_Name), *use,
                                useSpan);
            if (HasThreadBail())
            {
                return Type{};
            }
        }
        deferBounds = bounded && anyConcrete && !program.m_InstanceBoundsReady;
    }
    // H4.2: `Atomic<T>` with a T that has no lock-free atomic is E0860 where it
    // is formed.
    if (use && !program.m_Navigating && program.IsLangItem(LangItem::Atomic, structure) && args.size() == 1)
    {
        if (const auto k_Why = AtomicLockFree(program, args[0]); !k_Why.empty())
        {
            if (Source* errSrc = ActiveUnitSource(*use))
            {
                RecordThreadStop(*errSrc, "E0860", k_Why, useSpan);
            }
            return Type{};
        }
    }
    std::string name = (structure ? structure->m_Type.m_Name : enumeration->m_Type.m_Name).Str() + "<";
    bool parametric = false;
    for (size_t i = 0; i < args.size(); ++i)
    {
        parametric = parametric || TypeMentionsParameter(args[i]);
        if (i)
        {
            name += ", ";
        }
        name += args[i].m_Name.Str();
        if (parametric && args[i].m_Form != Type::Form::Named)
        {
            AppendParameterKey(name, args[i], structure ? structure->m_ModuleName : enumeration->m_ModuleName);
        }
    }
    name += '>';
    if (deferBounds)
    {
        if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
        {
            DeferNonInstanceTask();
            return Type{};
        }
        program.m_InstanceBoundChecks.emplace_back(name, use, useSpan);
    }
    // A root recheck reusing a parametric instance another unit made reads that
    // unit's parameter leaves where a full check may have made it anew from the
    // root's: check in full instead.
    const Unit* rootForUse = program.m_Units.empty() ? nullptr : program.m_Units[0].get();
    const Unit* curCheckingUnit = ActiveCheckingUnit(program);
    const bool k_NonRootContext = curCheckingUnit != nullptr && curCheckingUnit != rootForUse;
    const auto k_SameParamTraits = [](auto&& self, const Type& a, const Type& b) -> bool
    {
        if (a.m_Form != b.m_Form)
        {
            return false;
        }
        const bool k_CheckTraits = a.m_Form == Type::Form::Parameter || (a.m_Traits && a.m_Traits->m_Parametric) ||
                                   (b.m_Traits && b.m_Traits->m_Parametric);
        if (k_CheckTraits)
        {
            const bool k_Ta = a.m_Traits != nullptr;
            const bool k_Tb = b.m_Traits != nullptr;
            if (k_Ta != k_Tb)
            {
                return false;
            }
            if (k_Ta &&
                (a.m_Traits->m_Copyable != b.m_Traits->m_Copyable || a.m_Traits->m_Borrows != b.m_Traits->m_Borrows ||
                 a.m_Traits->m_Linear != b.m_Traits->m_Linear || a.m_Traits->m_LinearRoot != b.m_Traits->m_LinearRoot ||
                 a.m_Traits->m_Share != b.m_Traits->m_Share || a.m_Traits->m_Transfer != b.m_Traits->m_Transfer ||
                 a.m_Traits->m_ReloadSafe != b.m_Traits->m_ReloadSafe || a.m_Traits->m_Plain != b.m_Traits->m_Plain))
            {
                return false;
            }
        }
        if (static_cast<bool>(a.m_Element) != static_cast<bool>(b.m_Element))
        {
            return false;
        }
        if (a.m_Element && !self(self, *a.m_Element, *b.m_Element))
        {
            return false;
        }
        if (static_cast<bool>(a.m_Error) != static_cast<bool>(b.m_Error))
        {
            return false;
        }
        if (a.m_Error && !self(self, *a.m_Error, *b.m_Error))
        {
            return false;
        }
        if (static_cast<bool>(a.m_Params) != static_cast<bool>(b.m_Params))
        {
            return false;
        }
        if (a.m_Params)
        {
            if (a.m_Params->size() != b.m_Params->size())
            {
                return false;
            }
            for (size_t j = 0; j < a.m_Params->size(); ++j)
            {
                if (!self(self, (*a.m_Params)[j], (*b.m_Params)[j]))
                {
                    return false;
                }
            }
        }
        return true;
    };
    const auto k_ReusedStruct = [&](Structure& instance)
    {
        if (auto* ctx = g_ActiveBodyCtx)
        {
            if (k_NonRootContext)
            {
                ctx->m_TouchedNonRootStructs.push_back(&instance);
            }
            if (program.m_RootRechecking && !instance.m_RootMade && instance.m_Type.m_Traits &&
                instance.m_Type.m_Traits->m_Parametric)
            {
                ctx->m_ReclaimFailed = true;
            }
            if (program.m_HasSnapshotHydrated && !program.m_RootRechecking && !instance.m_RootMade &&
                instance.m_Type.m_Traits && instance.m_Type.m_Traits->m_Parametric && curCheckingUnit &&
                !curCheckingUnit->m_SnapshotHydrated && instance.m_InstanceArgs.size() == args.size())
            {
                for (size_t i = 0; i < args.size(); ++i)
                {
                    if (!k_SameParamTraits(k_SameParamTraits, instance.m_InstanceArgs[i], args[i]))
                    {
                        ctx->m_SnapshotReclaimFailed = true;
                        break;
                    }
                }
            }
            return;
        }
        if (k_NonRootContext)
        {
            instance.m_NonRootUsed = true;
        }
        if (program.m_RootRechecking && !instance.m_RootMade && instance.m_Type.m_Traits &&
            instance.m_Type.m_Traits->m_Parametric)
        {
            program.m_ReclaimFailed = true;
        }
        if (program.m_HasSnapshotHydrated && !program.m_RootRechecking && !instance.m_RootMade &&
            instance.m_Type.m_Traits && instance.m_Type.m_Traits->m_Parametric && curCheckingUnit &&
            !curCheckingUnit->m_SnapshotHydrated && instance.m_InstanceArgs.size() == args.size())
        {
            for (size_t i = 0; i < args.size(); ++i)
            {
                if (!k_SameParamTraits(k_SameParamTraits, instance.m_InstanceArgs[i], args[i]))
                {
                    program.m_SnapshotReclaimFailed = true;
                    break;
                }
            }
        }
    };
    const auto k_ReusedEnum = [&](Enumeration& instance)
    {
        if (auto* ctx = g_ActiveBodyCtx)
        {
            if (k_NonRootContext)
            {
                ctx->m_TouchedNonRootEnums.push_back(&instance);
            }
            if (program.m_RootRechecking && !instance.m_RootMade && instance.m_Type.m_Traits &&
                instance.m_Type.m_Traits->m_Parametric)
            {
                ctx->m_ReclaimFailed = true;
            }
            if (program.m_HasSnapshotHydrated && !program.m_RootRechecking && !instance.m_RootMade &&
                instance.m_Type.m_Traits && instance.m_Type.m_Traits->m_Parametric && curCheckingUnit &&
                !curCheckingUnit->m_SnapshotHydrated && instance.m_InstanceArgs.size() == args.size())
            {
                for (size_t i = 0; i < args.size(); ++i)
                {
                    if (!k_SameParamTraits(k_SameParamTraits, instance.m_InstanceArgs[i], args[i]))
                    {
                        ctx->m_SnapshotReclaimFailed = true;
                        break;
                    }
                }
            }
            return;
        }
        if (k_NonRootContext)
        {
            instance.m_NonRootUsed = true;
        }
        if (program.m_RootRechecking && !instance.m_RootMade && instance.m_Type.m_Traits &&
            instance.m_Type.m_Traits->m_Parametric)
        {
            program.m_ReclaimFailed = true;
        }
        if (program.m_HasSnapshotHydrated && !program.m_RootRechecking && !instance.m_RootMade &&
            instance.m_Type.m_Traits && instance.m_Type.m_Traits->m_Parametric && curCheckingUnit &&
            !curCheckingUnit->m_SnapshotHydrated && instance.m_InstanceArgs.size() == args.size())
        {
            for (size_t i = 0; i < args.size(); ++i)
            {
                if (!k_SameParamTraits(k_SameParamTraits, instance.m_InstanceArgs[i], args[i]))
                {
                    program.m_SnapshotReclaimFailed = true;
                    break;
                }
            }
        }
    };
    if (const auto k_S = program.m_Structures->find(name); k_S != program.m_Structures->end())
    {
        if (k_S->second->m_Poisoned && !program.m_Navigating)
        {
            RecordThreadPoisoned();
            return Type{};
        }
        k_ReusedStruct(*k_S->second);
        return k_S->second->m_Type;
    }
    if (const auto k_E = program.m_Enumerations->find(name); k_E != program.m_Enumerations->end())
    {
        if (k_E->second->m_Poisoned && !program.m_Navigating)
        {
            RecordThreadPoisoned();
            return Type{};
        }
        k_ReusedEnum(*k_E->second);
        return k_E->second->m_Type;
    }
    // Navigation reads checker state only (like an unresolved alias): making an
    // instance here would pay layout work and add program state outside checking.
    // Every instance a source spells was made by checking, so a lookup that
    // misses has nothing to describe.
    if (program.m_Navigating)
    {
        RecordThreadPoisoned();
        return Type{};
    }
    if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
    {
        if (!parametric && (!structure || (!structure->m_Closure && !structure->m_AsyncFn)))
        {
            DeferredInstanceRequest req;
            req.m_Kind = structure ? DeferredInstanceRequest::Kind::StructureInstance
                                   : DeferredInstanceRequest::Kind::EnumerationInstance;
            req.m_CanonicalKey = std::move(name);
            req.m_TemplateName = (structure ? structure->m_Type.m_Name : enumeration->m_Type.m_Name).Str();
            req.m_Args = std::move(args);
            req.m_UseSpan = useSpan;
            DeferInstanceTask(std::move(req));
            return Type{};
        }
        DeferNonInstanceTask();
        return Type{};
    }
    // Polymorphic recursion (`struct S<T> { next: own S<Pair<T, T>>?; }`) makes
    // each instance from a bigger one, and the names of the interned composites
    // do not count it: the instance names spend the same per-source-byte budget,
    // so the growth ends in E0002 (a linear growth ends at the type nesting
    // limit).
    program.m_InstanceNameBytes += name.size();
    if (program.m_InstanceNameBytes > program.m_TypeNameBudget)
    {
        const auto& unit = use ? *use : *(structure ? structure->m_GenericUnit : enumeration->m_GenericUnit);
        RecordThreadStop(*unit.m_Source, "E0002",
                         "generic instance names exceed " + std::to_string(Program::k_TypeNameBytesPerSourceByte) +
                             " bytes per source byte (at least 64 MiB); a generic type that "
                             "instantiates itself with ever larger arguments never ends",
                         use ? useSpan : (structure ? structure->m_Span : enumeration->m_Span));
        return Type{};
    }
    // D481: instance args nest through other instances
    // (`Holder<Tag<Holder<..>>>`), which the type nesting limit does not see (an
    // instance is one Named node) and rounds that make instances afresh
    // (destructor rooting) never deepen a request chain: count the nesting per
    // instance so self-growing instantiation stops here, long before the name
    // budget.
    size_t depth = 0;
    for (const auto& a : args)
    {
        depth = std::max(depth, InstanceDepth(program, a));
    }
    ++depth;
    if (depth > k_GenericInstanceDepthLimit)
    {
        const auto& unit = use ? *use : *(structure ? structure->m_GenericUnit : enumeration->m_GenericUnit);
        RecordThreadStop(*unit.m_Source, "E0002",
                         "generic instance of '" + (structure ? structure->m_Name : enumeration->m_Name) +
                             "' nests more than " + std::to_string(k_GenericInstanceDepthLimit) +
                             " levels of generic type arguments; a generic type or fn that "
                             "instantiates "
                             "itself with ever larger arguments never ends",
                         use ? useSpan : (structure ? structure->m_Span : enumeration->m_Span));
        return Type{};
    }
    // A root recheck keeps only instances made for other units
    // (forget_root_checking): the unit a phase visits decides (a root use through
    // a lib alias resolves in lib's unit).
    const Unit* root = program.m_Units.empty() ? nullptr : program.m_Units[0].get();
    // D1101: a request with no use site (a generic body's own spelling,
    // `Uninit<Self<T>>`) is the visited unit's; only with neither known is it the
    // root's.
    const bool k_RootMade = use == root || !program.m_CheckingUnit || program.m_CheckingUnit == root;
    std::vector<GenericParam> bound = generics;
    for (size_t i = 0; i < bound.size(); ++i)
    {
        bound[i].m_Type = args[i];
    }
    // Fields resolve with the parameters bound. After traits_final (an instance
    // made in a body) the initial field fold is provisional until the outermost
    // instance has all its fields: instances reach each other (`next: own
    // L<T>?`), so a layout needs the whole group resolved, and a failure poisons
    // the group (D201) instead of leaving a half-made instance for the next use
    // to find.
    const auto k_Build = [&](bool& poisoned, auto&& resolveFields, auto&& settle)
    {
        struct Guard
        {
            Program& m_Program;
            bool& m_Poisoned;
            bool m_Active = true;
            ~Guard()
            {
                if (!m_Active)
                {
                    return;
                }
                m_Poisoned = true;
                if (ActiveInstanceNesting(m_Program) == 0)
                {
                    DiscardPendingInstances(m_Program);
                }
            }
        } guard{program, poisoned};
        {
            const InstanceNesting k_Nesting(program);
            const TypeParameters k_Scope(program, bound);
            resolveFields();
        }
        if (HasThreadBail())
        {
            return;
        }
        if (program.m_TraitsFinal)
        {
            settle();
            ActiveUnsettledInstances(program).push_back(name);
            if (ActiveInstanceNesting(program) == 0)
            {
                SettlePendingInstances(program);
                if (HasThreadBail())
                {
                    return;
                }
            }
        }
        guard.m_Active = false;
    };
    if (structure)
    {
        auto made = std::make_unique<Structure>();
        auto& instance = *made;
        instance.m_Name = structure->m_Name;
        instance.m_ModuleName = structure->m_ModuleName;
        instance.m_Span = structure->m_Span;
        instance.m_PublicSymbol = structure->m_PublicSymbol;
        instance.m_Annotations = structure->m_Annotations; // H3.1b: an instance keeps its layout
        instance.m_Type = Type{name};
        instance.m_Type.m_Traits = std::make_shared<TypeTraits>();
        instance.m_Type.m_Traits->m_Parametric = parametric;
        instance.m_Type.m_Traits->m_NeverDrops = program.IsLangItem(LangItem::Uninit, structure);
        instance.m_Type.m_Traits->m_InteriorRoot = program.IsLangItem(LangItem::InteriorMut, structure);
        instance.m_Type.m_Traits->m_Destructor = structure->m_Destructor != nullptr;
        const bool k_KeepTemplateRef = structure->m_Closure || structure->m_AsyncFn || parametric ||
                                       (structure->m_RefStruct && !TemplateStoresRefParam(*structure));
        instance.m_Type.m_Traits->m_Borrows = k_KeepTemplateRef && structure->m_RefStruct;
        instance.m_RefStruct = k_KeepTemplateRef && structure->m_RefStruct;
        instance.m_Closure = structure->m_Closure;
        instance.m_ClosureMutable = structure->m_ClosureMutable;
        instance.m_ClosureOnce = structure->m_ClosureOnce;
        instance.m_InstanceOf = structure;
        instance.m_InstanceArgs = std::move(args);
        instance.m_InstanceDepth = depth;
        instance.m_RootMade = k_RootMade;
        instance.m_NonRootUsed = !k_RootMade;
        (*program.m_Structures)[name] = &instance;
        program.m_StructureInstances.push_back(std::move(made));
        k_Build(
            instance.m_Poisoned,
            [&]
            {
                const DeprecatedSuppressGuard k_DepGuard(true);
                if (structure->m_Closure || structure->m_AsyncFn)
                {
                    // d3 slice 7 (D755): a generic closure env has resolved field types
                    // (no written syntax): substitute the template's parameters. R9 s5:
                    // so has a generic async fn's operation (all its parameter types).
                    const auto& boundArgs = instance.m_InstanceArgs;
                    std::function<Type(const Type&)> map = [&](const Type& t) -> Type
                    {
                        if (HasThreadBail())
                        {
                            return t;
                        }
                        if (t.m_Form == Type::Form::Parameter)
                        {
                            for (size_t i = 0; i < generics.size(); ++i)
                            {
                                if (generics[i].m_Name == t.m_Name.Str())
                                {
                                    return boundArgs[i];
                                }
                            }
                            return t;
                        }
                        if (!TypeMentionsParameter(t))
                        {
                            return t;
                        }
                        if (t.m_Form == Type::Form::Named)
                        {
                            auto mapped = SubstituteInstanceType(program, t, map);
                            if (HasThreadBail())
                            {
                                return t;
                            }
                            return mapped;
                        }
                        if (t.SignatureLeaf())
                        { // H9.3d: a fn-type field keeps its
                          // params
                            auto mapped = t.MapSignature(map);
                            if (HasThreadBail())
                            {
                                return t;
                            }
                            return mapped;
                        }
                        auto element = map(*t.m_Element);
                        if (HasThreadBail())
                        {
                            return t;
                        }
                        if (t.m_Form == Type::Form::Result)
                        {
                            auto err = map(*t.m_Error);
                            if (HasThreadBail())
                            {
                                return t;
                            }
                            return Type::Result(std::move(element), std::move(err));
                        }
                        if (t.m_Form == Type::Form::Array)
                        {
                            return RebuildArrayType(std::move(element), t);
                        }
                        return Type::Compose(t.m_Form, std::move(element));
                    };
                    for (const auto& field : structure->m_Fields)
                    {
                        auto mapped = map(field.m_Type);
                        if (HasThreadBail())
                        {
                            return;
                        }
                        instance.m_Fields.push_back({field.m_Name, std::move(mapped), field.m_Span,
                                                     field.m_PublicSymbol, field.m_PackageOnly, field.m_Doc,
                                                     field.m_Annotations});
                        instance.m_Fields.back().m_HasDefault = field.m_HasDefault;
                    }
                    return;
                }
                const UninitLinearArrayScope k_UninitScope(instance.m_Type.m_Traits->m_NeverDrops);
                for (size_t i = 0; i < structure->m_Fields.size(); ++i)
                {
                    const auto& field = structure->m_Fields[i];
                    auto resolved =
                        ResolveType(program, *structure->m_GenericUnit, structure->m_WrittenFields.at(i), field.m_Span);
                    if (HasThreadBail())
                    {
                        return;
                    }
                    // Match the declaration check after substitution. A generic result
                    // may be void, but storing it in an ordinary struct field would
                    // emit a store with no operand. Enum payloads such as Poll<void>
                    // are separate.
                    if (resolved.m_Name == "void")
                    {
                        VoidResultUse::Fail(program, *structure->m_GenericUnit->m_Source, field.m_Span,
                                            ValueRequirement::Kind::Field);
                        return;
                    }
                    instance.m_Fields.push_back({field.m_Name, std::move(resolved), field.m_Span, field.m_PublicSymbol,
                                                 field.m_PackageOnly, field.m_Doc, field.m_Annotations});
                    instance.m_Fields.back().m_HasDefault = field.m_HasDefault;
                }
                ComputeInstanceBorrows(instance);
            },
            [&]
            {
                instance.m_Linear = structure->m_Linear;
                SettleInstanceTraits(instance, false, program.m_StrictCapabilityPromises);
            });
        if (HasThreadBail())
        {
            return Type{};
        }
        CopyInstanceAnnotations(instance, *structure);
        return instance.m_Type;
    }
    auto made = std::make_unique<Enumeration>();
    auto& instance = *made;
    instance.m_Name = enumeration->m_Name;
    instance.m_ModuleName = enumeration->m_ModuleName;
    instance.m_Span = enumeration->m_Span;
    instance.m_PublicSymbol = enumeration->m_PublicSymbol;
    instance.m_Type = Type{name};
    instance.m_Type.m_Traits = std::make_shared<TypeTraits>();
    instance.m_Type.m_Traits->m_Enumeration = true;
    instance.m_Type.m_Traits->m_Parametric = parametric;
    instance.m_Type.m_Traits->m_Destructor = enumeration->m_Destructor != nullptr;
    const bool k_KeepTemplateRef = enumeration->m_RefEnum && (parametric || !TemplateStoresRefParam(*enumeration));
    instance.m_Type.m_Traits->m_Borrows = k_KeepTemplateRef;
    instance.m_RefEnum = k_KeepTemplateRef;
    instance.m_Linear = enumeration->m_Linear;
    instance.m_InstanceOf = enumeration;
    instance.m_InstanceArgs = std::move(args);
    instance.m_InstanceDepth = depth;
    instance.m_RootMade = k_RootMade;
    instance.m_NonRootUsed = !k_RootMade;
    (*program.m_Enumerations)[name] = &instance;
    program.m_EnumerationInstances.push_back(std::move(made));
    k_Build(
        instance.m_Poisoned,
        [&]
        {
            const DeprecatedSuppressGuard k_DepGuard(true);
            for (size_t v = 0; v < enumeration->m_Variants.size(); ++v)
            {
                const auto& variant = enumeration->m_Variants[v];
                Variant copy{variant.m_Name,    variant.m_Span,  {},
                             variant.m_Doc,     variant.m_Wraps, variant.m_TargetConditions,
                             variant.m_Inactive};
                for (size_t i = 0; i < variant.m_Fields.size(); ++i)
                {
                    const auto& field = variant.m_Fields[i];
                    auto resolved = ResolveType(program, *enumeration->m_GenericUnit,
                                                enumeration->m_WrittenFields.at(v).at(i), field.m_Span);
                    if (HasThreadBail())
                    {
                        return;
                    }
                    copy.m_Fields.push_back({field.m_Name, std::move(resolved), field.m_Span, field.m_PublicSymbol,
                                             field.m_PackageOnly, field.m_Doc});
                }
                instance.m_Variants.push_back(std::move(copy));
            }
            ComputeInstanceBorrows(instance);
        },
        [&]
        {
            SettleInstanceTraits(instance, program.m_StrictCapabilityPromises);
        });
    if (HasThreadBail())
    {
        return Type{};
    }
    CopyInstanceAnnotations(instance, *enumeration);
    return instance.m_Type;
}

// L2.1 (D633): canonical structural anonymous tuple `(A, B, ...)`. Made on
// demand wherever a tuple type or literal is checked; identity is its element
// types (`name = "(A, B, ...)"`).
auto MakeTuple(Program& program, Unit* use, std::vector<Type> elements, Span span) -> Type
{
    const EffectCaptureScope k_FxScope(program);
    if (auto effect = k_FxScope.Recorder())
    {
        effect->Tuple(elements);
    }
    std::string name = "(";
    for (size_t i = 0; i < elements.size(); ++i)
    {
        if (i != 0)
        {
            name += ", ";
        }
        name += elements[i].m_Name.Str();
        AppendParameterKey(name, elements[i]);
    }
    name += ')';
    if (const auto k_Existing = program.m_Structures->find(name); k_Existing != program.m_Structures->end())
    {
        if (k_Existing->second->m_Poisoned && !program.m_Navigating)
        {
            RecordThreadPoisoned();
            return Type{};
        }
        const Unit* rootForUse = program.m_Units.empty() ? nullptr : program.m_Units[0].get();
        const Unit* curCheckingUnit = ActiveCheckingUnit(program);
        if (auto* ctx = g_ActiveBodyCtx)
        {
            if (curCheckingUnit != nullptr && curCheckingUnit != rootForUse)
            {
                ctx->m_TouchedNonRootStructs.push_back(k_Existing->second);
            }
            if (program.m_RootRechecking && !k_Existing->second->m_RootMade && k_Existing->second->m_Type.m_Traits &&
                k_Existing->second->m_Type.m_Traits->m_Parametric)
            {
                ctx->m_ReclaimFailed = true;
            }
            return k_Existing->second->m_Type;
        }
        if (curCheckingUnit != nullptr && curCheckingUnit != rootForUse)
        {
            k_Existing->second->m_NonRootUsed = true;
        }
        if (program.m_RootRechecking && !k_Existing->second->m_RootMade && k_Existing->second->m_Type.m_Traits &&
            k_Existing->second->m_Type.m_Traits->m_Parametric)
        {
            program.m_ReclaimFailed = true;
        }
        return k_Existing->second->m_Type;
    }
    if (program.m_Navigating)
    {
        RecordThreadPoisoned();
        return Type{};
    }
    const bool k_Parametric = std::ranges::any_of(elements, TypeMentionsParameter);
    if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
    {
        if (!k_Parametric)
        {
            DeferredInstanceRequest req;
            req.m_Kind = DeferredInstanceRequest::Kind::Tuple;
            req.m_CanonicalKey = std::move(name);
            req.m_Args = std::move(elements);
            req.m_UseSpan = span;
            DeferInstanceTask(std::move(req));
            return Type{};
        }
        DeferNonInstanceTask();
        return Type{};
    }
    Unit* owner = use ? use : (program.m_Units.empty() ? nullptr : program.m_Units[0].get());
    program.m_InstanceNameBytes += name.size();
    if (program.m_InstanceNameBytes > program.m_TypeNameBudget && owner)
    {
        RecordThreadStop(*owner->m_Source, "E0002",
                         "tuple type names exceed " + std::to_string(Program::k_TypeNameBytesPerSourceByte) +
                             " bytes per source byte (at least 64 MiB)",
                         span);
        return Type{};
    }
    size_t depth = 0;
    for (const auto& elem : elements)
    {
        depth = std::max(depth, InstanceDepth(program, elem));
    }
    ++depth;
    if (depth > k_GenericInstanceDepthLimit && owner)
    {
        RecordThreadStop(*owner->m_Source, "E0002",
                         "tuple type nests more than " + std::to_string(k_GenericInstanceDepthLimit) +
                             " levels of generic type arguments",
                         span);
        return Type{};
    }
    const Unit* root = program.m_Units.empty() ? nullptr : program.m_Units[0].get();
    const bool k_RootMade = !use || use == root || !program.m_CheckingUnit || program.m_CheckingUnit == root;
    const bool k_Borrows = std::ranges::any_of(elements,
                                               [](const Type& e)
                                               {
                                                   return e.ContainsBorrow();
                                               });
    auto made = std::make_unique<Structure>();
    auto& instance = *made;
    instance.m_Tuple = true;
    instance.m_Name = name;
    instance.m_Span = span;
    instance.m_PublicSymbol = true;
    instance.m_GenericUnit = owner;
    instance.m_RefStruct = k_Borrows;
    instance.m_InstanceArgs = elements;
    instance.m_InstanceDepth = depth;
    instance.m_RootMade = k_RootMade;
    instance.m_NonRootUsed = !k_RootMade;
    instance.m_Fields.reserve(elements.size());
    for (size_t i = 0; i < elements.size(); ++i)
    {
        instance.m_Fields.push_back(Field{std::to_string(i), elements[i], span, true});
    }
    instance.m_Type = Type{name};
    instance.m_Type.m_Params = std::make_shared<const std::vector<Type>>(std::move(elements));
    instance.m_Type.m_Traits = std::make_shared<TypeTraits>();
    instance.m_Type.m_Traits->m_Parametric = k_Parametric;
    instance.m_Type.m_Traits->m_Borrows = k_Borrows;
    SettleFields(instance);
    (*program.m_Structures)[name] = &instance;
    program.m_TupleStructures.push_back(std::move(made));
    if (program.m_TraitsFinal)
    {
        program.m_UnsettledInstances.push_back(name);
        if (program.m_InstanceNesting == 0)
        {
            SettlePendingInstances(program);
            if (HasThreadBail())
            {
                return Type{};
            }
        }
    }
    return instance.m_Type;
}

} // namespace Agni
