// Module summary reader harness (fast-builds P2 b4, docs/history.md#fast-builds-p2 b4
// slice 2). The summary file and its size sidecar sit in the cache slot, possibly an untrusted
// checkout: parse_summaries / parse_summary_size must never crash, throw or read past their
// bounds, whatever the bytes. Slice 2 lets an accepted summary steer the lexer (recorded body
// spans), so LexSkipping must refuse any span it cannot honour instead of misreading the text.
//
// Each input is parsed raw (nearly always refused at the MAC, as a planted file would be) and as
// a body MAC'd under the harness secret (so the grammar after the MAC is reached). An accepted
// file formats back to exactly its bytes (one canonical encoding), stays within the unit /
// function bounds and is refused by a foreign secret. Every accepted unit's spans are then lexed
// against the input itself as source text: LexSkipping either refuses or yields tokens whose
// placeholders sit exactly on the spans, in order.
//
// With AGNI_LIBFUZZER this is a libFuzzer target (Linux, scripts/build-linux.sh --fuzz). Without
// it a replay main runs every file of the given directories (ctest fuzz-replay-summary over
// tests/fuzz/summary/): files named accept-* must parse as raw bytes, refuse-* must not.
// `agni-fuzz-summary --write-seeds <dir>` regenerates the seed corpus.

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "diagnostics/Recovery.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/BodySummary.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{
using Agni::Digest;

constexpr auto MakeKey(unsigned char seed) noexcept -> Digest
{
    Digest key{};
    for (size_t i = 0; i < key.size(); ++i)
    {
        key[i] = static_cast<unsigned char>(size_t{seed} * 31 + i);
    }
    return key;
}
constexpr Digest k_Secret = MakeKey(1);
constexpr Digest k_Foreign = MakeKey(2);

void Require(bool condition, const char* what)
{
    if (!condition)
    {
        std::fprintf(stderr, "fuzz_summary: %s\n", what);
        std::abort();
    }
}

auto Sign(const Digest& key, std::string_view body) -> std::string
{
    Agni::Hasher mac(key);
    mac.Update("agni-summary-mac-4\n").Update(body);
    return "agni-summary-4\nmac " + mac.GetHexDigest() + '\n' + std::string(body);
}

// The spans one accepted unit records, lexed against `text`.
void LexSpans(const Agni::UnitSummary& unit, std::string_view text)
{
    std::vector<Agni::Span> spans;
    for (const auto& f : unit.m_Functions)
    {
        if (f.m_BodyEnd != 0)
        {
            spans.push_back({f.m_BodyStart, f.m_BodyEnd});
        }
    }
    Agni::Source source;
    source.m_Path = "fuzz.agni";
    source.m_Text = std::string(text);
    Agni::ClearThreadBail();
    auto tokens = Agni::LexSkipping(source, spans);
    if (Agni::HasThreadBail())
    {
        Agni::ClearThreadBail();
        return; // a lex error in the text between spans: a diagnostic, not a crash
    }
    if (!tokens)
    {
        return;
    }
    size_t at = 0;
    for (const auto& token : *tokens)
    {
        if (token.m_Text != Agni::k_LazyBodyText)
        {
            continue;
        }
        Require(at < spans.size() && token.m_Span.m_Start == spans[at].m_Start && token.m_Span.m_End == spans[at].m_End,
                "a placeholder off its span");
        ++at;
    }
    Require(at == spans.size(), "a span lexed without its placeholder");
}

