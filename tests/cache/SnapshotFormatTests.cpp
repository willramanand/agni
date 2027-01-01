#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/Manifest.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace
{
static_assert(Agni::k_StdSnapshotVersion == 27);
static_assert(Agni::k_PkgSnapshotVersion == 16);

auto Require(bool ok, const char* message) -> bool
{
    if (!ok)
    {
        std::fprintf(stderr, "%s\n", message);
        return false;
    }
    return true;
}

auto CheckSnapshot(bool package) -> bool
{
    const std::filesystem::path k_Root = "fixture";
    const auto k_File = k_Root / "std" / "sample.agni";
    Agni::Program program;
    program.m_PhasesComplete = true;
    program.m_BorrowsChecked = true;
    program.m_Units.push_back(std::make_unique<Agni::Unit>());
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Storage = std::make_unique<Agni::Source>();
    unit->m_Source = unit->m_Storage.get();
    unit->m_Source->m_Text = "module std::sample;\npub fn answer(): i32;\n";
    unit->m_Source->m_Path = k_File.string();
    unit->m_Origin.m_ReadStat = Agni::FileStatMeta{};
    unit->m_Origin.m_ReadStat->m_Size = unit->m_Source->m_Text.size();
    unit->m_Module.m_Name = "std.sample";
    unit->m_ShippedStd = !package;
    if (package)
    {
        unit->m_PackageId = "demo";
    }
    auto& fn = unit->m_Module.m_Functions.emplace_back();
    fn.m_Name = "answer";
    fn.m_LinkName = "sample.answer";
    fn.m_PublicSymbol = true;
    fn.m_Result = Agni::Type{"i32"};
    fn.m_Span = {20, 41};
    unit->m_InactiveSpans.push_back({1, 4});
    program.m_Units.push_back(std::move(unit));

    const auto k_Secret = Agni::HashBytes("snapshot fixture");
    const auto k_Context = Agni::HashBytes("snapshot context");
    const auto k_Bytes = package ? Agni::SerializePackageSnapshot(k_Secret, k_Context, "demo", k_Root, {}, {}, program)
                                 : Agni::SerializeStdSnapshot(k_Secret, k_Context, program, k_Root);
    if (!k_Bytes)
    {
        std::fprintf(stderr, "serializing fixture\n");
        return false;
    }
    const auto k_Parse = [&](std::string data)
    {
        if (!package)
        {
            return Agni::ParseStdSnapshot(k_Secret, k_Context, std::move(data));
        }
        auto outer = Agni::ParsePackageSnapshot(k_Secret, "demo", k_Context, std::move(data));
        return outer ? std::optional<Agni::StdSnapshot>(std::move(outer->m_Bundle)) : std::nullopt;
    };
    const auto k_RecomputeMac = [&](std::string& data)
    {
        const std::string_view k_Header16(data.data(), 16);
        const std::string_view k_Payload(data.data() + Agni::k_StdSnapshotHeaderBytes,
                                         data.size() - Agni::k_StdSnapshotHeaderBytes);
        Agni::Digest mac{};
        if (!package)
        {
            mac = Agni::SnapshotInternal::ComputeSnapshotMac(k_Secret, k_Header16, k_Payload);
        }
        else
        {
            Agni::Hasher h(k_Secret);
            h.Update(std::string_view("agni-pkg-agnipkgmod-mac-1\n")).Update(k_Header16).Update(k_Payload);
            mac = h.GetDigest();
        }
        std::memcpy(data.data() + 16, mac.data(), mac.size());
    };
    const std::string_view k_Magic(package ? "AGPK01\0\0" : "AGMD01\0\0", 8);
    const char k_Version = static_cast<char>(package ? Agni::k_PkgSnapshotVersion : Agni::k_StdSnapshotVersion);
    if (!Require(k_Bytes->size() >= 48 && k_Bytes->starts_with(k_Magic) && (*k_Bytes)[8] == k_Version &&
                     k_Bytes->substr(9, 7) == std::string(7, '\0'),
                 "wire magic, little-endian version and flags"))
    {
        return false;
    }
    // Header validation checks recompute a valid MAC so failures isolate header
    // checks rather than accidental authentication rejection.
    {
        auto badMagic = *k_Bytes;
        badMagic[0] = 'X';
        k_RecomputeMac(badMagic);
        if (!Require(!k_Parse(std::move(badMagic)), "bad snapshot magic with valid mac"))
        {
            return false;
        }
    }
    for (const int k_Delta : {-1, 1})
    {
        auto changed = *k_Bytes;
        changed[8] = static_cast<char>(k_Version + k_Delta);
        k_RecomputeMac(changed);
        if (!Require(!k_Parse(std::move(changed)), "unsupported snapshot version with valid mac"))
        {
            return false;
        }
    }
    {
        auto flagged = *k_Bytes;
        flagged[12] = static_cast<char>(package ? (1u << 2u) : 1u);
        k_RecomputeMac(flagged);
        if (!Require(!k_Parse(std::move(flagged)), "unknown snapshot flags with valid mac"))
        {
            return false;
        }
    }
    if (package)
    {
        auto orphan = *k_Bytes;
        orphan[12] = static_cast<char>(Agni::k_PkgSnapshotFlagHasReplaceBit);
        k_RecomputeMac(orphan);
        if (!Require(!k_Parse(std::move(orphan)), "orphan replace-bit flag with valid mac"))
        {
            return false;
        }
        auto knownFlag = *k_Bytes;
        knownFlag[12] = static_cast<char>(Agni::k_PkgSnapshotFlagReplaceBitKnown);
        k_RecomputeMac(knownFlag);
        auto parsedFlagged = Agni::ParsePackageSnapshot(k_Secret, "demo", k_Context, std::move(knownFlag));
        if (!Require(parsedFlagged.has_value() && parsedFlagged->m_HasReplaceBit == std::optional<bool>(false),
                     "known replace-bit flag with valid mac accepted"))
        {
            return false;
        }
    }
    // Separate MAC-integrity rejection checks (header otherwise valid).
    {
        auto badMac = *k_Bytes;
        badMac[16] = static_cast<char>(static_cast<unsigned char>(badMac[16]) ^ 0xFFu);
        if (!Require(!k_Parse(std::move(badMac)), "corrupted snapshot mac"))
        {
            return false;
        }
        auto badPayload = *k_Bytes;
        badPayload.back() = static_cast<char>(static_cast<unsigned char>(badPayload.back()) ^ 0xFFu);
        if (!Require(!k_Parse(std::move(badPayload)), "corrupted snapshot payload mac"))
        {
            return false;
        }
    }
    for (size_t end = 0; end < k_Bytes->size(); ++end)
    {
        if (!Require(!k_Parse(k_Bytes->substr(0, end)), "truncated container"))
        {
            return false;
        }
    }
    auto snapshot = k_Parse(*k_Bytes);
    if (!snapshot || snapshot->m_Units.size() != 1)
    {
        std::fprintf(stderr, "reading fixture\n");
        return false;
    }
    auto& index = snapshot->m_Units.front();
    const auto k_Blob = snapshot->RawView().substr(index.m_BlobOffset, index.m_BlobSize);
    const auto k_Tables = snapshot->RawView().substr(snapshot->m_ProgOffset, snapshot->m_ProgSize);
    // Recorded before splitting std_snapshot.cpp at 127d6316c. The enclosing
    // manifest includes a wall-clock timestamp. These payloads are deterministic.
    if (!Require(k_Blob.size() == 126 && Agni::HashHex(k_Blob) == "6bb59470ddbddff3b0bddadf3e8ed81b3b396"
                                                                  "7105a4aabf0a562d1a459b08b93",
                 "unit wire bytes"))
    {
        return false;
    }
    if (!Require(k_Tables.size() == 19 && Agni::HashHex(k_Tables) == "8889cccff881662bea300cf9973c7790ccb9"
                                                                     "0002d4fb29ff0860680e6db2582e",
                 "program tables wire bytes"))
    {
        return false;
    }
    Agni::Source source;
    Agni::Module module;
    std::vector<Agni::Span> inactive;
    Agni::StdSnapshotUnitFixups fixups;
    const auto k_Decode = [&]
    {
        return snapshot->DecodeUnit(0, k_File, source, module, inactive, fixups);
    };
    for (index.m_BlobSize = 0; index.m_BlobSize < k_Blob.size(); ++index.m_BlobSize)
    {
        if (!Require(!k_Decode(), "truncated unit payload"))
        {
            return false;
        }
    }
    if (!Require(k_Decode(), "decoding unit"))
    {
        return false;
    }
    return Require(module.m_Name == "std.sample" && module.m_Functions.size() == 1 &&
                       module.m_Functions.front().m_Name == "answer" &&
                       module.m_Functions.front().m_Span.m_Start == 20 &&
                       module.m_Functions.front().m_Result.m_Name == "i32" && inactive.size() == 1 &&
                       inactive.front().m_Start == 1 && inactive.front().m_End == 4,
                   "decoded unit fields");
}
} // namespace
auto main() -> int
{
    return (CheckSnapshot(false) && CheckSnapshot(true)) ? 0 : 1;
}
