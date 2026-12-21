// Build cache manifest parser harness (fast-builds P1c 14c). The manifest sits in the cache
// directory, possibly an untrusted checkout: parse_manifest must never crash, throw or read past
// its bounds, whatever the bytes.
//
// Each input is parsed twice: as raw manifest bytes (nearly always refused at the MAC, as a
// planted file would be) and as a body MAC'd under the harness secret (so the grammar after the
// MAC is reached too). Either way, a manifest that is accepted holds at most the entry bound and
// formats back to exactly the bytes it was parsed from (one canonical encoding: no second
// spelling of the same entries can be smuggled past the parser), and a foreign secret never
// accepts it.
//
// With AGNI_LIBFUZZER this is a libFuzzer target (Linux, scripts/build-linux.sh --fuzz). Without
// it a replay main runs every file of the given directories (ctest fuzz-replay-manifest over
// tests/fuzz/manifest/): files named accept-* must parse as raw bytes, refuse-* must not.
// `agni-fuzz-manifest --write-seeds <dir>` regenerates the seed corpus.
//
// P1c 15: every input also goes through parse_input_manifest (the no-op input manifest, same
// directory, same trust) with the same contract: raw and MAC'd under the harness secret, under a
// small byte bound and the real one; accepted means canonical and refused by a foreign secret.
// Seeds named accept-input-* / refuse-input-* are checked against the raw input-manifest parse.

#include "base/Digest.hpp"
#include "cache/InputManifest.hpp"
#include "cache/Manifest.hpp"
#include "base/Hash.hpp"
#include "platform/Files.hpp"
#include "source/InputProbe.hpp"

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
// Small enough that the corpus can hold an over-bound manifest; the harness also parses with
// the real limit.
constexpr size_t k_SmallBound = 3;

void Require(bool condition, const char* what)
{
    if (!condition)
    {
        std::fprintf(stderr, "fuzz_manifest: %s\n", what);
        std::abort();
    }
}

auto Sign(const Digest& key, std::string_view body) -> std::string
{
    Agni::Hasher mac(key);
    mac.Update("agni-cgu-manifest-mac-1\n").Update(body);
    return "agni-cgu-manifest 4\nmac " + mac.GetHexDigest() + '\n' + std::string(body);
}

// Parses `bytes` under both bounds and checks every accepted manifest. Returns whether the
// small-bound parse accepted it.
auto Exercise(std::string_view bytes) -> bool
{
    bool acceptedSmall = false;
    for (const size_t k_Bound : {k_SmallBound, Agni::k_ManifestEntryLimit})
    {
        const auto k_Parsed = Agni::ParseManifest(k_Secret, bytes, k_Bound);
        if (!k_Parsed)
        {
            continue;
        }
        Require(k_Parsed->m_Cgus.size() <= k_Bound, "accepted more entries than the bound");
        const auto k_Text = Agni::FormatManifest(k_Secret, *k_Parsed);
        Require(k_Text && *k_Text == bytes, "accepted bytes are not the canonical encoding");
        Require(!Agni::ParseManifest(k_Foreign, bytes, k_Bound), "a foreign secret accepted it");
        acceptedSmall = acceptedSmall || k_Bound == k_SmallBound;
    }
    return acceptedSmall;
}

// Input manifest (P1c 15): small enough for an over-bound corpus file.
constexpr size_t k_SmallInputBound = 1024;

auto SignInput(const Digest& key, std::string_view body) -> std::string
{
    Agni::Hasher mac(key);
    mac.Update("agni-input-manifest-mac-1\n").Update(body);
    return "agni-input-manifest 1\nmac " + mac.GetHexDigest() + '\n' + std::string(body);
}

