#include "base/Interner.hpp"
#include "base/StringHash.hpp"
#include "borrow/Cfg.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "source/Span.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace Agni;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "FAIL at line " << __LINE__ << ": " #cond "\n";                           \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

namespace {

void check_preseeded_builtins() {
    static_assert(sizeof(InternedString) == 4);
    static_assert(sizeof(TypeName) == sizeof(uintptr_t));
    static_assert(sizeof(CompactString) == 4);
    static_assert(sizeof(AstPtr<Expr>) == sizeof(void*));
    static_assert(sizeof(AstPtr<Stmt>) == sizeof(void*));
    static_assert(sizeof(AstPtr<MatchArm>) == sizeof(void*));

    const InternedString empty;
    CHECK(empty.Empty());
    CHECK(empty.Id() == k_EmptySymbolId);
    CHECK(empty == "");
    CHECK(empty.Str().empty());

    const TypeName& v = TypeName::VoidName();
    CHECK(v.IsInterned());
    CHECK(v.SymbolId() == k_VoidSymbolId);
    CHECK(v == "void");
    CHECK(v.Shares(TypeName("void")));
    CHECK(v == InternedString("void"));

    const char* builtins[] = {"void", "bool", "i8",   "i16",   "i32",  "i64", "i128",
                              "u8",   "u16",  "u32",  "u64",   "u128", "f16", "bf16",
                              "f32",  "f64",  "char", "isize", "usize"};
    for (uint32_t i = 0; i < 19; ++i) {
        const TypeName tn(builtins[i]);
        CHECK(tn.IsInterned());
        CHECK(tn.SymbolId() == i + 1);
        CHECK(tn == builtins[i]);
    }
    CHECK(StringInterner::Instance().Size() >= 1 + k_BuiltinSymbolCount);

    // StringUnorderedMap transparent lookup compatibility with InternedString & TypeName.
    StringUnorderedMap<int> map;
    map["alpha"] = 42;
    const InternedString alpha("alpha");
    CHECK(map.find(alpha) != map.end());
    CHECK(map.find(alpha)->second == 42);
    CHECK(alpha.StartsWith("al") && alpha.EndsWith("pha"));
    CHECK(alpha.StartsWith('a') && alpha.EndsWith('a'));
    CHECK(alpha + "_tail" == "alpha_tail");
}

void check_pointer_stability_and_pages() {
    constexpr size_t count = 10000; // Spans multiple 4096-slot pages
    std::vector<InternedString> handles;
    std::vector<const std::string*> addrs;
    handles.reserve(count);
    addrs.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const std::string text = "phase9_stable_sym_" + std::to_string(i);
        const InternedString s(text);
        handles.push_back(s);
        addrs.push_back(&s.Str());
    }
    for (size_t i = 0; i < count; ++i) {
        const std::string text = "phase9_stable_sym_" + std::to_string(i);
        const InternedString again(text);
        CHECK(again.Id() == handles[i].Id());
        CHECK(&again.Str() == addrs[i]);
        CHECK(*addrs[i] == text);
    }
}

void check_multithread_interner() {
    constexpr int kThreads = 8;
    constexpr int kShared = 600;
    constexpr int kPerThreadUnique =
        4500; // > kTlsCacheSize to force TLS evictions + page expansion

    std::vector<std::vector<SymbolId>> shared_ids(kThreads, std::vector<SymbolId>(kShared, 0));
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::vector<std::pair<SymbolId, std::string>> unique_records;
            unique_records.reserve(kPerThreadUnique);
            for (int i = 0; i < kPerThreadUnique; ++i) {
                const int s_idx = (i * 7 + t) % kShared;
                const std::string shared_str = "mt_shared_" + std::to_string(s_idx);
                const InternedString sh(shared_str);
                if (shared_ids[static_cast<size_t>(t)][static_cast<size_t>(s_idx)] == 0) {
                    shared_ids[static_cast<size_t>(t)][static_cast<size_t>(s_idx)] = sh.Id();
                } else {
                    CHECK(shared_ids[static_cast<size_t>(t)][static_cast<size_t>(s_idx)] ==
                          sh.Id());
                }
                CHECK(sh.Str() == shared_str);

                const std::string uniq_str =
                    "mt_uniq_" + std::to_string(t) + "_" + std::to_string(i);
                const InternedString uq(uniq_str);
                CHECK(uq.Str() == uniq_str);
                unique_records.emplace_back(uq.Id(), uniq_str);
            }
            for (const auto& [id, text] : unique_records) {
                CHECK(StringInterner::Instance().Str(id) == text);
                CHECK(InternedString(text).Id() == id);
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& w : workers) {
        w.join();
    }
    for (int i = 0; i < kShared; ++i) {
        const SymbolId expected = shared_ids[0][static_cast<size_t>(i)];
        CHECK(expected != 0);
        for (int t = 1; t < kThreads; ++t) {
            CHECK(shared_ids[static_cast<size_t>(t)][static_cast<size_t>(i)] == expected);
        }
    }
}

