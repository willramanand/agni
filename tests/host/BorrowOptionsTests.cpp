#include "borrow/options/BorrowOptions.hpp"

#include <cstdint>
#include <string_view>

auto main() -> int
{
    using Agni::Borrow::BorrowOptions;
    using Agni::Borrow::Engine;
    using Agni::Borrow::Fault;
    using Agni::Borrow::FaultName;
    using Agni::Borrow::NoteSite;
    using Agni::Borrow::ParseFault;
    using Agni::Borrow::ParseSkippedNote;
    using Agni::Borrow::ParseSmallBodyBytes;

    // Note sites
    if (ParseSkippedNote("") != NoteSite::None || ParseSkippedNote("unknown") != NoteSite::None)
    {
        return 1;
    }
    if (ParseSkippedNote("note_join_deferred") != NoteSite::JoinDeferred ||
        ParseSkippedNote("note_join_local") != NoteSite::JoinLocal ||
        ParseSkippedNote("note_reinstate") != NoteSite::Reinstate ||
        ParseSkippedNote("note_retain") != NoteSite::Retain || ParseSkippedNote("note_store") != NoteSite::Store ||
        ParseSkippedNote("note_defer") != NoteSite::Defer || ParseSkippedNote("note_field") != NoteSite::Field)
    {
        return 2;
    }

    // Fault parsing and names
    if (ParseFault("") != Fault::Off || ParseFault("unknown") != Fault::Off || ParseFault("off") != Fault::Off)
    {
        return 3;
    }
    if (ParseFault("1") != Fault::On || ParseFault("replay") != Fault::Replay ||
        ParseFault("replay_stop") != Fault::ReplayStop || ParseFault("addressed") != Fault::Addressed ||
        ParseFault("close") != Fault::Close || ParseFault("edges") != Fault::Edges ||
        ParseFault("static_m") != Fault::StaticM || ParseFault("permit_fold") != Fault::PermitFold ||
        ParseFault("oracle") != Fault::Oracle || ParseFault("lost") != Fault::Lost)
    {
        return 4;
    }
    if (std::string_view(FaultName(Fault::Off)) != "off" || std::string_view(FaultName(Fault::On)) != "1" ||
        std::string_view(FaultName(Fault::Replay)) != "replay" ||
        std::string_view(FaultName(Fault::ReplayStop)) != "replay_stop" ||
        std::string_view(FaultName(Fault::Addressed)) != "addressed" ||
        std::string_view(FaultName(Fault::Close)) != "close" || std::string_view(FaultName(Fault::Edges)) != "edges" ||
        std::string_view(FaultName(Fault::StaticM)) != "static_m" ||
        std::string_view(FaultName(Fault::PermitFold)) != "permit_fold" ||
        std::string_view(FaultName(Fault::Oracle)) != "oracle" || std::string_view(FaultName(Fault::Lost)) != "lost")
    {
        return 5;
    }

    // Small body byte cutoff parsing
    if (ParseSmallBodyBytes("") != 2048U || ParseSmallBodyBytes(" 7") != 2048U || ParseSmallBodyBytes("-1") != 2048U ||
        ParseSmallBodyBytes("7!") != 2048U || ParseSmallBodyBytes("18446744073709551615x") != 2048U ||
        ParseSmallBodyBytes("18446744073709551616") != 2048U)
    {
        return 6;
    }
    if (ParseSmallBodyBytes("0") != 0U || ParseSmallBodyBytes("001") != 1U || ParseSmallBodyBytes("4096") != 4096U ||
        ParseSmallBodyBytes("18446744073709551610") != 18446744073709551610ULL ||
        ParseSmallBodyBytes("18446744073709551611") != 18446744073709551611ULL ||
        ParseSmallBodyBytes("18446744073709551612") != 18446744073709551612ULL ||
        ParseSmallBodyBytes("18446744073709551613") != 18446744073709551613ULL ||
        ParseSmallBodyBytes("18446744073709551614") != 18446744073709551614ULL ||
        ParseSmallBodyBytes("18446744073709551615") != 18446744073709551615ULL)
    {
        return 7;
    }

    // Default BorrowOptions and UseDenseForSmallBody predicate
    BorrowOptions options;
    if (options.m_Engine != Engine::Sparse || options.m_Fault != Fault::Off ||
        options.m_SkippedSite != NoteSite::None || options.m_SmallBodyBytes != 2048U || options.m_Forced ||
        options.m_Crosscheck || options.m_LivenessReport || options.m_ShareDisabled || options.m_CloseCheck ||
        options.m_LogDirectory.has_value())
    {
        return 8;
    }
    if (!options.UseDenseForSmallBody(0U) || !options.UseDenseForSmallBody(2048U) ||
        options.UseDenseForSmallBody(2049U))
    {
        return 9;
    }

    options.m_SmallBodyBytes = 0U;
    if (options.UseDenseForSmallBody(0U))
    {
        return 10;
    }
    options.m_SmallBodyBytes = 32U;
    options.m_Crosscheck = true;
    if (options.UseDenseForSmallBody(1U))
    {
        return 11;
    }
    options.m_Crosscheck = false;
    options.m_Fault = Fault::Replay;
    if (options.UseDenseForSmallBody(1U))
    {
        return 12;
    }
    options.m_Fault = Fault::Off;
    options.m_SkippedSite = NoteSite::Store;
    if (options.UseDenseForSmallBody(1U))
    {
        return 15;
    }
    options.m_SkippedSite = NoteSite::None;
    if (!options.UseDenseForSmallBody(1U))
    {
        return 16;
    }
    options.m_Forced = true;
    if (options.UseDenseForSmallBody(1U))
    {
        return 13;
    }
    options.m_Forced = false;
    options.m_Engine = Engine::Dense;
    if (options.UseDenseForSmallBody(1U))
    {
        return 14;
    }

    return 0;
}
