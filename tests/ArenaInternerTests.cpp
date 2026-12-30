#include "base/Interner.hpp"
#include "base/StringHash.hpp"
#include "borrow/Cfg.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Clone.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "source/Span.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace Agni;

#define CHECK(cond)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            std::cerr << "FAIL at line " << __LINE__ << ": " #cond "\n";                                               \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{

void CheckPreseededBuiltins()
{
    static_assert(sizeof(InternedString) == 4);
    static_assert(sizeof(TypeName) == sizeof(uintptr_t));
    static_assert(sizeof(CompactString) == 4);
    static_assert(sizeof(AstPtr<Expr>) == sizeof(void*));
    static_assert(sizeof(AstPtr<Stmt>) == sizeof(void*));
    static_assert(sizeof(AstPtr<MatchArm>) == sizeof(void*));

    const InternedString k_Empty;
    CHECK(k_Empty.Empty());
    CHECK(k_Empty.Id() == k_EmptySymbolId);
    CHECK(k_Empty == "");
    CHECK(k_Empty.Str().empty());

    const TypeName& v = TypeName::VoidName();
    CHECK(v.IsInterned());
    CHECK(v.SymbolId() == k_VoidSymbolId);
    CHECK(v == "void");
    CHECK(v.Shares(TypeName("void")));
    CHECK(v == InternedString("void"));

    const char* builtins[] = {"void", "bool", "i8",  "i16",  "i32", "i64", "i128", "u8",    "u16",  "u32",
                              "u64",  "u128", "f16", "bf16", "f32", "f64", "char", "isize", "usize"};
    for (uint32_t i = 0; i < 19; ++i)
    {
        const TypeName k_Tn(builtins[i]);
        CHECK(k_Tn.IsInterned());
        CHECK(k_Tn.SymbolId() == i + 1);
        CHECK(k_Tn == builtins[i]);
    }
    CHECK(StringInterner::Instance().Size() >= 1 + k_BuiltinSymbolCount);

    // StringUnorderedMap transparent lookup compatibility with InternedString & TypeName.
    StringUnorderedMap<int> map;
    map["alpha"] = 42;
    const InternedString k_Alpha("alpha");
    CHECK(map.find(k_Alpha) != map.end());
    CHECK(map.find(k_Alpha)->second == 42);
    CHECK(k_Alpha.StartsWith("al") && k_Alpha.EndsWith("pha"));
    CHECK(k_Alpha.StartsWith('a') && k_Alpha.EndsWith('a'));
    CHECK(k_Alpha + "_tail" == "alpha_tail");
}

void CheckPointerStabilityAndPages()
{
    constexpr size_t k_Count = 10000; // Spans multiple 4096-slot pages
    std::vector<InternedString> handles;
    std::vector<const std::string*> addrs;
    handles.reserve(k_Count);
    addrs.reserve(k_Count);
    for (size_t i = 0; i < k_Count; ++i)
    {
        const std::string k_Text = "phase9_stable_sym_" + std::to_string(i);
        const InternedString k_S(k_Text);
        handles.push_back(k_S);
        addrs.push_back(&k_S.Str());
    }
    for (size_t i = 0; i < k_Count; ++i)
    {
        const std::string k_Text = "phase9_stable_sym_" + std::to_string(i);
        const InternedString k_Again(k_Text);
        CHECK(k_Again.Id() == handles[i].Id());
        CHECK(&k_Again.Str() == addrs[i]);
        CHECK(*addrs[i] == k_Text);
    }
}

