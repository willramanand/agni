#include "cache/BuildDemand.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/FnReusePlan.hpp"
#include "cache/FnSummary.hpp"
#include "cache/ObjectStore.hpp"
#include "cache/Products.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace
{

using namespace Agni;
namespace Fs = std::filesystem;

void Fail(const std::string& msg)
{
    std::fprintf(stderr, "BuildDemandTests FAIL: %s\n", msg.c_str());
    std::exit(1);
}

void Check(bool cond, const std::string& msg)
{
    if (!cond)
    {
        Fail(msg);
    }
}

auto MakeDigest(std::string_view tag) -> Digest
{
    Hasher hasher;
    hasher.Update(tag);
    return hasher.GetDigest();
}

auto BuildParsedProgram(const std::string& modA, const std::string& modB) -> Program
{
    Program prog;
    const auto k_AddUnit = [&](const std::string& name, const std::string& path, const std::string& text)
    {
        auto unit = std::make_unique<Unit>();
        unit->m_Storage = std::make_unique<Source>(path, text);
        unit->m_Source = unit->m_Storage.get();
        const auto k_Tokens = Lex(*unit->m_Source);
        unit->m_Module = Parse(*unit->m_Source, k_Tokens, {});
        unit->m_Module.m_Name = name;
        for (auto& fn : unit->m_Module.m_Functions)
        {
            fn.m_LinkName = "agni_fn_" + name + "$" + fn.m_Name;
        }
        prog.m_Units.push_back(std::move(unit));
    };
    k_AddUnit("mod_a", "src/mod_a.agni", modA);
    k_AddUnit("mod_b", "src/mod_b.agni", modB);
    return prog;
}

void TestCodecRoundTripAndTamper()
{
    const Digest k_Secret = MakeDigest("build-demand-secret");
    const Digest k_Ctx = MakeDigest("build-demand-ctx");
    BuildDemandRecord rec;
    rec.m_Version = k_BuildDemandVersion;
    rec.m_ContextDigest = k_Ctx;

    BuildDemandUnit u;
    u.m_ModuleName = "mod_a";
    u.m_PackageId = "pkg";
    u.m_ShippedStd = false;
    u.m_HasCopiedOut = false;
    u.m_UnitDeclDigest = MakeDigest("decl_a");
    u.m_UpstreamDigest = MakeDigest("up_a");
    u.m_UnitSourceDigest = MakeDigest("src_a");
    u.m_MemberStableIds = {"id1", "id2"};
    rec.m_Units.push_back(u);

    BuildDemandCgu c;
    c.m_CguIndex = 0;
    c.m_ModuleName = "mod_a";
    c.m_Bucket = 0;
    c.m_Buckets = 1;
    c.m_CguKey = MakeDigest("cgu_key_0");
    c.m_ObjectDigest = MakeDigest("obj_dig_0");
    c.m_ObjectSize = 128;
    c.m_MemberStableIds = {"id1", "id2"};
    rec.m_Cgus.push_back(c);

    BuildDemandFn f;
    f.m_StableId = "id1";
    f.m_LinkName = "agni_fn_mod_a$leaf";
    f.m_ModuleName = "mod_a";
    f.m_CguIndex = 0;
    f.m_IsPrivateMonoLeaf = true;
    rec.m_Functions.push_back(f);

    const auto k_Encoded = FormatBuildDemand(k_Secret, rec);
    Check(k_Encoded.has_value(), "FormatBuildDemand should succeed");
    if (!k_Encoded.has_value())
    {
        return;
    }
    const auto k_Decoded = ParseBuildDemand(k_Secret, *k_Encoded);
    Check(k_Decoded.has_value(), "ParseBuildDemand should succeed");
    if (!k_Decoded.has_value())
    {
        return;
    }
    Check(*k_Decoded == rec, "decoded BuildDemandRecord must match original");

    // Wrong secret must fail MAC check.
    Check(!ParseBuildDemand(MakeDigest("wrong-secret"), *k_Encoded).has_value(), "wrong secret must fail");
    // Truncated bytes must fail.
    Check(!ParseBuildDemand(k_Secret, std::string_view(*k_Encoded).substr(0, k_Encoded->size() - 5)).has_value(),
          "truncated payload must fail");
    // Bit-flipped payload must fail.
    std::string tampered = *k_Encoded;
    tampered[25] = tampered[25] == 'a' ? 'b' : 'a';
    Check(!ParseBuildDemand(k_Secret, tampered).has_value(), "tampered payload must fail");
}

void TestPlanSeparateUnitAndMissingObject()
{
    const Digest k_Secret = MakeDigest("plan-secret");
    const Digest k_Ctx = MakeDigest("plan-ctx");
    const std::string k_SrcA1 = "module mod_a;\n"
                                "fn leaf_a(x: i32): i32 { let y = x; return y + 1; }\n"
                                "pub fn pub_a(x: i32): i32 { return leaf_a(x); }\n";
    const std::string k_SrcA2 = "module mod_a;\n"
                                "fn leaf_a(x: i32): i32 { let y = x; return y + 2; }\n"
                                "pub fn pub_a(x: i32): i32 { return leaf_a(x); }\n";
    const std::string k_SrcB = "module mod_b;\n"
                               "fn leaf_b1(x: i32): i32 { let y = x; return y * 3; }\n"
                               "fn leaf_b2(x: i32): i32 { return x + 7; }\n"
                               "pub fn pub_b(x: i32): i32 { return leaf_b1(x) + leaf_b2(x); }\n";

    const Program k_Base = BuildParsedProgram(k_SrcA1, k_SrcB);
    const FnSummaryFile k_FnSum = CollectFunctionSummaries(k_Base, k_Secret, k_Ctx, nullptr, nullptr);

    // Put fake object files for mod_a and mod_b into a temporary ObjectStore.
    const Fs::path k_TmpDir = Fs::temp_directory_path() / "agni-build-demand-unit-test";
    std::error_code ec;
    Fs::remove_all(k_TmpDir, ec);
    Fs::create_directories(k_TmpDir / "objects", ec);
    Fs::create_directories(k_TmpDir / "staging", ec);

    const ObjectStore k_Store(k_TmpDir / "objects", k_Secret);
    const Digest k_KeyA = MakeDigest("cgu_a");
    const Digest k_KeyB = MakeDigest("cgu_b");
    const std::string k_ObjBytesA = "OBJECT_A_PAYLOAD";
    const std::string k_ObjBytesB = "OBJECT_B_PAYLOAD";
    const Digest k_DigA = ProductDigest(k_Secret, k_ObjBytesA);
    const Digest k_DigB = ProductDigest(k_Secret, k_ObjBytesB);
    Check(TryWriteWholeFile(k_TmpDir / "staging" / "a.o", k_ObjBytesA).has_value(), "write a.o");
    Check(TryWriteWholeFile(k_TmpDir / "staging" / "b.o", k_ObjBytesB).has_value(), "write b.o");
    (void)k_Store.Put(k_KeyA, k_TmpDir / "staging" / "a.o", k_DigA, k_ObjBytesA.size());
    (void)k_Store.Put(k_KeyB, k_TmpDir / "staging" / "b.o", k_DigB, k_ObjBytesB.size());

    // Build baseline BuildDemandRecord manually matching k_Base.
    BuildDemandRecord prev;
    prev.m_Version = k_BuildDemandVersion;
    prev.m_ContextDigest = k_Ctx;
    for (size_t uIdx = 0; uIdx < k_Base.m_Units.size(); ++uIdx)
    {
        const Unit& u = *k_Base.m_Units[uIdx];
        BuildDemandUnit du;
        du.m_ModuleName = u.m_Module.m_Name;
        du.m_UnitDeclDigest = ComputeUnitDeclSurfaceDigest(k_Secret, u);
        du.m_UpstreamDigest = ComputeUpstreamSurfaceDigest(k_Secret, k_Base, uIdx);
        Hasher h(k_Secret);
        h.Update("agni-build-demand-src-1\n");
        h.Update(std::to_string(u.m_Source->m_Path.size())).Update(":").Update(u.m_Source->m_Path).Update("\n");
        h.Update(std::to_string(u.m_Source->m_Text.size())).Update(":").Update(u.m_Source->m_Text);
        du.m_UnitSourceDigest = h.GetDigest();
        for (const auto& fn : u.m_Module.m_Functions)
        {
            du.m_MemberStableIds.push_back(ComputeFnStableId(u, fn));
        }
        std::ranges::sort(du.m_MemberStableIds);
        prev.m_Units.push_back(std::move(du));

        BuildDemandCgu dc;
        dc.m_CguIndex = uIdx;
        dc.m_ModuleName = u.m_Module.m_Name;
        dc.m_CguKey = uIdx == 0 ? k_KeyA : k_KeyB;
        dc.m_ObjectDigest = uIdx == 0 ? k_DigA : k_DigB;
        dc.m_ObjectSize = uIdx == 0 ? k_ObjBytesA.size() : k_ObjBytesB.size();
        prev.m_Cgus.push_back(std::move(dc));

        for (const auto& fn : u.m_Module.m_Functions)
        {
            BuildDemandFn df;
            df.m_StableId = ComputeFnStableId(u, fn);
            df.m_LinkName = fn.m_LinkName;
            df.m_ModuleName = u.m_Module.m_Name;
            df.m_CguIndex = uIdx;
            df.m_IsPrivateMonoLeaf = !fn.m_PublicSymbol;
            prev.m_Functions.push_back(std::move(df));
        }
    }

    // Edit mod_a only -> mod_a dirty (BodyRequired=true), mod_b leaves valid (ObjectValid=true, BodyRequired=false)!
    const Program k_Edited = BuildParsedProgram(k_SrcA2, k_SrcB);
    const FnReusePlan k_FnPlan = PlanFunctionReuse(k_Edited, k_Secret, k_Ctx, &k_FnSum, FnReuseMode::Use, false);
    const BuildDemandPlan k_Plan =
        PlanBuildDemandReuse(k_Edited, k_Secret, k_Ctx, &prev, k_FnPlan, k_Store, BuildFnReuseMode::Use);

    Check(k_Plan.m_UnitObjectValid.size() == 2, "2 units");
    Check(!k_Plan.m_UnitObjectValid[0], "edited mod_a must NOT be object-valid");
    Check(k_Plan.m_UnitObjectValid[1], "untouched mod_b MUST be object-valid");
    if (k_Plan.m_Stats.m_PredictedSkips != 2)
    {
        for (const auto& d : k_Plan.m_Decisions)
        {
            std::fprintf(stderr, "  dec unit=%zu fn=%zu id=%s obj=%d req=%d reason=%.*s\n", d.m_UnitIndex, d.m_FnIndex,
                         d.m_StableId.c_str(), d.m_ObjectValid ? 1 : 0, d.m_BodyRequired ? 1 : 0,
                         static_cast<int>(d.m_Reason.size()), d.m_Reason.data());
        }
    }
    Check(k_Plan.m_Stats.m_PredictedSkips == 2, "both private leaves in mod_b should be predicted skips");

    // Delete mod_b's object from store -> mod_b must now be marked missing_or_corrupt_object and BodyRequired=true!
    Fs::remove(k_Store.ObjectPath(k_KeyB), ec);
    const BuildDemandPlan k_MissingPlan =
        PlanBuildDemandReuse(k_Edited, k_Secret, k_Ctx, &prev, k_FnPlan, k_Store, BuildFnReuseMode::Use);
    Check(!k_MissingPlan.m_UnitObjectValid[1], "mod_b without object must NOT be object-valid");
    Check(k_MissingPlan.m_Stats.m_PredictedSkips == 0, "no skips when object is missing");
    Check(k_MissingPlan.m_Stats.m_MissingObjectUnits >= 1, "missing object unit must be counted");

    Fs::remove_all(k_TmpDir, ec);
}

} // namespace

auto main() -> int
{
    TestCodecRoundTripAndTamper();
    TestPlanSeparateUnitAndMissingObject();
    std::printf("BuildDemandTests PASS\n");
    return 0;
}
