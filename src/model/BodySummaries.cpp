#include "model/BodySummaries.hpp"

#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StatementQueries.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto SummaryExclusion(const Function& f) -> std::string_view
{
    if (!f.m_Generics.empty() || f.m_OwnerGenerics != 0)
    {
        return "generic";
    }
    if (f.m_ConstFn)
    {
        return "const";
    }
    if (f.m_AsyncFunction)
    {
        return "async";
    }
    if (f.m_Closure)
    {
        return "closure";
    }
    if (f.m_Instance)
    {
        return "instance";
    }
    if (!f.m_Body)
    {
        return "no_body";
    }
    if (ContainsConstFor(*f.m_Body))
    {
        return "const_for";
    }
    // inline_projection needs one `return` statement; anything that shape stays
    // checked.
    if (f.m_Body->m_Kind == Stmt::Kind::Block && f.m_Body->m_Statements.size() == 1 && f.m_Body->m_Statements[0] &&
        f.m_Body->m_Statements[0]->m_Kind == Stmt::Kind::Return)
    {
        return "single_return";
    }
    return {};
}

auto SummaryPlainFunction(const Function& f) -> bool
{
    return SummaryExclusion(f).empty();
}

void SummaryObservation::Record(const Function& function, BodyEffects effects)
{
    if (m_First == SummaryEffect::Count)
    {
        m_First = effects.m_First;
        m_FirstFunction = function.m_Name;
    }
    auto& stored = m_Functions[function.m_LinkName];
    if (stored.m_Kinds.none())
    {
        stored.m_First = effects.m_First;
    }
    stored.m_Kinds |= effects.m_Kinds;
}

void BodySummaries::RecordFnTaint(std::string_view fnLinkName)
{
    if (fnLinkName.empty())
    {
        return;
    }
    const std::lock_guard k_Guard(m_TaintedFnsLock);
    m_TaintedFns.emplace(fnLinkName);
}

auto BodySummaries::CommitPendingEffectsForFn(std::string_view fnLinkName) -> bool
{
    if (!m_CapturePerFn || fnLinkName.empty())
    {
        m_PendingEffects.clear();
        return false;
    }
    std::vector<RecordedEffect> fnEffects;
    std::unordered_set<std::string> fnKeys;
    fnEffects.reserve(m_PendingEffects.size());
    for (auto& fx : m_PendingEffects)
    {
        if (!ValidateRecordedEffect(fx))
        {
            m_PendingEffects.clear();
            return false;
        }
        std::string key;
        key.reserve(fx.m_Primary.size() + fx.m_Member.size() + 32);
        key.push_back(static_cast<char>(fx.m_Kind));
        key += ':';
        key += std::to_string(fx.m_Primary.size()) + ':' + fx.m_Primary;
        key += std::to_string(fx.m_Member.size()) + ':' + fx.m_Member;
        key += std::to_string(fx.m_Args.size()) + ':';
        for (const auto& arg : fx.m_Args)
        {
            key += std::to_string(arg.size()) + ':' + arg;
        }
        if (!fnKeys.insert(std::move(key)).second)
        {
            continue;
        }
        if (fnEffects.size() >= k_SummaryEffectLimit)
        {
            m_PendingEffects.clear();
            return false;
        }
        fnEffects.push_back(std::move(fx));
    }
    m_RecordedByFn[std::string(fnLinkName)] = std::move(fnEffects);
    m_PendingEffects.clear();
    return true;
}

auto BodySummaries::CommitPendingEffects(std::size_t index) -> bool
{
    if (index >= m_Recorded.size() || index >= m_RecordedKeys.size())
    {
        m_PendingEffects.clear();
        return false;
    }
    auto& out = m_Recorded[index];
    auto& keys = m_RecordedKeys[index];
    const bool k_CaptureFn = m_CapturePerFn && !m_CurrentPlainFn.empty();
    std::vector<RecordedEffect> fnEffects;
    std::unordered_set<std::string> fnKeys;
    if (k_CaptureFn)
    {
        fnEffects.reserve(m_PendingEffects.size());
    }
    for (auto& fx : m_PendingEffects)
    {
        if (!ValidateRecordedEffect(fx))
        {
            m_PendingEffects.clear();
            return false;
        }
        std::string key;
        key.reserve(fx.m_Primary.size() + fx.m_Member.size() + 32);
        key.push_back(static_cast<char>(fx.m_Kind));
        key += ':';
        key += std::to_string(fx.m_Primary.size()) + ':' + fx.m_Primary;
        key += std::to_string(fx.m_Member.size()) + ':' + fx.m_Member;
        key += std::to_string(fx.m_Args.size()) + ':';
        for (const auto& arg : fx.m_Args)
        {
            key += std::to_string(arg.size()) + ':' + arg;
        }
        if (k_CaptureFn && fnKeys.insert(key).second)
        {
            if (fnEffects.size() >= k_SummaryEffectLimit)
            {
                m_PendingEffects.clear();
                return false;
            }
            fnEffects.push_back(fx);
        }
        if (!keys.insert(std::move(key)).second)
        {
            continue;
        }
        if (out.size() >= k_SummaryEffectLimit)
        {
            m_PendingEffects.clear();
            return false;
        }
        out.push_back(std::move(fx));
    }
    if (k_CaptureFn)
    {
        m_RecordedByFn[m_CurrentPlainFn] = std::move(fnEffects);
    }
    m_PendingEffects.clear();
    return true;
}

void ApplySummaryBits(Program& program)
{
    auto* summaries = program.m_BodySummaries;
    if (!summaries)
    {
        return;
    }
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        if (!summaries->Skips(index))
        {
            continue;
        }
        auto& functions = program.m_Units[index]->m_Module.m_Functions;
        for (const auto& recorded : summaries->m_Used[index]->m_Functions)
        {
            auto& f = functions[recorded.m_Index];
            f.m_ReplacesParameters = recorded.m_Replaces;
            if (f.m_ReplacesParameters.empty())
            {
                f.m_ReplacesParameters.assign(f.m_Parameters.size(), false);
            }
            f.m_ReplacementSpans.assign(f.m_Parameters.size(), Span{});
            f.m_ReplacementCalls.clear();
        }
        auto& synth = program.m_Units[index]->m_Module.m_SynthesizedMethods;
        for (const auto& iv : summaries->m_Used[index]->m_InferredViews)
        {
            if (!iv.m_IsSynthesized && iv.m_FnIndex < functions.size() &&
                (iv.m_LinkName.empty() || functions[iv.m_FnIndex].m_LinkName == iv.m_LinkName))
            {
                functions[iv.m_FnIndex].m_InferredReceiverView = iv.m_View;
            }
            else if (iv.m_IsSynthesized && iv.m_FnIndex < synth.size() && synth[iv.m_FnIndex] &&
                     (iv.m_LinkName.empty() || synth[iv.m_FnIndex]->m_LinkName == iv.m_LinkName))
            {
                synth[iv.m_FnIndex]->m_InferredReceiverView = iv.m_View;
            }
        }
    }
}

} // namespace Agni
