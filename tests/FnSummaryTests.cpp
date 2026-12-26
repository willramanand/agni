#include "cache/FnSummary.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "model/BodyEffects.hpp"
#include "model/Function.hpp"
#include "platform/InputLimits.hpp"

namespace
{

namespace Fs = std::filesystem;
using namespace Agni;

[[noreturn]]
void Fail(const std::string& message)
{
    std::fprintf(stderr, "FnSummaryTests FAIL: %s\n", message.c_str());
    std::fflush(stderr);
    std::_Exit(1);
}

void Require(bool condition, const std::string& message)
{
    if (!condition)
    {
        Fail(message);
    }
}

auto TestDigest(unsigned char seed) -> Digest
{
    Digest digest{};
    for (size_t i = 0; i < digest.size(); ++i)
    {
        digest[i] = static_cast<unsigned char>(seed + i * 11);
    }
    return digest;
}

auto SignBody(const Digest& secret, std::string_view body, std::string_view header = "agni-fn-summary 1\n",
              std::string_view domain = "agni-fn-summary-mac-1\n") -> std::string
{
    Hasher mac(secret);
    mac.Update(domain).Update(body);
    return std::string(header) + "mac " + mac.GetHexDigest() + '\n' + std::string(body);
}

auto Field(std::string_view value) -> std::string
{
    return std::to_string(value.size()) + ':' + std::string(value);
}

auto UpperHex(std::string hex) -> std::string
{
    for (char& ch : hex)
    {
        if (ch >= 'a' && ch <= 'f')
        {
            ch = static_cast<char>(ch - 'a' + 'A');
        }
    }
    return hex;
}

auto SampleSummaryFile(const Digest& secret) -> FnSummaryFile
{
    FnSummaryFile file;
    const auto k_Ctx = FnContextDigest(secret, {"check", "target=windows-x64", "edition=3"});

    std::string embeddedSpecial = "pkg::mod::fn";
    embeddedSpecial.push_back('\0');
    embeddedSpecial += ":with space\nline2";

    FnBodyRecord first;
    first.m_StableId = "pkg::a::leaf_0";
    first.m_ContextDigest = k_Ctx;
    first.m_UnitDeclDigest = TestDigest(10);
    first.m_UpstreamDigest = TestDigest(11);
    first.m_BodyDigest = TestDigest(12);
    first.m_OwnershipKey = TestDigest(13);
    first.m_Stage = FnReuseStage::LeafA;
    first.m_IsProjection = false;
    first.m_ReplacesParameters = {};
    first.m_InferredReceiverView.m_Active = false;

    FnBodyRecord second;
    second.m_StableId = embeddedSpecial;
    second.m_ContextDigest = k_Ctx;
    second.m_UnitDeclDigest = TestDigest(20);
    second.m_UpstreamDigest = TestDigest(21);
    second.m_BodyDigest = TestDigest(22);
    second.m_OwnershipKey = TestDigest(23);
    second.m_Stage = FnReuseStage::CallsB;
    second.m_IsProjection = false;
    second.m_ReplacesParameters = {true, false, true};
    second.m_InferredReceiverView.m_Active = true;
    ReceiverViewEntry viewA;
    viewA.m_Exclusive = true;
    viewA.m_FieldNames = {"state", "items"};
    viewA.m_FieldIndices = {0, 2};
    viewA.m_Span = {123, 456}; // Must not affect serialization or equality.
    ReceiverViewEntry viewB;
    viewB.m_Exclusive = false;
    viewB.m_FieldNames = {};
    viewB.m_FieldIndices = {1};
    second.m_InferredReceiverView.m_Entries = {std::move(viewA), std::move(viewB)};
    second.m_Dependencies = {
        {FnDepFacet::Declaration, "pkg::a::leaf_0", TestDigest(30)},
        {FnDepFacet::LookupSet, "pkg::a", TestDigest(31)},
        {FnDepFacet::Ownership, "pkg::a::leaf_0", TestDigest(32)},
        {FnDepFacet::Representation, "pkg::a::State", TestDigest(33)},
        {FnDepFacet::CompileTime, "pkg::a::LIMIT", TestDigest(34)},
        {FnDepFacet::CodeAvailability, "pkg::a::helper", TestDigest(35)},
    };
    second.m_Effects = {
        {SummaryEffect::TypeInstance, "Vec<i32>", "", {"i32"}},
        {SummaryEffect::GenericCall, "pkg::a::id", "call", {"Vec<i32>", "i32"}},
        {SummaryEffect::Tuple, "Pair", "", {}},
    };

    FnBodyRecord third;
    third.m_StableId = "pkg::z::single_ret";
    third.m_ContextDigest = k_Ctx;
    third.m_UnitDeclDigest = TestDigest(40);
    third.m_UpstreamDigest = TestDigest(41);
    third.m_BodyDigest = TestDigest(42);
    third.m_OwnershipKey = TestDigest(43);
    third.m_Stage = FnReuseStage::NonProjectionSingleReturnC;
    third.m_IsProjection = true;
    third.m_ReplacesParameters = {false};

    file.m_Records = {std::move(first), std::move(second), std::move(third)};
    return file;
}

void CheckDomainsAndBounds(const Digest& secret)
{
    static_assert(k_FnSummaryVersion == 1);
    static_assert(k_FnSummaryRecordLimit == 100000);
    static_assert(k_FnSummaryDepLimit == 4096);
    Require(FnSummarySizeBound() == MetadataSizeLimit(), "size bound must equal metadata limit");
    Require(FnSummarySizeBound() > 0, "size bound must be positive");

    const std::vector<std::string> k_Fields = {"alpha", "beta", "gamma"};
    const auto k_Ctx = FnContextDigest(secret, k_Fields);
    Require(k_Ctx == FnContextDigest(secret, k_Fields), "context digest must be deterministic");
    Require(k_Ctx != FnContextDigest(TestDigest(99), k_Fields), "context digest must depend on secret");
    Require(FnContextDigest(secret, {"ab", "c"}) != FnContextDigest(secret, {"a", "bc"}),
            "context digest must be length-prefixed");
}

void CheckRoundtripAndBounds(const Digest& secret)
{
    const auto k_Bound = FnSummarySizeBound();
    const auto k_File = SampleSummaryFile(secret);

    const auto k_TextOpt = FormatFnSummaries(secret, k_File, k_Bound);
    if (!k_TextOpt)
    {
        Fail("format sample summary file");
    }
    const auto& text = *k_TextOpt;
    Require(text.starts_with("agni-fn-summary 1\n"), "header must match version 1");

    const auto k_ParsedOpt = ParseFnSummaries(secret, text, k_Bound);
    if (!k_ParsedOpt)
    {
        Fail("parse roundtrip");
    }
    Require(*k_ParsedOpt == k_File, "roundtrip equality");

    // Span offsets are intentionally omitted from the wire format.
    Require(k_ParsedOpt->m_Records[1].m_InferredReceiverView.m_Entries[0].m_Span.m_Start == 0 &&
                k_ParsedOpt->m_Records[1].m_InferredReceiverView.m_Entries[0].m_Span.m_End == 0,
            "source spans must not be serialized");

    // Exact size bound passes; one byte smaller fails.
    Require(FormatFnSummaries(secret, k_File, text.size()).has_value(), "format at exact bound");
    Require(!FormatFnSummaries(secret, k_File, text.size() - 1).has_value(), "format over bound");
    Require(ParseFnSummaries(secret, text, text.size()).has_value(), "parse at exact bound");
    Require(!ParseFnSummaries(secret, text, text.size() - 1).has_value(), "parse over bound");
    Require(!FormatFnSummaries(secret, k_File, 0).has_value(), "format with zero bound");
    Require(!ParseFnSummaries(secret, text, 0).has_value(), "parse with zero bound");

    // Empty file roundtrips cleanly.
    const FnSummaryFile k_Empty;
    const auto k_EmptyText = FormatFnSummaries(secret, k_Empty, k_Bound);
    if (!k_EmptyText)
    {
        Fail("format empty file");
    }
    const auto k_EmptyParsed = ParseFnSummaries(secret, *k_EmptyText, k_Bound);
    if (!k_EmptyParsed)
    {
        Fail("parse empty file");
    }
    Require(*k_EmptyParsed == k_Empty, "empty roundtrip equality");

    // Format rejections.
    FnSummaryFile duplicate = k_File;
    duplicate.m_Records[1].m_StableId = duplicate.m_Records[0].m_StableId;
    Require(!FormatFnSummaries(secret, duplicate, k_Bound).has_value(), "format rejects duplicate IDs");

    FnSummaryFile unsorted = k_File;
    std::swap(unsorted.m_Records[0], unsorted.m_Records[2]);
    Require(!FormatFnSummaries(secret, unsorted, k_Bound).has_value(), "format rejects unsorted IDs");

    FnSummaryFile emptyId = k_Empty;
    const FnBodyRecord k_Blank;
    emptyId.m_Records.push_back(k_Blank);
    Require(!FormatFnSummaries(secret, emptyId, k_Bound).has_value(), "format rejects empty stable ID");

    FnSummaryFile badStage = k_Empty;
    FnBodyRecord badStageRec;
    badStageRec.m_StableId = "pkg::a";
    badStageRec.m_Stage = static_cast<FnReuseStage>(9);
    badStage.m_Records.push_back(badStageRec);
    Require(!FormatFnSummaries(secret, badStage, k_Bound).has_value(), "format rejects invalid stage");

    FnSummaryFile badFacet = k_Empty;
    FnBodyRecord badFacetRec;
    badFacetRec.m_StableId = "pkg::a";
    badFacetRec.m_Dependencies.push_back({static_cast<FnDepFacet>(9), "pkg::b", TestDigest(1)});
    badFacet.m_Records.push_back(badFacetRec);
    Require(!FormatFnSummaries(secret, badFacet, k_Bound).has_value(), "format rejects invalid facet");

    FnSummaryFile badDepCount = k_Empty;
    FnBodyRecord badDepRec;
    badDepRec.m_StableId = "pkg::a";
    badDepRec.m_Dependencies.resize(k_FnSummaryDepLimit + 1, {FnDepFacet::Declaration, "pkg::b", TestDigest(1)});
    badDepCount.m_Records.push_back(badDepRec);
    Require(!FormatFnSummaries(secret, badDepCount, k_Bound).has_value(), "format rejects excessive deps");

    FnSummaryFile badEffect = k_Empty;
    FnBodyRecord badEffectRec;
    badEffectRec.m_StableId = "pkg::a";
    badEffectRec.m_Effects.push_back({SummaryEffect::Diagnostic, "x", "", {}});
    badEffect.m_Records.push_back(badEffectRec);
    Require(!FormatFnSummaries(secret, badEffect, k_Bound).has_value(), "format rejects non-replayable effect");
}

void CheckAuthenticationAndFraming(const Digest& secret)
{
    const auto k_Bound = FnSummarySizeBound();
    const auto k_File = SampleSummaryFile(secret);
    const auto k_TextOpt = FormatFnSummaries(secret, k_File, k_Bound);
    if (!k_TextOpt)
    {
        Fail("format sample");
    }
    const auto& text = *k_TextOpt;

    Require(!ParseFnSummaries(TestDigest(77), text, k_Bound).has_value(), "wrong secret rejected");
    Require(!ParseFnSummaries(secret, "", k_Bound).has_value(), "empty bytes rejected");
    Require(!ParseFnSummaries(secret, text + "x", k_Bound).has_value(), "trailing byte rejected");
    Require(!ParseFnSummaries(secret, text + "\n", k_Bound).has_value(), "trailing newline rejected");
    Require(!ParseFnSummaries(secret, text + "end\n", k_Bound).has_value(), "duplicate end rejected");

    // Flip every byte across header, MAC, body and terminator.
    for (size_t i = 0; i < text.size(); ++i)
    {
        std::string damaged = text;
        damaged[i] = static_cast<char>(static_cast<unsigned char>(damaged[i]) ^ 0x01U);
        Require(!ParseFnSummaries(secret, damaged, k_Bound).has_value(),
                "single-byte flip rejected at " + std::to_string(i));
    }

    // Truncation at key offsets.
    for (const size_t k_Len :
         {size_t{1}, size_t{17}, size_t{18}, size_t{86}, text.size() / 2, text.size() - 4, text.size() - 1})
    {
        Require(!ParseFnSummaries(secret, std::string_view(text).substr(0, k_Len), k_Bound).has_value(),
                "truncated rejected at " + std::to_string(k_Len));
    }

    // Uppercase MAC hex rejected.
    std::string upperMac = text;
    const size_t k_MacStart = std::string_view("agni-fn-summary 1\nmac ").size();
    upperMac.replace(k_MacStart, 64, UpperHex(upperMac.substr(k_MacStart, 64)));
    Require(!ParseFnSummaries(secret, upperMac, k_Bound).has_value(), "uppercase MAC rejected");
}

void CheckStrictGrammar(const Digest& secret)
{
    const auto k_Bound = FnSummarySizeBound();
    const std::string k_H = ToHex(TestDigest(15));
    const std::string k_RecPrefix =
        "rec " + Field("pkg::a") + ' ' + k_H + ' ' + k_H + ' ' + k_H + ' ' + k_H + ' ' + k_H + ' ';
    const std::string k_GoodRec = k_RecPrefix + "0 0 - 0 0 0 0\n";
    const std::string k_GoodBody = "records 1\n" + k_GoodRec + "end\n";

    Require(ParseFnSummaries(secret, SignBody(secret, k_GoodBody), k_Bound).has_value(), "baseline body parses");

    // Unsupported version and wrong MAC domain.
    Require(!ParseFnSummaries(secret, SignBody(secret, k_GoodBody, "agni-fn-summary 2\n"), k_Bound).has_value(),
            "version 2 rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, k_GoodBody, "agni-fn-summary 0\n"), k_Bound).has_value(),
            "version 0 rejected");
    Require(!ParseFnSummaries(
                 secret, SignBody(secret, k_GoodBody, "agni-fn-summary 1\n", "agni-check-manifest-mac-1\n"), k_Bound)
                 .has_value(),
            "wrong MAC domain rejected");

    // Duplicate and unsorted records.
    const std::string k_RecB =
        "rec " + Field("pkg::b") + ' ' + k_H + ' ' + k_H + ' ' + k_H + ' ' + k_H + ' ' + k_H + " 0 0 - 0 0 0 0\n";
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 2\n" + k_GoodRec + k_GoodRec + "end\n"), k_Bound)
                 .has_value(),
            "duplicate stable IDs rejected");
    Require(
        !ParseFnSummaries(secret, SignBody(secret, "records 2\n" + k_RecB + k_GoodRec + "end\n"), k_Bound).has_value(),
        "unsorted records rejected");