void check_arena_and_to_shared_expr() {
    std::shared_ptr<Expr> surviving_from_arena;
    std::shared_ptr<Expr> surviving_mixed;
    std::shared_ptr<Expr> surviving_zero_copy;
    const Expr* zero_copy_raw = nullptr;

    {
        auto arena = std::make_shared<AstArena>();
        Module m;
        m.m_Arena = arena;
        {
            AstArenaScope scope(arena.get());
            // Allocate > 300 nodes across multiple 128-entry slabs.
            auto root = MakeStmt();
            root->m_Kind = Stmt::Kind::Block;
            CHECK(root.IsArena());
            for (int i = 0; i < 300; ++i) {
                auto st = MakeStmt();
                st->m_Kind = Stmt::Kind::Expression;
                auto ex = MakeExpr();
                ex->m_Kind = Expr::Kind::Integer;
                ex->m_Text = std::to_string(i);
                CHECK(st.IsArena() && ex.IsArena());
                st->m_Expr = std::move(ex);
                root->m_Statements.push_back(std::move(st));
            }
            const Expr* raw_before_move = root->m_Statements[0]->m_Expr.Get();
            m.m_Embeds.push_back({const_cast<Expr*>(raw_before_move), 0});
            Module moved = std::move(m);
            CHECK(moved.m_Embeds[0].m_Node == raw_before_move);
            CHECK(moved.m_Embeds[0].m_Node->m_Text == "0");

            // Arena Expr -> to_shared_expr must deep-clone to heap.
            auto a_parent = MakeExpr();
            a_parent->m_Kind = Expr::Kind::Call;
            a_parent->m_LinkName = "callee_link";
            auto a_child = MakeExpr();
            a_child->m_Kind = Expr::Kind::Name;
            a_child->m_Text = "x";
            auto arm = MakeMatchArm();
            arm->m_Variant = ".ok";
            arm->m_TargetConditions = {{"os", "linux", Span{1, 5}, {}, TargetPredicate::Kind::Leaf}};
            arm->m_Expr = MakeExpr();
            arm->m_Expr->m_Kind = Expr::Kind::Boolean;
            arm->m_Expr->m_Text = "true";
            a_parent->m_Args.push_back(std::move(a_child));
            a_parent->m_Arms.push_back(std::move(arm));
            CHECK(a_parent.IsArena());
            surviving_from_arena = ToSharedExpr(std::move(a_parent));
            CHECK(surviving_from_arena != nullptr);
            CHECK(!surviving_from_arena->m_Args[0].IsArena());
            CHECK(!surviving_from_arena->m_Arms[0].IsArena());
            CHECK(!surviving_from_arena->m_Arms[0]->m_Expr.IsArena());
            CHECK(surviving_from_arena->m_Arms[0]->m_TargetConditions.size() == 1);
            CHECK(surviving_from_arena->m_Arms[0]->m_TargetConditions[0].m_Value == "linux");

            // Heap root with arena child -> to_shared_expr must clone subtree cleanly.
            E mixed;
            {
                AstArenaPauseGuard pause;
                mixed = MakeExpr();
                CHECK(!mixed.IsArena());
            }
            mixed->m_Kind = Expr::Kind::Binary;
            mixed->m_Text = "+";
            auto arena_rhs = MakeExpr();
            arena_rhs->m_Kind = Expr::Kind::Integer;
            arena_rhs->m_Text = "7";
            CHECK(arena_rhs.IsArena());
            mixed->m_Args.push_back(std::move(arena_rhs));
            surviving_mixed = ToSharedExpr(std::move(mixed));
            CHECK(surviving_mixed && !surviving_mixed->m_Args[0].IsArena());
            CHECK(surviving_mixed->m_Args[0]->m_Text == "7");

            // Heap root with heap child -> zero-copy transfer.
            {
                AstArenaPauseGuard pause;
                auto pure_heap = MakeExpr();
                pure_heap->m_Kind = Expr::Kind::Integer;
                pure_heap->m_Text = "99";
                zero_copy_raw = pure_heap.Get();
                surviving_zero_copy = ToSharedExpr(std::move(pure_heap));
                CHECK(surviving_zero_copy.get() == zero_copy_raw);
            }

            moved.m_Functions.push_back(Function{});
            moved.m_Functions.back().m_Body = std::move(root);
        }
        // Scope exits & moved Module + arena destroy cleanly here.
    }

    // Surviving shared_ptr<Expr>s must remain valid after arena is destroyed.
    CHECK(surviving_from_arena->m_LinkName == "callee_link");
    CHECK(surviving_from_arena->m_Args[0]->m_Text == "x");
    CHECK(surviving_from_arena->m_Arms[0]->m_Expr->m_Text == "true");
    CHECK(surviving_mixed->m_Args[0]->m_Text == "7");
    CHECK(surviving_zero_copy->m_Text == "99");
}

