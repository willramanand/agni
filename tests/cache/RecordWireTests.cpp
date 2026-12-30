#include <cstddef>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include "base/Hash.hpp"
#include "cache/InputManifest.hpp"
#include "cache/InstanceVerdict.hpp"
#include "cache/Manifest.hpp"
#include "cache/PartitionMemo.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StatIndex.hpp"
#include "cache/StdlibFormat.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/BodySummary.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "partition/InstanceVerdict.hpp"
#include "partition/Memo.hpp"

namespace
{
template <class Read>
[[nodiscard]]
auto CheckRecord(const char* name, const std::string& bytes, const char* expected, Read read) -> bool
{
    if (Agni::HashHex(bytes) != expected)
    {
        std::fprintf(stderr, "%s\n", name);
        return false;
    }
    if (!read(bytes))
    {
        std::fprintf(stderr, "%s\n", name);
        return false;
    }
    if (read(bytes + "!"))
    {
        std::fprintf(stderr, "%s\n", name);
        return false;
    }
    for (size_t n = 0; n < bytes.size(); ++n)
    {
        if (read(std::string_view(bytes).substr(0, n)))
        {
            std::fprintf(stderr, "%s\n", name);
            return false;
        }
    }
    return true;
}

template <class Read>
[[nodiscard]]
auto CheckOptionalRecord(const char* name, const std::optional<std::string>& bytes, const char* expected, Read read)
    -> bool
{
    if (!bytes)
    {
        std::fprintf(stderr, "%s\n", name);
        return false;
    }
    return CheckRecord(name, *bytes, expected, read);
}

// Updated for snapshot format versions std=26 / pkg=14. Both keys include the strict capability policy.
// Relative roots keep the expected bytes independent of the checkout.
[[nodiscard]]
auto CheckSnapshotKeys() -> bool
{
    const auto k_Standard = Agni::StdSnapshotContextDigest("fixture", "stdlib");
    const auto k_Package = Agni::PackageSnapshotContextDigest("fixture", "pkg", "root");
    if (Agni::ToHex(k_Standard) != "1486e43be0671b2f94a6d295091285e2293108246ffb897bd63955f5269a3e0c" ||
        Agni::ToHex(k_Package) != "e5699d4def9629772b48c8fb9a832b924d086bfe81fe40410fec9aec50187769")
    {
        std::fprintf(stderr, "snapshot context bytes\n");
        return false;
    }
    if (k_Standard == Agni::StdSnapshotContextDigest("other", "stdlib") ||
        k_Standard == Agni::StdSnapshotContextDigest("fixture", "other") ||
        k_Package == Agni::PackageSnapshotContextDigest("other", "pkg", "root") ||
        k_Package == Agni::PackageSnapshotContextDigest("fixture", "other", "root") ||
        k_Package == Agni::PackageSnapshotContextDigest("fixture", "pkg", "other"))
    {
        std::fprintf(stderr, "snapshot context invalidation\n");
        return false;
    }
    return true;
}

// Stable records captured at b1b9f931f, before splitting the cache owners.
// Bytes cover the domain/version, field order, lengths and stored digest.
[[nodiscard]]
auto CheckFormats() -> bool
{
    const auto k_Key = Agni::HashBytes("fixture");
    const auto k_Input = Agni::HashBytes("input");
    const auto k_Executable = Agni::HashBytes("output");
    const Agni::Manifest k_Manifest{{{k_Input, k_Executable, 19}}, k_Executable};
    if (!CheckOptionalRecord("manifest", Agni::FormatManifest(k_Key, k_Manifest),
                             "6f705e5dfb1d2ac5b7405665f8cc32d9e72b2b37fa40b1ace15f525186904e53",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseManifest(k_Key, data);
                             }))
    {
        return false;
    }
    if (!CheckRecord("copies", Agni::FormatCopies(k_Key, {{k_Input, {"a", "z"}}}),
                     "572fec271e4463b58079a54315387c6220b136d7552f9fabd0a7aeadf9332213",
                     [&](std::string_view data)
                     {
                         return Agni::ParseCopies(k_Key, data, data.size());
                     }))
    {
        return false;
    }
    Agni::InputManifest inputs;
    inputs.m_Context = k_Input;
    inputs.m_Output = "app";
    inputs.m_CguManifest = k_Input;
    inputs.m_CguCount = 1;
    inputs.m_Executable = k_Executable;
    inputs.m_Files.push_back({"src/main.agni", 19, k_Input});
    if (!CheckOptionalRecord("inputs", Agni::FormatInputManifest(k_Key, inputs, 4096),
                             "a6d84eb5437983edbd5acc42a74295a5917d7cb541ff6bb5717996a28f276fb9",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseInputManifest(k_Key, data, data.size());
                             }))
    {
        return false;
    }
    const Agni::StatIndexEntry k_Entry{"app", {}, k_Input, k_Executable};
    if (!CheckOptionalRecord("stats", Agni::FormatStatIndex(k_Key, {k_Entry}),
                             "0e631ddb019e93d8189fa27470f3a6c4a9f650a9cc64f2d5d676007b04605bfa",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseStatIndex(k_Key, data);
                             }))
    {
        return false;
    }
    Agni::PartitionMemo memo;
    memo.m_SlotKey = k_Input;
    memo.m_ProgramDigest = k_Executable;
    memo.m_UnitInputs.push_back(k_Input);
    memo.m_UnitPlacements.push_back(k_Executable);
    if (!CheckOptionalRecord("partition", Agni::FormatPartitionMemo(k_Key, memo),
                             "d8f1728d06f9c7e6e46c7f96be0f9de079e3b3072fa0bddb4d28c91c0dc62e3a",
                             [&](std::string_view data)
                             {
                                 return Agni::ParsePartitionMemo(k_Key, data);
                             }))
    {
        return false;
    }
    Agni::InstanceVerdictCache verdict;
    verdict.m_SlotKey = k_Input;
    if (!CheckOptionalRecord("verdict", Agni::FormatInstanceVerdictCache(k_Key, verdict),
                             "0d0c24561e675936fde7922be654b8c4de2abfd63b68907812a5dc397a8fff74",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseInstanceVerdictCache(k_Key, data);
                             }))
    {
        return false;
    }
    Agni::SurfaceDepManifest surfaces;
    surfaces.m_SlotKey = k_Input;
    if (!CheckOptionalRecord("surface", Agni::FormatSurfaceDeps(k_Key, surfaces),
                             "9469f123f783a64051f42cc114406ba657bb082a92701eae8b542a6362a7e63c",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseSurfaceDeps(k_Key, data, data.size());
                             }))
    {
        return false;
    }
    Agni::SummaryFile summaries;
    summaries.m_Units.emplace_back();
    if (!CheckRecord("summaries", Agni::FormatSummaries(k_Key, summaries),
                     "6e61fd5291038416ed931a37790b5320a0dcca59225dd5c00b8dd18f7d2cb2f8",
                     [&](std::string_view data)
                     {
                         return Agni::ParseSummaries(k_Key, data, data.size());
                     }))
    {
        return false;
    }

    // Captured after the Phase 4B Agni cache-domain rename.
    if (!CheckRecord("stdlib object metadata", Agni::FormatStdObjectMeta(k_Key, {19, k_Executable}),
                     "a8c767591d9b823b7aae90cce7aaa2b308f7edb32f60e55ca7b1a2cb929822bf",
                     [&](std::string_view data)
                     {
                         return Agni::ParseStdObjectMeta(k_Key, data);
                     }))
    {
        return false;
    }
    return CheckRecord("stdlib callees", Agni::FormatStdCallees(k_Key, {"a", "z"}),
                       "9910ac10936b8b562bc0e114146e1f0a0b518685540488d2f105aaed4fe491ca",
                       [&](std::string_view data)
                       {
                           return Agni::ParseStdCallees(k_Key, data, data.size());
                       });
}
} // namespace

auto main() -> int
{
    if (!CheckFormats() || !CheckSnapshotKeys())
    {
        return 1;
    }
    const Agni::Program k_Program;
    const auto k_Decoded = Agni::DecodeMemoType(k_Program, "N3:i32");
    if (!k_Decoded || *k_Decoded != Agni::Type{"i32"} || Agni::EncodeMemoType(k_Program, *k_Decoded) != "N3:i32")
    {
        std::fprintf(stderr, "type identity\n");
        return 1;
    }
    for (const char* invalid : {"", "N3:i3", "N3:i32!", "N0:", "N999999999999999999999999:i32"})
    {
        if (Agni::DecodeMemoType(k_Program, invalid))
        {
            std::fprintf(stderr, "invalid type identity accepted\n");
            return 1;
        }
    }
    return 0;
}