    // Count mismatches and overflow.
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 2\n" + k_GoodRec + "end\n"), k_Bound).has_value(),
            "short record count rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 0\n" + k_GoodRec + "end\n"), k_Bound).has_value(),
            "excess record line rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 100001\nend\n"), k_Bound).has_value(),
            "record limit exceeded rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 99999999999999999999\nend\n"), k_Bound).has_value(),
            "record count overflow rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 01\n" + k_GoodRec + "end\n"), k_Bound).has_value(),
            "leading zero count rejected");

    // Invalid enum tags, booleans, replaces bits.
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 1\n" + k_RecPrefix + "3 0 - 0 0 0 0\nend\n"), k_Bound)
                 .has_value(),
            "invalid stage tag rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 1\n" + k_RecPrefix + "0 2 - 0 0 0 0\nend\n"), k_Bound)
                 .has_value(),
            "invalid projection flag rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 2 0 0 0 0\nend\n"), k_Bound)
                 .has_value(),
            "invalid replaces bit rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 2 0 0 0\nend\n"), k_Bound)
                 .has_value(),
            "invalid view active flag rejected");
    Require(!ParseFnSummaries(secret,
                              SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 0 0 1 0\ndep 6 " + k_H + ' ' +
                                                   Field("pkg::b") + "\nend\n"),
                              k_Bound)
                 .has_value(),
            "invalid dependency facet tag rejected");
    Require(!ParseFnSummaries(
                 secret, SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 0 0 0 1\nfx diagnostic 0: 0: 0\nend\n"),
                 k_Bound)
                 .has_value(),
            "non-replayable effect rejected");
    Require(
        !ParseFnSummaries(secret, SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 0 0 4097 0\nend\n"), k_Bound)
             .has_value(),
        "excessive dep count rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 0 0 0 0\n"), k_Bound)
                 .has_value(),
            "missing end rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 0 0 0 0\nend\nextra\n"),
                              k_Bound)
                 .has_value(),
            "trailing bytes after end rejected");
    Require(!ParseFnSummaries(secret,
                              SignBody(secret, "records 1\nrec " + Field("") + ' ' + k_H + ' ' + k_H + ' ' + k_H + ' ' +
                                                   k_H + ' ' + k_H + " 0 0 - 0 0 0 0\nend\n"),
                              k_Bound)
                 .has_value(),
            "empty stable ID rejected");
    Require(!ParseFnSummaries(secret,
                              SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 0 0 1 0\ndep 0 " + k_H + ' ' +
                                                   Field("") + "\nend\n"),
                              k_Bound)
                 .has_value(),
            "empty dep target rejected");
    Require(!ParseFnSummaries(secret,
                              SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 0 0 0 1\nfx tuple 0: 0: 0 \nend\n"),
                              k_Bound)
                 .has_value(),
            "zero args with trailing space rejected");
    Require(!ParseFnSummaries(
                 secret, SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 1 1 0 0\nrve 0 0 0 \nend\n"), k_Bound)
                 .has_value(),
            "zero view indices with trailing space rejected");
    Require(!ParseFnSummaries(secret, SignBody(secret, "records 1\n" + k_RecPrefix + "0 0 - 1 1 0 0\nrve 0 0 1\nend\n"),
                              k_Bound)
                 .has_value(),
            "nonzero view index count without indices rejected");
}