void check_borrow_cfg_csr() {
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

    auto then_blk = MakeStmt();
    then_blk->m_Kind = Stmt::Kind::Block;
    auto ret = MakeStmt();
    ret->m_Kind = Stmt::Kind::Return;
    then_blk->m_Statements.push_back(std::move(ret));

    auto else_blk = MakeStmt();
    else_blk->m_Kind = Stmt::Kind::Block;

    auto if_st = MakeStmt();
    if_st->m_Kind = Stmt::Kind::If;
    if_st->m_Condition = std::move(cond);
    if_st->m_Body = std::move(then_blk);
    if_st->m_Otherwise = std::move(else_blk);
    body->m_Statements.push_back(std::move(if_st));

    BorrowCfg::Graph g;
    BorrowCfg::BuildInto(*body, g);
    CHECK(g.m_Blocks.size() >= 4);
    size_t instr_sum = 0;
    for (uint32_t b = 0; b < g.m_Blocks.size(); ++b) {
        instr_sum += g.BlockInstructions(b).size();
        for (const uint32_t succ : g.BlockSuccessors(b)) {
            const auto preds = g.BlockPredecessors(succ);
            bool found = false;
            for (const uint32_t p : preds) {
                if (p == b) {
                    found = true;
                }
            }
            CHECK(found);
        }
    }
    CHECK(instr_sum == g.m_Instructions.size());

    // Reuse the same Graph via build_into.
    BorrowCfg::BuildInto(*body, g);
    CHECK(g.m_Blocks.size() >= 4);

    BorrowCfg::Forward f;
    BorrowCfg::BuildForwardInto(*body, f);
    CHECK(f.m_Blocks.size() >= 4);
    CHECK(f.m_ScopeCounts.size() >= 1);
    const auto ranks = BorrowCfg::ForwardRank(f);
    CHECK(ranks.size() == f.m_Blocks.size());
    CHECK(ranks[0] == 0);
    CHECK(f.ScopeSymbols(99999).empty());
}