auto ExerciseInput(std::string_view bytes) -> bool
{
    bool acceptedSmall = false;
    for (const size_t k_Bound : {k_SmallInputBound, Agni::InputManifestSizeBound()})
    {
        const auto k_Parsed = Agni::ParseInputManifest(k_Secret, bytes, k_Bound);
        if (!k_Parsed)
        {
            continue;
        }
        Require(bytes.size() <= k_Bound, "input: accepted more bytes than the bound");
        Require(!k_Parsed->m_Files.empty() && k_Parsed->m_CguCount <= Agni::k_ManifestEntryLimit,
                "input: accepted an unwritable manifest");
        const auto k_Text = Agni::FormatInputManifest(k_Secret, *k_Parsed, k_Bound);
        Require(k_Text && *k_Text == bytes, "input: accepted bytes are not the canonical encoding");
        Require(!Agni::ParseInputManifest(k_Foreign, bytes, k_Bound), "input: a foreign secret accepted it");
        acceptedSmall = acceptedSmall || k_Bound == k_SmallInputBound;
    }
    return acceptedSmall;
}

auto RawOutcome() -> std::optional<bool>&
{
    static std::optional<bool> value; // the replay main reads the last raw result
    return value;
}
auto RawInputOutcome() -> std::optional<bool>&
{
    static std::optional<bool> value; // ... and the last raw input-manifest result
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
    RawInputOutcome() = ExerciseInput(k_Bytes);
    (void)ExerciseInput(SignInput(k_Secret, k_Bytes));
    return 0;
}