void CheckReadFile(const Digest& secret)
{
    const auto k_Unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    const auto k_Dir = Fs::temp_directory_path(ec) / ("agni-fn-summary-tests-" + k_Unique);
    Require(!ec, "temp_directory_path failed");
    Fs::remove_all(k_Dir, ec);
    Fs::create_directories(k_Dir, ec);
    Require(!ec, "create_directories failed");

    const auto k_FileData = SampleSummaryFile(secret);
    const auto k_Text = FormatFnSummaries(secret, k_FileData, FnSummarySizeBound());
    if (!k_Text)
    {
        Fail("format for file read test");
    }

    const auto k_File = k_Dir / "fn-summaries";
    {
        std::ofstream out(k_File, std::ios::binary | std::ios::trunc);
        out.write(k_Text->data(), static_cast<std::streamsize>(k_Text->size()));
        Require(out.good(), "write test fn-summaries");
    }

    const auto k_Read = ReadFnSummaries(secret, k_File, k_Text->size());
    if (!k_Read)
    {
        Fail("ReadFnSummaries roundtrip");
    }
    Require(*k_Read == k_FileData, "ReadFnSummaries equality");
    Require(!ReadFnSummaries(secret, k_File, k_Text->size() - 1).has_value(), "ReadFnSummaries oversize rejected");
    Require(!ReadFnSummaries(TestDigest(55), k_File, k_Text->size()).has_value(),
            "ReadFnSummaries wrong secret rejected");
    Require(!ReadFnSummaries(secret, k_Dir / "missing", FnSummarySizeBound()).has_value(),
            "ReadFnSummaries missing file rejected");
    Require(!ReadFnSummaries(secret, k_Dir, FnSummarySizeBound()).has_value(), "ReadFnSummaries directory rejected");

    Fs::remove_all(k_Dir, ec);
}

} // namespace

auto main() -> int
{
    const auto k_Secret = TestDigest(42);
    CheckDomainsAndBounds(k_Secret);
    CheckRoundtripAndBounds(k_Secret);
    CheckAuthenticationAndFraming(k_Secret);
    CheckStrictGrammar(k_Secret);
    CheckReadFile(k_Secret);
    std::puts("FnSummary tests passed.");
    return 0;
}
