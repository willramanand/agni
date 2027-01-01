#include "cache/snapshot/PackageDag.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#else
#include <unistd.h>
#endif

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "platform/FileStat.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"

namespace
{

auto CurrentProcessId() -> uint64_t
{
#ifdef _WIN32
    return static_cast<uint64_t>(_getpid());
#else
    return static_cast<uint64_t>(getpid());
#endif
}

class ScopedTempDir
{
public:
    explicit ScopedTempDir(std::string_view prefix)
    {
        namespace Fs = std::filesystem;
        static std::atomic<uint64_t> counter{0};
        std::error_code ec;
        const Fs::path k_Base = Fs::temp_directory_path(ec);
        if (ec)
        {
            return;
        }
        const uint64_t k_Pid = CurrentProcessId();
        for (int attempt = 0; attempt < 128; ++attempt)
        {
            const uint64_t k_Seq = counter.fetch_add(1, std::memory_order_relaxed);
            const auto k_Stamp = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
            const Fs::path k_Candidate = k_Base / (std::string(prefix) + "-" + std::to_string(k_Pid) + "-" +
                                                   std::to_string(k_Stamp) + "-" + std::to_string(k_Seq));
            ec.clear();
            if (Fs::create_directory(k_Candidate, ec) && !ec)
            {
                m_Path = k_Candidate;
                return;
            }
        }
    }

    ~ScopedTempDir()
    {
        if (!m_Path.empty())
        {
            std::error_code ec;
            std::filesystem::remove_all(m_Path, ec);
        }
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    auto operator=(const ScopedTempDir&) -> ScopedTempDir& = delete;

    [[nodiscard]]
    auto Valid() const noexcept -> bool
    {
        return !m_Path.empty();
    }

    [[nodiscard]]
    auto Path() const noexcept -> const std::filesystem::path&
    {
        return m_Path;
    }

private:
    std::filesystem::path m_Path;
};

auto Require(bool ok, const char* message) -> bool
{
    if (!ok)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        return false;
    }
    return true;
}

auto ReadU32Le(const std::string& bytes, size_t offset) -> uint32_t
{
    return static_cast<uint32_t>(static_cast<unsigned char>(bytes[offset])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(bytes[offset + 1])) << 8u) |
           (static_cast<uint32_t>(static_cast<unsigned char>(bytes[offset + 2])) << 16u) |
           (static_cast<uint32_t>(static_cast<unsigned char>(bytes[offset + 3])) << 24u);
}

void WriteU32Le(std::string& bytes, size_t offset, uint32_t value)
{
    bytes[offset] = static_cast<char>(value & 0xFFu);
    bytes[offset + 1] = static_cast<char>((value >> 8u) & 0xFFu);
    bytes[offset + 2] = static_cast<char>((value >> 16u) & 0xFFu);
    bytes[offset + 3] = static_cast<char>((value >> 24u) & 0xFFu);
}

auto IndexOf(const std::vector<std::string>& items, std::string_view target) -> size_t
{
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (items[i] == target)
        {
            return i;
        }
    }
    return items.size();
}

auto Contains(const std::vector<std::string>& items, std::string_view target) -> bool
{
    return IndexOf(items, target) < items.size();
}

void AddPackage(Agni::SourcePlan& plan, const std::string& id, const std::vector<std::string>& deps)
{
    Agni::CompilerPackage pkg;
    pkg.m_Name = id;
    pkg.m_Version = "0.1.0";
    pkg.m_Root = std::filesystem::path("ws") / id;
    pkg.m_SourceRoot = pkg.m_Root / "src";
    pkg.m_Entry = pkg.m_SourceRoot / (id == plan.m_EntryPackage ? "main.agni" : "lib.agni");
    for (const auto& dep : deps)
    {
        pkg.m_Dependencies.emplace(dep, dep);
    }
    plan.m_Packages.emplace(id, std::move(pkg));
}