void check_ast_ptr_self_child_move() {
    // Heap parent -> heap child self-reassignment: must not delete parent before moving child!
    AstArenaPauseGuard pause;
    E child = MakeExpr();
    child->m_Kind = Expr::Kind::Name;
    child->m_Text = "inner_expr";
    E parent = MakeExpr();
    parent->m_Kind = Expr::Kind::Call;
    parent->m_Args.push_back(std::move(child));
    CHECK(!parent.IsArena() && !parent->m_Args[0].IsArena());
    parent = std::move(parent->m_Args[0]);
    CHECK(parent && !parent.IsArena() && parent->m_Text == "inner_expr");

    S inner_stmt = MakeStmt();
    inner_stmt->m_Kind = Stmt::Kind::Return;
    inner_stmt->m_Name = "ret_stmt";
    S outer_stmt = MakeStmt();
    outer_stmt->m_Kind = Stmt::Kind::If;
    outer_stmt->m_Body = std::move(inner_stmt);
    CHECK(!outer_stmt.IsArena() && !outer_stmt->m_Body.IsArena());
    outer_stmt = std::move(outer_stmt->m_Body);
    CHECK(outer_stmt && !outer_stmt.IsArena() && outer_stmt->m_Name == "ret_stmt");
}

struct ThrowingNode {
    alignas(8) int id = 0;
    static inline int constructed = 0;
    static inline int destroyed = 0;

    ThrowingNode(int v, bool should_throw) : id(v) {
        if (should_throw) {
            throw std::runtime_error("boom");
        }
        ++constructed;
    }
    ~ThrowingNode() {
        ++destroyed;
    }
};

void check_typed_slab_pool_exception_safety() {
    ThrowingNode::constructed = 0;
    ThrowingNode::destroyed = 0;
    {
        TypedSlabPool<ThrowingNode, 4> pool;
        pool.Create(1, false);
        pool.Create(2, false);
        CHECK(pool.AllocatedCount() == 2);
        bool caught = false;
        try {
            pool.Create(3, true);
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(caught);
        CHECK(pool.AllocatedCount() == 2);
        CHECK(ThrowingNode::constructed == 2);
        CHECK(ThrowingNode::destroyed == 0);
        pool.Create(4, false);
        CHECK(pool.AllocatedCount() == 3);
    }
    // ~TypedSlabPool must destroy all 3 successfully constructed nodes and zero unconstructed ones.
    CHECK(ThrowingNode::constructed == 3);
    CHECK(ThrowingNode::destroyed == 3);
}

void check_hybrid_long_type_name() {
    const uint32_t size_before = StringInterner::Instance().Size();
    const std::string long_a(700, 'a');
    const std::string long_b(700, 'b');
    {
        TypeName a1(long_a);
        TypeName a2(a1);
        TypeName a3(long_a);
        TypeName b1(long_b);
        CHECK(!a1.IsInterned());
        CHECK(!a1.SymbolId().has_value());
        CHECK(a1.Shares(a2));
        CHECK(!a1.Shares(a3));
        CHECK(a1.MemoKey() == a2.MemoKey());
        CHECK((a1.MemoKey() & 1ULL) == 0ULL);
        CHECK(a1 == a2);
        CHECK(a1 == a3);
        CHECK(a1 == long_a);
        CHECK(a1 != b1);
        CHECK((a1 <=> b1) < 0);
        CHECK((a1 <=> std::string_view(long_a)) == 0);
        CHECK((a1 <=> long_b.c_str()) < 0);

        TypeName moved = std::move(a3);
        CHECK(a3.Empty()); // NOLINT(bugprone-use-after-move): intentional test of moved-from
                           // TypeName
        CHECK(moved == long_a);
        a2 = b1;
        CHECK(a2 == long_b);
        a2 = std::move(moved);
        CHECK(a2 == long_a);
    }
    // Long (>512B) names must never leak into StringInterner.
    CHECK(StringInterner::Instance().Size() == size_before);
}

} // namespace

int main() {
    try {
        check_preseeded_builtins();
        check_pointer_stability_and_pages();
        check_multithread_interner();
        check_arena_and_to_shared_expr();
        check_borrow_cfg_csr();
        check_ast_ptr_self_child_move();
        check_typed_slab_pool_exception_safety();
        check_hybrid_long_type_name();
        std::cout << "arena_interner tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "arena_interner failed: %s\n", error.what());
        return 1;
    } catch (...) {
        std::fputs("arena_interner failed: unknown exception\n", stderr);
        return 1;
    }
}
