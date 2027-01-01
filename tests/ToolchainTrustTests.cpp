#include "toolchain/ArchivePreflight.hpp"
#include "toolchain/Trust.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace Agni::Toolchain;

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "ToolchainTrustTests failed: %s\n", message);
        std::fflush(stderr);
        std::_Exit(1);
    }
}

auto ToBytes(std::string_view sv) -> std::vector<uint8_t>
{
    return {sv.begin(), sv.end()};
}

template <size_t N>
auto MustHex(std::string_view hex) -> std::array<uint8_t, N>
{
    std::array<uint8_t, N> out{};
    Require(DecodeLowerHex(hex, out), "valid hex literal");
    return out;
}

void AppendLe16(std::vector<uint8_t>& out, uint16_t v)
{
    const auto k_Val = static_cast<uint32_t>(v);
    out.push_back(static_cast<uint8_t>(k_Val & 0xFFU));
    out.push_back(static_cast<uint8_t>((k_Val >> 8U) & 0xFFU));
}

void AppendLe32(std::vector<uint8_t>& out, uint32_t v)
{
    for (unsigned i = 0; i < 4U; ++i)
    {
        out.push_back(static_cast<uint8_t>((v >> (i * 8U)) & 0xFFU));
    }
}

struct ZipSpecEntry
{
    std::string m_Name;
    std::string m_Payload;
    uint16_t m_Flags = 0;
    uint16_t m_VersionMadeBy = 0x031E;      // Unix
    uint32_t m_ExternalAttrs = 0x81A40000U; // regular 0644
    uint64_t m_OverrideUncomp = 0;
    bool m_UseOverrideUncomp = false;
};

auto BuildSyntheticZip(const std::vector<ZipSpecEntry>& entries) -> std::vector<uint8_t>
{
    std::vector<uint8_t> out;
    std::vector<uint32_t> offsets;
    for (const auto& e : entries)
    {
        offsets.push_back(static_cast<uint32_t>(out.size()));
        AppendLe32(out, 0x04034b50U);
        AppendLe16(out, 20);
        AppendLe16(out, e.m_Flags);
        AppendLe16(out, 0); // store
        AppendLe16(out, 0);
        AppendLe16(out, 0);
        AppendLe32(out, 0); // crc32 ignored by preflight
        AppendLe32(out, static_cast<uint32_t>(e.m_Payload.size()));
        AppendLe32(out, static_cast<uint32_t>(e.m_UseOverrideUncomp ? e.m_OverrideUncomp : e.m_Payload.size()));
        AppendLe16(out, static_cast<uint16_t>(e.m_Name.size()));
        AppendLe16(out, 0);
        out.insert(out.end(), e.m_Name.begin(), e.m_Name.end());
        out.insert(out.end(), e.m_Payload.begin(), e.m_Payload.end());
    }
    const uint32_t k_CdOffset = static_cast<uint32_t>(out.size());
    for (size_t i = 0; i < entries.size(); ++i)
    {
        const auto& e = entries[i];
        AppendLe32(out, 0x02014b50U);
        AppendLe16(out, e.m_VersionMadeBy);
        AppendLe16(out, 20);
        AppendLe16(out, e.m_Flags);
        AppendLe16(out, 0);
        AppendLe16(out, 0);
        AppendLe16(out, 0);
        AppendLe32(out, 0);
        AppendLe32(out, static_cast<uint32_t>(e.m_Payload.size()));
        AppendLe32(out, static_cast<uint32_t>(e.m_UseOverrideUncomp ? e.m_OverrideUncomp : e.m_Payload.size()));
        AppendLe16(out, static_cast<uint16_t>(e.m_Name.size()));
        AppendLe16(out, 0);
        AppendLe16(out, 0);
        AppendLe16(out, 0);
        AppendLe16(out, 0);
        AppendLe32(out, e.m_ExternalAttrs);
        AppendLe32(out, offsets[i]);
        out.insert(out.end(), e.m_Name.begin(), e.m_Name.end());
    }
    const uint32_t k_CdSize = static_cast<uint32_t>(out.size()) - k_CdOffset;
    AppendLe32(out, 0x06054b50U);
    AppendLe16(out, 0);
    AppendLe16(out, 0);
    AppendLe16(out, static_cast<uint16_t>(entries.size()));
    AppendLe16(out, static_cast<uint16_t>(entries.size()));
    AppendLe32(out, k_CdSize);
    AppendLe32(out, k_CdOffset);
    AppendLe16(out, 0);
    return out;
}

