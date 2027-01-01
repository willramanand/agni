#include "borrow/options/BorrowOptions.hpp"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <thread>

#include "analysis/BorrowPolicy.hpp"
#include "borrow/Check.hpp"
#include "platform/Environment.hpp"

namespace
{
using Agni::ReadBorrowOptions;
using Agni::SetBorrowEngineForTesting;
using Agni::Borrow::Engine;
using Agni::Borrow::Fault;
using Agni::Borrow::NoteSite;

void Require(bool pass, const char* message)
{
    if (!pass)
    {
        std::cerr << "FAIL " << message << "\n";
        std::exit(1);
    }
}

void Set(const char* name, const std::string& value)
{
    Require(Agni::ProcessVariable(name, value).Apply(), name);
}

void CheckRequests()
{
    Set("AGNI_INTERNAL_BORROW_DENSE", "1");
    Set("AGNI_INTERNAL_BORROW_SMALL", "19");
    Set("AGNI_INTERNAL_SPARSE_CROSSCHECK", "1");
    Set("AGNI_INTERNAL_BORROW_SHARE", "0");
    Set("AGNI_INTERNAL_CLOSE_CHECK", "1");
    Set("AGNI_INTERNAL_LIVENESS_WORK", "1");
    Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "replay_stop");
    Set("AGNI_INTERNAL_BORROW_LOG", "first");
    const auto k_First = ReadBorrowOptions();
    Set("AGNI_INTERNAL_BORROW_DENSE", "0");
    Set("AGNI_INTERNAL_BORROW_SMALL", "20");
    Set("AGNI_INTERNAL_SPARSE_CROSSCHECK", "0");
    Set("AGNI_INTERNAL_BORROW_SHARE", "1");
    Set("AGNI_INTERNAL_CLOSE_CHECK", "0");
    Set("AGNI_INTERNAL_LIVENESS_WORK", "0");
    Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "note_store");
    Set("AGNI_INTERNAL_BORROW_LOG", "second");
    const auto k_Second = ReadBorrowOptions();
    Require(k_Second.m_Engine == Engine::Sparse, "second request still selected dense");
    Require(k_First.m_Engine == Engine::Dense && k_First.m_Crosscheck && k_First.m_ShareDisabled &&
                k_First.m_CloseCheck && k_First.m_LivenessReport && k_First.m_Fault == Fault::ReplayStop &&
                k_First.m_SkippedSite == NoteSite::None && k_First.m_SmallBodyBytes == 19 &&
                k_First.m_LogDirectory == "first",
            "first request changed");
    Require(!k_Second.m_Crosscheck && !k_Second.m_ShareDisabled && !k_Second.m_CloseCheck &&
                !k_Second.m_LivenessReport && k_Second.m_Fault == Fault::Off &&
                k_Second.m_SkippedSite == NoteSite::Store && k_Second.m_LogDirectory == "second",
            "switch leakage");
    Require(!k_Second.UseDenseForSmallBody(20), "skipped site disables dense small-body");
    Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "off");
    const auto k_Third = ReadBorrowOptions();
    Require(k_Third.UseDenseForSmallBody(20) && !k_Third.UseDenseForSmallBody(21), "body cutoff");
}

void CheckOverride()
{
    SetBorrowEngineForTesting(true);
    auto forced = ReadBorrowOptions();
    Require(forced.m_Forced && forced.m_Engine == Engine::Dense, "dense override");
    auto worker = forced;
    std::thread thread(
        [&worker]
        {
            worker = ReadBorrowOptions();
        });
    thread.join();
    Require(!worker.m_Forced && worker.m_Engine == Engine::Sparse, "override crossed threads");
    SetBorrowEngineForTesting(false);
    forced = ReadBorrowOptions();
    Require(forced.m_Engine == Engine::Sparse && !forced.UseDenseForSmallBody(1), "sparse override");
    SetBorrowEngineForTesting(std::nullopt);
    Require(ReadBorrowOptions().UseDenseForSmallBody(1), "override restoration");
}

void CheckCutoff()
{
    using Agni::Borrow::ParseSmallBodyBytes;
    for (const auto* invalid : {"", " 7", "-1", "7!", "18446744073709551615x", "18446744073709551616"})
    {
        Require(ParseSmallBodyBytes(invalid) == 2048, "cutoff fallback");
    }
    Require(ParseSmallBodyBytes("001") == 1, "cutoff leading zero");
    Require(ParseSmallBodyBytes("18446744073709551610") == 18446744073709551610ULL, "cutoff max minus 5");
    Require(ParseSmallBodyBytes("18446744073709551611") == 18446744073709551611ULL, "cutoff max minus 4");
    Require(ParseSmallBodyBytes("18446744073709551612") == 18446744073709551612ULL, "cutoff max minus 3");
    Require(ParseSmallBodyBytes("18446744073709551613") == 18446744073709551613ULL, "cutoff max minus 2");
    Require(ParseSmallBodyBytes("18446744073709551614") == 18446744073709551614ULL, "cutoff max minus 1");
    Require(ParseSmallBodyBytes("18446744073709551615") == 18446744073709551615ULL, "cutoff max");
    Set("AGNI_INTERNAL_BORROW_SMALL", "0");
    Require(!ReadBorrowOptions().UseDenseForSmallBody(0), "disabled cutoff");
    Set("AGNI_INTERNAL_BORROW_SMALL", "32");
    Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "replay");
    Require(!ReadBorrowOptions().UseDenseForSmallBody(1), "fault requires sparse");
    Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "note_store");
    Require(!ReadBorrowOptions().UseDenseForSmallBody(1), "note selector requires sparse");
    Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "off");
    Set("AGNI_INTERNAL_SPARSE_CROSSCHECK", "0");
    Require(ReadBorrowOptions().UseDenseForSmallBody(1), "normal dispatch restored");
    Set("AGNI_INTERNAL_SPARSE_CROSSCHECK", "1");
    Require(!ReadBorrowOptions().UseDenseForSmallBody(1), "crosscheck requires sparse");
}
} // namespace

auto main() -> int
{
    CheckRequests();
    CheckOverride();
    CheckCutoff();
}
