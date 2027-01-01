#include "cache/Summary.hpp"
#include "cache/SummaryFormat.hpp"

#include <iostream>
#include <memory>

#include "base/Hash.hpp"
#include "model/Arena.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "model/Unit.hpp"
#include "source/BodySkips.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace
{
auto CheckEffectCommit() -> bool
{
    Agni::BodySummaries summaries;
    summaries.m_Recorded.resize(1);
    summaries.m_RecordedKeys.resize(1);
    const Agni::RecordedEffect k_First{Agni::SummaryEffect::GenericCall, "fn", "", {"ab", "c"}};
    const Agni::RecordedEffect k_Other{Agni::SummaryEffect::GenericCall, "fn", "", {"a", "bc"}};
    summaries.m_PendingEffects = {k_First, k_First, k_Other};
    if (!summaries.CommitPendingEffects(0) || !summaries.m_PendingEffects.empty() ||
        summaries.m_Recorded[0].size() != 2 || summaries.m_Recorded[0][0] != k_First ||
        summaries.m_Recorded[0][1] != k_Other)
    {
        return false;
    }
    summaries.m_PendingEffects.push_back(k_First);
    if (!summaries.CommitPendingEffects(0) || summaries.m_Recorded[0].size() != 2)
    {
        return false;
    }
    auto invalid = k_First;
    invalid.m_Kind = Agni::SummaryEffect::Diagnostic;
    summaries.m_PendingEffects.push_back(invalid);
    if (summaries.CommitPendingEffects(0) || !summaries.m_PendingEffects.empty() || summaries.m_Recorded[0].size() != 2)
    {
        return false;
    }
    summaries.m_PendingEffects.push_back(k_First);
    return !summaries.CommitPendingEffects(1) && summaries.m_PendingEffects.empty();
}

auto CheckBorrowReplay() -> bool
{
    Agni::UnitSummary saved;
    Agni::BodySummaries summaries;
    Agni::Program program;
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    auto& function = unit.m_Module.m_Functions.emplace_back();
    function.m_LinkName = "f";
    function.m_Parameters.resize(2);
    function.m_ReplacementCalls.emplace_back();
    auto& record = saved.m_Functions.emplace_back();
    record.m_Replaces = {false, true};
    auto& view = saved.m_InferredViews.emplace_back();
    view.m_LinkName = "wrong";
    view.m_View.m_Active = true;
    program.m_BodySummaries = &summaries;
    summaries.m_Used = {nullptr};
    Agni::ApplySummaryBits(program);
    if (!function.m_ReplacesParameters.empty() || function.m_ReplacementCalls.empty())
    {
        return false;
    }
    summaries.m_Used[0] = &saved;
    Agni::ApplySummaryBits(program);
    if (function.m_ReplacesParameters != record.m_Replaces || function.m_ReplacementSpans.size() != 2 ||
        !function.m_ReplacementCalls.empty() || function.m_InferredReceiverView.m_Active)
    {
        return false;
    }
    record.m_Replaces.clear();
    view.m_LinkName = function.m_LinkName;
    Agni::ApplySummaryBits(program);
    return function.m_InferredReceiverView.m_Active && function.m_ReplacesParameters.size() == 2 &&
           !function.m_ReplacesParameters[0] && !function.m_ReplacesParameters[1];
}

auto CheckSourceReuse() -> bool
{
    Agni::Source source{"m.agni", "abcdefg", {}};
    Agni::BodySummaries summaries;
    summaries.m_Context = "project";
    summaries.m_StdContext = "shared";
    auto& local = summaries.m_Loaded.m_Units.emplace_back();
    local.m_Source = Agni::SummarySourceKey(summaries.m_Secret, summaries.m_Context, source);
    local.m_Functions.resize(3);
    local.m_Functions[0].m_BodyStart = 5;
    local.m_Functions[0].m_BodyEnd = 7;
    local.m_Functions[2].m_BodyStart = 1;
    local.m_Functions[2].m_BodyEnd = 4;
    auto& shared = summaries.m_StdLoaded.m_Units.emplace_back();
    shared.m_Source = Agni::SummarySourceKey(summaries.m_Secret, summaries.m_StdContext, source);
    shared.m_Functions.resize(1);
    shared.m_Functions[0].m_BodyStart = 2;
    shared.m_Functions[0].m_BodyEnd = 3;
    summaries.Index();
    const Agni::BodySkips& loader = summaries;
    const auto k_Spans = loader.SkippedBodies(source);
    if (k_Spans.size() != 2 || k_Spans[0].m_Start != 1 || k_Spans[0].m_End != 4 || k_Spans[1].m_Start != 5 ||
        k_Spans[1].m_End != 7)
    {
        return false;
    }
    summaries.m_Loaded.m_Units.clear();
    summaries.Index();
    const auto k_Fallback = loader.SkippedBodies(source);
    if (k_Fallback.size() != 1 || k_Fallback.front().m_Start != 2 || k_Fallback.front().m_End != 3)
    {
        return false;
    }
    loader.ForgetSource(source);
    if (!summaries.m_SourceKeys.empty() || !summaries.m_StdSourceKeys.empty())
    {
        return false;
    }
    source.m_Text[0] = 'A';
    return loader.SkippedBodies(source).empty();
}

auto CheckLazyBodies() -> bool
{
    Agni::Source source{"unit.agni", "module demo; pub fn calc(x: i32): i32 { return x + 2 * 3; }", {}};
    Agni::Program program;
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    unit.m_Source = &source;
    unit.m_Module = Agni::ParseDeclOnly(source, Agni::Lex(source));
    auto& fn = unit.m_Module.m_Functions.at(0);
    Agni::BodySummaries summaries;
    const auto* outer = Agni::g_CurrentAstArena;
    fn.m_SummarySkipped = true;
    if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody))
    {
        return false;
    }
    if (!fn.m_LazyBody.m_End || summaries.m_LazyParsed != 0 || Agni::g_CurrentAstArena != outer)
    {
        return false;
    }
    fn.m_SummarySkipped = false;
    source.m_Text[47] = ')';
    if (summaries.EnterUnit(program, 0, Agni::ParseLazyBody))
    {
        return false;
    }
    if (!fn.m_LazyBody.m_End || summaries.m_LazyParsed || !source.m_Diagnostics.empty() || !source.m_Warnings.empty() ||
        Agni::g_CurrentAstArena != outer)
    {
        return false;
    }
    source.m_Text[47] = 'x';
    if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody))
    {
        return false;
    }
    if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody))
    {
        return false;
    }
    return !fn.m_LazyBody.m_End && summaries.m_LazyParsed == 1 && Agni::g_CurrentAstArena == outer;
}

