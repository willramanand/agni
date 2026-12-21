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

// Captured at 04d41e742. Both keys include the strict capability policy.
// Relative roots keep the expected bytes independent of the checkout.
[[nodiscard]]
auto CheckSnapshotKeys() -> bool
{
    const auto k_Standard = Agni::StdSnapshotContextDigest("fixture", "stdlib");
    const auto k_Package = Agni::PackageSnapshotContextDigest("fixture", "pkg", "root");
    if (Agni::ToHex(k_Standard) != "596ba4c2bfe3ffee81472c3007e5b580d034823117f106baf47934786e9cfcd6" ||
        Agni::ToHex(k_Package) != "e193a01b712b7fa35718504e70ced5daca087fe367b87969375ef289ae6ea3a2")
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
                             "ae836584443ea071e3aa2f53e8890a7404ce21f08445b25b95f059a3df84ddf5",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseManifest(k_Key, data);
                             }))
    {
        return false;
    }
    if (!CheckRecord("copies", Agni::FormatCopies(k_Key, {{k_Input, {"a", "z"}}}),
                     "4be51185e7313b20fca01ce960d9d05c428544c9400c3b728257e94acd98369d",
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
                             "02e60d61afe5e7fe4dbbed48979425aa7c1375bd7e1112a0467038a4c6c2f1bf",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseInputManifest(k_Key, data, data.size());
                             }))
    {
        return false;
    }
    const Agni::StatIndexEntry k_Entry{"app", {}, k_Input, k_Executable};
    if (!CheckOptionalRecord("stats", Agni::FormatStatIndex(k_Key, {k_Entry}),
                             "7db1a240781e02f5575c47c811f495e147a1266d2bc88dba23c00bf93cd6f644",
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
                             "1a2321d330c170b4ebea9b69a5299e2f32efc682508e07f6378d5e494c958fe1",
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
                             "e0aa311983723d3ae73c1b7ee93f0f9f13e2aab52149092e1174ec62474c5c12",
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
                             "92aeb2e40e4dd92ecd7b7091b63293f38b64fda14f01c57622100485c8a5366b",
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
                     "65cb970c6d07c6a956ce6c82767a51402019408be30dbb6e53387372fa3995da",
                     [&](std::string_view data)
                     {
                         return Agni::ParseSummaries(k_Key, data, data.size());
                     }))
    {
        return false;
    }

    // Captured before moving the shared stdlib cache at 8a0f610d1.
    if (!CheckRecord("stdlib object metadata", Agni::FormatStdObjectMeta(k_Key, {19, k_Executable}),
                     "643c917a15330d3710adc7fb85cca69e52cfac906013cebb284b993db983d25c",
                     [&](std::string_view data)
                     {
                         return Agni::ParseStdObjectMeta(k_Key, data);
                     }))
    {
        return false;
    }
    return CheckRecord("stdlib callees", Agni::FormatStdCallees(k_Key, {"a", "z"}),
                       "00f0e673f2529560dfc3666fc6dae2fe3a84c901b1918ed62c4e314b1b182820",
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