auto Exercise(std::string_view bytes) -> bool
{
    const auto k_Parsed = Agni::ParseSummaries(k_Secret, bytes, bytes.size());
    if (!k_Parsed)
    {
        return false;
    }
    Require(k_Parsed->m_Units.size() <= Agni::k_SummaryUnitLimit, "accepted over the unit bound");
    const bool k_HasV5Section = std::any_of(k_Parsed->m_Units.begin(), k_Parsed->m_Units.end(),
                                            [](const Agni::UnitSummary& unit)
                                            {
                                                return !unit.m_SurfaceDeps.empty() || !unit.m_InferredViews.empty();
                                            });
    const auto k_Formatted = Agni::FormatSummaries(k_Secret, *k_Parsed);
    const bool k_IsV4 = bytes.starts_with("agni-summary-4\n");
    const bool k_IsV5WithSection = bytes.starts_with("agni-summary-5\n") && k_HasV5Section;
    if (k_IsV4 || k_IsV5WithSection)
    {
        Require(k_Formatted == bytes, "accepted bytes are not the canonical encoding");
    }
    else
    {
        // Accepted noncanonical header (legacy v3, or v5 without sdep/irv): must normalize to v4
        // with an identical body and round-trip idempotently.
        const auto k_BodyOffset = [](std::string_view text) -> size_t
        {
            const auto k_FirstNl = text.find('\n');
            if (k_FirstNl == std::string_view::npos)
            {
                return std::string_view::npos;
            }
            const auto k_SecondNl = text.find('\n', k_FirstNl + 1);
            return k_SecondNl == std::string_view::npos ? std::string_view::npos : k_SecondNl + 1;
        };
        const size_t k_RawBody = k_BodyOffset(bytes);
        const size_t k_FmtBody = k_BodyOffset(k_Formatted);
        Require(k_RawBody != std::string_view::npos && k_FmtBody != std::string_view::npos &&
                    bytes.substr(k_RawBody) == k_Formatted.substr(k_FmtBody),
                "accepted noncanonical version changed the body on re-encode");
        Require(k_Formatted.starts_with("agni-summary-4\n"),
                "noncanonical version without v5 sections did not normalize to v4");
        const auto k_Reparsed = Agni::ParseSummaries(k_Secret, k_Formatted, k_Formatted.size());
        Require(k_Reparsed.has_value(), "canonical re-encoding did not re-parse");
        if (k_Reparsed.has_value())
        {
            Require(Agni::FormatSummaries(k_Secret, *k_Reparsed) == k_Formatted,
                    "canonical re-encoding is not idempotent");
        }
    }
    Require(!Agni::ParseSummaries(k_Foreign, bytes, bytes.size()), "a foreign secret accepted it");
    Require(!bytes.empty() && !Agni::ParseSummaries(k_Secret, bytes, bytes.size() - 1), "accepted over the byte bound");
    for (const auto& unit : k_Parsed->m_Units)
    {
        Require(unit.m_Functions.size() <= Agni::k_SummaryFunctionLimit, "accepted over the function bound");
        LexSpans(unit, bytes);
    }
    return true;
}

auto ExerciseSize(std::string_view bytes) -> bool
{
    const auto k_Size = Agni::ParseSummarySize(k_Secret, bytes);
    if (!k_Size)
    {
        return false;
    }
    Require(Agni::FormatSummarySize(k_Secret, *k_Size) == bytes, "size: not canonical");
    Require(!Agni::ParseSummarySize(k_Foreign, bytes), "size: a foreign secret accepted it");
    return true;
}

auto RawOutcome() -> std::optional<bool>&
{
    static std::optional<bool> value; // the replay main reads the last raw result
    return value;
}
auto RawSizeOutcome() -> std::optional<bool>&
{
    static std::optional<bool> value; // ... and the last raw size-sidecar result
    return value;
}
} // namespace

extern "C" auto LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) -> int
{
    std::string bytes(size, '\0');
    if (size > 0)
    {
        std::memcpy(bytes.data(), data, size);
    }
    const std::string_view k_Bytes(bytes);
    RawOutcome() = Exercise(k_Bytes);
    (void)Exercise(Sign(k_Secret, k_Bytes));
    RawSizeOutcome() = ExerciseSize(k_Bytes);
    return 0;
}