void CheckMultithreadInterner()
{
    constexpr int k_Threads = 8;
    constexpr int k_Shared = 600;
    constexpr int k_PerThreadUnique = 4500; // > kTlsCacheSize to force TLS evictions + page expansion

    std::vector<std::vector<SymbolId>> sharedIds(k_Threads, std::vector<SymbolId>(k_Shared, 0));
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    workers.reserve(k_Threads);

    for (int t = 0; t < k_Threads; ++t)
    {
        workers.emplace_back(
            [&, t]()
            {
                while (!start.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
                std::vector<std::pair<SymbolId, std::string>> uniqueRecords;
                uniqueRecords.reserve(k_PerThreadUnique);
                for (int i = 0; i < k_PerThreadUnique; ++i)
                {
                    const int k_SIdx = (i * 7 + t) % k_Shared;
                    const std::string k_SharedStr = "mt_shared_" + std::to_string(k_SIdx);
                    const InternedString k_Sh(k_SharedStr);
                    if (sharedIds[static_cast<size_t>(t)][static_cast<size_t>(k_SIdx)] == 0)
                    {
                        sharedIds[static_cast<size_t>(t)][static_cast<size_t>(k_SIdx)] = k_Sh.Id();
                    }
                    else
                    {
                        CHECK(sharedIds[static_cast<size_t>(t)][static_cast<size_t>(k_SIdx)] == k_Sh.Id());
                    }
                    CHECK(k_Sh.Str() == k_SharedStr);

                    const std::string k_UniqStr = "mt_uniq_" + std::to_string(t) + "_" + std::to_string(i);
                    const InternedString k_Uq(k_UniqStr);
                    CHECK(k_Uq.Str() == k_UniqStr);
                    uniqueRecords.emplace_back(k_Uq.Id(), k_UniqStr);
                }
                for (const auto& [k_Id, k_Text] : uniqueRecords)
                {
                    CHECK(StringInterner::Instance().Str(k_Id) == k_Text);
                    CHECK(InternedString(k_Text).Id() == k_Id);
                }
            });
    }
    start.store(true, std::memory_order_release);
    for (auto& w : workers)
    {
        w.join();
    }
    for (int i = 0; i < k_Shared; ++i)
    {
        const SymbolId k_Expected = sharedIds[0][static_cast<size_t>(i)];
        CHECK(k_Expected != 0);
        for (int t = 1; t < k_Threads; ++t)
        {
            CHECK(sharedIds[static_cast<size_t>(t)][static_cast<size_t>(i)] == k_Expected);
        }
    }
}

void CheckArenaAndToSharedExpr()
{
    std::shared_ptr<Expr> survivingFromArena;
    std::shared_ptr<Expr> survivingMixed;
    std::shared_ptr<Expr> survivingZeroCopy;
    const Expr* zeroCopyRaw = nullptr;

    {
        const auto k_Arena = std::make_shared<AstArena>();
        Module m;
        m.m_Arena = k_Arena;
        {
            const AstArenaScope k_Scope(k_Arena.get());
            // Allocate > 300 nodes across multiple 128-entry slabs.
            auto root = MakeStmt();
            root->m_Kind = Stmt::Kind::Block;
            CHECK(root.IsArena());
            for (int i = 0; i < 300; ++i)
            {
                auto st = MakeStmt();
                st->m_Kind = Stmt::Kind::Expression;
                auto ex = MakeExpr();
                ex->m_Kind = Expr::Kind::Integer;
                ex->m_Text = std::to_string(i);
                CHECK(st.IsArena() && ex.IsArena());
                st->m_Expr = std::move(ex);
                root->m_Statements.push_back(std::move(st));
            }
            Expr* rawBeforeMove = root->m_Statements[0]->m_Expr.Get();
            m.m_Embeds.push_back({rawBeforeMove, 0});
            Module moved = std::move(m);
            CHECK(moved.m_Embeds[0].m_Node == rawBeforeMove);
            CHECK(moved.m_Embeds[0].m_Node->m_Text == "0");

            // Arena Expr -> to_shared_expr must deep-clone to heap.
            auto aParent = MakeExpr();
            aParent->m_Kind = Expr::Kind::Call;
            aParent->m_LinkName = "callee_link";
            auto aChild = MakeExpr();
            aChild->m_Kind = Expr::Kind::Name;
            aChild->m_Text = "x";
            auto arm = MakeMatchArm();
            arm->m_Variant = ".ok";
            arm->m_TargetConditions = {{"os", "linux", Span{1, 5}, {}, TargetPredicate::Kind::Leaf}};
            arm->m_Expr = MakeExpr();
            arm->m_Expr->m_Kind = Expr::Kind::Boolean;
            arm->m_Expr->m_Text = "true";
            aParent->m_Args.push_back(std::move(aChild));
            aParent->m_Arms.push_back(std::move(arm));
            CHECK(aParent.IsArena());
            survivingFromArena = ToSharedExpr(std::move(aParent));
            CHECK(survivingFromArena != nullptr);
            CHECK(!survivingFromArena->m_Args[0].IsArena());
            CHECK(!survivingFromArena->m_Arms[0].IsArena());
            CHECK(!survivingFromArena->m_Arms[0]->m_Expr.IsArena());
            CHECK(survivingFromArena->m_Arms[0]->m_TargetConditions.size() == 1);
            CHECK(survivingFromArena->m_Arms[0]->m_TargetConditions[0].m_Value == "linux");

            // Heap root with arena child -> to_shared_expr must clone subtree cleanly.
            E mixed;
            {
                const AstArenaPauseGuard k_Pause;
                mixed = MakeExpr();
                CHECK(!mixed.IsArena());
            }
            mixed->m_Kind = Expr::Kind::Binary;
            mixed->m_Text = "+";
            auto arenaRhs = MakeExpr();
            arenaRhs->m_Kind = Expr::Kind::Integer;
            arenaRhs->m_Text = "7";
            CHECK(arenaRhs.IsArena());
            mixed->m_Args.push_back(std::move(arenaRhs));
            survivingMixed = ToSharedExpr(std::move(mixed));
            CHECK(survivingMixed && !survivingMixed->m_Args[0].IsArena());
            CHECK(survivingMixed->m_Args[0]->m_Text == "7");

            // Heap root with heap child -> zero-copy transfer.
            {
                const AstArenaPauseGuard k_Pause;
                auto pureHeap = MakeExpr();
                pureHeap->m_Kind = Expr::Kind::Integer;
                pureHeap->m_Text = "99";
                zeroCopyRaw = pureHeap.Get();
                survivingZeroCopy = ToSharedExpr(std::move(pureHeap));
                CHECK(survivingZeroCopy.get() == zeroCopyRaw);
            }

            moved.m_Functions.push_back(Function{});
            moved.m_Functions.back().m_Body = std::move(root);
        }
        // Scope exits & moved Module + arena destroy cleanly here.
    }

    // Surviving shared_ptr<Expr>s must remain valid after arena is destroyed.
    CHECK(survivingFromArena->m_LinkName == "callee_link");
    CHECK(survivingFromArena->m_Args[0]->m_Text == "x");
    CHECK(survivingFromArena->m_Arms[0]->m_Expr->m_Text == "true");
    CHECK(survivingMixed->m_Args[0]->m_Text == "7");
    CHECK(survivingZeroCopy->m_Text == "99");
}

void CheckBorrowCfgCsr()
{
    auto body = MakeStmt();
    body->m_Kind = Stmt::Kind::Block;

    auto b0 = MakeStmt();
    b0->m_Kind = Stmt::Kind::Binding;
    b0->m_Name = "x";
    b0->m_Symbol = 0;
    b0->m_Type = Type{"i32"};
    b0->m_Expr = MakeExpr();
    b0->m_Expr->m_Kind = Expr::Kind::Integer;
    b0->m_Expr->m_Text = "1";
    body->m_Statements.push_back(std::move(b0));

    auto cond = MakeExpr();
    cond->m_Kind = Expr::Kind::Boolean;
    cond->m_Text = "true";

    auto thenBlk = MakeStmt();
    thenBlk->m_Kind = Stmt::Kind::Block;
    auto ret = MakeStmt();
    ret->m_Kind = Stmt::Kind::Return;
    thenBlk->m_Statements.push_back(std::move(ret));

    auto elseBlk = MakeStmt();
    elseBlk->m_Kind = Stmt::Kind::Block;

    auto ifSt = MakeStmt();
    ifSt->m_Kind = Stmt::Kind::If;
    ifSt->m_Condition = std::move(cond);
    ifSt->m_Body = std::move(thenBlk);
    ifSt->m_Otherwise = std::move(elseBlk);
    body->m_Statements.push_back(std::move(ifSt));

    BorrowCfg::Graph g;
    BorrowCfg::BuildInto(*body, g);
    CHECK(g.m_Blocks.size() >= 4);
    size_t instrSum = 0;
    for (uint32_t b = 0; b < g.m_Blocks.size(); ++b)
    {
        instrSum += g.BlockInstructions(b).size();
        for (const uint32_t k_Succ : g.BlockSuccessors(b))
        {
            const auto k_Preds = g.BlockPredecessors(k_Succ);
            bool found = false;
            for (const uint32_t k_P : k_Preds)
            {
                if (k_P == b)
                {
                    found = true;
                }
            }
            CHECK(found);
        }
    }
    CHECK(instrSum == g.m_Instructions.size());

    // Reuse the same Graph via build_into.
    BorrowCfg::BuildInto(*body, g);
    CHECK(g.m_Blocks.size() >= 4);

    BorrowCfg::Forward f;
    BorrowCfg::BuildForwardInto(*body, f);
    CHECK(f.m_Blocks.size() >= 4);
    CHECK(!f.m_ScopeCounts.empty());
    const auto k_Ranks = BorrowCfg::ForwardRank(f);
    CHECK(k_Ranks.size() == f.m_Blocks.size());
    CHECK(k_Ranks[0] == 0);
    CHECK(f.ScopeSymbols(99999).empty());
}

void CheckAstPtrSelfChildMove()
{
    // Heap parent -> heap child self-reassignment: must not delete parent before moving child!
    const AstArenaPauseGuard k_Pause;
    E child = MakeExpr();
    child->m_Kind = Expr::Kind::Name;
    child->m_Text = "inner_expr";
    E parent = MakeExpr();
    parent->m_Kind = Expr::Kind::Call;
    parent->m_Args.push_back(std::move(child));
    CHECK(!parent.IsArena() && !parent->m_Args[0].IsArena());
    parent = std::move(parent->m_Args[0]);
    CHECK(parent && !parent.IsArena() && parent->m_Text == "inner_expr");

    S innerStmt = MakeStmt();
    innerStmt->m_Kind = Stmt::Kind::Return;
    innerStmt->m_Name = "ret_stmt";
    S outerStmt = MakeStmt();
    outerStmt->m_Kind = Stmt::Kind::If;
    outerStmt->m_Body = std::move(innerStmt);
    CHECK(!outerStmt.IsArena() && !outerStmt->m_Body.IsArena());
    outerStmt = std::move(outerStmt->m_Body);
    CHECK(outerStmt && !outerStmt.IsArena() && outerStmt->m_Name == "ret_stmt");
}

struct TrackedNode
{
    alignas(8) int m_Id = 0;
    static inline int s_Constructed = 0;
    static inline int s_Destroyed = 0;

    explicit TrackedNode(int v) : m_Id(v)
    {
        ++s_Constructed;
    }
    ~TrackedNode()
    {
        ++s_Destroyed;
    }
};

void CheckTypedSlabPoolLifecycle()
{
    TrackedNode::s_Constructed = 0;
    TrackedNode::s_Destroyed = 0;
    {
        TypedSlabPool<TrackedNode, 4> pool;
        pool.Create(1);
        pool.Create(2);
        CHECK(pool.AllocatedCount() == 2);
        // ReserveSlot must not advance AllocatedCount until placement construction commits.
        CHECK(pool.ReserveSlot() != nullptr);
        CHECK(pool.AllocatedCount() == 2);
        CHECK(TrackedNode::s_Constructed == 2);
        CHECK(TrackedNode::s_Destroyed == 0);
        pool.Create(3);
        CHECK(pool.AllocatedCount() == 3);
    }
    // ~TypedSlabPool must destroy all 3 constructed nodes and zero unconstructed ones.
    CHECK(TrackedNode::s_Constructed == 3);
    CHECK(TrackedNode::s_Destroyed == 3);
}

void CheckHybridLongTypeName()
{
    const uint32_t k_SizeBefore = StringInterner::Instance().Size();
    const std::string k_LongA(700, 'a');
    const std::string k_LongB(700, 'b');
    {
        const TypeName k_A1(k_LongA);
        TypeName a2(k_A1);
        TypeName a3(k_LongA);
        const TypeName k_B1(k_LongB);
        CHECK(!k_A1.IsInterned());
        CHECK(!k_A1.SymbolId().has_value());
        CHECK(k_A1.Shares(a2));
        CHECK(!k_A1.Shares(a3));
        CHECK(k_A1.MemoKey() == a2.MemoKey());
        CHECK((k_A1.MemoKey() & 1ULL) == 0ULL);
        CHECK(k_A1 == a2);
        CHECK(k_A1 == a3);
        CHECK(k_A1 == k_LongA);
        CHECK(k_A1 != k_B1);
        CHECK((k_A1 <=> k_B1) < 0);
        CHECK((k_A1 <=> std::string_view(k_LongA)) == 0);
        CHECK((k_A1 <=> k_LongB.c_str()) < 0);

        TypeName moved = std::move(a3);
        CHECK(a3.Empty()); // NOLINT(bugprone-use-after-move): intentional test of moved-from
                           // TypeName
        CHECK(moved == k_LongA);
        a2 = k_B1;
        CHECK(a2 == k_LongB);
        a2 = std::move(moved);
        CHECK(a2 == k_LongA);
    }
    // Long (>512B) names must never leak into StringInterner.
    CHECK(StringInterner::Instance().Size() == k_SizeBefore);
}

void CheckExprIdentityNoReuseAba()
{
    // Reconstructing an Expr at the EXACT same memory address after destruction must
    // still produce a strictly distinct NodeId so address reuse can never alias
    // Checker hint/operator caches (FR-927 / SEQ 42).
    std::optional<Expr> storage;
    storage.emplace();
    const Expr* firstAddr = &*storage;
    const uint64_t k_FirstId = storage->NodeId();
    CHECK(k_FirstId != 0);
    storage.reset();

    storage.emplace();
    CHECK(&*storage == firstAddr);
    CHECK(storage->NodeId() != k_FirstId);
    const uint64_t k_SecondId = storage->NodeId();

    // CloneAstExpr, move construction, and move assignment must all mint fresh IDs.
    const E k_Cloned = CloneAstExpr(*storage);
    CHECK(k_Cloned->NodeId() != k_SecondId);
    const Expr k_Moved(std::move(*storage));
    CHECK(k_Moved.NodeId() != k_SecondId);
    CHECK(k_Moved.NodeId() != k_Cloned->NodeId());
    storage.reset();

    Expr lhs;
    const uint64_t k_LhsBefore = lhs.NodeId();
    Expr rhs;
    const uint64_t k_RhsId = rhs.NodeId();
    lhs = std::move(rhs);
    CHECK(lhs.NodeId() != k_LhsBefore);
    CHECK(lhs.NodeId() != k_RhsId);

    // Concurrent threads must never mint colliding NodeIds.
    constexpr size_t k_Threads = 4;
    constexpr size_t k_PerThread = 256;
    std::vector<std::vector<uint64_t>> perThread(k_Threads, std::vector<uint64_t>(k_PerThread));
    std::vector<std::thread> workers;
    workers.reserve(k_Threads);
    for (size_t t = 0; t < k_Threads; ++t)
    {
        workers.emplace_back(
            [&, t]()
            {
                for (size_t i = 0; i < k_PerThread; ++i)
                {
                    const Expr k_E;
                    perThread[t][i] = k_E.NodeId();
                }
            });
    }
    for (auto& w : workers)
    {
        w.join();
    }
    std::unordered_set<uint64_t> allIds;
    allIds.reserve(k_Threads * k_PerThread);
    for (const auto& ids : perThread)
    {
        for (const uint64_t k_Id : ids)
        {
            CHECK(k_Id != 0);
            CHECK(allIds.insert(k_Id).second);
        }
    }
}

} // namespace

auto main() -> int
{
    CheckPreseededBuiltins();
    CheckPointerStabilityAndPages();
    CheckMultithreadInterner();
    CheckArenaAndToSharedExpr();
    CheckBorrowCfgCsr();
    CheckAstPtrSelfChildMove();
    CheckTypedSlabPoolLifecycle();
    CheckHybridLongTypeName();
    CheckExprIdentityNoReuseAba();
    std::cout << "arena_interner tests passed\n";
    return 0;
}