auto TestBuildResolvedPackageDagDiamond() -> bool
{
    Agni::SourcePlan plan;
    plan.m_EntryPackage = "app";
    plan.m_Identity = "diamond-plan-v1";
    AddPackage(plan, "app", {"left", "right"});
    AddPackage(plan, "left", {"core"});
    AddPackage(plan, "right", {"core"});
    AddPackage(plan, "core", {});

    const auto k_Dag = Agni::BuildResolvedPackageDag(plan);
    const std::vector<std::vector<std::string>> k_ExpectedLevels = {{"core"}, {"left", "right"}};

    if (!Require(k_Dag.m_EntryPackage == "app", "diamond entry package"))
    {
        return false;
    }
    if (!Require(k_Dag.m_Levels == k_ExpectedLevels, "diamond levels"))
    {
        return false;
    }
    if (!Require(k_Dag.m_TopoOrder.size() == 3, "diamond topo size"))
    {
        return false;
    }
    const size_t k_CorePos = IndexOf(k_Dag.m_TopoOrder, "core");
    const size_t k_LeftPos = IndexOf(k_Dag.m_TopoOrder, "left");
    const size_t k_RightPos = IndexOf(k_Dag.m_TopoOrder, "right");
    if (!Require(k_CorePos < k_LeftPos && k_CorePos < k_RightPos && k_LeftPos < 3 && k_RightPos < 3,
                 "diamond topo ordering"))
    {
        return false;
    }

    const auto* leftNode = k_Dag.FindNode("left");
    const auto* rightNode = k_Dag.FindNode("right");
    const auto* coreNode = k_Dag.FindNode("core");
    if (!Require(leftNode != nullptr && rightNode != nullptr && coreNode != nullptr, "diamond FindNode"))
    {
        return false;
    }
    if (!Require(k_Dag.FindNode("app") == nullptr && k_Dag.FindNode("unknown") == nullptr,
                 "diamond excludes entry and unknown"))
    {
        return false;
    }
    if (!Require(Contains(leftNode->m_TransitiveUpstreams, "core") &&
                     Contains(rightNode->m_TransitiveUpstreams, "core") && coreNode->m_TransitiveUpstreams.empty(),
                 "diamond transitive upstreams"))
    {
        return false;
    }
    if (!Require(leftNode->m_MutablePath && rightNode->m_MutablePath && coreNode->m_MutablePath,
                 "diamond mutable path"))
    {
        return false;
    }

    const auto k_DagAgain = Agni::BuildResolvedPackageDag(plan);
    return Require(Agni::DigestEqual(k_Dag.m_DagDigest, k_DagAgain.m_DagDigest) &&
                       k_Dag.m_Levels == k_DagAgain.m_Levels && k_Dag.m_TopoOrder == k_DagAgain.m_TopoOrder,
                   "diamond determinism");
}

auto TestBuildResolvedPackageDagChainAndStar() -> bool
{
    Agni::SourcePlan chainPlan;
    chainPlan.m_EntryPackage = "app";
    chainPlan.m_Identity = "chain-plan-v1";
    AddPackage(chainPlan, "app", {"p3"});
    AddPackage(chainPlan, "p3", {"p2"});
    AddPackage(chainPlan, "p2", {"p1"});
    AddPackage(chainPlan, "p1", {});

    const auto k_ChainDag = Agni::BuildResolvedPackageDag(chainPlan);
    const std::vector<std::vector<std::string>> k_ExpectedChain = {{"p1"}, {"p2"}, {"p3"}};
    if (!Require(k_ChainDag.m_Levels == k_ExpectedChain, "chain levels"))
    {
        return false;
    }
    const auto* p3Node = k_ChainDag.FindNode("p3");
    if (!Require(p3Node != nullptr && p3Node->m_TransitiveUpstreams == std::vector<std::string>{"p1", "p2"},
                 "chain transitive upstreams"))
    {
        return false;
    }

    Agni::SourcePlan starPlan;
    starPlan.m_EntryPackage = "app";
    starPlan.m_Identity = "star-plan-v1";
    AddPackage(starPlan, "app", {"d4", "d2", "d1", "d3"});
    AddPackage(starPlan, "d4", {});
    AddPackage(starPlan, "d2", {});
    AddPackage(starPlan, "d1", {});
    AddPackage(starPlan, "d3", {});

    const auto k_StarDag = Agni::BuildResolvedPackageDag(starPlan);
    const std::vector<std::vector<std::string>> k_ExpectedStar = {{"d1", "d2", "d3", "d4"}};
    if (!Require(k_StarDag.m_Levels == k_ExpectedStar, "star levels sorted"))
    {
        return false;
    }
    const auto k_StarDagAgain = Agni::BuildResolvedPackageDag(starPlan);
    return Require(Agni::DigestEqual(k_StarDag.m_DagDigest, k_StarDagAgain.m_DagDigest) &&
                       k_StarDag.m_Levels == k_StarDagAgain.m_Levels,
                   "star determinism");
}