#ifndef AGNI_LIBFUZZER
namespace
{
auto WriteSeeds(const std::filesystem::path& directory) -> int
{
    namespace Fs = std::filesystem;
    std::error_code ec;
    Fs::create_directories(directory, ec);
    if (ec)
    {
        std::fprintf(stderr, "fuzz_summary: %s\n", ec.message().c_str());
        return 1;
    }
    const auto k_Put = [&](const std::string& name, const std::string& bytes)
    {
        if (const auto k_Wrote = Agni::TryWriteWholeFile(directory / name, bytes); !k_Wrote)
        {
            std::fprintf(stderr, "fuzz_summary: %s\n", k_Wrote.error().c_str());
            std::exit(1);
        }
    };
    Agni::SummaryFile valid;
    Agni::SummaryFunction lazy{2, "agni_fn_lib$f", {true, false}};
    lazy.m_BodyStart = 3;
    lazy.m_BodyEnd = 9;
    valid.m_Units.push_back({MakeKey(10), MakeKey(11), MakeKey(12), {{0, "agni_fn_lib$a", {}}, lazy}, {}, {}, {}, {}});
    valid.m_Units.push_back({MakeKey(13), MakeKey(11), MakeKey(14), {}, {MakeKey(10)}, {}, {}, {}});
    const auto k_Text = Agni::FormatSummaries(k_Secret, valid);
    const auto k_P = Agni::ToHex(MakeKey(20));
    const auto k_I = Agni::ToHex(MakeKey(21));
    const auto k_S = Agni::ToHex(MakeKey(22));
    const auto k_Unit = "unit " + k_P + ' ' + k_I + ' ' + k_S + ' ';
    k_Put("accept-valid", k_Text);
    k_Put("accept-empty-body", Sign(k_Secret, ""));
    k_Put("accept-span-limit", Sign(k_Secret, k_Unit + "1\nfn 0 - 0:4294967295 1:a\n"));
    // A span on this very file's bytes (the harness lexes accepted spans against the input).
    k_Put("accept-span-on-brace", Sign(k_Secret, k_Unit + "1\nfn 0 - 0:1 1:a\n"));
    k_Put("refuse-empty", "");
    k_Put("refuse-truncated", k_Text.substr(0, k_Text.size() - 1));
    k_Put("refuse-foreign-secret", Agni::FormatSummaries(k_Foreign, valid));
    k_Put("refuse-v1-header", "agni-summary-1\nmac " + std::string(64, '0') + '\n');
    auto badMac = k_Text;
    badMac[20] = badMac[20] == '0' ? '1' : '0';
    k_Put("refuse-bad-mac", badMac);
    k_Put("refuse-span-empty", Sign(k_Secret, k_Unit + "1\nfn 0 - 4:4 1:a\n"));
    k_Put("refuse-span-reversed", Sign(k_Secret, k_Unit + "1\nfn 0 - 9:4 1:a\n"));
    k_Put("refuse-span-over-limit", Sign(k_Secret, k_Unit + "1\nfn 0 - 0:4294967296 1:a\n"));
    k_Put("refuse-span-missing", Sign(k_Secret, k_Unit + "1\nfn 0 - 1:a\n"));
    k_Put("refuse-duplicate-source",
          Sign(k_Secret, k_Unit + "0\nunit " + Agni::ToHex(MakeKey(23)) + ' ' + k_I + ' ' + k_S + " 0\n"));
    k_Put("refuse-index-order", Sign(k_Secret, k_Unit + "2\nfn 1 - - 1:a\nfn 1 - - 1:b\n"));
    k_Put("refuse-crlf", Sign(k_Secret, k_Unit + "0\r\n"));
    k_Put("refuse-v2-header", "agni-summary-2\nmac " + std::string(64, '0') + '\n');
    k_Put("refuse-dep-order", Sign(k_Secret, k_Unit + "0\ndep " + k_S + "\ndep " + k_P + '\n'));
    // P2 a7: a unit never copies from itself (summary_copies), so a self dep is forged.
    k_Put("refuse-dep-self", Sign(k_Secret, k_Unit + "0\ndep " + k_P + '\n'));
    k_Put("accept-size-valid", Agni::FormatSummarySize(k_Secret, 4096));
    k_Put("refuse-size-foreign", Agni::FormatSummarySize(k_Foreign, 4096));
    k_Put("refuse-size-leading-zero", "agni-summary-size-1 04096 " + std::string(64, '0') + '\n');
    std::printf("wrote seeds to %s\n", directory.string().c_str());
    return 0;
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    namespace Fs = std::filesystem;
    size_t inputs = 0;
    size_t accepted = 0;
    size_t refused = 0;
    const auto k_Replay = [&](const Fs::path& path)
    {
        const auto k_Text = Agni::TryReadWholeFile(path);
        if (!k_Text)
        {
            std::fprintf(stderr, "input %zu failed to read: %s\n", inputs + 1, k_Text.error().c_str());
            std::exit(1);
        }
        std::vector<uint8_t> bytes(k_Text->size());
        if (!bytes.empty())
        {
            std::memcpy(bytes.data(), k_Text->data(), k_Text->size());
        }
        LLVMFuzzerTestOneInput(bytes.data(), bytes.size());
        ++inputs;
        const auto k_Name = path.filename().string();
        const auto& outcome = k_Name.find("-size-") != std::string::npos ? RawSizeOutcome() : RawOutcome();
        if (k_Name.starts_with("accept-"))
        {
            ++accepted;
            if (!outcome.value_or(false))
            {
                std::fprintf(stderr, "%s: must parse\n", path.string().c_str());
                std::exit(1);
            }
        }
        else if (k_Name.starts_with("refuse-"))
        {
            ++refused;
            if (outcome.value_or(true))
            {
                std::fprintf(stderr, "%s: must be refused\n", path.string().c_str());
                std::exit(1);
            }
        }
    };
    if (argc == 3 && std::string_view(argv[1]) == "--write-seeds")
    {
        return WriteSeeds(argv[2]);
    }
    for (int i = 1; i < argc; ++i)
    {
        const Fs::path k_Path = argv[i];
        std::error_code ec;
        if (Fs::is_directory(k_Path, ec))
        {
            for (Fs::recursive_directory_iterator it(k_Path, ec), end; !ec && it != end; it.increment(ec))
            {
                std::error_code fileEc;
                if (it->is_regular_file(fileEc))
                {
                    k_Replay(it->path());
                }
            }
            if (ec)
            {
                std::fprintf(stderr, "input %zu failed to walk %s: %s\n", inputs + 1, k_Path.string().c_str(),
                             ec.message().c_str());
                return 1;
            }
        }
        else
        {
            k_Replay(k_Path);
        }
    }
    std::printf("replayed %zu inputs (%zu accept, %zu refuse)\n", inputs, accepted, refused);
    return inputs && accepted && refused ? 0 : 1;
}
#endif
