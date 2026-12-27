#include "cache/CheckManifest.hpp"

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
#include "cache/InputManifest.hpp"
#include "cache/Manifest.hpp"
#include "platform/InputLimits.hpp"
#include "source/InputProbe.hpp"

namespace
{

namespace Fs = std::filesystem;
using namespace Agni;

[[noreturn]]
void Fail(const std::string& message)
{
    std::fprintf(stderr, "CheckManifestTests FAIL: %s\n", message.c_str());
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
        digest[i] = static_cast<unsigned char>(seed + i * 7);
    }
    return digest;
}

auto SignCheckBody(const Digest& secret, std::string_view body, std::string_view header = "agni-check-manifest 1\n",
                   std::string_view domain = "agni-check-manifest-mac-1\n") -> std::string
{
    Hasher mac(secret);
    mac.Update(domain).Update(body);
    return std::string(header) + "mac " + mac.GetHexDigest() + '\n' + std::string(body);
}

auto Field(std::string_view value) -> std::string
{
    return std::to_string(value.size()) + ':' + std::string(value);
}

auto SampleManifest(const Digest& secret) -> CheckManifest
{
    CheckManifest manifest;
    manifest.m_Context = CheckContextDigest(secret, {"check", "target=windows-x64", "edition=1"});
    manifest.m_Policy = CheckPolicyDigest(secret, {"warnings=default", "lints=on"});
    manifest.m_CompleteSuccess = true;

    std::string embeddedNull = "c/b";
    embeddedNull.push_back('\0');
    embeddedNull += "c.agni";

    manifest.m_Files = {
        {"a/main.agni", 0, TestDigest(10)},
        {"b/colon:name\nline2.agni", 4096, TestDigest(20)},
        {embeddedNull, k_ObjectSizeLimit, TestDigest(30)},
        {"z/space name.agni", 123, TestDigest(40)},
    };
    manifest.m_Probes = {
        {InputProbe::Kind::Exists, "a/main.agni", "", "1"},
        {InputProbe::Kind::Regular, "a/main.agni", "", "1"},
        {InputProbe::Kind::Directory, "a", "", "1"},
        {InputProbe::Kind::Canonical, "a/./main.agni", "", "a/main.agni"},
        {InputProbe::Kind::WeaklyCanonical, "a/missing.agni", "", "a/missing.agni"},
        {InputProbe::Kind::Equivalent, "a/main.agni", "b/colon:name\nline2.agni", "0"},
        {InputProbe::Kind::DirListing, "a", "", "main.agni:r\n"},
    };
    return manifest;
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

void CheckDomainsAndDigests(const Digest& secret)
{
    static_assert(k_CheckManifestVersion == 1);
    Require(CheckManifestSizeBound() == MetadataSizeLimit(), "size bound must equal metadata limit");
    Require(CheckManifestSizeBound() > 0, "size bound must be positive");

    const std::vector<std::string> k_Fields = {"alpha", "beta", "gamma"};
    const auto k_Ctx = CheckContextDigest(secret, k_Fields);
    const auto k_Pol = CheckPolicyDigest(secret, k_Fields);
    const auto k_Inp = InputContext(secret, k_Fields);

    Require(k_Ctx == CheckContextDigest(secret, k_Fields), "context digest must be deterministic");
    Require(k_Pol == CheckPolicyDigest(secret, k_Fields), "policy digest must be deterministic");
    Require(k_Ctx != k_Pol, "context and policy digests must be domain-separated");
    Require(k_Ctx != k_Inp, "context digest must be domain-separated from InputContext");
    Require(k_Pol != k_Inp, "policy digest must be domain-separated from InputContext");

    const auto k_OtherSecret = TestDigest(99);
    Require(k_Ctx != CheckContextDigest(k_OtherSecret, k_Fields), "context digest must depend on secret");
    Require(k_Pol != CheckPolicyDigest(k_OtherSecret, k_Fields), "policy digest must depend on secret");

    // Length prefixing prevents boundary confusion between adjacent fields.
    Require(CheckContextDigest(secret, {"ab", "c"}) != CheckContextDigest(secret, {"a", "bc"}),
            "context digest must be length-prefixed");
    Require(CheckPolicyDigest(secret, {"ab", "c"}) != CheckPolicyDigest(secret, {"a", "bc"}),
            "policy digest must be length-prefixed");
    Require(CheckContextDigest(secret, {}) != CheckPolicyDigest(secret, {}),
            "empty field lists remain domain-separated");
}

void CheckRoundtripAndBounds(const Digest& secret)
{
    const auto k_Bound = CheckManifestSizeBound();
    const auto k_Manifest = SampleManifest(secret);

    const auto k_TextOpt = FormatCheckManifest(secret, k_Manifest, k_Bound);
    if (!k_TextOpt)
    {
        Fail("format valid manifest");
    }
    const auto& text = *k_TextOpt;
    Require(text.starts_with("agni-check-manifest 1\n"), "header must match format version 1");

    const auto k_Parsed = ParseCheckManifest(secret, text, k_Bound);
    if (!k_Parsed)
    {
        Fail("parse roundtrip");
    }
    Require(*k_Parsed == k_Manifest, "roundtrip equality");

    // Exact boundary passes; one byte smaller fails for both format and parse.
    Require(FormatCheckManifest(secret, k_Manifest, text.size()).has_value(), "format at exact size bound");
    Require(!FormatCheckManifest(secret, k_Manifest, text.size() - 1).has_value(), "format over size bound");
    Require(ParseCheckManifest(secret, text, text.size()).has_value(), "parse at exact size bound");
    Require(!ParseCheckManifest(secret, text, text.size() - 1).has_value(), "parse over size bound");
    Require(!FormatCheckManifest(secret, k_Manifest, 0).has_value(), "format with zero bound");
    Require(!ParseCheckManifest(secret, text, 0).has_value(), "parse with zero bound");

    // Minimal valid manifest: single file, zero probes.
    CheckManifest minimal;
    minimal.m_Context = TestDigest(1);
    minimal.m_Policy = TestDigest(2);
    minimal.m_CompleteSuccess = true;
    minimal.m_Files = {{"entry.agni", 1, TestDigest(3)}};
    const auto k_MinText = FormatCheckManifest(secret, minimal, k_Bound);
    if (!k_MinText)
    {
        Fail("format minimal manifest");
    }
    const auto k_MinParsed = ParseCheckManifest(secret, *k_MinText, k_Bound);
    Require(k_MinParsed.has_value() && *k_MinParsed == minimal, "minimal roundtrip");

    // Format rejections.
    CheckManifest incomplete = minimal;
    incomplete.m_CompleteSuccess = false;
    Require(!FormatCheckManifest(secret, incomplete, k_Bound).has_value(), "format rejects complete=false");

    CheckManifest emptyFiles = minimal;
    emptyFiles.m_Files.clear();
    Require(!FormatCheckManifest(secret, emptyFiles, k_Bound).has_value(), "format rejects empty files");

    CheckManifest unsorted = minimal;
    unsorted.m_Files = {{"b.agni", 1, TestDigest(3)}, {"a.agni", 1, TestDigest(4)}};
    Require(!FormatCheckManifest(secret, unsorted, k_Bound).has_value(), "format rejects unsorted files");

    CheckManifest duplicate = minimal;
    duplicate.m_Files = {{"a.agni", 1, TestDigest(3)}, {"a.agni", 2, TestDigest(4)}};
    Require(!FormatCheckManifest(secret, duplicate, k_Bound).has_value(), "format rejects duplicate files");

    CheckManifest oversizeFile = minimal;
    oversizeFile.m_Files[0].m_Size = k_ObjectSizeLimit + 1;
    Require(!FormatCheckManifest(secret, oversizeFile, k_Bound).has_value(), "format rejects oversize file");

    CheckManifest badProbe = minimal;
    badProbe.m_Probes.push_back({static_cast<InputProbe::Kind>('x'), "a", "", "0"});
    Require(!FormatCheckManifest(secret, badProbe, k_Bound).has_value(), "format rejects invalid probe kind");
}

void CheckAuthenticationAndFraming(const Digest& secret)
{
    const auto k_Bound = CheckManifestSizeBound();
    const auto k_Manifest = SampleManifest(secret);
    const auto k_TextOpt = FormatCheckManifest(secret, k_Manifest, k_Bound);
    if (!k_TextOpt)
    {
        Fail("format sample");
    }
    const auto& text = *k_TextOpt;

    Require(!ParseCheckManifest(TestDigest(77), text, k_Bound).has_value(), "wrong secret rejected");
    Require(!ParseCheckManifest(secret, "", k_Bound).has_value(), "empty bytes rejected");
    Require(!ParseCheckManifest(secret, text + "x", k_Bound).has_value(), "trailing byte rejected");
    Require(!ParseCheckManifest(secret, text + "\n", k_Bound).has_value(), "trailing newline rejected");
    Require(!ParseCheckManifest(secret, text + "end\n", k_Bound).has_value(), "duplicate end rejected");

    // Flip every single byte in header, MAC line, body and terminator.
    for (size_t i = 0; i < text.size(); ++i)
    {
        std::string damaged = text;
        damaged[i] = static_cast<char>(static_cast<unsigned char>(damaged[i]) ^ 0x01U);
        Require(!ParseCheckManifest(secret, damaged, k_Bound).has_value(),
                "single-byte flip rejected at " + std::to_string(i));
    }

    // Truncation at key boundaries.
    for (const size_t k_Len :
         {size_t{1}, size_t{21}, size_t{22}, size_t{90}, text.size() / 2, text.size() - 4, text.size() - 1})
    {
        Require(!ParseCheckManifest(secret, std::string_view(text).substr(0, k_Len), k_Bound).has_value(),
                "truncated rejected at " + std::to_string(k_Len));
    }

    // Uppercase MAC hex rejected.
    std::string upperMac = text;
    const size_t k_MacStart = std::string_view("agni-check-manifest 1\nmac ").size();
    const std::string k_Upper = UpperHex(upperMac.substr(k_MacStart, 64));
    upperMac.replace(k_MacStart, 64, k_Upper);
    Require(!ParseCheckManifest(secret, upperMac, k_Bound).has_value(), "uppercase MAC rejected");

    // Cross-manifest domain separation against InputManifest.
    InputManifest inputManifest;
    inputManifest.m_Context = TestDigest(1);
    inputManifest.m_Output = "out.exe";
    inputManifest.m_CguManifest = TestDigest(2);
    inputManifest.m_CguCount = 1;
    inputManifest.m_Executable = TestDigest(3);
    inputManifest.m_Files = {{"entry.agni", 1, TestDigest(4)}};
    const auto k_InputText = FormatInputManifest(secret, inputManifest, InputManifestSizeBound());
    if (!k_InputText)
    {
        Fail("format InputManifest");
    }
    Require(!ParseCheckManifest(secret, *k_InputText, k_Bound).has_value(),
            "InputManifest rejected by ParseCheckManifest");
    Require(!ParseInputManifest(secret, text, InputManifestSizeBound()).has_value(),
            "CheckManifest rejected by ParseInputManifest");
}

void CheckStrictGrammar(const Digest& secret)
{
    const auto k_Bound = CheckManifestSizeBound();
    const std::string k_CtxHex = ToHex(TestDigest(11));
    const std::string k_PolHex = ToHex(TestDigest(12));
    const std::string k_FileHex = ToHex(TestDigest(13));
    const std::string k_FileA = "file " + k_FileHex + " 10 " + Field("a.agni") + "\n";
    const std::string k_FileB = "file " + k_FileHex + " 20 " + Field("b.agni") + "\n";
    const std::string k_Prefix = "context " + k_CtxHex + "\npolicy " + k_PolHex + "\ncomplete 1\n";

    // Sanity check baseline body parses.
    Require(ParseCheckManifest(secret, SignCheckBody(secret, k_Prefix + k_FileA + "end\n"), k_Bound).has_value(),
            "baseline signed body parses");

    // Unsupported versions and wrong MAC domains.
    Require(!ParseCheckManifest(secret, SignCheckBody(secret, k_Prefix + k_FileA + "end\n", "agni-check-manifest 2\n"),
                                k_Bound)
                 .has_value(),
            "version 2 rejected");
    Require(!ParseCheckManifest(secret, SignCheckBody(secret, k_Prefix + k_FileA + "end\n", "agni-check-manifest 0\n"),
                                k_Bound)
                 .has_value(),
            "version 0 rejected");
    Require(!ParseCheckManifest(secret,
                                SignCheckBody(secret, k_Prefix + k_FileA + "end\n", "agni-check-manifest 1\n",
                                              "agni-input-manifest-mac-1\n"),
                                k_Bound)
                 .has_value(),
            "InputManifest MAC domain rejected");

    // Complete flag rejections.
    for (const std::string_view k_Complete : {"complete 0\n", "complete 2\n", "complete 01\n", "complete true\n"})
    {
        std::string body = "context ";
        body += k_CtxHex;
        body += "\npolicy ";
        body += k_PolHex;
        body += '\n';
        body += k_Complete;
        body += k_FileA;
        body += "end\n";
        Require(!ParseCheckManifest(secret, SignCheckBody(secret, body), k_Bound).has_value(),
                "rejected complete line: " + std::string(k_Complete));
    }

    // Empty, unsorted, duplicate file lists.
    Require(!ParseCheckManifest(secret, SignCheckBody(secret, k_Prefix + "end\n"), k_Bound).has_value(),
            "empty file list rejected");
    Require(
        !ParseCheckManifest(secret, SignCheckBody(secret, k_Prefix + k_FileB + k_FileA + "end\n"), k_Bound).has_value(),
        "unsorted files rejected");
    Require(
        !ParseCheckManifest(secret, SignCheckBody(secret, k_Prefix + k_FileA + k_FileA + "end\n"), k_Bound).has_value(),
        "duplicate files rejected");

    // Bad sizes / integer overflow.
    for (const std::string_view k_Size : {"01", "-1", "12a", "10000000000000", "1099511627777", ""})
    {
        std::string body = k_Prefix;
        body += "file ";
        body += k_FileHex;
        body += ' ';
        body += k_Size;
        body += ' ';
        body += Field("a.agni");
        body += "\nend\n";
        Require(!ParseCheckManifest(secret, SignCheckBody(secret, body), k_Bound).has_value(),
                "bad file size rejected: " + std::string(k_Size));
    }

    // Bad length-prefixed fields / overflow.
    for (const std::string_view k_Field : {"99:a", "01:a", "-1:a", "99999999999999999999:a", "a.agni"})
    {
        std::string body = k_Prefix;
        body += "file ";
        body += k_FileHex;
        body += " 1 ";
        body += k_Field;
        body += "\nend\n";
        Require(!ParseCheckManifest(secret, SignCheckBody(secret, body), k_Bound).has_value(),
                "bad field rejected: " + std::string(k_Field));
    }

    // Uppercase hex in body fields.
    Require(!ParseCheckManifest(secret,
                                SignCheckBody(secret, "context " + UpperHex(k_CtxHex) + "\npolicy " + k_PolHex +
                                                          "\ncomplete 1\n" + k_FileA + "end\n"),
                                k_Bound)
                 .has_value(),
            "uppercase context digest rejected");
    Require(!ParseCheckManifest(secret,
                                SignCheckBody(secret, "context " + k_CtxHex + "\npolicy " + UpperHex(k_PolHex) +
                                                          "\ncomplete 1\n" + k_FileA + "end\n"),
                                k_Bound)
                 .has_value(),
            "uppercase policy digest rejected");
    Require(!ParseCheckManifest(
                 secret, SignCheckBody(secret, k_Prefix + "file " + UpperHex(k_FileHex) + " 1 1:a\nend\n"), k_Bound)
                 .has_value(),
            "uppercase file digest rejected");

    // Probe grammar checks.
    for (const std::string_view k_Probe : {"probe x 1:a 0: 1:1\n", "probe E 1:a 0: 1:1\n", "probe e 1:a 0:\n",
                                           "probe e 1:a 0: 1:1 0:\n", "probe e 5:a 0: 1:1\n"})
    {
        const std::string k_Body = k_Prefix + k_FileA + std::string(k_Probe) + "end\n";
        Require(!ParseCheckManifest(secret, SignCheckBody(secret, k_Body), k_Bound).has_value(),
                "bad probe rejected: " + std::string(k_Probe));
    }

    // Ordering, missing terminator, extra directive, CRLF.
    const std::string k_GoodProbe = "probe e 1:a 0: 1:1\n";
    Require(!ParseCheckManifest(secret, SignCheckBody(secret, k_Prefix + k_GoodProbe + k_FileA + "end\n"), k_Bound)
                 .has_value(),
            "probe before file rejected");
    Require(!ParseCheckManifest(secret, SignCheckBody(secret, k_Prefix + k_FileA), k_Bound).has_value(),
            "missing end rejected");
    Require(
        !ParseCheckManifest(secret, SignCheckBody(secret, k_Prefix + k_FileA + "extra 1\nend\n"), k_Bound).has_value(),
        "unknown directive rejected");
    Require(!ParseCheckManifest(secret,
                                SignCheckBody(secret, "context " + k_CtxHex + "\r\npolicy " + k_PolHex +
                                                          "\r\ncomplete 1\r\n" + k_FileA + "end\r\n"),
                                k_Bound)
                 .has_value(),
            "CRLF rejected");
    Require(!ParseCheckManifest(secret,
                                SignCheckBody(secret, "policy " + k_PolHex + "\ncontext " + k_CtxHex +
                                                          "\ncomplete 1\n" + k_FileA + "end\n"),
                                k_Bound)
                 .has_value(),
            "reordered policy/context rejected");
}

void CheckReadFile(const Digest& secret)
{
    const auto k_Unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    const auto k_Dir = Fs::temp_directory_path(ec) / ("agni-check-manifest-tests-" + k_Unique);
    Require(!ec, "temp_directory_path failed");
    Fs::remove_all(k_Dir, ec);
    Fs::create_directories(k_Dir, ec);
    Require(!ec, "create_directories failed");

    const auto k_Manifest = SampleManifest(secret);
    const auto k_Text = FormatCheckManifest(secret, k_Manifest, CheckManifestSizeBound());
    if (!k_Text)
    {
        Fail("format for file read test");
    }

    const auto k_File = k_Dir / "check.manifest";
    {
        std::ofstream out(k_File, std::ios::binary | std::ios::trunc);
        out.write(k_Text->data(), static_cast<std::streamsize>(k_Text->size()));
        Require(out.good(), "write test manifest");
    }

    const auto k_Read = ReadCheckManifest(secret, k_File, k_Text->size());
    Require(k_Read.has_value() && *k_Read == k_Manifest, "ReadCheckManifest roundtrip");
    Require(!ReadCheckManifest(secret, k_File, k_Text->size() - 1).has_value(), "ReadCheckManifest oversize rejected");
    Require(!ReadCheckManifest(TestDigest(55), k_File, k_Text->size()).has_value(),
            "ReadCheckManifest wrong secret rejected");
    Require(!ReadCheckManifest(secret, k_Dir / "missing.manifest", CheckManifestSizeBound()).has_value(),
            "ReadCheckManifest missing file rejected");
    Require(!ReadCheckManifest(secret, k_Dir, CheckManifestSizeBound()).has_value(),
            "ReadCheckManifest directory rejected");

    Fs::remove_all(k_Dir, ec);
}

} // namespace

auto main() -> int
{
    const auto k_Secret = TestDigest(42);
    CheckDomainsAndDigests(k_Secret);
    CheckRoundtripAndBounds(k_Secret);
    CheckAuthenticationAndFraming(k_Secret);
    CheckStrictGrammar(k_Secret);
    CheckReadFile(k_Secret);
    std::puts("CheckManifest tests passed.");
    return 0;
}
