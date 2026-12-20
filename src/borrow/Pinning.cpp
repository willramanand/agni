#include "borrow/Pinning.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/PinningInternal.hpp"
#include "diagnostic_rules.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::Pinning
{
namespace Detail
{

auto FindIfaceRequirement(const Interface* iface, std::string_view name) -> const Function*
{
    if (!iface)
    {
        return nullptr;
    }
    for (const auto& req : iface->m_Requirements)
    {
        if (req.m_Name == name)
        {
            return &req;
        }
    }
    return nullptr;
}

auto BuildFnLookup(const Program& program) -> FnLookup
{
    FnLookup out;
    out.m_OpIface = program.LangInterface(LangItem::Operation);
    for (const auto& [k_Key, k_Val] : program.m_ConformanceMethods)
    {
        if (!k_Val.first)
        {
            continue;
        }
        const Interface* iface = std::get<0>(k_Key);
        const std::string& reqName = std::get<3>(k_Key);
        if (out.m_OpIface && iface == out.m_OpIface && reqName == "poll")
        {
            out.m_OpPollFns.insert(k_Val.first);
        }
        if (const Function* req = FindIfaceRequirement(iface, reqName))
        {
            auto& reqs = out.m_ConformanceImplToReq[k_Val.first];
            if (std::ranges::find(reqs, req) == reqs.end())
            {
                reqs.push_back(req);
            }
        }
    }
    for (const auto& u : program.m_Units)
    {
        if (!u)
        {
            continue;
        }
        for (const auto& f : u->m_Module.m_Functions)
        {
            if (!f.m_LinkName.empty())
            {
                out.m_ByLink.try_emplace(f.m_LinkName, &f);
            }
            if (!f.m_Name.empty())
            {
                out.m_ByName.try_emplace(f.m_Name, &f);
            }
        }
        for (const auto& fp : u->m_Module.m_SynthesizedMethods)
        {
            if (!fp)
            {
                continue;
            }
            if (!fp->m_LinkName.empty())
            {
                out.m_ByLink.try_emplace(fp->m_LinkName, fp.get());
            }
        }
    }
    for (const auto& fp : program.m_AsyncPolls)
    {
        if (!fp)
        {
            continue;
        }
        if (!fp->m_LinkName.empty())
        {
            out.m_ByLink.try_emplace(fp->m_LinkName, fp.get());
        }
        if (fp->m_AsyncBody)
        {
            out.m_OpPollFns.insert(fp.get());
        }
    }
    for (const auto& [k_Iface, k_Target] : program.m_Conformances)
    {
        if (k_Iface && (k_Iface->m_Name == "Copy" || k_Iface->m_Name == "Plain"))
        {
            out.m_CopyOrPlainNominals.insert(k_Target);
        }
    }
    return out;
}

auto IsOperationPollFn(const Program& program, const FnLookup& lookup, const Function* f) -> bool
{
    if (!f || !f->m_Receiver || f->m_Parameters.empty() ||
        f->m_Parameters[0].m_Type.m_Form != Type::Form::MutableReference)
    {
        return false;
    }
    if (f->m_ConformanceQualifier && lookup.m_OpIface && f->m_ConformanceQualifier->m_Name == "Operation")
    {
        return f->m_Name.ends_with(".poll");
    }
    if (lookup.m_OpPollFns.contains(f))
    {
        return true;
    }
    if (!lookup.m_OpIface)
    {
        return false;
    }
    const bool k_NameIsPoll =
        f->m_Name == "poll" || f->m_Name.ends_with(".poll") || f->m_Name.ends_with(".Operation.poll");
    if (!k_NameIsPoll)
    {
        return false;
    }
    const Type* recvElem = f->m_Parameters[0].m_Type.m_Element.get();
    if (!recvElem)
    {
        return false;
    }
    const std::string k_Rname = recvElem->m_Name.Str();
    if (program.m_Conformances.contains({lookup.m_OpIface, k_Rname}) ||
        program.m_ConformanceConditions.contains({lookup.m_OpIface, k_Rname}))
    {
        return true;
    }
    const auto k_Lt = k_Rname.find('<');
    if (k_Lt != std::string::npos)
    {
        const std::string k_Base = k_Rname.substr(0, k_Lt);
        return program.m_Conformances.contains({lookup.m_OpIface, k_Base}) ||
               program.m_ConformanceConditions.contains({lookup.m_OpIface, k_Base});
    }
    return false;
}

auto IsPinParameter(const Program& program, const FnLookup& lookup, const PinParamOverride* overrides,
                    const Function* callee, size_t idx, const Expr* callExpr) -> bool
{
    if (callee && idx < callee->m_Parameters.size() && callee->m_Parameters[idx].m_Pinning)
    {
        return true;
    }
    if (callee)
    {
        if (const auto k_It = lookup.m_ConformanceImplToReq.find(callee); k_It != lookup.m_ConformanceImplToReq.end())
        {
            for (const Function* req : k_It->second)
            {
                if (req && idx < req->m_Parameters.size() && req->m_Parameters[idx].m_Pinning)
                {
                    return true;
                }
            }
        }
    }
    if (overrides && callee)
    {
        if (!callee->m_LinkName.empty())
        {
            if (const auto k_It = overrides->m_PinParams.find(callee->m_LinkName);
                k_It != overrides->m_PinParams.end() && std::ranges::find(k_It->second, idx) != k_It->second.end())
            {
                return true;
            }
        }
        if (const auto k_It = overrides->m_PinParams.find(callee->m_Name);
            k_It != overrides->m_PinParams.end() && std::ranges::find(k_It->second, idx) != k_It->second.end())
        {
            return true;
        }
    }
    if (callExpr && !callExpr->m_Text.empty())
    {
        const Interface* iface = callExpr->m_BoundInterface ? callExpr->m_BoundInterface : callExpr->m_DynInterface;
        if (iface)
        {
            if (const Function* req = FindIfaceRequirement(iface, callExpr->m_Text);
                req && idx < req->m_Parameters.size() && req->m_Parameters[idx].m_Pinning)
            {
                return true;
            }
        }
        if (idx == 0 && lookup.m_OpIface && iface == lookup.m_OpIface && callExpr->m_Text == "poll")
        {
            return true;
        }
    }
    if (idx == 0 && IsOperationPollFn(program, lookup, callee))
    {
        return true;
    }
    return false;
}

} // namespace Detail

auto ComputeFixedTypes(const Program& program) -> FixedIndex
{
    FixedIndex index;
    std::vector<const Structure*> allStructs;
    std::vector<const Enumeration*> allEnums;

    const auto k_NoteStruct = [&](const Structure* st)
    {
        if (!st)
        {
            return;
        }
        allStructs.push_back(st);
        const Function* asyncSrc =
            st->m_AsyncFn ? st->m_AsyncFn : (st->m_InstanceOf ? st->m_InstanceOf->m_AsyncFn : nullptr);
        if (asyncSrc || Detail::HasTaskFixedAnn(st->m_Annotations) ||
            (st->m_InstanceOf && Detail::HasTaskFixedAnn(st->m_InstanceOf->m_Annotations)))
        {
            index.m_FixedStructs.insert(st);
        }
    };
    const auto k_NoteEnum = [&](const Enumeration* en)
    {
        if (!en)
        {
            return;
        }
        allEnums.push_back(en);
        if (Detail::HasTaskFixedAnn(en->m_Annotations) ||
            (en->m_InstanceOf && Detail::HasTaskFixedAnn(en->m_InstanceOf->m_Annotations)))
        {
            index.m_FixedEnums.insert(en);
        }
    };

    for (const auto& u : program.m_Units)
    {
        if (!u)
        {
            continue;
        }
        for (const auto& s : u->m_Module.m_Structures)
        {
            k_NoteStruct(&s);
        }
        for (const auto& e : u->m_Module.m_Enumerations)
        {
            k_NoteEnum(&e);
        }
    }
    for (const auto& s : program.m_StructureInstances)
    {
        k_NoteStruct(s.get());
    }
    for (const auto& s : program.m_TupleStructures)
    {
        k_NoteStruct(s.get());
    }
    for (const auto& s : program.m_ClosureEnvironments)
    {
        k_NoteStruct(s.get());
    }
    for (const auto& e : program.m_EnumerationInstances)
    {
        k_NoteEnum(e.get());
    }
    for (const auto& e : program.m_ResultShapes)
    {
        k_NoteEnum(e.get());
    }

    bool changed = true;
    while (changed)
    {
        changed = false;
        for (const Structure* st : allStructs)
        {
            if (st->m_COpaque || index.m_FixedStructs.contains(st))
            {
                continue;
            }
            for (const auto& f : st->m_Fields)
            {
                if (Detail::IsFixedStep(program, index.m_FixedStructs, index.m_FixedEnums, f.m_Type))
                {
                    index.m_FixedStructs.insert(st);
                    changed = true;
                    break;
                }
            }
        }
        for (const Enumeration* en : allEnums)
        {
            if (index.m_FixedEnums.contains(en))
            {
                continue;
            }
            for (const auto& v : en->m_Variants)
            {
                if (v.m_Inactive)
                {
                    continue;
                }
                const bool k_Hit = std::ranges::any_of(v.m_Fields,
                                                       [&](const Field& f)
                                                       {
                                                           return Detail::IsFixedStep(program, index.m_FixedStructs,
                                                                                      index.m_FixedEnums, f.m_Type);
                                                       });
                if (k_Hit)
                {
                    index.m_FixedEnums.insert(en);
                    changed = true;
                    break;
                }
            }
        }
    }
    return index;
}

auto IsFixedType(const Program& program, const FixedIndex& index, const Type& type) -> bool
{
    return Detail::IsFixedStep(program, index.m_FixedStructs, index.m_FixedEnums, type);
}

auto ClassifyType(const Program& program, const FixedIndex& index, const Type& type, const Function* currentFn)
    -> PinKind
{
    if (IsFixedType(program, index, type))
    {
        return PinKind::Fixed;
    }
    if (currentFn)
    {
        std::unordered_set<const void*> visiting;
        if (Detail::ContainsMaybeFixedParam(program, index, type, currentFn, nullptr, nullptr, visiting, 0))
        {
            return PinKind::MaybeFixed;
        }
    }
    return PinKind::NonFixed;
}

auto AuditFixedMutMethods(const Program& program, const PinParamOverride* overrides) -> std::vector<std::string>
{
    const FixedIndex k_Index = ComputeFixedTypes(program);
    const Detail::FnLookup k_Lookup = Detail::BuildFnLookup(program);
    std::vector<std::string> out;
    for (const auto& u : program.m_Units)
    {
        if (!u)
        {
            continue;
        }
        for (const auto& f : u->m_Module.m_Functions)
        {
            if (!f.m_Receiver || f.m_Parameters.empty() ||
                f.m_Parameters[0].m_Type.m_Form != Type::Form::MutableReference || !f.m_Parameters[0].m_Type.m_Element)
            {
                continue;
            }
            if (Detail::IsPinParameter(program, k_Lookup, overrides, &f, 0))
            {
                continue;
            }
            const Type& recv = *f.m_Parameters[0].m_Type.m_Element;
            bool isOpOrFixed = IsFixedType(program, k_Index, recv);
            if (!isOpOrFixed)
            {
                std::unordered_set<const void*> visiting;
                isOpOrFixed =
                    Detail::ContainsMaybeFixedParam(program, k_Index, recv, &f, nullptr, nullptr, visiting, 0, true);
            }
            if (isOpOrFixed)
            {
                out.push_back(u->m_Module.m_Name + "::" + f.m_Name);
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

namespace
{

void CheckFnPinSignature(Source& src, const Detail::FnLookup& lookup, const Function& fn)
{
    for (const auto& p : fn.m_Parameters)
    {
        if (p.m_Pinning && p.m_Type.m_Form != Type::Form::MutableReference)
        {
            auto d = diagnostic_rules::error(src, diagnostic_rules::pin_non_pin_mut,
                                             p.m_Span.m_Start < p.m_Span.m_End ? p.m_Span : fn.m_Span,
                                             "pin parameter '" + p.m_Name + "' must have '&mut' type", "pin.signature",
                                             "Pin parameters accept '&mut T' references only.");
            src.m_Diagnostics.push_back(std::move(d));
        }
    }
    if (const auto k_It = lookup.m_ConformanceImplToReq.find(&fn); k_It != lookup.m_ConformanceImplToReq.end())
    {
        for (const Function* reqPtr : k_It->second)
        {
            if (!reqPtr)
            {
                continue;
            }
            const Function& req = *reqPtr;
            const size_t k_N = std::min(fn.m_Parameters.size(), req.m_Parameters.size());
            for (size_t i = 0; i < k_N; ++i)
            {
                if (fn.m_Parameters[i].m_Pinning && !req.m_Parameters[i].m_Pinning)
                {
                    const Parameter& p = fn.m_Parameters[i];
                    auto d = diagnostic_rules::error(src, diagnostic_rules::pin_non_pin_mut,
                                                     p.m_Span.m_Start < p.m_Span.m_End ? p.m_Span : fn.m_Span,
                                                     "conformance method parameter '" + p.m_Name +
                                                         "' cannot add 'pin' when interface requirement '" +
                                                         req.m_Name + "' does not mark it 'pin'",
                                                     "pin.signature",
                                                     "Interface conformance methods inherit 'pin' from their "
                                                     "requirement and "
                                                     "cannot add extra 'pin' constraints.");
                    src.m_Diagnostics.push_back(std::move(d));
                }
            }
        }
    }
}

void CheckPinSignaturesInUnit(Source& src, const Module& mod, const Detail::FnLookup& lookup)
{
    for (const auto& iface : mod.m_Interfaces)
    {
        for (const auto& req : iface.m_Requirements)
        {
            CheckFnPinSignature(src, lookup, req);
        }
    }
    for (const auto& f : mod.m_Functions)
    {
        if (!f.m_Poisoned)
        {
            CheckFnPinSignature(src, lookup, f);
        }
    }
    for (const auto& fp : mod.m_SynthesizedMethods)
    {
        if (fp && !fp->m_Poisoned)
        {
            CheckFnPinSignature(src, lookup, *fp);
        }
    }
}

} // namespace

auto CheckPinSignatures(const Program& program) -> size_t
{
    const Detail::FnLookup k_Lookup = Detail::BuildFnLookup(program);
    size_t totalEmitted = 0;
    for (const auto& unit : program.m_Units)
    {
        if (!unit || !unit->m_Source || unit->m_SnapshotHydrated)
        {
            continue;
        }
        Source& src = *unit->m_Source;
        const size_t k_Before = src.m_Diagnostics.size();
        CheckPinSignaturesInUnit(src, unit->m_Module, k_Lookup);
        totalEmitted += src.m_Diagnostics.size() - k_Before;
    }
    return totalEmitted;
}

auto CheckPinning(const Program& program, const Source& rootSource, const PinParamOverride* overrides) -> size_t
{
    (void)rootSource;
    const FixedIndex k_Index = ComputeFixedTypes(program);
    const Detail::FnLookup k_Lookup = Detail::BuildFnLookup(program);
    size_t totalEmitted = 0;

    for (const auto& unit : program.m_Units)
    {
        if (!unit || !unit->m_Source || unit->m_SnapshotHydrated)
        {
            continue;
        }
        Source& src = *unit->m_Source;
        const size_t k_Before = src.m_Diagnostics.size();
        CheckPinSignaturesInUnit(src, unit->m_Module, k_Lookup);

        // P5: Fixed types cannot implement or promise Copy or Plain.
        for (const auto& st : unit->m_Module.m_Structures)
        {
            if (!k_Index.m_FixedStructs.contains(&st))
            {
                continue;
            }
            const bool k_BadCopy = st.m_PromisedCopy || st.m_PromisedPlain || !st.m_CopyNeeds.empty() ||
                                   !st.m_PlainNeeds.empty() || k_Lookup.m_CopyOrPlainNominals.contains(st.m_Name) ||
                                   k_Lookup.m_CopyOrPlainNominals.contains(unit->m_Module.m_Name + "." + st.m_Name);
            if (k_BadCopy)
            {
                auto d = diagnostic_rules::error(src, diagnostic_rules::pin_copy_trait, st.m_Span,
                                                 "fixed type '" + st.m_Name + "' cannot implement 'Copy' or 'Plain'",
                                                 "pin.trait",
                                                 "Self-referential async frames and '@task::fixed' types must "
                                                 "remain at a "
                                                 "single address and cannot be bitwise copied.");
                if (d.m_Facts)
                {
                    d.m_Facts->m_Place = st.m_Name;
                }
                src.m_Diagnostics.push_back(std::move(d));
            }
        }
        for (const auto& en : unit->m_Module.m_Enumerations)
        {
            if (!k_Index.m_FixedEnums.contains(&en))
            {
                continue;
            }
            const bool k_BadCopy = en.m_PromisedCopy || en.m_PromisedPlain || !en.m_CopyNeeds.empty() ||
                                   !en.m_PlainNeeds.empty() || k_Lookup.m_CopyOrPlainNominals.contains(en.m_Name) ||
                                   k_Lookup.m_CopyOrPlainNominals.contains(unit->m_Module.m_Name + "." + en.m_Name);
            if (k_BadCopy)
            {
                auto d = diagnostic_rules::error(src, diagnostic_rules::pin_copy_trait, en.m_Span,
                                                 "fixed enum '" + en.m_Name + "' cannot implement 'Copy' or 'Plain'",
                                                 "pin.trait",
                                                 "Fixed enums holding immovable values cannot be bitwise copied.");
                if (d.m_Facts)
                {
                    d.m_Facts->m_Place = en.m_Name;
                }
                src.m_Diagnostics.push_back(std::move(d));
            }
        }

        // Flow-sensitive per-function CFG verification (P1-P4 + base no-move).
        for (const auto& f : unit->m_Module.m_Functions)
        {
            if (f.m_Poisoned || f.m_PartialBody || f.m_SummarySkipped || f.m_LazyBody.m_End != 0 ||
                f.m_CAbi == Function::CAbi::Extern || f.m_Builtin)
            {
                continue;
            }
            Detail::FunctionPinChecker checker(program, k_Index, k_Lookup, overrides, src, f);
            checker.Run();
        }
        for (const auto& fp : unit->m_Module.m_SynthesizedMethods)
        {
            if (!fp || fp->m_Poisoned || fp->m_PartialBody || fp->m_SummarySkipped || fp->m_LazyBody.m_End != 0 ||
                fp->m_CAbi == Function::CAbi::Extern || fp->m_Builtin)
            {
                continue;
            }
            Detail::FunctionPinChecker checker(program, k_Index, k_Lookup, overrides, src, *fp);
            checker.Run();
        }
        totalEmitted += src.m_Diagnostics.size() - k_Before;
    }
    return totalEmitted;
}

} // namespace Agni::Pinning