auto TestBuildResolvedPackageDagRejectsCycles() -> bool
{
    const auto k_AssertEmpty = [](const Agni::ResolvedPackageDag& dag, const char* label) -> bool
    {
        return Require(dag.m_EntryPackage == "app" && dag.m_TopoOrder.empty() && dag.m_Levels.empty() &&
                           dag.m_Nodes.empty() && dag.m_DagDigest == Agni::Digest{},
                       label);
    };

    // 1. Direct 2-node cycle.
    {
        Agni::SourcePlan plan;
        plan.m_EntryPackage = "app";
        plan.m_Identity = "cycle2-v1";
        AddPackage(plan, "app", {"a"});
        AddPackage(plan, "a", {"b"});
        AddPackage(plan, "b", {"a"});
        if (!k_AssertEmpty(Agni::BuildResolvedPackageDag(plan), "2-node cycle yields empty DAG"))
        {
            return false;
        }
    }

    // 2. 3-node cycle plus an unrelated valid leaf (must produce no partial ordering).
    {
        Agni::SourcePlan plan;
        plan.m_EntryPackage = "app";
        plan.m_Identity = "cycle3-partial-v1";
        AddPackage(plan, "app", {"a", "leaf"});
        AddPackage(plan, "a", {"b"});
        AddPackage(plan, "b", {"c"});
        AddPackage(plan, "c", {"a"});
        AddPackage(plan, "leaf", {});
        if (!k_AssertEmpty(Agni::BuildResolvedPackageDag(plan), "3-node cycle with leaf yields empty DAG"))
        {
            return false;
        }
    }

    // 3. Self-loop cycle.
    {
        Agni::SourcePlan plan;
        plan.m_EntryPackage = "app";
        plan.m_Identity = "self-cycle-v1";
        AddPackage(plan, "app", {"self"});
        AddPackage(plan, "self", {"self"});
        if (!k_AssertEmpty(Agni::BuildResolvedPackageDag(plan), "self-cycle yields empty DAG"))
        {
            return false;
        }
    }

    // 4. Cycle through entry package.
    {
        Agni::SourcePlan plan;
        plan.m_EntryPackage = "app";
        plan.m_Identity = "entry-cycle-v1";
        AddPackage(plan, "app", {"a"});
        AddPackage(plan, "a", {"app"});
        if (!k_AssertEmpty(Agni::BuildResolvedPackageDag(plan), "entry-package cycle yields empty DAG"))
        {
            return false;
        }
    }

    return true;
}

