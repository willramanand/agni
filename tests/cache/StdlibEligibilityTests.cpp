#include "cache/StdlibEligibility.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "cache/CguKeyDelta.hpp"
#include "cache/CguKeys.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/PartitionEffects.hpp"
#include "cache/StdlibCache.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace
{
auto EligibleUnits() -> bool
{
    Agni::Program program;
    for (int i = 0; i < 4; ++i)
    {
        program.m_Units.push_back(std::make_unique<Agni::Unit>());
    }
    // The root cannot be shared even if it carries the shipped flag.
    program.m_Units[0]->m_ShippedStd = true;
    program.m_Units[1]->m_ShippedStd = true;
    program.m_Units[2]->m_ShippedStd = true;
    Agni::Partition partition;
    auto& cgu = partition.m_Cgus.emplace_back();
    const auto k_Eligible = [&]
    {
        return Agni::IsStdCacheEligible(program, partition, 0);
    };
    if (k_Eligible() || Agni::IsStdCacheEligible(program, partition, 1))
    {
        return false;
    }
    cgu.m_Unit = 1;
    if (!k_Eligible())
    {
        return false;
    }
    cgu.m_Entry = true;
    if (k_Eligible())
    {
        return false;
    }
    cgu.m_Entry = false;
    cgu.m_WholeProgram = true;
    if (k_Eligible())
    {
        return false;
    }
    cgu.m_WholeProgram = false;
    cgu.m_Instances = true;
    if (k_Eligible())
    {
        return false;
    }
    cgu.m_StdInstances = true;
    cgu.m_Providers = {2};
    cgu.m_GenericProviders = {{2, nullptr}};
    cgu.m_Fns = {{2, nullptr}};
    if (!k_Eligible())
    {
        return false;
    }
    // Reject the entry unit, a project source and an out-of-bounds index at
    // each point where an otherwise shareable shard can depend on another unit.
    for (const size_t k_Bad : {0U, 3U, 4U})
    {
        cgu.m_Unit = k_Bad;
        if (k_Eligible())
        {
            return false;
        }
        cgu.m_Unit = 1;
        cgu.m_Providers.front() = k_Bad;
        if (k_Eligible())
        {
            return false;
        }
        cgu.m_Providers.front() = 2;
        cgu.m_GenericProviders.front().first = k_Bad;
        if (k_Eligible())
        {
            return false;
        }
        cgu.m_GenericProviders.front().first = 2;
        cgu.m_Fns.front().m_Unit = k_Bad;
        if (k_Eligible())
        {
            return false;
        }
        cgu.m_Fns.front().m_Unit = 2;
    }
    return k_Eligible();
}
namespace Fs = std::filesystem;

struct TempDir
{
    Fs::path m_Path;
    explicit TempDir(const char* tag)
    {
        static std::atomic<uint64_t> counter{0};
#ifdef _WIN32
        const auto k_Pid = static_cast<unsigned long long>(_getpid());
#else
        const auto k_Pid = static_cast<unsigned long long>(::getpid());
#endif
        m_Path = Fs::temp_directory_path() / (std::string("agni-stdlib-test-") + tag + "-" + std::to_string(k_Pid) +
                                              "-" + std::to_string(++counter));
        std::error_code ec;
        Fs::remove_all(m_Path, ec);
        Fs::create_directories(m_Path, ec);
    }
    TempDir(const TempDir&) = delete;
    auto operator=(const TempDir&) -> TempDir& = delete;
    ~TempDir()
    {
        std::error_code ec;
        Fs::remove_all(m_Path, ec);
    }
};

struct EnvGuard
{
    std::string m_Name;
    std::string m_Old;
    bool m_HadOld = false;
    EnvGuard(const char* name, const char* value) : m_Name(name)
    {
        if (const auto k_Cur = Agni::TryEnvironmentValue(name); k_Cur && *k_Cur)
        {
            m_HadOld = true;
            m_Old = **k_Cur;
        }
        Set(value);
    }
    EnvGuard(const EnvGuard&) = delete;
    auto operator=(const EnvGuard&) -> EnvGuard& = delete;
    ~EnvGuard()
    {
        Set(m_HadOld ? m_Old.c_str() : nullptr);
    }

private:
    void Set(const char* value) const
    {
        const auto k_Var =
            value ? Agni::ProcessVariable::TryCreate(m_Name, value) : Agni::ProcessVariable::TryCreate(m_Name);
        if (k_Var)
        {
            (void)k_Var->Apply();
        }
    }
};

auto CheckWholeProgramEntryKeys() -> bool
{
    // CR-199: whole-program CGU keys and delta reuse must distinguish plain,
    // test (with distinct filters), and bench modes.
    Agni::Source src;
    src.m_Path = "root.agni";
    src.m_Text = "fn test_alpha() {} fn test_beta() {}";

    Agni::Program program;
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Source = &src;
    unit->m_PackageId = "pkg";
    unit->m_Module.m_Name = "root";
    Agni::Function fnAlpha;
    fnAlpha.m_Name = "test_alpha";
    fnAlpha.m_LinkName = "root::test_alpha";
    fnAlpha.m_Test = true;
    fnAlpha.m_TestName = "alpha";
    Agni::Function fnBeta;
    fnBeta.m_Name = "test_beta";
    fnBeta.m_LinkName = "root::test_beta";
    fnBeta.m_Test = true;
    fnBeta.m_TestName = "beta";
    unit->m_Module.m_Functions.push_back(std::move(fnAlpha));
    unit->m_Module.m_Functions.push_back(std::move(fnBeta));
    program.m_Units.push_back(std::move(unit));
    program.m_Order = {0};

    Agni::Partition partition;
    auto& cgu = partition.m_Cgus.emplace_back();
    cgu.m_WholeProgram = true;
    cgu.m_Entry = true;
    cgu.m_Fns.push_back({0, &program.m_Units[0]->m_Module.m_Functions[0]});
    cgu.m_Fns.push_back({0, &program.m_Units[0]->m_Module.m_Functions[1]});

    const auto k_Secret = Agni::HashBytes("cr199-secret");
    Agni::UnitInputs inputs(program);

    Agni::CguKeyContext plain;
    plain.m_Option = "-O2";
    plain.m_Cgus = "whole";

    Agni::CguKeyContext testAlpha = plain;
    testAlpha.m_TestBuild = true;
    testAlpha.m_TestFilter = "alpha";

    Agni::CguKeyContext testBeta = plain;
    testBeta.m_TestBuild = true;
    testBeta.m_TestFilter = "beta";

    Agni::CguKeyContext bench = plain;
    bench.m_BenchBuild = true;

    const auto k_PlainKeys = Agni::CguKeys(k_Secret, plain, program, partition, inputs);
    const auto k_AlphaKeys = Agni::CguKeys(k_Secret, testAlpha, program, partition, inputs);
    const auto k_BetaKeys = Agni::CguKeys(k_Secret, testBeta, program, partition, inputs);
    const auto k_BenchKeys = Agni::CguKeys(k_Secret, bench, program, partition, inputs);

    if (k_PlainKeys == k_AlphaKeys || k_PlainKeys == k_BetaKeys || k_PlainKeys == k_BenchKeys ||
        k_AlphaKeys == k_BetaKeys || k_AlphaKeys == k_BenchKeys || k_BetaKeys == k_BenchKeys)
    {
        std::cerr << "CR-199: whole-program entry keys collided across mode/filter\n";
        return false;
    }

    Agni::CguKeyDeltaCache deltaCache;
    const auto k_DeltaAlpha = Agni::CguKeysDelta(k_Secret, testAlpha, program, partition, inputs, nullptr,
                                                 Agni::CguKeyDeltaMode::Use, &deltaCache);
    Agni::CguKeyDeltaStats stats{};
    const auto k_DeltaBeta = Agni::CguKeysDelta(k_Secret, testBeta, program, partition, inputs, &deltaCache,
                                                Agni::CguKeyDeltaMode::Use, nullptr, &stats);
    if (k_DeltaAlpha != k_AlphaKeys || k_DeltaBeta != k_BetaKeys || stats.m_Recomputed != 1 || stats.m_Reused != 0)
    {
        std::cerr << "CR-199: whole-program delta key reused stale test-filter entry\n";
        return false;
    }
    return true;
}

auto CheckCopyKeyCoversVisiblePrivateHelperAbi() -> bool
{
    // CR-200: a copied function calling a CguVisible private helper (omitted from
    // UnitProviderContextDigest) must still change CopyKey when only the helper's
    // ABI changes.
    const auto k_Compute = [](std::string_view helperResultType, std::string_view helperBodyText) -> Agni::Digest
    {
        Agni::Source src;
        src.m_Path = "prov.agni";
        src.m_Text = "pub fn caller() { helper(); }\nfn helper() -> i32 { " + std::string(helperBodyText) + " }\n";
        const size_t k_CallerEnd = src.m_Text.find('\n');
        const size_t k_CallerBodyStart = src.m_Text.find('{');
        const size_t k_CallerBodyEnd = src.m_Text.find('}') + 1;
        const size_t k_HelperStart = k_CallerEnd + 1;
        const size_t k_HelperEnd = src.m_Text.size();

        Agni::Program program;
        auto unit = std::make_unique<Agni::Unit>();
        unit->m_Source = &src;
        unit->m_PackageId = "pkg";
        unit->m_Module.m_Name = "prov";

        Agni::Function caller;
        caller.m_Name = "caller";
        caller.m_LinkName = "prov::caller";
        caller.m_PublicSymbol = true;
        caller.m_InlineHint = "always";
        caller.m_Span = {0, k_CallerEnd};
        auto callExpr = Agni::MakeExpr();
        callExpr->m_Kind = Agni::Expr::Kind::Call;
        callExpr->m_LinkName = "prov::helper";
        auto callStmt = Agni::MakeStmt();
        callStmt->m_Kind = Agni::Stmt::Kind::Expression;
        callStmt->m_Expr = std::move(callExpr);
        auto callerBody = Agni::MakeStmt();
        callerBody->m_Kind = Agni::Stmt::Kind::Block;
        callerBody->m_Span = {k_CallerBodyStart, k_CallerBodyEnd};
        callerBody->m_Statements.push_back(std::move(callStmt));
        caller.m_Body = std::move(callerBody);

        Agni::Function helper;
        helper.m_Name = "helper";
        helper.m_LinkName = "prov::helper";
        helper.m_PublicSymbol = false;
        helper.m_Result.m_Form = Agni::Type::Form::Named;
        helper.m_Result.m_Name = helperResultType;
        helper.m_Span = {k_HelperStart, k_HelperEnd};
        helper.m_Body = Agni::MakeStmt();
        helper.m_Body->m_Kind = Agni::Stmt::Kind::Block;

        unit->m_Module.m_Functions.push_back(std::move(caller));
        unit->m_Module.m_Functions.push_back(std::move(helper));
        program.m_Units.push_back(std::move(unit));
        program.m_Order = {0};

        Agni::Partition partition;
        partition.m_CrossUnitInline = true;
        // Buckets > 1 makes private `helper` CguVisible (so CopyKey does not inline it).
        partition.m_UnitBuckets = {2};
        const auto& cRef = program.m_Units[0]->m_Module.m_Functions[0];
        const auto& hRef = program.m_Units[0]->m_Module.m_Functions[1];
        partition.m_Functions.emplace(cRef.m_LinkName, &cRef);
        partition.m_Functions.emplace(hRef.m_LinkName, &hRef);
        partition.m_FunctionUnits.emplace(&cRef, 0);
        partition.m_FunctionUnits.emplace(&hRef, 0);

        Agni::UnitInputs inputs(program);
        const auto k_Secret = Agni::HashBytes("cr200-secret");
        const auto k_Base = Agni::HashBytes("cr200-base");
        return Agni::CopyKey(k_Secret, k_Base, program, partition, {"prov::caller"}, inputs);
    };

    const auto k_I32 = k_Compute("i32", "return 1;");
    const auto k_I64 = k_Compute("i64", "return 1;");
    if (k_I32 == k_I64)
    {
        std::cerr << "CR-200: CopyKey missed private CguVisible helper ABI change\n";
        return false;
    }
    return true;
}

auto CheckEffectMultisetPreservesCallerIdentity() -> bool
{
    // CR-205: swapping callees between two callers while keeping the global callee
    // multiset identical must produce distinct UnitPlacementDigest values.
    const auto k_Compute = [](const char* aCallee, const char* bCallee) -> Agni::Digest
    {
        Agni::Source src;
        src.m_Path = "fx.agni";
        src.m_Text = "pub fn a() {} pub fn b() {}";

        Agni::Program program;
        auto unit = std::make_unique<Agni::Unit>();
        unit->m_Source = &src;
        unit->m_PackageId = "pkg";
        unit->m_Module.m_Name = "fx";
        Agni::UnitSummary summary;
        summary.m_Predict = Agni::HashBytes("fx-pred");
        Agni::BodySummaries summaries;
        summaries.m_Predict = {summary.m_Predict};
        summaries.m_Used = {&summary};
        program.m_BodySummaries = &summaries;
        program.m_Units.push_back(std::move(unit));

        Agni::SummaryReachMap reach;
        auto& unitReach = reach.m_Units[Agni::CacheInternal::DigestBytes(summary.m_Predict)];
        unitReach["fx::a"] = Agni::SummaryFunctionReach{"fx::a", {aCallee}, {}};
        unitReach["fx::b"] = Agni::SummaryFunctionReach{"fx::b", {bCallee}, {}};

        const auto k_Secret = Agni::HashBytes("cr205-secret");
        return Agni::CacheInternal::UnitPlacementDigest(k_Secret, program, 0, &reach);
    };

    if (k_Compute("callee::x", "callee::y") == k_Compute("callee::y", "callee::x"))
    {
        std::cerr << "CR-205: UnitPlacementDigest collapsed swapped caller->callee edges\n";
        return false;
    }
    return true;
}

auto CheckPublishSummariesCoherentOnFailure() -> bool
{
    // CR-206: reach write failure must abort summary publication; summary write
    // failure must restore prior reach bytes.
    const auto k_Secret = Agni::HashBytes("cr206-secret");
    const auto k_Ctx = Agni::HashBytes("cr206-ctx");
    const auto k_MakeBundle = [](const char* tag) -> std::pair<Agni::SummaryFile, Agni::SummaryReachMap>
    {
        Agni::SummaryFile sum;
        Agni::UnitSummary u;
        u.m_Predict = Agni::HashBytes(std::string("pred-") + tag);
        u.m_Source = Agni::HashBytes(std::string("src-") + tag);
        sum.m_Units.push_back(u);
        Agni::SummaryReachMap reach;
        reach.m_Units[Agni::CacheInternal::DigestBytes(u.m_Predict)]["std::f"] =
            Agni::SummaryFunctionReach{"std::f", {std::string("std::") + tag}, {}};
        return {sum, reach};
    };

    // Case 1: reach destination is a non-empty directory -> summary must NOT be written.
    {
        const TempDir k_Dir("cr206-reach-fail");
        const Agni::StdlibCache k_Cache(k_Dir.m_Path, k_Secret);
        std::error_code ec;
        const auto k_Rpath = k_Cache.ReachPath(k_Ctx);
        Fs::create_directories(k_Rpath / "blocker", ec);
        const auto [k_Sum1, k_Reach1] = k_MakeBundle("v1");
        k_Cache.PublishSummaries(k_Ctx, k_Sum1, k_Reach1);
        if (Fs::exists(k_Cache.SummaryPath(k_Ctx), ec))
        {
            std::cerr << "CR-206: published summary despite failed reach write\n";
            return false;
        }
    }

    // Case 2: summary write fails after v1 exists -> prior reach bytes stay intact.
    {
        const TempDir k_Dir("cr206-sum-fail");
        const Agni::StdlibCache k_Cache(k_Dir.m_Path, k_Secret);
        const auto [k_Sum1, k_Reach1] = k_MakeBundle("v1");
        k_Cache.PublishSummaries(k_Ctx, k_Sum1, k_Reach1);
        const auto k_Rpath = k_Cache.ReachPath(k_Ctx);
        const auto k_Spath = k_Cache.SummaryPath(k_Ctx);
        std::ifstream in(k_Rpath, std::ios::binary);
        const std::string k_PriorReach((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        std::error_code ec;
        Fs::remove(k_Spath, ec);
        Fs::create_directories(k_Spath / "blocker", ec);
        const auto [k_Sum2, k_Reach2] = k_MakeBundle("v2");
        k_Cache.PublishSummaries(k_Ctx, k_Sum2, k_Reach2);
        std::ifstream after(k_Rpath, std::ios::binary);
        const std::string k_AfterReach((std::istreambuf_iterator<char>(after)), std::istreambuf_iterator<char>());
        if (k_PriorReach.empty() || k_AfterReach != k_PriorReach)
        {
            std::cerr << "CR-206: reach file was not restored after summary write failure\n";
            return false;
        }
    }
    return true;
}

auto CheckSubThresholdObjectWritesTrim() -> bool
{
    // CR-207: repeated fresh StdlibCache instances writing sub-threshold objects
    // (200 KiB < 256 KiB threshold for a 1 MiB budget) must still trim on disk.
    const TempDir k_Dir("cr207-trim");
    const EnvGuard k_BudgetEnv("AGNI_STD_CACHE_MAX_MIB", "1");
    const auto k_Secret = Agni::HashBytes("cr207-secret");
    constexpr uint64_t k_Budget = uint64_t{1} << 20U;
    constexpr size_t k_ObjSize = size_t{200} << 10U;
    const Fs::path k_SrcObj = k_Dir.m_Path / "payload.obj";
    {
        std::ofstream out(k_SrcObj, std::ios::binary);
        const std::string k_Payload(k_ObjSize, 'x');
        out.write(k_Payload.data(), static_cast<std::streamsize>(k_Payload.size()));
    }
    const Fs::path k_CacheRoot = k_Dir.m_Path / "cache";
    for (int i = 0; i < 8; ++i)
    {
        const Agni::StdlibCache k_Cache(k_CacheRoot, k_Secret);
        k_Cache.PublishObject(Agni::HashBytes("obj-" + std::to_string(i)), k_SrcObj, k_ObjSize);
    }
    uint64_t objBytes = 0;
    std::error_code ec;
    const Fs::path k_ObjTop = k_CacheRoot / "obj";
    if (Fs::is_directory(k_ObjTop, ec))
    {
        for (const auto& entry : Fs::recursive_directory_iterator(k_ObjTop, ec))
        {
            if (entry.is_regular_file(ec))
            {
                objBytes += entry.file_size(ec);
            }
        }
    }
    if (objBytes > k_Budget)
    {
        std::cerr << "CR-207: sub-threshold object writes exceeded 1 MiB budget (" << objBytes << " bytes)\n";
        return false;
    }
    return true;
}

} // namespace

auto main() -> int
{
    if (!EligibleUnits())
    {
        std::cerr << "stdlib cache eligibility changed\n";
        return 1;
    }
    if (!CheckWholeProgramEntryKeys() || !CheckCopyKeyCoversVisiblePrivateHelperAbi() ||
        !CheckEffectMultisetPreservesCallerIdentity() || !CheckPublishSummariesCoherentOnFailure() ||
        !CheckSubThresholdObjectWritesTrim())
    {
        return 1;
    }
    return 0;
}