void AppendTarHeader(std::vector<uint8_t>& out, std::string_view name, uint64_t size, char typeFlag, uint32_t mode)
{
    std::array<uint8_t, 512> hdr{};
    const auto k_WriteOctal = [&hdr](size_t offset, size_t digits, uint64_t value)
    {
        for (size_t i = digits; i > 0U; --i)
        {
            hdr[offset + i - 1U] = static_cast<uint8_t>(uint32_t{'0'} + static_cast<uint32_t>(value & 7U));
            value >>= 3U;
        }
        hdr[offset + digits] = 0U;
    };
    const size_t k_NameLen = name.size() < 100U ? name.size() : 100U;
    std::memcpy(hdr.data(), name.data(), k_NameLen);
    k_WriteOctal(100U, 7U, mode);
    k_WriteOctal(108U, 7U, 0U);
    k_WriteOctal(116U, 7U, 0U);
    k_WriteOctal(124U, 11U, size);
    k_WriteOctal(136U, 11U, 0U);
    std::memset(hdr.data() + 148U, ' ', 8U);
    hdr[156U] = static_cast<uint8_t>(typeFlag);
    std::memcpy(hdr.data() + 257U, "ustar", 5U);
    hdr[262U] = 0;
    hdr[263U] = '0';
    hdr[264U] = '0';
    uint32_t sum = 0;
    for (const uint8_t k_B : hdr)
    {
        sum += k_B;
    }
    k_WriteOctal(148U, 6U, sum);
    hdr[154U] = 0;
    hdr[155U] = ' ';
    out.insert(out.end(), hdr.begin(), hdr.end());
}

void AppendTarPayload(std::vector<uint8_t>& out, std::string_view payload)
{
    out.insert(out.end(), payload.begin(), payload.end());
    const size_t k_Rem = payload.size() % 512U;
    if (k_Rem != 0U)
    {
        out.insert(out.end(), 512U - k_Rem, 0);
    }
}

