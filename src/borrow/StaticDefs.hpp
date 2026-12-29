#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"

namespace Agni
{
struct Expr;
struct Stmt;
struct Function;
struct Program;
} // namespace Agni

namespace Agni::BorrowInternal
{

// sp5 slice 6 (D174): flow-insensitive Steensgaard points-to over one body. A
// class (union-find node) stands for the storage of some locals,
// field-insensitive (a struct, array or owner payload is its local's storage);
// its pointee class holds what that storage's references may point to. `&x` /
// reference copies / bindings unify; a call conflates its arguments and their
// pointees (returned borrows, writes through `&mut` arguments). An indirect
// write
// (`*r = v`, `r.f = v`, `(*r).f = v` through references) may define every local
// of its place's slot class: the may-defs a sparse engine needs. The crosscheck
// asks the dense pass's write log to stay inside them (a missed may-def = an
// unsound sparse accept).
class MayDefs
{
public:
    MayDefs(const Function& function, const Program& program);
    // sp6h (sp6 §7): the locals of the indirect Assign `st`'s slot class (none:
    // not indirect).
    void SlotMembers(const Stmt& st, std::vector<int>& out);
    // sp6h: the locals of `symbol`'s class and of every class its references
    // reach (a call's writes through `&mut` arguments and their pointees).
    void ReachMembers(int symbol, std::vector<int>& out);
    // Every symbol a statement names (its place, right side, match bindings).
    static void Named(const Expr& e, std::vector<int>& out);

private:
    const Program& m_Program;
    std::vector<uint32_t> m_Parent, m_Size;
    std::vector<int32_t> m_Pointee;
    std::unordered_map<int, uint32_t> m_Nodes;
    // Borrowing parameters (their referents live outside the body) + raw pointer
    // bindings.
    std::vector<int> m_Parameters;
    std::unordered_map<const Stmt*, int32_t> m_Slots;         // indirect Assign -> its place's class
    std::unordered_map<uint32_t, std::vector<int>> m_Members; // class root -> its locals (lazy)

    void AppendMembers(uint32_t root, std::vector<int>& out);

    auto Find(uint32_t x) -> uint32_t;
    auto Fresh() -> int32_t;
    auto Node(int symbol) -> int32_t;
    // Steensgaard join: unify two classes and, recursively, their pointees.
    auto Unify(int32_t a, int32_t b) -> int32_t;
    auto Deref(int32_t c) -> int32_t;
    static auto Owner(const Expr& e) -> bool;
    // The class whose storage `place` designates.
    auto Address(const Expr& e) -> int32_t;
    // The class `e`'s references may point to (-1: none seen).
    auto Value(const Expr& e) -> int32_t;
    // A binding of `symbol` from `source`'s references; a borrowed scrutinee may
    // bind either a reference into the referent or a payload copy.
    void Bind(int symbol, int32_t source, bool borrowed);
    static auto Indirect(const Expr& e) -> bool;
    void Statement(const Stmt& st);
};
// sp6h (sp6 §7, D166): static defs, one CSR row per forward-graph step + one
// per block branch: the symbols a step may define = the symbols it names
// (place, right side, temporaries, binding / if-let / arm symbols), the closing
// scope's list (Close), the slot class of an indirect Assign place and, for
// each call, the classes its arguments' references reach (M). Conservative
// (I6): a write outside its row is a sparse-engine hole (CROSSCHECK E9000), a
// row wider than the writes only costs precision. Built off the meter,
// CROSSCHECK only (sp6i reads the rows for owners); freed with the forward
// pass.
class StaticDefs
{
public:
    StaticDefs(MayDefs& classes, const BorrowCfg::Forward& graph, bool skipM);
    // Block `block`'s step `index` (index == its step count: the branch).
    [[nodiscard]]
    auto Contains(uint32_t block, size_t index, int symbol) const -> bool
    {
        const size_t k_At = m_FirstRow[block] + index;
        return std::binary_search(m_Defs.begin() + m_Offsets[k_At], m_Defs.begin() + m_Offsets[k_At + 1], symbol);
    }
    [[nodiscard]]
    auto Size() const -> size_t
    {
        return m_Defs.size();
    }
    // Every symbol block `block`'s rows name (steps + branch; may repeat).
    template <class F>
    void EachSymbol(uint32_t block, F&& f) const
    {
        const size_t k_End = block + 1 < m_FirstRow.size() ? m_FirstRow[block + 1] : m_Offsets.size() - 1;
        for (size_t row = m_FirstRow[block]; row < k_End; ++row)
        {
            for (uint32_t i = m_Offsets[row]; i < m_Offsets[row + 1]; ++i)
            {
                f(m_Defs[i]);
            }
        }
    }

private:
    std::vector<uint32_t> m_FirstRow, m_Offsets;
    std::vector<int> m_Defs;