auto TestPackageUnitIndex() -> bool
{
    Agni::Program program;

    auto std0 = std::make_unique<Agni::Unit>();
    std0->m_ShippedStd = true;
    std0->m_SnapshotHydrated = false;
    std0->m_Module.m_Name = "std.core";
    program.m_Units.push_back(std::move(std0)); // index 0

    auto std1 = std::make_unique<Agni::Unit>();
    std1->m_ShippedStd = true;
    std1->m_SnapshotHydrated = true;
    std1->m_Module.m_Name = "std.io";
    program.m_Units.push_back(std::move(std1)); // index 1

    auto core = std::make_unique<Agni::Unit>();
    core->m_PackageId = "core";
    core->m_SnapshotHydrated = true;
    core->m_Module.m_Name = "core";
    program.m_Units.push_back(std::move(core)); // index 2

    auto left = std::make_unique<Agni::Unit>();
    left->m_PackageId = "left";
    left->m_SnapshotHydrated = false;
    left->m_Module.m_Name = "left";
    left->m_Imports.emplace("core", size_t{2});
    program.m_Units.push_back(std::move(left)); // index 3

    auto right = std::make_unique<Agni::Unit>();
    right->m_PackageId = "right";
    right->m_SnapshotHydrated = false;
    right->m_Module.m_Name = "right";
    Agni::Unit::ImportedSymbol sym{};
    sym.m_Kind = Agni::Unit::ImportedSymbol::Kind::Function;
    sym.m_Unit = 2;
    sym.m_Name = "helper";
    right->m_ImportedSymbols.emplace("helper", std::move(sym));
    program.m_Units.push_back(std::move(right)); // index 4

    const auto k_Index = Agni::PackageUnitIndex::Build(program);
    if (!Require(k_Index.HydratedStdCount() == 1, "hydrated std count"))
    {
        return false;
    }
    if (!Require(k_Index.StdUnitIndices().size() == 2 && k_Index.HydratedStdUnitIndices() == std::vector<size_t>{1},
                 "std unit indices"))
    {
        return false;
    }

    const auto* coreBucket = k_Index.FindPackage("core");
    const auto* leftBucket = k_Index.FindPackage("left");
    const auto* rightBucket = k_Index.FindPackage("right");
    if (!Require(coreBucket != nullptr && leftBucket != nullptr && rightBucket != nullptr, "FindPackage present"))
    {
        return false;
    }
    if (!Require(k_Index.FindPackage("missing") == nullptr, "FindPackage missing"))
    {
        return false;
    }
    if (!Require(k_Index.HasHydratedUnits("core") && !k_Index.HasHydratedUnits("left") &&
                     !k_Index.HasHydratedUnits("right") && !k_Index.HasHydratedUnits("missing"),
                 "HasHydratedUnits"))
    {
        return false;
    }
    if (!Require(coreBucket->m_UnitIndices == std::vector<size_t>{2} &&
                     coreBucket->m_HydratedIndices == std::vector<size_t>{2} &&
                     coreBucket->m_ActualUpstreamPackages.empty(),
                 "core bucket"))
    {
        return false;
    }
    const std::vector<std::string> k_ExpectedUpstream = {"core"};
    if (!Require(leftBucket->m_UnitIndices == std::vector<size_t>{3} && leftBucket->m_HydratedIndices.empty() &&
                     leftBucket->m_ActualUpstreamPackages == k_ExpectedUpstream,
                 "left bucket upstreams"))
    {
        return false;
    }
    return Require(rightBucket->m_UnitIndices == std::vector<size_t>{4} && rightBucket->m_HydratedIndices.empty() &&
                       rightBucket->m_ActualUpstreamPackages == k_ExpectedUpstream,
                   "right bucket upstreams");
}