auto CheckIrvSpaces() -> bool
{
    const auto k_Secret = Agni::HashBytes("irv-secret");
    Agni::SummaryFile file;
    auto& unit = file.m_Units.emplace_back();
    unit.m_Predict = Agni::HashBytes("irv-predict");
    unit.m_Input = Agni::HashBytes("irv-input");
    unit.m_Source = Agni::HashBytes("irv-source");
    auto& sd = unit.m_SurfaceDeps.emplace_back();
    sd.m_UnitKey = Agni::HashBytes("irv-dep");
    sd.m_ConsumedMask = 1;
    sd.m_Surface = {Agni::HashBytes("d"), Agni::HashBytes("l"), Agni::HashBytes("b"), Agni::HashBytes("i")};
    auto& fn0 = unit.m_Functions.emplace_back();
    fn0.m_Index = 0;
    fn0.m_Name = "mod.Type::method with spaces";
    auto& fn1 = unit.m_Functions.emplace_back();
    fn1.m_Index = 1;
    fn1.m_Name = "mod.Type::next:name";
    unit.m_InferredViews.reserve(2);
    auto& iv0 = unit.m_InferredViews.emplace_back();
    iv0.m_FnIndex = 0;
    iv0.m_LinkName = "mod.Type::method with spaces";
    iv0.m_IsSynthesized = false;
    iv0.m_View.m_Active = true;
    iv0.m_View.m_Entries.push_back({{}, {0, 2}, true, {}});
    auto& iv1 = unit.m_InferredViews.emplace_back();
    iv1.m_FnIndex = 1;
    iv1.m_LinkName = "mod.Type::next:name";
    iv1.m_IsSynthesized = true;
    iv1.m_View.m_Active = false;
    iv1.m_View.m_Entries.push_back({{}, {1}, false, {}});
    const auto k_Encoded = Agni::FormatSummaries(k_Secret, file);
    const auto k_Parsed = Agni::ParseSummaries(k_Secret, k_Encoded, 65536);
    if (!k_Parsed || k_Parsed->m_Units.size() != 1 || k_Parsed->m_Units[0].m_InferredViews.size() != 2)
    {
        return false;
    }
    const auto& got0 = k_Parsed->m_Units[0].m_InferredViews[0];
    const auto& got1 = k_Parsed->m_Units[0].m_InferredViews[1];
    return got0.m_FnIndex == 0 && got0.m_LinkName == iv0.m_LinkName && !got0.m_IsSynthesized && got0.m_View.m_Active &&
           got0.m_View.m_Entries.size() == 1 && got0.m_View.m_Entries[0].m_Exclusive &&
           got0.m_View.m_Entries[0].m_FieldIndices.size() == 2 && got0.m_View.m_Entries[0].m_FieldIndices[0] == 0 &&
           got0.m_View.m_Entries[0].m_FieldIndices[1] == 2 && got1.m_FnIndex == 1 &&
           got1.m_LinkName == iv1.m_LinkName && got1.m_IsSynthesized && !got1.m_View.m_Active &&
           got1.m_View.m_Entries.size() == 1 && !got1.m_View.m_Entries[0].m_Exclusive &&
           got1.m_View.m_Entries[0].m_FieldIndices.size() == 1 && got1.m_View.m_Entries[0].m_FieldIndices[0] == 1;
}