    void Add(std::vector<int>& row)
    {
        std::sort(row.begin(), row.end());
        row.erase(std::unique(row.begin(), row.end()), row.end());
        m_Offsets.push_back(static_cast<uint32_t>(m_Defs.size()));
        m_Defs.insert(m_Defs.end(), row.begin(), row.end());
    }
    // The statement's own expressions (a compound statement's branch: its
    // condition / scrutinee).
    static void Statement(MayDefs& classes, const Stmt& st, std::vector<int>& row, bool skipM);
    static void Expression(MayDefs& classes, const Expr& e, std::vector<int>& row, bool skipM)
    {
        MayDefs::Named(e, row);
        if (!skipM)
        {
            Calls(classes, e, row);
        }
    }
    static void Calls(MayDefs& classes, const Expr& e, std::vector<int>& row);
};

// sp6i slice 2 (sp6 §8, D167, D422): shared loop-head phis. The loop forest
// over the forward graph (borrow/ssa.cc's union-find: a head's first
// predecessor is its entry edge, inner heads have larger indexes) laid out so
// each loop is one contiguous position range, and per symbol the sorted
// positions of the blocks whose static-defs rows name it. A head h shares its
// phi of symbol s with its parent p's when every def of s in p lies in h (equal
// def counts) and h's exit reaches p's one latch on a straight path (no branch,
// no other loop: so that path holds no def of s and every value h's back edges
// bring reaches p's back edge). Then h's phi equals p's (h's entry = p's entry
// + h's back-edge values, which p's latch already carries). The owner is the
// outermost head reached that way; it only needs the counts of h and its
// top-level loop (equal -> every loop in between has the same defs). O(blocks +
// defs) to build (charged), O(log defs) per query.
class ShareForest
{
public:
    static constexpr uint32_t k_None = UINT32_MAX;
    ShareForest(const BorrowCfg::Forward& graph, const StaticDefs& defs);
    // The symbols head `h` anticipates a phi for (none: null).
    [[nodiscard]]
    auto Owned(uint32_t h) const
    {
        const auto k_Found = m_Owned.find(h);
        return k_Found == m_Owned.end() ? nullptr : &k_Found->second;
    }
    // The head whose (head, s) phi head `h` joins s into (h itself when it does
    // not share).
    [[nodiscard]]
    auto Owner(uint32_t h, int symbol) const -> uint32_t;
    uint64_t m_Units = 0; // build work, charged by the caller

private:
    std::vector<uint32_t> m_Parent, m_Position, m_Low, m_High, m_Top, m_LinkTop;
    std::vector<bool> m_Head;
    std::unordered_map<int, std::vector<uint32_t>> m_Positions;
    std::unordered_map<uint32_t, std::vector<int>> m_Owned;

    [[nodiscard]]
    auto DefsIn(const std::vector<uint32_t>& at, uint32_t loop) const -> uint32_t
    {
        return static_cast<uint32_t>(std::upper_bound(at.begin(), at.end(), m_High[loop]) -
                                     std::lower_bound(at.begin(), at.end(), m_Low[loop]));
    }
    // h's exit block reaches p's only latch through blocks of p itself, one
    // successor each.
    auto Linked(const BorrowCfg::Forward& graph, const std::vector<uint32_t>& innermost, uint32_t h, uint32_t p)
        -> bool;
};

} // namespace Agni::BorrowInternal