auto TestReplaceBitAndDetailedRead() -> bool
{
    const std::filesystem::path k_Root = "fixture";
    const auto k_File = k_Root / "src" / "lib.agni";
    Agni::Program program;
    program.m_PhasesComplete = true;
    program.m_BorrowsChecked = true;
    program.m_Units.push_back(std::make_unique<Agni::Unit>());
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Storage = std::make_unique<Agni::Source>();
    unit->m_Source = unit->m_Storage.get();
    unit->m_Source->m_Text = "module demo;\npub fn answer(): i32;\n";
    unit->m_Source->m_Path = k_File.string();
    unit->m_Origin.m_ReadStat = Agni::FileStatMeta{};
    unit->m_Origin.m_ReadStat->m_Size = unit->m_Source->m_Text.size();
    unit->m_Module.m_Name = "demo";
    unit->m_ShippedStd = false;
    unit->m_PackageId = "demo";
    auto& fn = unit->m_Module.m_Functions.emplace_back();
    fn.m_Name = "answer";
    fn.m_LinkName = "demo.answer";
    fn.m_PublicSymbol = true;
    fn.m_Result = Agni::Type{"i32"};
    fn.m_Span = {13, 34};
    program.m_Units.push_back(std::move(unit));

    const auto k_Secret = Agni::HashBytes("p06 snapshot fixture secret");
    const auto k_Context = Agni::HashBytes("p06 snapshot fixture context");

    const auto k_NulloptBytes =
        Agni::SerializePackageSnapshot(k_Secret, k_Context, "demo", k_Root, {}, {}, program, std::nullopt);
    const auto k_FalseBytes =
        Agni::SerializePackageSnapshot(k_Secret, k_Context, "demo", k_Root, {}, {}, program, false);
    const auto k_TrueBytes = Agni::SerializePackageSnapshot(k_Secret, k_Context, "demo", k_Root, {}, {}, program, true);
    if (!k_NulloptBytes.has_value() || !k_FalseBytes.has_value() || !k_TrueBytes.has_value())
    {
        return Require(false, "serialize replace-bit variants");
    }

    if (!Require(k_NulloptBytes->size() >= Agni::k_StdSnapshotHeaderBytes && ReadU32Le(*k_NulloptBytes, 12) == 0u,
                 "nullopt flags == 0"))
    {
        return false;
    }
    const auto k_ParsedNull = Agni::ParsePackageSnapshotDetailed(k_Secret, "demo", k_Context, *k_NulloptBytes);
    if (!k_ParsedNull.m_Snapshot.has_value() || !Require(k_ParsedNull.m_Status == Agni::PackageSnapshotReadStatus::Ok &&
                                                             !k_ParsedNull.m_Snapshot->m_HasReplaceBit.has_value(),
                                                         "parse nullopt replace-bit"))
    {
        return false;
    }

    if (!Require(ReadU32Le(*k_FalseBytes, 12) == Agni::k_PkgSnapshotFlagReplaceBitKnown, "false flags"))
    {
        return false;
    }
    const auto k_ParsedFalse = Agni::ParsePackageSnapshotDetailed(k_Secret, "demo", k_Context, *k_FalseBytes);
    if (!k_ParsedFalse.m_Snapshot.has_value() ||
        !Require(k_ParsedFalse.m_Status == Agni::PackageSnapshotReadStatus::Ok &&
                     k_ParsedFalse.m_Snapshot->m_HasReplaceBit == std::optional<bool>(false),
                 "parse false replace-bit"))
    {
        return false;
    }

    if (!Require(ReadU32Le(*k_TrueBytes, 12) ==
                     (Agni::k_PkgSnapshotFlagReplaceBitKnown | Agni::k_PkgSnapshotFlagHasReplaceBit),
                 "true flags"))
    {
        return false;
    }
    const auto k_ParsedTrue = Agni::ParsePackageSnapshotDetailed(k_Secret, "demo", k_Context, *k_TrueBytes);
    if (!k_ParsedTrue.m_Snapshot.has_value() ||
        !Require(k_ParsedTrue.m_Status == Agni::PackageSnapshotReadStatus::Ok &&
                     k_ParsedTrue.m_Snapshot->m_HasReplaceBit == std::optional<bool>(true),
                 "parse true replace-bit"))
    {
        return false;
    }

    auto corrupt = *k_TrueBytes;
    corrupt[corrupt.size() - 1] = static_cast<char>(static_cast<unsigned char>(corrupt[corrupt.size() - 1]) ^ 0xFFu);
    const auto k_CorruptRes = Agni::ParsePackageSnapshotDetailed(k_Secret, "demo", k_Context, std::move(corrupt));
    if (!Require(k_CorruptRes.m_Status == Agni::PackageSnapshotReadStatus::DeserializationError &&
                     !k_CorruptRes.m_Snapshot.has_value(),
                 "corrupt byte -> DeserializationError"))
    {
        return false;
    }

    // Version downgrade/mismatch -> DeserializationError
    for (const uint32_t k_BadVersion : {Agni::k_PkgSnapshotVersion - 1u, Agni::k_PkgSnapshotVersion + 1u})
    {
        auto badVer = *k_NulloptBytes;
        WriteU32Le(badVer, 8, k_BadVersion);
        const auto k_BadVerRes = Agni::ParsePackageSnapshotDetailed(k_Secret, "demo", k_Context, std::move(badVer));
        if (!Require(k_BadVerRes.m_Status == Agni::PackageSnapshotReadStatus::DeserializationError &&
                         !k_BadVerRes.m_Snapshot.has_value(),
                     "version mismatch -> DeserializationError"))
        {
            return false;
        }
    }

    // Unknown flag bits -> DeserializationError
    auto unknownFlag = *k_NulloptBytes;
    WriteU32Le(unknownFlag, 12, Agni::k_PkgSnapshotFlagReplaceBitKnown | (1u << 2u));
    const auto k_UnknownFlagRes =
        Agni::ParsePackageSnapshotDetailed(k_Secret, "demo", k_Context, std::move(unknownFlag));
    if (!Require(k_UnknownFlagRes.m_Status == Agni::PackageSnapshotReadStatus::DeserializationError &&
                     !k_UnknownFlagRes.m_Snapshot.has_value(),
                 "unknown flag bits -> DeserializationError"))
    {
        return false;
    }

    // Orphan HasReplaceBit without ReplaceBitKnown -> DeserializationError
    auto orphanFlag = *k_NulloptBytes;
    WriteU32Le(orphanFlag, 12, Agni::k_PkgSnapshotFlagHasReplaceBit);
    const auto k_OrphanFlagRes = Agni::ParsePackageSnapshotDetailed(k_Secret, "demo", k_Context, std::move(orphanFlag));
    if (!Require(k_OrphanFlagRes.m_Status == Agni::PackageSnapshotReadStatus::DeserializationError &&
                     !k_OrphanFlagRes.m_Snapshot.has_value(),
                 "orphan HasReplaceBit -> DeserializationError"))
    {
        return false;
    }

    const auto k_WrongPkgRes = Agni::ParsePackageSnapshotDetailed(k_Secret, "other", k_Context, *k_TrueBytes);
    if (!Require(k_WrongPkgRes.m_Status == Agni::PackageSnapshotReadStatus::ContextMismatch &&
                     !k_WrongPkgRes.m_Snapshot.has_value(),
                 "wrong package id -> ContextMismatch"))
    {
        return false;
    }

    const ScopedTempDir k_MissingRoot("agni-p06-missing");
    if (!Require(k_MissingRoot.Valid(), "create unique temp dir for missing snapshot"))
    {
        return false;
    }
    const auto k_MissingPath = k_MissingRoot.Path() / "nonexistent-snapshot.agnipkgmod";
    const auto k_AbsentRes = Agni::ReadPackageSnapshotDetailed(k_Secret, "demo", k_Context, k_MissingPath);
    return Require(k_AbsentRes.m_Status == Agni::PackageSnapshotReadStatus::Absent &&
                       !k_AbsentRes.m_Snapshot.has_value(),
                   "nonexistent path -> Absent");
}