void TestShaAndEd25519Rfc8032Vectors()
{
    // NIST SHA-256("abc")
    Require(Sha256Hex(ToBytes("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            "SHA-256(abc) vector");

    // RFC 8032 §7.1 TEST 1 (empty message)
    const auto k_Pk1 = MustHex<32>("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
    const auto k_Sig1 = MustHex<64>("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                                    "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
    Require(VerifyEd25519Signature(k_Pk1, {}, k_Sig1), "RFC 8032 vector 1 valid");

    // 1-bit flip in signature must fail
    auto flippedSig = k_Sig1;
    flippedSig[0] ^= 0x01U;
    Require(!VerifyEd25519Signature(k_Pk1, {}, flippedSig), "RFC 8032 vector 1 flipped sig rejected");
    Require(!VerifyEd25519Signature(k_Pk1, ToBytes("x"), k_Sig1), "RFC 8032 vector 1 altered msg rejected");

    // RFC 8032 §7.1 TEST 2 (message = 0x72)
    const auto k_Pk2 = MustHex<32>("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c");
    const uint8_t k_Msg2[] = {0x72};
    const auto k_Sig2 = MustHex<64>("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
                                    "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00");
    Require(VerifyEd25519Signature(k_Pk2, k_Msg2, k_Sig2), "RFC 8032 vector 2 valid");

    // RFC 8032 §7.1 TEST 3 (message = 0xaf82)
    const auto k_Pk3 = MustHex<32>("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025");
    const uint8_t k_Msg3[] = {0xaf, 0x82};
    const auto k_Sig3 = MustHex<64>("6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
                                    "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a");
    Require(VerifyEd25519Signature(k_Pk3, k_Msg3, k_Sig3), "RFC 8032 vector 3 valid");

    // Non-canonical S >= L must be rejected
    auto badS = k_Sig1;
    std::memset(badS.data() + 32, 0xFF, 32);
    Require(!VerifyEd25519Signature(k_Pk1, {}, badS), "non-canonical S >= L rejected");

    // Non-canonical public key y >= p must be rejected
    auto badPk = k_Pk1;
    std::memset(badPk.data(), 0xFF, 32);
    badPk[31] = 0x7FU;
    Require(!VerifyEd25519Signature(badPk, {}, k_Sig1), "non-canonical public key rejected");

    // Small-order identity point (0, 1) public key & R must be rejected (prevents trivial forgery)
    std::array<uint8_t, 32> identityPt{};
    identityPt[0] = 0x01U;
    std::array<uint8_t, 64> zeroOrderSig{};
    zeroOrderSig[0] = 0x01U;
    Require(!VerifyEd25519Signature(identityPt, ToBytes("forged"), zeroOrderSig),
            "small-order identity key/R rejected");
}

void TestArchivePreflight()
{
    ArchiveLimits limits;
    limits.m_MaxExpandedBytes = 4096;
    limits.m_MaxFileBytes = 2048;
    limits.m_MaxEntryCount = 10;

    // Valid ZIP
    const auto k_ValidZip = BuildSyntheticZip({
        {"agni-pkg/", "", 0, 0x031E, 0x41ED0000U, 0, false},
        {"agni-pkg/bin/agni", "hello", 0, 0x031E, 0x81ED0000U, 0, false},
    });
    const auto k_ValidRes = PreflightZipBuffer(k_ValidZip, limits);
    Require(k_ValidRes.has_value(), "valid ZIP accepted");
    Require(k_ValidRes->m_EnclosingRoot == "agni-pkg", "enclosing root extracted");
    Require(k_ValidRes->m_FileCount == 1U, "one regular file counted");

    // Traversal ZIP rejected
    const auto k_TravZip = BuildSyntheticZip({
        {"agni-pkg/../escape", "x", 0, 0x031E, 0x81A40000U, 0, false},
    });
    Require(!PreflightZipBuffer(k_TravZip, limits).has_value(), "ZIP traversal rejected");

    // Symlink ZIP rejected (including macOS version_made_by=19)
    const auto k_SymZip = BuildSyntheticZip({
        {"agni-pkg/link", "/etc/passwd", 0, 0x131E, 0xA1FF0000U, 0, false},
    });
    const auto k_SymRes = PreflightZipBuffer(k_SymZip, limits);
    Require(!k_SymRes.has_value() && k_SymRes.error().m_Reason == ArchiveErrorReason::UnsupportedEntryType,
            "ZIP macOS symlink rejected");

    // NTFS reparse point attribute 0x0400 rejected unconditionally
    const auto k_ReparseZip = BuildSyntheticZip({
        {"agni-pkg/reparse", "x", 0, 0x0014, 0x00000400U, 0, false},
    });
    const auto k_ReparseRes = PreflightZipBuffer(k_ReparseZip, limits);
    Require(!k_ReparseRes.has_value() && k_ReparseRes.error().m_Reason == ArchiveErrorReason::UnsupportedEntryType,
            "ZIP NTFS reparse point rejected");

    // Ancestor directory case collision (Pkg/a vs pkg/b) rejected
    const auto k_AncCollZip = BuildSyntheticZip({
        {"agni-pkg/Dir/a.txt", "a", 0, 0x031E, 0x81A40000U, 0, false},
        {"agni-pkg/dir/b.txt", "b", 0, 0x031E, 0x81A40000U, 0, false},
    });
    const auto k_AncCollRes = PreflightZipBuffer(k_AncCollZip, limits);
    Require(!k_AncCollRes.has_value() && k_AncCollRes.error().m_Reason == ArchiveErrorReason::CaseCollision,
            "ZIP ancestor directory case collision rejected");

    // Directory entry with non-zero uncompressed size rejected
    const auto k_DirBombZip = BuildSyntheticZip({
        {"agni-pkg/dir/", "x", 0, 0x031E, 0x41ED0000U, 1024, true},
    });
    Require(!PreflightZipBuffer(k_DirBombZip, limits).has_value(), "ZIP non-zero dir size rejected");

    // Windows ASCII case-folding collision rejected
    const auto k_CollZip = BuildSyntheticZip({
        {"agni-pkg/Readme.md", "a", 0, 0x031E, 0x81A40000U, 0, false},
        {"agni-pkg/readme.md", "b", 0, 0x031E, 0x81A40000U, 0, false},
    });
    const auto k_CollRes = PreflightZipBuffer(k_CollZip, limits);
    Require(!k_CollRes.has_value() && k_CollRes.error().m_Reason == ArchiveErrorReason::CaseCollision,
            "ZIP case collision rejected");

    // Duplicate member rejected
    const auto k_DupZip = BuildSyntheticZip({
        {"agni-pkg/a.txt", "a", 0, 0x031E, 0x81A40000U, 0, false},
        {"agni-pkg/a.txt", "b", 0, 0x031E, 0x81A40000U, 0, false},
    });
    const auto k_DupRes = PreflightZipBuffer(k_DupZip, limits);
    Require(!k_DupRes.has_value() && k_DupRes.error().m_Reason == ArchiveErrorReason::DuplicateEntry,
            "ZIP duplicate entry rejected");

    // Bomb size limit rejected
    const auto k_BombZip = BuildSyntheticZip({
        {"agni-pkg/huge.bin", "tiny", 0, 0x031E, 0x81A40000U, 999999, true},
    });
    const auto k_BombRes = PreflightZipBuffer(k_BombZip, limits);
    Require(!k_BombRes.has_value() && k_BombRes.error().m_Reason == ArchiveErrorReason::FileSizeLimit,
            "ZIP bomb file size rejected");

    // File/dir prefix conflict rejected
    const auto k_ConflictZip = BuildSyntheticZip({
        {"agni-pkg/foo", "file", 0, 0x031E, 0x81A40000U, 0, false},
        {"agni-pkg/FOO/bar", "nested", 0, 0x031E, 0x81A40000U, 0, false},
    });
    const auto k_ConflictRes = PreflightZipBuffer(k_ConflictZip, limits);
    Require(!k_ConflictRes.has_value() && k_ConflictRes.error().m_Reason == ArchiveErrorReason::FileDirectoryConflict,
            "ZIP case-folded file/dir conflict rejected");

    // Valid tar
    std::vector<uint8_t> tar;
    AppendTarHeader(tar, "agni-pkg/", 0, '5', 0755);
    AppendTarHeader(tar, "agni-pkg/bin/agni", 4, '0', 0755);
    AppendTarPayload(tar, "test");
    tar.insert(tar.end(), 1024U, 0);
    Require(PreflightTarBuffer(tar, limits).has_value(), "valid tar accepted");

    // Tar hardlink rejected
    std::vector<uint8_t> hlTar;
    AppendTarHeader(hlTar, "agni-pkg/hard", 0, '1', 0644);
    hlTar.insert(hlTar.end(), 1024U, 0);
    const auto k_HlRes = PreflightTarBuffer(hlTar, limits);
    Require(!k_HlRes.has_value() && k_HlRes.error().m_Reason == ArchiveErrorReason::UnsupportedEntryType,
            "tar hardlink rejected");

    // Windows reserved device name & trailing dot rejected
    ArchiveEntryMeta resEntry{"agni-pkg/CON.txt", ArchiveEntryKind::RegularFile, 1, 1, false, false, 0};
    Require(!PreflightArchiveEntries(std::span(&resEntry, 1), 1, limits).has_value(), "Windows reserved name rejected");
    ArchiveEntryMeta dotEntry{"agni-pkg/file.", ArchiveEntryKind::RegularFile, 1, 1, false, false, 0};
    Require(!PreflightArchiveEntries(std::span(&dotEntry, 1), 1, limits).has_value(), "trailing dot rejected");
}

void TestTrustStateMachine()
{
    TrustStore unprovisioned;
    Require(!unprovisioned.AutomatedAcquisitionEnabled(), "unprovisioned disables automated acquisition");

    const auto k_Now = ParseIso8601Utc("2027-01-15T12:00:00Z");
    Require(k_Now.has_value(), "valid ISO-8601 UTC timestamp");
    Require(!ParseIso8601Utc("2027-02-29T00:00:00Z").has_value(), "non-leap Feb 29 rejected");
    Require(!ParseIso8601Utc("2027-01-15 12:00:00Z").has_value(), "missing T rejected");

    // Verify real RFC 8032 key ID format & duplicate key rejection
    const auto k_Pk1 = MustHex<32>("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
    const std::string k_KeyId = ComputeEd25519KeyId(k_Pk1);
    Require(k_KeyId.size() == 64U, "keyid is 64-char sha256 hex");

    // Duplicate JSON key rejected in root metadata
    const std::string k_DupJson = "{\"signed\":{\"schema\":1,\"schema\":1},\"signatures\":[]}";
    const auto k_DupRes = unprovisioned.ProvisionInitialRoot(k_DupJson, *k_Now);
    Require(!k_DupRes.has_value() && k_DupRes.error().m_Reason == TrustErrorReason::DuplicateKey,
            "duplicate JSON key rejected");

    // Offline durability check works without network/fresh metadata
    unprovisioned.RecordInstalledVerified("agni-0.20.0-portable-linux-x64-gnu");
    Require(unprovisioned.CheckInstalledOffline("agni-0.20.0-portable-linux-x64-gnu", *k_Now + 99999999),
            "previously verified installed target remains usable offline after expiry");
    Require(!unprovisioned.CheckInstalledOffline("unknown-target", *k_Now), "unverified target rejected offline");

    // Save/load round-trip preserves offline verified list
    const std::string k_Saved = unprovisioned.SaveStateJson();
    const auto k_Loaded = TrustStore::LoadStateJson(k_Saved);
    Require(k_Loaded.has_value(), "state JSON round-trip succeeds");
    Require(!k_Loaded->AutomatedAcquisitionEnabled(), "loaded unprovisioned store stays disabled");
    Require(k_Loaded->CheckInstalledOffline("agni-0.20.0-portable-linux-x64-gnu", *k_Now),
            "loaded store keeps installed verified ID");
}

void TestFullTufRotationAndTargetsVerification()
{
    constexpr std::string_view k_Root1 =
        R"({"signed":{"schema":1,"_type":"root","version":1,"expires":"2027-06-01T00:00:00Z","channel":"stable","keys":{"94659818d0585244cdeabe350579ddb0328326d9ac1771624d403a9fd791d503":{"keytype":"ed25519","keyval":{"public":"67d5abb82d47402d6c42c34b67738853eca395020cd8c2456466a95c204c8da1"}},"468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f":{"keytype":"ed25519","keyval":{"public":"8b705be24c2f327f9b6182aa3d1f46f08dc2b8fc60328ef5cbab9b9e62abcdd8"}}},"roles":{"root":{"keyids":["94659818d0585244cdeabe350579ddb0328326d9ac1771624d403a9fd791d503"],"threshold":1},"targets":{"keyids":["468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f"],"threshold":1},"snapshot":{"keyids":["468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f"],"threshold":1},"timestamp":{"keyids":["468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f"],"threshold":1}}},"signatures":[{"keyid":"94659818d0585244cdeabe350579ddb0328326d9ac1771624d403a9fd791d503","sig":"b1a9d5c24ee0d786ee56be885b144a61016b6f1427faa5d3d839bbdd8ecdfa88f40ac33c4ba81dc8503196633afc8706124656c318ed38de9b7fa448ef370608"}]})";
    constexpr std::string_view k_Root2Dual =
        R"({"signed":{"schema":1,"_type":"root","version":2,"expires":"2027-06-01T00:00:00Z","channel":"stable","keys":{"b5e97330e378e0c5062dd8ed9b89a61869558fc71f60fc804a5f0b9eec2a0d0f":{"keytype":"ed25519","keyval":{"public":"19a355d02f3da31bfecde984255e83345ea8e7a0d8cdee4fb4c19b57834b6498"}},"468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f":{"keytype":"ed25519","keyval":{"public":"8b705be24c2f327f9b6182aa3d1f46f08dc2b8fc60328ef5cbab9b9e62abcdd8"}}},"roles":{"root":{"keyids":["b5e97330e378e0c5062dd8ed9b89a61869558fc71f60fc804a5f0b9eec2a0d0f"],"threshold":1},"targets":{"keyids":["468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f"],"threshold":1},"snapshot":{"keyids":["468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f"],"threshold":1},"timestamp":{"keyids":["468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f"],"threshold":1}}},"signatures":[{"keyid":"94659818d0585244cdeabe350579ddb0328326d9ac1771624d403a9fd791d503","sig":"dd2736226dedbcf497d214e5ea8d48166652c77b11430dd56895685b0812f1081f24ec7b624ec54c731ad32a6f7a6a3544b0b74c4707c560f0fb64ad71c5d703"},{"keyid":"b5e97330e378e0c5062dd8ed9b89a61869558fc71f60fc804a5f0b9eec2a0d0f","sig":"7aa15c66f0c13e3f2191f5b437bd62fe9c75134989fda95f3363bb2b321d7260bceef8cb8f89f425f36de562bd926f92c30ec0b390ef07ca1503c0fb0ec49e02"}]})";
    constexpr std::string_view k_Root2NoOld =
        R"({"signed":{"schema":1,"_type":"root","version":2,"expires":"2027-06-01T00:00:00Z","channel":"stable","keys":{"b5e97330e378e0c5062dd8ed9b89a61869558fc71f60fc804a5f0b9eec2a0d0f":{"keytype":"ed25519","keyval":{"public":"19a355d02f3da31bfecde984255e83345ea8e7a0d8cdee4fb4c19b57834b6498"}},"468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f":{"keytype":"ed25519","keyval":{"public":"8b705be24c2f327f9b6182aa3d1f46f08dc2b8fc60328ef5cbab9b9e62abcdd8"}}},"roles":{"root":{"keyids":["b5e97330e378e0c5062dd8ed9b89a61869558fc71f60fc804a5f0b9eec2a0d0f"],"threshold":1},"targets":{"keyids":["468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f"],"threshold":1},"snapshot":{"keyids":["468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f"],"threshold":1},"timestamp":{"keyids":["468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f"],"threshold":1}}},"signatures":[{"keyid":"b5e97330e378e0c5062dd8ed9b89a61869558fc71f60fc804a5f0b9eec2a0d0f","sig":"7aa15c66f0c13e3f2191f5b437bd62fe9c75134989fda95f3363bb2b321d7260bceef8cb8f89f425f36de562bd926f92c30ec0b390ef07ca1503c0fb0ec49e02"}]})";
    constexpr std::string_view k_Tgt1 =
        R"({"signed":{"schema":1,"_type":"targets","version":1,"expires":"2027-06-01T00:00:00Z","channel":"stable","targets":{"agni-0.20.0-portable-linux-x64-gnu.tar.gz":{"length":18,"hashes":{"sha256":"1fe04aaf25809aa31893f629b452cd77cb69ef510a83179f76ad1c546a87a9f6"},"custom":{"channel":"stable","sequence":1,"version":"0.20.0","flavor":"portable","host":"linux-x64","targetProfile":"linux-x64","runtimeAbi":1,"compatibleCompilerVersions":["0.20.0"],"immutableUrl":"https://example.invalid/agni-0.20.0-portable-linux-x64-gnu.tar.gz"}}}},"signatures":[{"keyid":"468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f","sig":"780c11835ee45f18fbc017986767b63526371094e97ffec38e508484ae5a79e8ee78b7724f074c2b17e97cf08b7725f0319113d213cd513a61d78f9e6b88a206"}]})";
    constexpr std::string_view k_Tgt2 =
        R"({"signed":{"schema":1,"_type":"targets","version":2,"expires":"2027-06-01T00:00:00Z","channel":"stable","targets":{"agni-0.20.0-portable-linux-x64-gnu.tar.gz":{"length":18,"hashes":{"sha256":"1fe04aaf25809aa31893f629b452cd77cb69ef510a83179f76ad1c546a87a9f6"},"custom":{"channel":"stable","sequence":1,"version":"0.20.0","flavor":"portable","host":"linux-x64","targetProfile":"linux-x64","runtimeAbi":1,"compatibleCompilerVersions":["0.20.0"],"immutableUrl":"https://example.invalid/agni-0.20.0-portable-linux-x64-gnu.tar.gz"}}}},"signatures":[{"keyid":"468bc0290d94a60f9307f6e256a95b17f4cbe2e75a58d00270b22c3343eaca2f","sig":"6b9896655770df7ed6e84a4765ed17f7e539c4facab67db77ce1ccddd58fd4897b449968bb4f70a5ed3b3ee7ce1b378dfe66d82c2792a28dc6d04ac1a60e1300"}]})";

    const int64_t k_Now = *ParseIso8601Utc("2027-01-15T12:00:00Z");
    const int64_t k_Expired = *ParseIso8601Utc("2027-07-01T00:00:00Z");

    TrustStore store;
    Require(!store.ProvisionInitialRoot(k_Root1, k_Expired).has_value(), "expired initial root rejected");
    Require(store.ProvisionInitialRoot(k_Root1, k_Now).has_value(), "initial Python-signed root v1 accepted");
    Require(store.AutomatedAcquisitionEnabled(), "provisioned store enables acquisition");
    // Re-provisioning an already trusted root must fail (must use RotateRoot).
    const auto k_Reprov = store.ProvisionInitialRoot(k_Root1, k_Now);
    Require(!k_Reprov.has_value() && k_Reprov.error().m_Reason == TrustErrorReason::RootRotationInvalid,
            "re-provisioning trusted root rejected");

    // Rotation without previous root signature rejected
    const auto k_NoOld = store.RotateRoot(k_Root2NoOld, k_Now);
    Require(!k_NoOld.has_value() && k_NoOld.error().m_Reason == TrustErrorReason::RootRotationInvalid,
            "rotation missing old root signature rejected");

    // Valid dual-threshold rotation N=1 -> N=2 accepted
    Require(store.RotateRoot(k_Root2Dual, k_Now).has_value(), "dual-threshold root rotation v1->v2 accepted");
    Require(store.State().m_RootVersion == 2U, "root version updated to 2");

    // Replay / downgrade of root v1 rejected
    const auto k_RootRollback = store.RotateRoot(k_Root1, k_Now);
    Require(!k_RootRollback.has_value() && k_RootRollback.error().m_Reason == TrustErrorReason::VersionRollback,
            "root downgrade v2->v1 rejected");

    // Targets v2 accepted, rollback to v1 rejected
    Require(store.VerifyAndUpdateTargets(k_Tgt2, k_Now).has_value(), "Python-signed targets v2 accepted");
    const auto k_TgtRollback = store.VerifyAndUpdateTargets(k_Tgt1, k_Now);
    Require(!k_TgtRollback.has_value() && k_TgtRollback.error().m_Reason == TrustErrorReason::VersionRollback,
            "targets rollback v2->v1 rejected");

    // Resolve matching target and verify artifact bytes
    const TargetQuery k_Query{"stable", "linux-x64", "portable", "linux-x64", "1", "0.20.0"};
    const auto k_Target = store.ResolveCompatibleTarget(k_Query, k_Now);
    Require(k_Target.has_value(), "compatible target resolved");
    Require(store.VerifyArtifactBytes(*k_Target, ToBytes("agni-release-bytes")).has_value(),
            "exact artifact bytes verified");
    Require(!store.VerifyArtifactBytes(*k_Target, ToBytes("agni-release-byte!")).has_value(),
            "tampered artifact bytes rejected");

    // Channel and runtimeAbi mismatch rejected
    const TargetQuery k_BadChan{"nightly", "linux-x64", "portable", "linux-x64", "1", "0.20.0"};
    const auto k_ChanRes = store.ResolveCompatibleTarget(k_BadChan, k_Now);
    Require(!k_ChanRes.has_value() && k_ChanRes.error().m_Reason == TrustErrorReason::ChannelMismatch,
            "channel mismatch rejected");

    const TargetQuery k_BadAbi{"stable", "linux-x64", "portable", "linux-x64", "2", "0.20.0"};
    const auto k_AbiRes = store.ResolveCompatibleTarget(k_BadAbi, k_Now);
    Require(!k_AbiRes.has_value() && k_AbiRes.error().m_Reason == TrustErrorReason::CompatibilityMismatch,
            "runtimeAbi mismatch rejected");

    // Expiry blocks remote resolution but keeps previously installed target usable offline
    store.RecordInstalledVerified(k_Target->m_TargetName);
    const auto k_ExpRes = store.ResolveCompatibleTarget(k_Query, k_Expired);
    Require(!k_ExpRes.has_value() && k_ExpRes.error().m_Reason == TrustErrorReason::MetadataExpired,
            "expired metadata blocks remote acquisition");
    Require(store.CheckInstalledOffline(k_Target->m_TargetName, k_Expired),
            "installed verified target stays usable offline after expiry");

    // Persisted state round-trip re-verifies full Ed25519 root + targets signatures
    const auto k_Reloaded = TrustStore::LoadStateJson(store.SaveStateJson());
    Require(k_Reloaded.has_value() && k_Reloaded->State().m_RootVersion == 2U &&
                k_Reloaded->State().m_TargetsVersion == 2U,
            "reloaded trust state preserves verified root and targets");
}

} // namespace

auto main() -> int
{
    TestShaAndEd25519Rfc8032Vectors();
    TestArchivePreflight();
    TestTrustStateMachine();
    TestFullTufRotationAndTargetsVerification();
    std::printf("ToolchainTrustTests: OK\n");
    return 0;
}
