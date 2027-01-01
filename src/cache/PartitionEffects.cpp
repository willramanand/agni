#include "cache/PartitionEffects.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "base/LengthPrefix.hpp"
#include "cache/CguKeys.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/RecordFields.hpp"
#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "TypedWalk.hpp"

namespace Agni
{

using CacheInternal::HashField;

namespace CacheInternal
{

auto PartitionCompilerFingerprint(const Program& program) -> std::string
{
    if (program.m_BodySummaries && !program.m_BodySummaries->m_Context.empty())
    {
        const std::string_view k_Ctx = program.m_BodySummaries->m_Context;
        const size_t k_Nl = k_Ctx.find('\n');
        return std::string(k_Nl == std::string_view::npos ? k_Ctx : k_Ctx.substr(0, k_Nl));
    }
    static const std::string k_Cached = []
    {
        const auto k_Exe = TryExecutablePath();
        if (!k_Exe || k_Exe->empty())
        {
            return std::string();
        }
        if (const auto k_St = QueryFileStat(*k_Exe))
        {
            return k_Exe->string() + ":" + std::to_string(k_St->m_Size) + ":" + std::to_string(k_St->m_MtimeNs) + ":" +
                   std::to_string(k_St->m_CtimeNs);
        }
        return k_Exe->string();
    }();
    return k_Cached;
}

namespace
{

auto EncodeRecordedEffectToken(const RecordedEffect& fx) -> std::string
{
    std::string out = "fx:";
    out += std::to_string(static_cast<int>(fx.m_Kind));
    out.push_back(':');
    AppendLengthPrefixed(out, fx.m_Primary);
    AppendLengthPrefixed(out, fx.m_Member);
    AppendLengthPrefixed(out, std::to_string(fx.m_Args.size()));
    for (const auto& a : fx.m_Args)
    {
        AppendLengthPrefixed(out, a);
    }
    return out;
}

template <class OnName>
auto CollectMemoConcreteNominals(const Type& t, OnName&& onName) -> bool
{
    if (t.m_Form == Type::Form::Named && !t.m_Element && !t.m_Error && !t.m_Params)
    {
        const std::string_view k_Sv = t.m_Name.Str();
        if (k_Sv.empty() || (k_Sv[0] != '(' && k_Sv.find('.') == std::string_view::npos))
        {
            return false;
        }
        if (!(t.m_Traits && t.m_Traits->m_Parametric))
        {
            onName(k_Sv);
            return false;
        }
        return true;
    }
    bool parametric = t.m_Form == Type::Form::Parameter || (t.m_Traits && t.m_Traits->m_Parametric) ||
                      (t.m_Form == Type::Form::Array && t.m_LengthExpr != nullptr);
    if (t.m_Element && CollectMemoConcreteNominals(*t.m_Element, onName))
    {
        parametric = true;
    }
    if (t.m_Error && CollectMemoConcreteNominals(*t.m_Error, onName))
    {
        parametric = true;
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            if (CollectMemoConcreteNominals(p, onName))
            {
                parametric = true;
            }
        }
    }
    if (!parametric && t.m_Form == Type::Form::Named && !t.m_Name.Empty() && t.m_Name != "void")
    {
        onName(std::string_view(t.m_Name.Str()));
    }
    return parametric;
}

auto UnitEffectMultisetDigest(const Program& program, size_t index, const SummaryReachMap* summaryReach) -> Digest
{
    const auto& unit = *program.m_Units.at(index);
    std::vector<std::string> items;
    auto addTypeNominals = [&](std::string_view tag, std::string_view owner, const Type& t)
    {
        CollectMemoConcreteNominals(t,
                                    [&](std::string_view nom)
                                    {
                                        std::string entry(tag);
                                        AppendLengthPrefixed(entry, owner);
                                        AppendLengthPrefixed(entry, nom);
                                        items.push_back(std::move(entry));
                                    });
    };
    auto addCall = [&](std::string_view tag, std::string_view caller, const InstanceCall& call)
    {
        std::string entry(tag);
        AppendLengthPrefixed(entry, caller);
        AppendLengthPrefixed(entry, call.m_Generic->m_LinkName);
        AppendLengthPrefixed(entry, std::to_string(call.m_Args.size()));
        for (const auto& a : call.m_Args)
        {
            const auto k_Enc = EncodeMemoType(program, a);
            if (!k_Enc.empty())
            {
                AppendLengthPrefixed(entry, k_Enc);
            }
            else
            {
                AppendLengthPrefixed(entry, "?");
                AppendLengthPrefixed(entry, a.m_Name.Str());
            }
        }
        items.push_back(std::move(entry));
    };

    const bool k_Skipped = program.m_BodySummaries && program.m_BodySummaries->Skips(index);
    const bool k_UseSummaryFx = program.m_BodySummaries && !unit.m_ShippedStd && !unit.m_SnapshotHydrated &&
                                (k_Skipped || index < program.m_BodySummaries->m_Recorded.size());
    if (k_UseSummaryFx)
    {
        const auto& fxs =
            k_Skipped ? program.m_BodySummaries->m_Used[index]->m_Effects : program.m_BodySummaries->m_Recorded[index];
        for (const auto& fx : fxs)
        {
            items.push_back(EncodeRecordedEffectToken(fx));
        }
    }
    if (k_Skipped && summaryReach && index < program.m_BodySummaries->m_Predict.size())
    {
        const auto& pred = program.m_BodySummaries->m_Predict[index];
        const std::string k_Key = CacheInternal::DigestBytes(pred);
        if (const auto k_UIt = summaryReach->m_Units.find(k_Key); k_UIt != summaryReach->m_Units.end())
        {
            for (const auto& [k_FnName, k_Sr] : k_UIt->second)
            {
                items.push_back("sr:" + k_FnName);
                for (const auto& callee : k_Sr.m_Callees)
                {
                    std::string entry = "src:";
                    AppendLengthPrefixed(entry, k_FnName);
                    AppendLengthPrefixed(entry, callee);
                    items.push_back(std::move(entry));
                }
                for (const auto& nom : k_Sr.m_NominalTypes)
                {
                    std::string entry = "srn:";
                    AppendLengthPrefixed(entry, k_FnName);
                    AppendLengthPrefixed(entry, nom);
                    items.push_back(std::move(entry));
                }
            }
        }
    }

    const auto k_VisitNonGeneric = [&](const Function& f)
    {
        if (!f.m_Generics.empty())
        {
            return;
        }
        addTypeNominals("sig:", f.m_LinkName, f.m_Result);
        for (const auto& p : f.m_Parameters)
        {
            addTypeNominals("sig:", f.m_LinkName, p.m_Type);
        }
        if (f.m_AsyncOp)
        {
            addTypeNominals("sig:", f.m_LinkName, f.m_AsyncOp->m_Type);
        }
        if (f.m_SummarySkipped || !f.m_Body)
        {
            return;
        }
        if (k_UseSummaryFx && SummaryPlainFunction(f))
        {
            items.push_back("sr:" + f.m_LinkName);
            std::vector<std::string> callees;
            std::vector<std::string> nominals;
            auto recordType = [&](const Type& rootType)
            {
                CollectMemoConcreteNominals(rootType,
                                            [&](std::string_view nom)
                                            {
                                                nominals.emplace_back(nom);
                                            });
            };
            auto recordLink = [&](std::string_view link)
            {
                if (!link.empty())
                {
                    callees.emplace_back(link);
                }
            };
            recordType(f.m_Result);
            for (const auto& p : f.m_Parameters)
            {
                recordType(p.m_Type);
            }
            if (f.m_AsyncOp)
            {
                recordType(f.m_AsyncOp->m_Type);
            }
            if (f.m_AsyncPoll)
            {
                recordLink(f.m_AsyncPoll->m_LinkName);
            }
            if (f.m_AsyncBody)
            {
                recordLink(f.m_AsyncBody->m_LinkName);
            }
            std::function<void(const Expr&)> walkPlain = [&](const Expr& e)
            {
                if (!e.m_LinkName.Empty() && e.m_Kind != Expr::Kind::Cast)
                {
                    recordLink(e.m_LinkName);
                }
                if (e.m_Kind == Expr::Kind::Cast &&
                    (e.m_DynInterface || e.m_Type.InterfaceReference() || e.m_Type.OwnedClosure()))
                {
                    for (const auto& slot : e.m_FieldNames)
                    {
                        recordLink(slot);
                    }
                    if (e.m_DynInterface && !e.m_Args.empty() && e.m_Args[0] && e.m_Args[0]->m_Type.m_Element)
                    {
                        const Type& concrete = *e.m_Args[0]->m_Type.m_Element;
                        std::string_view key = concrete.m_Name.Str();
                        if (program.m_Structures)
                        {
                            if (const auto k_St = program.m_Structures->find(concrete.m_Name);
                                k_St != program.m_Structures->end() && k_St->second->m_InstanceOf)
                            {
                                key = k_St->second->m_InstanceOf->m_Type.m_Name.Str();
                            }
                        }
                        if (program.m_Enumerations && key == concrete.m_Name.Str())
                        {
                            if (const auto k_En = program.m_Enumerations->find(concrete.m_Name);
                                k_En != program.m_Enumerations->end() && k_En->second->m_InstanceOf)
                            {
                                key = k_En->second->m_InstanceOf->m_Type.m_Name.Str();
                            }
                        }
                        const std::string k_LookupKey(key);
                        for (const auto& req : e.m_DynInterface->m_Requirements)
                        {
                            const auto k_Met =
                                program.m_ConformanceMethods.find({e.m_DynInterface, k_LookupKey, "", req.m_Name});
                            if (k_Met != program.m_ConformanceMethods.end() && k_Met->second.first &&
                                k_Met->second.first->m_Generics.empty())
                            {
                                recordLink(k_Met->second.first->m_LinkName);
                            }
                        }
                    }
                }
            };
            TypedWalk::WalkReachStmtImpl(*f.m_Body, walkPlain, recordType);
            std::sort(callees.begin(), callees.end());
            callees.erase(std::unique(callees.begin(), callees.end()), callees.end());
            for (const auto& c : callees)
            {
                std::string entry = "src:";
                AppendLengthPrefixed(entry, f.m_LinkName);
                AppendLengthPrefixed(entry, c);
                items.push_back(std::move(entry));
            }
            std::sort(nominals.begin(), nominals.end());
            nominals.erase(std::unique(nominals.begin(), nominals.end()), nominals.end());
            for (const auto& nom : nominals)
            {
                std::string entry = "srn:";
                AppendLengthPrefixed(entry, f.m_LinkName);
                AppendLengthPrefixed(entry, nom);
                items.push_back(std::move(entry));
            }
            return;
        }
        std::function<void(const Expr&)> walkExpr;
        auto onType = [&](const Type& t)
        {
            addTypeNominals("nom:", f.m_LinkName, t);
        };
        walkExpr = [&](const Expr& e)
        {
            if (e.m_InstanceCall && e.m_InstanceCall->m_Generic && !e.m_InstanceCall->m_Generic->m_Builtin)
            {
                addCall("inst:", f.m_LinkName, *e.m_InstanceCall);
            }
            if (!e.m_LinkName.Empty() && e.m_Kind != Expr::Kind::Cast)
            {
                std::string entry = "call:";
                AppendLengthPrefixed(entry, f.m_LinkName);
                AppendLengthPrefixed(entry, e.m_LinkName.Str());
                items.push_back(std::move(entry));
            }
            if (e.m_Kind == Expr::Kind::Cast &&
                (e.m_DynInterface || e.m_Type.InterfaceReference() || e.m_Type.OwnedClosure()))
            {
                for (const auto& slot : e.m_FieldNames)
                {
                    std::string entry = "slot:";
                    AppendLengthPrefixed(entry, f.m_LinkName);
                    AppendLengthPrefixed(entry, slot);
                    items.push_back(std::move(entry));
                }
                if (e.m_DynSlotCalls)
                {
                    for (const auto& call : *e.m_DynSlotCalls)
                    {
                        if (call && call->m_Generic && !call->m_Generic->m_Builtin)
                        {
                            addCall("dyn:", f.m_LinkName, *call);
                        }
                    }
                }
            }
        };
        TypedWalk::WalkReachStmtImpl(*f.m_Body, walkExpr, onType);
    };
    for (const auto& f : unit.m_Module.m_Functions)
    {
        k_VisitNonGeneric(f);
    }
    for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
    {
        k_VisitNonGeneric(*fp);
    }
    for (const auto& g : unit.m_Module.m_Globals)
    {
        if (g.m_IsStatic)
        {
            addTypeNominals("stat:", g.m_Name, g.m_Type);
        }
    }

    std::sort(items.begin(), items.end());
    Hasher hasher;
    hasher.Update("agni-unit-fx-multiset-3\n");
    HashField(hasher, std::to_string(items.size()));
    for (const auto& item : items)
    {
        HashField(hasher, item);
    }
    return hasher.GetDigest();
}

} // namespace

auto UnitPlacementDigest(const Digest& secret, const Program& program, size_t index,
                         const SummaryReachMap* summaryReach) -> Digest
{
    const auto& unit = *program.m_Units.at(index);
    const auto& text = unit.m_Source->m_Text;
    Hasher hasher(secret);
    hasher.Update("agni-unit-placement-2\n");
    HashField(hasher, UnitProviderContextDigest(program, index));
    // PartitionMemo caches the exact per-CGU `non_generic_fns` list, so include
    // every function's link_name (including private helpers and closures omitted
    // from the downstream provider ctx).
    HashField(hasher, "allfns=" + std::to_string(unit.m_Module.m_Functions.size()));
    for (const auto& f : unit.m_Module.m_Functions)
    {
        HashField(hasher, f.m_LinkName);
    }
    HashField(hasher, "allsynth=" + std::to_string(unit.m_Module.m_SynthesizedMethods.size()));
    for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
    {
        if (fp)
        {
            HashField(hasher, fp->m_LinkName);
        }
    }
    HashField(hasher, UnitEffectMultisetDigest(program, index, summaryReach));

    // Generic template body slices (unit_provider_context_digest masks generic
    // bodies).
    std::vector<const Function*> templates;
    for (const auto& f : unit.m_Module.m_Functions)
    {
        if (!f.m_Generics.empty())
        {
            templates.push_back(&f);
        }
    }
    for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
    {
        if (!fp->m_Generics.empty())
        {
            templates.push_back(fp.get());
        }
    }
    HashField(hasher, "tpls=" + std::to_string(templates.size()));
    for (const Function* tmpl : templates)
    {
        HashField(hasher, tmpl->m_LinkName);
        const bool k_HasSpan = tmpl->m_Span.m_Start < tmpl->m_Span.m_End && tmpl->m_Span.m_End <= text.size();
        const bool k_HasBody = tmpl->m_Body && tmpl->m_Body->m_Span.m_Start < tmpl->m_Body->m_Span.m_End &&
                               tmpl->m_Body->m_Span.m_End <= text.size();
        if (!k_HasSpan || !k_HasBody)
        {
            HashField(hasher, "no-slice");
        }
        else
        {
            const auto [k_FnLine, k_FnCol] = unit.m_Source->Position(tmpl->m_Span.m_Start);
            const auto [k_BodyLine, k_BodyCol] = unit.m_Source->Position(tmpl->m_Body->m_Span.m_Start);
            HashField(hasher, std::to_string(k_FnLine) + ':' + std::to_string(k_FnCol));
            HashField(hasher, std::to_string(k_BodyLine) + ':' + std::to_string(k_BodyCol));
            const size_t k_S0 = std::min(tmpl->m_Span.m_Start, tmpl->m_Body->m_Span.m_Start);
            const size_t k_S1 = std::max(tmpl->m_Span.m_End, tmpl->m_Body->m_Span.m_End);
            HashField(hasher, HashBytes(std::string_view(text.data() + k_S0, k_S1 - k_S0)));
        }
    }

    // D36 LPT bucket assignment weights when unit exceeds 64 KiB.
    constexpr size_t k_BucketBytes = 65536;
    const size_t k_Bytes = text.size();
    const size_t k_Buckets = std::max<size_t>(1, k_Bytes == 0 ? 0 : (k_Bytes - 1) / k_BucketBytes + 1);
    HashField(hasher, "buckets=" + std::to_string(k_Buckets));
    if (k_Buckets > 1)
    {
        const auto k_HashFnWeight = [&](const Function& f)
        {
            if (!f.m_Generics.empty())
            {
                return;
            }
            const size_t k_Sw = f.m_Span.m_End > f.m_Span.m_Start ? f.m_Span.m_End - f.m_Span.m_Start : 0;
            const size_t k_Pw = f.m_AsyncPoll && f.m_AsyncPoll->m_Span.m_End > f.m_AsyncPoll->m_Span.m_Start
                                    ? f.m_AsyncPoll->m_Span.m_End - f.m_AsyncPoll->m_Span.m_Start
                                    : 0;
            HashField(hasher, f.m_LinkName);
            HashField(hasher, std::to_string(k_Sw + 64 + k_Pw));
        };
        for (const auto& f : unit.m_Module.m_Functions)
        {
            k_HashFnWeight(f);
        }
        for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
        {
            k_HashFnWeight(*fp);
        }
    }
    return hasher.GetDigest();
}

auto DigestFromRaw(std::string_view raw) -> Digest
{
    Digest out{};
    if (raw.size() == out.size())
    {
        std::memcpy(out.data(), raw.data(), out.size());
    }
    return out;
}

} // namespace CacheInternal

} // namespace Agni