auto TestSharedPhysicalValidationReuse() -> bool
{
    namespace Fs = std::filesystem;
    std::error_code ec;
    const ScopedTempDir k_TempRoot("agni-p06-physical-reuse");
    if (!Require(k_TempRoot.Valid(), "create unique temp dir for PackageInputsFresh"))
    {
        return false;
    }
    const Fs::path& tempDir = k_TempRoot.Path();
    const Fs::path k_StdDir = tempDir / "std";
    const Fs::path k_PkgDir = tempDir / "pkg";
    Fs::create_directories(k_StdDir, ec);
    Fs::create_directories(k_PkgDir, ec);
    if (!Require(!ec, "create temp dirs for PackageInputsFresh"))
    {
        return false;
    }

    const Fs::path k_SharedFile = k_StdDir / "core.agni";
    const std::string k_OrigText = "module std::core;\npub fn id(x: i32): i32 { return x; }\n";
    {
        std::ofstream out(k_SharedFile, std::ios::binary);
        if (!Require(out.good(), "write shared file"))
        {
            return false;
        }
        out.write(k_OrigText.data(), static_cast<std::streamsize>(k_OrigText.size()));
        out.flush();
        if (!Require(out.good(), "fwrite shared file"))
        {
            return false;
        }
    }

    const auto k_Stat = Agni::QueryFileStat(k_SharedFile);
    if (!k_Stat.has_value())
    {
        return Require(false, "stat shared file");
    }

    Agni::PackageSnapshot snap;
    snap.m_StdInputs.push_back(Agni::PackageSourceInput{"core.agni", Agni::HashBytes(k_OrigText), *k_Stat, 0});

    std::unordered_map<std::string, Agni::Digest> verified;
    uint64_t reused = 0;
    const bool k_First = Agni::PackageInputsFresh(snap, k_StdDir, k_PkgDir, 0, verified, &reused);
    if (!Require(k_First && reused == 0 && verified.size() == 1, "first physical validation populates cache"))
    {
        return false;
    }

    const bool k_Second = Agni::PackageInputsFresh(snap, k_StdDir, k_PkgDir, 0, verified, &reused);
    if (!Require(k_Second && reused == 1, "second physical validation reuses cached result"))
    {
        return false;
    }

    // Mismatched expected digest against shared cache must be rejected.
    Agni::PackageSnapshot wrongDigestSnap;
    wrongDigestSnap.m_StdInputs.push_back(
        Agni::PackageSourceInput{"core.agni", Agni::HashBytes("different content"), *k_Stat, 0});
    if (!Require(!Agni::PackageInputsFresh(wrongDigestSnap, k_StdDir, k_PkgDir, 0, verified, &reused),
                 "shared cache rejects mismatched expected digest"))
    {
        return false;
    }

    // Modifying file content on disk must fail fresh validation.
    const std::string k_ModifiedText = "module std::core;\npub fn id(x: i32): i32 { return 1; }\n";
    {
        std::ofstream out(k_SharedFile, std::ios::binary);
        if (!Require(out.good(), "overwrite shared file"))
        {
            return false;
        }
        out.write(k_ModifiedText.data(), static_cast<std::streamsize>(k_ModifiedText.size()));
        out.flush();
        if (!Require(out.good(), "fwrite modified shared file"))
        {
            return false;
        }
    }
    std::unordered_map<std::string, Agni::Digest> freshVerified;
    uint64_t freshReused = 0;
    const bool k_AfterEdit = Agni::PackageInputsFresh(snap, k_StdDir, k_PkgDir, 0, freshVerified, &freshReused);
    return Require(!k_AfterEdit && freshReused == 0, "modified file invalidates PackageInputsFresh");
}

} // namespace

auto main() -> int
{
    if (!TestBuildResolvedPackageDagDiamond() || !TestBuildResolvedPackageDagChainAndStar() ||
        !TestBuildResolvedPackageDagRejectsCycles() || !TestPackageUnitIndex() || !TestReplaceBitAndDetailedRead() ||
        !TestSharedPhysicalValidationReuse())
    {
        return 1;
    }
    return 0;
}