auto CheckTakeSummaryRestoresEffectKeys() -> bool
{
    Agni::Source source{"replay.agni", "module replay; pub fn f(): i32 { return 1; }", {}};
    Agni::Program program;
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    unit.m_Source = &source;
    unit.m_Module.m_Name = "replay";
    Agni::BodySummaries summaries;
    summaries.m_Context = "ctx";
    summaries.m_Read = false;
    summaries.Begin(program);
    if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody))
    {
        return false;
    }
    const Agni::RecordedEffect k_Fx{Agni::SummaryEffect::GenericCall, "fn", "", {"ab", "c"}};
    auto& saved = summaries.m_Loaded.m_Units.emplace_back();
    saved.m_Predict = summaries.m_Predict[0];
    saved.m_Effects = {k_Fx};
    summaries.m_Read = true;
    summaries.m_ReplayEffect = [](const Agni::RecordedEffect&)
    {
        return true;
    };
    summaries.Begin(program);
    summaries.Index();
    if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody) || !summaries.Skips(0) ||
        summaries.m_Recorded[0].size() != 1 || summaries.m_RecordedKeys[0].size() != 1)
    {
        return false;
    }
    summaries.m_PendingEffects = {k_Fx};
    return summaries.CommitPendingEffects(0) && summaries.m_Recorded[0].size() == 1 &&
           summaries.m_RecordedKeys[0].size() == 1;
}
} // namespace

auto main() -> int
{
    if (!CheckEffectCommit())
    {
        std::cerr << "summary effect commit changed\n";
        return 1;
    }
    if (!CheckBorrowReplay())
    {
        std::cerr << "summary replacement or receiver replay changed\n";
        return 1;
    }
    if (!CheckIrvSpaces())
    {
        std::cerr << "summary irv spaced link name round-trip failed\n";
        return 1;
    }
    if (!CheckTakeSummaryRestoresEffectKeys())
    {
        std::cerr << "summary replay did not restore effect deduplication keys\n";
        return 1;
    }
    if (CheckSourceReuse() && CheckLazyBodies())
    {
        return 0;
    }
    std::cerr << "summary span selection or deferred parsing changed\n";
    return 1;
}
