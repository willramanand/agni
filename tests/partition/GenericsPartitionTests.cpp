#include "cache/CguKeyDelta.hpp"
#include "partition/BodySharing.hpp"
#include "partition/DemandGraph.hpp"
#include "partition/SpecializationDedup.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "base/Digest.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace
{

auto Fail(std::string_view message) -> int
{
    std::cerr << "FAIL: " << message << '\n';
    return 1;
}

auto Require(bool condition, std::string_view message) -> bool
{
    if (!condition)
    {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

auto MakeDigest(unsigned char seed) -> Agni::Digest
{
    Agni::Digest d{};
    for (size_t i = 0; i < d.size(); ++i)
    {
        d[i] = static_cast<unsigned char>((seed + i * 31U) & 0xFFU);
    }
    return d;
}

auto MakeNamedType(std::string_view name) -> Agni::Type
{
    Agni::Type t(name);
    t.m_Form = Agni::Type::Form::Named;
    return t;
}

auto MakeParamType(std::string_view name) -> Agni::Type
{
    Agni::Type t(name);
    t.m_Form = Agni::Type::Form::Parameter;
    return t;
}

auto MakeGenericParam(std::string_view name) -> Agni::GenericParam
{
    Agni::GenericParam param;
    param.m_Name = std::string(name);
    param.m_Type = MakeParamType(name);
    return param;
}

auto MakeBlockWithReturn(Agni::E retExpr) -> Agni::S
{
    auto ret = std::make_unique<Agni::Stmt>();
    ret->m_Kind = Agni::Stmt::Kind::Return;
    ret->m_Expr = std::move(retExpr);

    auto block = std::make_unique<Agni::Stmt>();
    block->m_Kind = Agni::Stmt::Kind::Block;
    block->m_Statements.push_back(Agni::AstPtr<Agni::Stmt>::FromHeap(std::move(ret)));
    return Agni::AstPtr<Agni::Stmt>::FromHeap(std::move(block));
}

auto TestSpecializationDedup() -> bool
{
    // (a) 8 threads concurrently claim the same key: exactly 1 owner, 7 ReusedReady.
    {
        Agni::SpecializationDedup dedup;
        constexpr size_t k_Threads = 8;
        constexpr size_t k_OwnerIndex = 42;
        std::atomic<size_t> readyCount{0};
        std::atomic<bool> go{false};
        std::atomic<size_t> ownerCount{0};
        std::atomic<size_t> reusedCount{0};
        std::atomic<size_t> wrongIndexCount{0};
        std::atomic<size_t> unexpectedCount{0};

        std::vector<std::thread> workers;
        workers.reserve(k_Threads);
        for (size_t i = 0; i < k_Threads; ++i)
        {
            workers.emplace_back(
                [&]()
                {
                    readyCount.fetch_add(1, std::memory_order_release);
                    while (!go.load(std::memory_order_acquire))
                    {
                        std::this_thread::yield();
                    }
                    const Agni::SpecClaimResult k_Res = dedup.Claim("inst::foo<i32>");
                    if (k_Res.m_Status == Agni::SpecClaimStatus::ComputeOwner)
                    {
                        ownerCount.fetch_add(1, std::memory_order_relaxed);
                        std::this_thread::sleep_for(std::chrono::milliseconds(15));
                        dedup.FinishSuccess("inst::foo<i32>", k_OwnerIndex);
                    }
                    else if (k_Res.m_Status == Agni::SpecClaimStatus::ReusedReady)
                    {
                        reusedCount.fetch_add(1, std::memory_order_relaxed);
                        if (k_Res.m_Index != k_OwnerIndex)
                        {
                            wrongIndexCount.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    else
                    {
                        unexpectedCount.fetch_add(1, std::memory_order_relaxed);
                    }
                });
        }

        while (readyCount.load(std::memory_order_acquire) < k_Threads)
        {
            std::this_thread::yield();
        }
        go.store(true, std::memory_order_release);
        for (auto& w : workers)
        {
            w.join();
        }

        if (!Require(ownerCount.load() == 1, "dedup concurrent claim: expected exactly 1 owner") ||
            !Require(reusedCount.load() == 7, "dedup concurrent claim: expected 7 ReusedReady") ||
            !Require(wrongIndexCount.load() == 0, "dedup concurrent claim: mismatched owner index") ||
            !Require(unexpectedCount.load() == 0, "dedup concurrent claim: unexpected claim status") ||
            !Require(dedup.DedupHitCount() == 7, "dedup concurrent claim: DedupHitCount != 7") ||
            !Require(dedup.UniqueCompletedCount() == 1, "dedup concurrent claim: UniqueCompletedCount != 1"))
        {
            return false;
        }
    }

    // (b) Recursive same-thread call returns CycleDetected without deadlock.
    {
        Agni::SpecializationDedup dedup;
        const Agni::SpecClaimResult k_First = dedup.Claim("inst::rec<i32>");
        if (!Require(k_First.m_Status == Agni::SpecClaimStatus::ComputeOwner, "dedup cycle: first claim not owner"))
        {
            return false;
        }
        const Agni::SpecClaimResult k_Second = dedup.Claim("inst::rec<i32>");
        if (!Require(k_Second.m_Status == Agni::SpecClaimStatus::CycleDetected,
                     "dedup cycle: recursive claim did not return CycleDetected"))
        {
            return false;
        }
        dedup.FinishSuccess("inst::rec<i32>", 7);
        if (!Require(dedup.CycleCount() == 1, "dedup cycle: CycleCount != 1"))
        {
            return false;
        }
    }

    // (c) FinishFailure wakes concurrent waiters with Failed, never ReusedReady.
    // Repeat for single-waiter and multi-waiter cases using a bounded condition
    // variable handshake instead of sleeping.
    for (const size_t k_WaiterCount : {size_t{1}, size_t{4}})
    {
        Agni::SpecializationDedup dedup;
        constexpr auto k_Timeout = std::chrono::seconds(5);
        std::mutex syncMu;
        std::condition_variable syncCv;
        bool ownerClaimed = false;
        bool ownerFailed = false;
        bool waitersTimedOut = false;
        bool ownerTimedOut = false;
        size_t waitersEntered = 0;

        std::atomic<size_t> failedWaiters{0};
        std::atomic<size_t> reusedWaiters{0};
        std::atomic<size_t> otherWaiters{0};

        std::thread owner(
            [&]()
            {
                const Agni::SpecClaimResult k_Res = dedup.Claim("inst::bad<i32>");
                if (k_Res.m_Status != Agni::SpecClaimStatus::ComputeOwner)
                {
                    {
                        const std::scoped_lock k_Lock(syncMu);
                        ownerFailed = true;
                    }
                    syncCv.notify_all();
                    return;
                }
                {
                    std::unique_lock<std::mutex> lock(syncMu);
                    ownerClaimed = true;
                    syncCv.notify_all();
                    // SpecializationDedup exposes no internal waiter-count hook;
                    // synchronize waiter arrival at the claim boundary before
                    // publishing failure (bounded wait prevents hangs).
                    if (!syncCv.wait_for(lock, k_Timeout,
                                         [&]()
                                         {
                                             return waitersEntered == k_WaiterCount;
                                         }))
                    {
                        waitersTimedOut = true;
                    }
                }
                dedup.FinishFailure("inst::bad<i32>");
            });

        {
            std::unique_lock<std::mutex> lock(syncMu);
            if (!syncCv.wait_for(lock, k_Timeout,
                                 [&]()
                                 {
                                     return ownerClaimed || ownerFailed;
                                 }))
            {
                ownerTimedOut = true;
            }
        }

        std::vector<std::thread> waiters;
        waiters.reserve(k_WaiterCount);
        for (size_t i = 0; i < k_WaiterCount; ++i)
        {
            waiters.emplace_back(
                [&]()
                {
                    {
                        std::unique_lock<std::mutex> lock(syncMu);
                        if (!syncCv.wait_for(lock, k_Timeout,
                                             [&]()
                                             {
                                                 return ownerClaimed || ownerFailed || ownerTimedOut;
                                             }) ||
                            !ownerClaimed)
                        {
                            otherWaiters.fetch_add(1, std::memory_order_relaxed);
                            return;
                        }
                        ++waitersEntered;
                        if (waitersEntered == k_WaiterCount)
                        {
                            syncCv.notify_all();
                        }
                    }
                    const Agni::SpecClaimResult k_Res = dedup.Claim("inst::bad<i32>");
                    if (k_Res.m_Status == Agni::SpecClaimStatus::Failed)
                    {
                        failedWaiters.fetch_add(1, std::memory_order_relaxed);
                    }
                    else if (k_Res.m_Status == Agni::SpecClaimStatus::ReusedReady)
                    {
                        reusedWaiters.fetch_add(1, std::memory_order_relaxed);
                    }
                    else
                    {
                        otherWaiters.fetch_add(1, std::memory_order_relaxed);
                    }
                });
        }

        owner.join();
        for (auto& w : waiters)
        {
            w.join();
        }

        if (!Require(!ownerFailed, "dedup failure: owner did not obtain ComputeOwner") ||
            !Require(!ownerTimedOut, "dedup failure: timed out waiting for owner claim") ||
            !Require(!waitersTimedOut, "dedup failure: timed out waiting for waiters to enter claim") ||
            !Require(waitersEntered == k_WaiterCount, "dedup failure: not all waiters entered claim") ||
            !Require(failedWaiters.load() == k_WaiterCount, "dedup failure: not all waiters received Failed") ||
            !Require(reusedWaiters.load() == 0, "dedup failure: waiter received ReusedReady") ||
            !Require(otherWaiters.load() == 0, "dedup failure: waiter received unexpected status") ||
            !Require(dedup.FailureCount() >= 1, "dedup failure: FailureCount < 1"))
        {
            return false;
        }
    }

    return true;
}

auto TestDemandGraph() -> bool
{
    // (a) Diamond graph: root -> A, B; A -> C; B -> C. Remove A -> C => C retained.
    {
        Agni::DemandGraph graph;
        graph.AddRoot("root");
        graph.AddEdge("root", "A");
        graph.AddEdge("root", "B");
        graph.AddEdge("A", "C");
        graph.AddEdge("B", "C");
        graph.FinalizeFullReachability();

        Agni::DemandDelta delta;
        delta.m_UpdatedOutgoing.emplace("A", std::vector<std::string>{});
        const Agni::DemandUpdateStats k_Stats = graph.ApplyDelta(delta);

        if (!Require(k_Stats.m_RetainedViaAlternatePath >= 1, "demand diamond: RetainedViaAlternatePath < 1") ||
            !Require(graph.IsReachable("C"), "demand diamond: C must stay reachable") ||
            !Require(!graph.VerifyAgainstFullTraversal().has_value(),
                     "demand diamond: VerifyAgainstFullTraversal mismatch"))
        {
            return false;
        }
    }

    // (b) Cyclic component: root -> X; X -> Y; Y -> X. Remove root -> X => X and Y pruned.
    {
        Agni::DemandGraph graph;
        graph.AddRoot("root");
        graph.AddEdge("root", "X");
        graph.AddEdge("X", "Y");
        graph.AddEdge("Y", "X");
        graph.FinalizeFullReachability();

        Agni::DemandDelta delta;
        delta.m_UpdatedOutgoing.emplace("root", std::vector<std::string>{});
        const Agni::DemandUpdateStats k_Stats = graph.ApplyDelta(delta);

        if (!Require(k_Stats.m_CyclicNodesPruned >= 2, "demand cycle: CyclicNodesPruned < 2") ||
            !Require(!graph.IsReachable("X"), "demand cycle: X must be pruned") ||
            !Require(!graph.IsReachable("Y"), "demand cycle: Y must be pruned") ||
            !Require(!graph.VerifyAgainstFullTraversal().has_value(),
                     "demand cycle: VerifyAgainstFullTraversal mismatch"))
        {
            return false;
        }
    }

    // (c) Rooted cycle: root1 -> X, root2 -> Y, X <-> Y. Remove root1 => X and Y stay reachable.
    {
        Agni::DemandGraph graph;
        graph.AddRoot("root1");
        graph.AddRoot("root2");
        graph.AddEdge("root1", "X");
        graph.AddEdge("root2", "Y");
        graph.AddEdge("X", "Y");
        graph.AddEdge("Y", "X");
        graph.FinalizeFullReachability();

        Agni::DemandDelta delta;
        delta.m_RemovedRoots.push_back("root1");
        (void)graph.ApplyDelta(delta);

        if (!Require(graph.IsReachable("X"), "demand rooted cycle: X must remain reachable via root2") ||
            !Require(graph.IsReachable("Y"), "demand rooted cycle: Y must remain reachable via root2") ||
            !Require(!graph.VerifyAgainstFullTraversal().has_value(),
                     "demand rooted cycle: VerifyAgainstFullTraversal mismatch"))
        {
            return false;
        }
    }

    return true;
}

auto TestBodySharing() -> bool
{
    const Agni::Program k_Program;
    const Agni::Type k_I32 = MakeNamedType("i32");
    const Agni::Type k_U32 = MakeNamedType("u32");
    const Agni::Type k_U64 = MakeNamedType("u64");
    const Agni::Type k_Bool = MakeNamedType("bool");
    const Agni::Type k_F64 = MakeNamedType("f64");

    // (a) Unused type parameters: fn tag<T, U>(x: i32): i32 { return x + 1; }
    {
        Agni::Function fn;
        fn.m_Name = "tag";
        fn.m_LinkName = "mod__tag";
        fn.m_Generics.push_back(MakeGenericParam("T"));
        fn.m_Generics.push_back(MakeGenericParam("U"));
        Agni::Parameter xParam;
        xParam.m_Name = "x";
        xParam.m_Type = k_I32;
        fn.m_Parameters.push_back(xParam);
        fn.m_Result = k_I32;

        auto xRef = std::make_unique<Agni::Expr>();
        xRef->m_Kind = Agni::Expr::Kind::Name;
        xRef->m_Text = "x";
        xRef->m_Type = k_I32;

        auto oneLit = std::make_unique<Agni::Expr>();
        oneLit->m_Kind = Agni::Expr::Kind::Integer;
        oneLit->m_Text = "1";
        oneLit->m_Type = k_I32;

        auto addExpr = std::make_unique<Agni::Expr>();
        addExpr->m_Kind = Agni::Expr::Kind::Binary;
        addExpr->m_Text = "+";
        addExpr->m_Type = k_I32;
        addExpr->m_Args.push_back(Agni::AstPtr<Agni::Expr>::FromHeap(std::move(xRef)));
        addExpr->m_Args.push_back(Agni::AstPtr<Agni::Expr>::FromHeap(std::move(oneLit)));

        fn.m_Body = MakeBlockWithReturn(Agni::AstPtr<Agni::Expr>::FromHeap(std::move(addExpr)));

        const std::vector<bool> k_Unused = Agni::AnalyzeUnusedTypeParams(fn);
        if (!Require(k_Unused.size() == 2 && k_Unused[0] && k_Unused[1],
                     "body sharing: expected both T and U marked unused"))
        {
            return false;
        }

        Agni::BodySharingContext cleanCtx;
        cleanCtx.m_DebugLevel = "none";
        const std::optional<std::string> k_Key1 = Agni::ComputeSharedBodyKey(k_Program, fn, {k_I32, k_U64}, cleanCtx);
        const std::optional<std::string> k_Key2 = Agni::ComputeSharedBodyKey(k_Program, fn, {k_Bool, k_F64}, cleanCtx);
        if (!k_Key1.has_value() || !k_Key2.has_value())
        {
            return Require(false, "body sharing: expected shared key for unused params under debug=none");
        }
        if (!Require(*k_Key1 == *k_Key2, "body sharing: unused params produced different keys"))
        {
            return false;
        }

        // (b) Negative Drill 15 guard tests.
        Agni::BodySharingContext debugFullCtx = cleanCtx;
        debugFullCtx.m_DebugLevel = "full";
        if (!Require(!Agni::ComputeSharedBodyKey(k_Program, fn, {k_I32, k_U64}, debugFullCtx).has_value(),
                     "body sharing Drill 15: debug=full must decline"))
        {
            return false;
        }

        Agni::BodySharingContext debugLinesCtx = cleanCtx;
        debugLinesCtx.m_DebugLevel = "lines";
        if (!Require(!Agni::ComputeSharedBodyKey(k_Program, fn, {k_I32, k_U64}, debugLinesCtx).has_value(),
                     "body sharing Drill 15: debug=lines must decline"))
        {
            return false;
        }

        Agni::BodySharingContext exportedCtx = cleanCtx;
        exportedCtx.m_Exported = true;
        if (!Require(!Agni::ComputeSharedBodyKey(k_Program, fn, {k_I32, k_U64}, exportedCtx).has_value(),
                     "body sharing Drill 15: exported must decline"))
        {
            return false;
        }

        Agni::BodySharingContext addrTakenCtx = cleanCtx;
        addrTakenCtx.m_AddressTaken = true;
        if (!Require(!Agni::ComputeSharedBodyKey(k_Program, fn, {k_I32, k_U64}, addrTakenCtx).has_value(),
                     "body sharing Drill 15: address-taken must decline"))
        {
            return false;
        }

        Agni::BodySharingContext reflCtx = cleanCtx;
        reflCtx.m_ReflectionObserved = true;
        if (!Require(!Agni::ComputeSharedBodyKey(k_Program, fn, {k_I32, k_U64}, reflCtx).has_value(),
                     "body sharing Drill 15: reflection-observed must decline"))
        {
            return false;
        }

        fn.m_PublicSymbol = true;
        if (!Require(!Agni::ComputeSharedBodyKey(k_Program, fn, {k_I32, k_U64}, cleanCtx).has_value(),
                     "body sharing Drill 15: public symbol must decline"))
        {
            return false;
        }
        fn.m_PublicSymbol = false;

        fn.m_AsyncFunction = true;
        if (!Require(!Agni::ComputeSharedBodyKey(k_Program, fn, {k_I32, k_U64}, cleanCtx).has_value(),
                     "body sharing Drill 15: async function must decline"))
        {
            return false;
        }
    }

    // (c) Used parameter test: fn id<T>(x: T): T { return x; }
    {
        Agni::Function fn;
        fn.m_Name = "id";
        fn.m_LinkName = "mod__id";
        const Agni::Type k_ParamT = MakeParamType("T");
        fn.m_Generics.push_back(MakeGenericParam("T"));
        Agni::Parameter xParam;
        xParam.m_Name = "x";
        xParam.m_Type = k_ParamT;
        fn.m_Parameters.push_back(xParam);
        fn.m_Result = k_ParamT;

        auto xRef = std::make_unique<Agni::Expr>();
        xRef->m_Kind = Agni::Expr::Kind::Name;
        xRef->m_Text = "x";
        xRef->m_Type = k_ParamT;
        fn.m_Body = MakeBlockWithReturn(Agni::AstPtr<Agni::Expr>::FromHeap(std::move(xRef)));

        const std::vector<bool> k_Unused = Agni::AnalyzeUnusedTypeParams(fn);
        if (!Require(k_Unused.size() == 1 && !k_Unused[0], "body sharing: used param T must be marked false"))
        {
            return false;
        }

        Agni::BodySharingContext cleanCtx;
        cleanCtx.m_DebugLevel = "none";
        if (!Require(!Agni::ComputeSharedBodyKey(k_Program, fn, {k_I32}, cleanCtx).has_value(),
                     "body sharing: used param i32 must not share") ||
            !Require(!Agni::ComputeSharedBodyKey(k_Program, fn, {k_U32}, cleanCtx).has_value(),
                     "body sharing: used param u32 must not share"))
        {
            return false;
        }
    }

    return true;
}

auto TestCguKeyDelta() -> bool
{
    const Agni::Digest k_Secret = MakeDigest(0x11U);
    const Agni::Digest k_WrongSecret = MakeDigest(0x99U);

    Agni::CguKeyDeltaCache cache;
    cache.m_ContextDigest = MakeDigest(0x21U);
    cache.m_UnitInputDigests = {MakeDigest(0x31U), MakeDigest(0x32U)};
    cache.m_UnitProviderCtxDigests = {MakeDigest(0x41U), MakeDigest(0x42U)};
    cache.m_UnitSurfaceDigests = {MakeDigest(0x51U), MakeDigest(0x52U)};
    cache.m_Entries = {
        Agni::CguKeyDeltaEntry{MakeDigest(0x61U), MakeDigest(0x71U)},
        Agni::CguKeyDeltaEntry{MakeDigest(0x62U), MakeDigest(0x72U)},
    };

    const std::optional<std::string> k_Encoded = Agni::FormatCguKeyDelta(k_Secret, cache);
    if (!k_Encoded.has_value() || k_Encoded->empty())
    {
        return Require(false, "cgu key delta: FormatCguKeyDelta failed");
    }

    // (a) Valid round-trip preserves all digests and entries.
    const std::optional<Agni::CguKeyDeltaCache> k_Parsed = Agni::ParseCguKeyDelta(k_Secret, *k_Encoded);
    if (!k_Parsed.has_value())
    {
        return Require(false, "cgu key delta: valid ParseCguKeyDelta failed");
    }
    if (!Require(Agni::DigestEqual(k_Parsed->m_ContextDigest, cache.m_ContextDigest),
                 "cgu key delta: context digest mismatch") ||
        !Require(k_Parsed->m_UnitInputDigests.size() == cache.m_UnitInputDigests.size(),
                 "cgu key delta: unit input count mismatch") ||
        !Require(k_Parsed->m_UnitProviderCtxDigests.size() == cache.m_UnitProviderCtxDigests.size(),
                 "cgu key delta: provider ctx count mismatch") ||
        !Require(k_Parsed->m_UnitSurfaceDigests.size() == cache.m_UnitSurfaceDigests.size(),
                 "cgu key delta: surface count mismatch") ||
        !Require(k_Parsed->m_Entries.size() == cache.m_Entries.size(), "cgu key delta: entries count mismatch"))
    {
        return false;
    }
    for (size_t i = 0; i < cache.m_UnitInputDigests.size(); ++i)
    {
        if (!Require(Agni::DigestEqual(k_Parsed->m_UnitInputDigests[i], cache.m_UnitInputDigests[i]),
                     "cgu key delta: unit input digest mismatch") ||
            !Require(Agni::DigestEqual(k_Parsed->m_UnitProviderCtxDigests[i], cache.m_UnitProviderCtxDigests[i]),
                     "cgu key delta: provider ctx digest mismatch") ||
            !Require(Agni::DigestEqual(k_Parsed->m_UnitSurfaceDigests[i], cache.m_UnitSurfaceDigests[i]),
                     "cgu key delta: surface digest mismatch"))
        {
            return false;
        }
    }
    for (size_t i = 0; i < cache.m_Entries.size(); ++i)
    {
        if (!Require(Agni::DigestEqual(k_Parsed->m_Entries[i].m_StructureDigest, cache.m_Entries[i].m_StructureDigest),
                     "cgu key delta: entry structure digest mismatch") ||
            !Require(Agni::DigestEqual(k_Parsed->m_Entries[i].m_BaseKey, cache.m_Entries[i].m_BaseKey),
                     "cgu key delta: entry base key mismatch"))
        {
            return false;
        }
    }

    // (b) Tampered byte, truncated record, bad header, and wrong secret all return nullopt.
    std::string tampered = *k_Encoded;
    const size_t k_Mid = tampered.size() / 2;
    tampered[k_Mid] = static_cast<char>(static_cast<unsigned char>(tampered[k_Mid]) ^ 0x01U);
    if (!Require(!Agni::ParseCguKeyDelta(k_Secret, tampered).has_value(),
                 "cgu key delta: tampered byte must return nullopt"))
    {
        return false;
    }

    const std::string_view k_Truncated = std::string_view(*k_Encoded).substr(0, k_Encoded->size() - 1);
    if (!Require(!Agni::ParseCguKeyDelta(k_Secret, k_Truncated).has_value(),
                 "cgu key delta: truncated record must return nullopt"))
    {
        return false;
    }

    std::string badHeader = *k_Encoded;
    badHeader[0] = static_cast<char>(static_cast<unsigned char>(badHeader[0]) ^ 0x20U);
    if (!Require(!Agni::ParseCguKeyDelta(k_Secret, badHeader).has_value(),
                 "cgu key delta: bad header must return nullopt"))
    {
        return false;
    }

    if (!Require(!Agni::ParseCguKeyDelta(k_WrongSecret, *k_Encoded).has_value(),
                 "cgu key delta: wrong secret must return nullopt"))
    {
        return false;
    }

    return true;
}

} // namespace

auto main() -> int
{
    if (!TestSpecializationDedup())
    {
        return Fail("TestSpecializationDedup");
    }
    if (!TestDemandGraph())
    {
        return Fail("TestDemandGraph");
    }
    if (!TestBodySharing())
    {
        return Fail("TestBodySharing");
    }
    if (!TestCguKeyDelta())
    {
        return Fail("TestCguKeyDelta");
    }
    return 0;
}
