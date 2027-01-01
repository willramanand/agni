#include "cli/TestCommand.hpp"
#include "cli/TestImpact.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

namespace
{

using namespace Agni::Cli;

void Check(bool cond, const std::string& msg)
{
    if (!cond)
    {
        std::fprintf(stderr, "TestImpactTests FAIL: %s\n", msg.c_str());
        std::exit(1);
    }
}

auto MakeGraph(const std::string& cfg) -> TestImpactGraph
{
    TestImpactGraph g;
    g.m_SchemaVersion = 1;
    g.m_ConfigKey = cfg;
    g.m_Generation = "gen-1";
    g.m_Complete = true;
    return g;
}

// Worked example M1 + 3-node asymmetric chain (a -> b -> c) + union of old & new edges.
void TestWorkedExampleM1AndUnionEdges()
{
    const std::string k_Cfg = "cfg-m1";
    TestImpactGraph prev = MakeGraph(k_Cfg);
    prev.m_NodeFingerprints = {
        {"src/mapper.agni", "h1"},     {"src/format.agni", "h2"},  {"src/cli.agni", "h3"},
        {"tests/t_mapper.agni", "h4"}, {"tests/t_cli.agni", "h5"},
    };
    // consumer -> provider
    prev.m_Edges = {
        {"src/format.agni", "src/mapper.agni", "import"},
        {"tests/t_mapper.agni", "src/format.agni", "import"},
        {"tests/t_cli.agni", "src/cli.agni", "import"},
    };
    prev.m_TestRoots = {
        {"unit::mapper::direct", "src/mapper.agni", true, "", false, {}},
        {"program::tests/t_mapper.agni", "tests/t_mapper.agni", false, "tests/t_mapper.agni", false, {}},
        {"program::tests/t_cli.agni", "tests/t_cli.agni", false, "tests/t_cli.agni", false, {}},
    };

    TestImpactGraph curr = prev;
    curr.m_NodeFingerprints["src/mapper.agni"] = "h1_edited";

    TestImpactRequest req;
    req.m_Previous = &prev;
    req.m_Current = &curr;
    req.m_ExpectedConfigKey = k_Cfg;

    const auto k_Sel = SelectAffectedTests(req);
    Check(!k_Sel.m_FallbackFull, "M1 must not fall back to full");
    Check(k_Sel.m_Selected.size() == 2, "M1 must select exactly 2 affected tests");
    Check(k_Sel.m_Selected[0] == "unit::mapper::direct", "direct unit test selected first in canonical order");
    Check(k_Sel.m_Selected[1] == "program::tests/t_mapper.agni", "transitive consumer integration test selected");
    Check(k_Sel.m_ShortestPaths.contains("program::tests/t_mapper.agni"), "shortest path recorded");
    const auto& path = k_Sel.m_ShortestPaths.at("program::tests/t_mapper.agni");
    Check(path.size() == 4 && path.front() == "src/mapper.agni" && path.back() == "program::tests/t_mapper.agni",
          "shortest path must trace mapper -> format -> t_mapper -> test root");

    // Reverse direction check: editing consumer (src/format.agni) must NOT select provider test (unit::mapper::direct)!
    TestImpactGraph currConsumerEdit = prev;
    currConsumerEdit.m_NodeFingerprints["src/format.agni"] = "h2_edited";
    req.m_Current = &currConsumerEdit;
    const auto k_Sel2 = SelectAffectedTests(req);
    Check(k_Sel2.m_Selected.size() == 1 && k_Sel2.m_Selected[0] == "program::tests/t_mapper.agni",
          "asymmetric chain: editing consumer must not select upstream provider test");

    // Tombstone + old-edge union check: remove edge in curr AND edit provider -> still selected via old edge!
    TestImpactGraph currRemovedEdge = curr;
    currRemovedEdge.m_Edges = {
        {"tests/t_cli.agni", "src/cli.agni", "import"},
    };
    req.m_Current = &currRemovedEdge;
    const auto k_SelUnion = SelectAffectedTests(req);
    Check(k_SelUnion.m_Selected.size() == 2, "union(old, new) edges must retain consumer when edge removed in new");
}

void TestCyclesFixtureUnknownDispatchAndShards()
{
    const std::string k_Cfg = "cfg-adv";
    TestImpactGraph prev = MakeGraph(k_Cfg);
    prev.m_NodeFingerprints = {
        {"src/a.agni", "a1"},       {"src/b.agni", "b1"},     {"fixtures/data.json", "f1"},
        {"src/dyn_mod.agni", "d1"}, {"src/other.agni", "o1"},
    };
    // Cycle a <-> b, plus fixture edge.
    prev.m_Edges = {
        {"src/a.agni", "src/b.agni", "import"},
        {"src/b.agni", "src/a.agni", "import"},
        {"src/a.agni", "fixtures/data.json", "fixture"},
    };
    prev.m_TestRoots = {
        {"unit::a::t1", "src/a.agni", true, "", false, {"unit::other::setup"}},
        {"unit::b::t2", "src/b.agni", true, "", false, {}},
        {"unit::other::setup", "src/other.agni", true, "", false, {}},
        {"unit::other::unrelated", "src/other.agni", true, "", false, {}},
    };

    // Fixture edit -> selects a::t1 (changed_fixture), b::t2 (cycle), AND prerequisite unit::other::setup!
    TestImpactGraph curr = prev;
    curr.m_NodeFingerprints["fixtures/data.json"] = "f2";
    TestImpactRequest req;
    req.m_Previous = &prev;
    req.m_Current = &curr;
    req.m_ExpectedConfigKey = k_Cfg;

    const auto k_Sel = SelectAffectedTests(req);
    Check(k_Sel.m_Selected.size() == 3, "fixture + cycle + prerequisite should select 3 tests");
    Check(k_Sel.m_Reasons.at("unit::a::t1")[0] == "changed_fixture", "reason should be changed_fixture");

    // Shard union preservation: union of shards 1/3, 2/3, 3/3 == unsharded set, zero duplicates!
    std::set<std::string> shardUnion;
    size_t shardTotal = 0;
    for (size_t s = 1; s <= 3; ++s)
    {
        TestImpactRequest sReq = req;
        sReq.m_ShardIndex = s;
        sReq.m_ShardCount = 3;
        const auto k_S = SelectAffectedTests(sReq);
        for (const auto& id : k_S.m_Selected)
        {
            Check(shardUnion.insert(id).second, "duplicate test across shards");
            ++shardTotal;
        }
    }
    Check(shardTotal == k_Sel.m_Selected.size(), "union of shards must equal unsharded selected set");

    // Unknown dispatch conservative widening.
    TestImpactGraph currDyn = prev;
    currDyn.m_UnknownDispatchNodes.insert("src/dyn_mod.agni");
    currDyn.m_NodeFingerprints["src/dyn_mod.agni"] = "d2";
    req.m_Current = &currDyn;
    const auto k_DynSel = SelectAffectedTests(req);
    Check(k_DynSel.m_Selected.size() == 4, "unknown_dispatch must conservatively widen to all tests");
    Check(k_DynSel.m_SelectionReason == "affected_unknown_dispatch", "selection reason must disclose unknown_dispatch");

    // Codec round-trip.
    const std::string k_Wire = FormatTestImpactGraph(currDyn);
    const auto k_Parsed = ParseTestImpactGraph(k_Wire);
    Check(k_Parsed.has_value() && *k_Parsed == currDyn, "TestImpactGraph codec round-trip must be exact");
}

void TestScale10kNodes50kEdges()
{
    const std::string k_Cfg = "cfg-scale";
    TestImpactGraph prev = MakeGraph(k_Cfg);
    for (int i = 0; i < 10000; ++i)
    {
        const std::string k_Node = "src/m" + std::to_string(i) + ".agni";
        prev.m_NodeFingerprints.emplace(k_Node, "h0");
        if (i < 1000)
        {
            prev.m_TestRoots.push_back({"unit::m" + std::to_string(i) + "::t", k_Node, true, "", false, {}});
        }
    }
    prev.m_Edges.reserve(50000);
    for (int i = 0; i < 10000; ++i)
    {
        for (int k = 1; k <= 5; ++k)
        {
            const int k_Prov = (i + k * 97) % 10000;
            prev.m_Edges.push_back(
                {"src/m" + std::to_string(i) + ".agni", "src/m" + std::to_string(k_Prov) + ".agni", "import"});
        }
    }
    TestImpactGraph curr = prev;
    curr.m_NodeFingerprints["src/m42.agni"] = "h1";
    TestImpactRequest req;
    req.m_Previous = &prev;
    req.m_Current = &curr;
    req.m_ExpectedConfigKey = k_Cfg;
    const auto k_Sel = SelectAffectedTests(req);
    Check(!k_Sel.m_FallbackFull, "10k/50k graph must not fall back");
    std::printf("TestImpactTests 10k-node/50k-edge selection: %.2f ms (selected=%zu)\n", k_Sel.m_ElapsedMs,
                k_Sel.m_Selected.size());
}

void TestWatchDebouncerAndConfigTriggers()
{
    using Clock = WatchDebouncer::Clock;
    const auto k_T0 = Clock::time_point{};
    const auto k_At = [&](int64_t ms)
    {
        return k_T0 + std::chrono::milliseconds(ms);
    };

    // CR-082: idle polls never restart.
    WatchDebouncer idle;
    for (int64_t ms = 0; ms <= 2000; ms += 50)
    {
        Check(!idle.Update(false, k_At(ms)), "idle watch must never restart");
    }

    // CR-082: single change restarts once quiet window (75 ms) elapses, then stays quiet.
    WatchDebouncer quiet;
    Check(!quiet.Update(true, k_At(100)), "change at t=100 must wait for debounce");
    Check(!quiet.Update(false, k_At(150)), "quiet for 50 ms must still wait");
    Check(quiet.Update(false, k_At(175)), "quiet for 75 ms must trigger restart");
    Check(!quiet.Update(false, k_At(1000)), "post-trigger idle polls must not restart");

    // CR-082: continuous changes every 50 ms must still trigger at max burst hold (500 ms).
    WatchDebouncer burst;
    int64_t firedAt = -1;
    for (int64_t ms = 50; ms <= 1000; ms += 50)
    {
        if (burst.Update(true, k_At(ms)))
        {
            firedAt = ms;
            break;
        }
    }
    Check(firedAt == 550, "continuous burst starting at t=50 must trigger at t=550");
    Check(!burst.Update(false, k_At(2000)), "burst debouncer must stay idle after firing");

    // CR-090: config triggers include manifest/lock/access/graph/dep and exclude ordinary sources.
    Check(IsGlobalImpactTrigger("agni.toml"), "agni.toml must trigger config reload");
    Check(IsGlobalImpactTrigger("agni.lock"), "agni.lock must trigger config reload");
    Check(IsGlobalImpactTrigger("agni-access.toml"), "agni-access.toml must trigger config reload");
    Check(IsGlobalImpactTrigger("__graph__"), "__graph__ must trigger config reload");
    Check(IsGlobalImpactTrigger("dep/foo/agni.toml"), "dep path must trigger config reload");
    Check(!IsGlobalImpactTrigger("src/main.agni"), "source file must not trigger config reload");
    Check(!IsGlobalImpactTrigger("tests/smoke.agni"), "test file must not trigger config reload");
}

} // namespace

auto main() -> int
{
    TestWorkedExampleM1AndUnionEdges();
    TestCyclesFixtureUnknownDispatchAndShards();
    TestScale10kNodes50kEdges();
    TestWatchDebouncerAndConfigTriggers();
    std::printf("TestImpactTests PASS\n");
    return 0;
}