#ifndef AGNI_LIBFUZZER
namespace
{
auto Line(const Digest& key, const Digest& digest, std::string_view size) -> std::string
{
    return "cgu " + Agni::ToHex(key) + ' ' + Agni::ToHex(digest) + ' ' + std::string(size) + '\n';
}
template <class Put>
void WriteInputSeeds(const Put& put)
{
    Agni::InputManifest valid;
    valid.m_Context = MakeKey(60);
    valid.m_Output = "out/app.exe";
    valid.m_CguManifest = MakeKey(61);
    valid.m_CguCount = 3;
    valid.m_Executable = MakeKey(62);
    valid.m_Files.push_back({"main.agni", 42, MakeKey(63)});
    valid.m_Files.push_back({"dep 1:\n.agni", Agni::k_ObjectSizeLimit, MakeKey(64)});
    valid.m_Probes.push_back({Agni::InputProbe::Kind::Exists, "dep.crn", "", "0"});
    valid.m_Probes.push_back({Agni::InputProbe::Kind::Equivalent, "a", "b", "1"});
    const auto k_Formatted = Agni::FormatInputManifest(k_Secret, valid, k_SmallInputBound);
    if (!k_Formatted.has_value())
    {
        Require(false, "failed to format valid input manifest seed");
        return;
    }
    const auto& text = *k_Formatted;
    const auto k_Head = "context " + Agni::ToHex(MakeKey(60)) + "\noutput 0:\ncgus " + Agni::ToHex(MakeKey(61)) +
                        " 0\nexe " + Agni::ToHex(MakeKey(62)) + '\n';
    const auto k_File = "file " + Agni::ToHex(MakeKey(63)) + " 1 9:main.agni\n";
    put("accept-input-valid", text);
    put("accept-input-minimal", SignInput(k_Secret, k_Head + k_File + "end\n"));
    put("refuse-input-truncated", text.substr(0, text.size() - 1));
    put("refuse-input-empty", "");
    put("refuse-input-header-only", "agni-input-manifest 1\n");
    auto badMac = text;
    badMac[26] = badMac[26] == '0' ? '1' : '0';
    put("refuse-input-bad-mac", badMac);
    const auto k_ForeignText = Agni::FormatInputManifest(k_Foreign, valid, k_SmallInputBound);
    if (!k_ForeignText.has_value())
    {
        Require(false, "failed to format foreign input manifest seed");
        return;
    }
    put("refuse-input-foreign-secret", *k_ForeignText);
    put("refuse-input-cgu-mac", Sign(k_Secret, k_Head + k_File + "end\n"));
    auto padded = text;
    padded.resize(k_SmallInputBound + 1, '\n');
    put("refuse-input-oversized", padded);
    put("refuse-input-no-files", SignInput(k_Secret, k_Head + "end\n"));
    put("refuse-input-no-end", SignInput(k_Secret, k_Head + k_File));
    put("refuse-input-field-overrun",
        SignInput(k_Secret, k_Head + "file " + Agni::ToHex(MakeKey(63)) + " 1 99:main.agni\nend\n"));
    put("refuse-input-size-over-limit",
        SignInput(k_Secret, k_Head + "file " + Agni::ToHex(MakeKey(63)) + ' ' +
                                std::to_string(Agni::k_ObjectSizeLimit + 1) + " 9:main.agni\nend\n"));
    put("refuse-input-leading-zero",
        SignInput(k_Secret, k_Head + "file " + Agni::ToHex(MakeKey(63)) + " 01 9:main.agni\nend\n"));
    put("refuse-input-probe-kind", SignInput(k_Secret, k_Head + k_File + "probe z 1:a 0: 1:0\nend\n"));
    put("refuse-input-probe-first", SignInput(k_Secret, k_Head + "probe e 1:a 0: 1:0\n" + k_File + "end\n"));
    put("refuse-input-crlf",
        SignInput(k_Secret, k_Head + "file " + Agni::ToHex(MakeKey(63)) + " 1 9:main.agni\r\nend\n"));
    put("refuse-input-trailing-bytes", SignInput(k_Secret, k_Head + k_File + "end\nx"));
    put("refuse-input-cgu-count",
        SignInput(k_Secret, "context " + Agni::ToHex(MakeKey(60)) + "\noutput 0:\ncgus " + Agni::ToHex(MakeKey(61)) +
                                ' ' + std::to_string(Agni::k_ManifestEntryLimit + 1) + "\nexe " +
                                Agni::ToHex(MakeKey(62)) + '\n' + k_File + "end\n"));
}
auto WriteSeeds(const std::filesystem::path& directory) -> int
{
    namespace Fs = std::filesystem;
    std::error_code ec;
    Fs::create_directories(directory, ec);
    if (ec)
    {
        std::fprintf(stderr, "input 1 escaped with an exception: %s\n", ec.message().c_str());
        return 1;
    }
    const auto k_Put = [&](const std::string& name, const std::string& bytes)
    {
        if (const auto k_Wrote = Agni::TryWriteWholeFile(directory / name, bytes); !k_Wrote)
        {
            std::fprintf(stderr, "input 1 escaped with an exception: %s\n", k_Wrote.error().c_str());
            std::exit(1);
        }
    };
    Agni::Manifest valid;
    for (unsigned char i = 0; i < k_SmallBound; ++i)
    {
        valid.m_Cgus.push_back(
            {MakeKey(static_cast<unsigned char>(10 + i)), MakeKey(static_cast<unsigned char>(20 + i)), 4096u + i});
    }
    valid.m_Executable = MakeKey(30);
    const auto k_Formatted = Agni::FormatManifest(k_Secret, valid);
    if (!k_Formatted.has_value())
    {
        Require(false, "failed to format valid manifest seed");
        return 1;
    }
    const auto& text = *k_Formatted;
    const auto k_Exe = "exe " + Agni::ToHex(MakeKey(30)) + '\n';
    const auto k_Key = MakeKey(40);
    const auto k_Digest = MakeKey(41);
    const auto k_Hex = Agni::ToHex(k_Key);
    k_Put("accept-valid", text);
    k_Put("accept-no-cgus", Sign(k_Secret, k_Exe));
    k_Put("accept-size-limit", Sign(k_Secret, Line(k_Key, k_Digest, std::to_string(Agni::k_ObjectSizeLimit)) + k_Exe));
    k_Put("refuse-truncated", text.substr(0, text.size() - 1));
    k_Put("refuse-empty", "");
    k_Put("refuse-header-only", "agni-cgu-manifest 4\n");
    auto padded = text;
    padded.resize(Agni::ManifestSizeBound(k_SmallBound) + 1, '\n');
    k_Put("refuse-oversized", padded);
    std::string four;
    for (unsigned char i = 0; i <= k_SmallBound; ++i)
    {
        four += Line(MakeKey(static_cast<unsigned char>(50 + i)), k_Digest, "1");
    }
    k_Put("refuse-over-entry-bound", Sign(k_Secret, four + k_Exe));
    auto badMac = text;
    badMac[24] = badMac[24] == '0' ? '1' : '0';
    k_Put("refuse-bad-mac", badMac);
    const auto k_ForeignText = Agni::FormatManifest(k_Foreign, valid);
    if (!k_ForeignText.has_value())
    {
        Require(false, "failed to format foreign manifest seed");
        return 1;
    }
    k_Put("refuse-foreign-secret", *k_ForeignText);
    k_Put("refuse-duplicate-keys", Sign(k_Secret, Line(k_Key, k_Digest, "1") + Line(k_Key, MakeKey(42), "2") + k_Exe));
    auto nonHex = k_Hex;
    nonHex[7] = 'g';
    k_Put("refuse-non-hex", Sign(k_Secret, "cgu " + nonHex + ' ' + Agni::ToHex(k_Digest) + " 1\n" + k_Exe));
    auto upper = k_Hex;
    upper[0] = 'A';
    k_Put("refuse-upper-hex", Sign(k_Secret, "cgu " + upper + ' ' + Agni::ToHex(k_Digest) + " 1\n" + k_Exe));
    k_Put("refuse-size-over-limit",
          Sign(k_Secret, Line(k_Key, k_Digest, std::to_string(Agni::k_ObjectSizeLimit + 1)) + k_Exe));
    k_Put("refuse-leading-zero", Sign(k_Secret, Line(k_Key, k_Digest, "01") + k_Exe));
    k_Put("refuse-path", Sign(k_Secret, "cgu ../" + k_Hex.substr(3) + ' ' + Agni::ToHex(k_Digest) + " 1\n" + k_Exe));
    k_Put("refuse-missing-exe", Sign(k_Secret, Line(k_Key, k_Digest, "1")));
    k_Put("refuse-trailing-bytes", Sign(k_Secret, k_Exe + "x"));
    k_Put("refuse-crlf", Sign(k_Secret, "cgu " + k_Hex + ' ' + Agni::ToHex(k_Digest) + " 1\r\n" + k_Exe));
    WriteInputSeeds(k_Put);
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
    const auto k_Replay = [&](const Fs::path& path) -> bool
    {
        const auto k_Text = Agni::TryReadWholeFile(path);
        if (!k_Text)
        {
            std::fprintf(stderr, "input %zu escaped with an exception: %s\n", inputs + 1, k_Text.error().c_str());
            return false;
        }
        std::vector<uint8_t> bytes(k_Text->size());
        if (!bytes.empty())
        {
            std::memcpy(bytes.data(), k_Text->data(), k_Text->size());
        }
        LLVMFuzzerTestOneInput(bytes.data(), bytes.size());
        ++inputs;
        const auto k_Name = path.filename().string();
        const auto& outcome = k_Name.find("-input-") != std::string::npos ? RawInputOutcome() : RawOutcome();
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
        return true;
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
            const Fs::recursive_directory_iterator k_End;
            for (Fs::recursive_directory_iterator it(k_Path, ec); !ec && it != k_End; it.increment(ec))
            {
                std::error_code fileEc;
                if (it->is_regular_file(fileEc) && !k_Replay(it->path()))
                {
                    return 1;
                }
            }
            if (ec)
            {
                std::fprintf(stderr, "input %zu escaped with an exception: %s\n", inputs + 1, ec.message().c_str());
                return 1;
            }
        }
        else if (!k_Replay(k_Path))
        {
            return 1;
        }
    }
    std::printf("replayed %zu inputs (%zu accept, %zu refuse)\n", inputs, accepted, refused);
    return inputs && accepted && refused ? 0 : 1;
}
#endif
