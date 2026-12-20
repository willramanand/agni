#ifndef AGNI_SRC_BORROW_STATIC_DEFS_H_
#define AGNI_SRC_BORROW_STATIC_DEFS_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow_cfg.hpp"

namespace crux {
struct Expr;
struct Stmt;
struct Function;
struct Program;
}

namespace crux::borrow_internal {

// sp5 slice 6 (D174): flow-insensitive Steensgaard points-to over one body. A class (union-find
// node) stands for the storage of some locals, field-insensitive (a struct, array or owner
// payload is its local's storage); its pointee class holds what that storage's references
// may point to. `&x` / reference copies / bindings unify; a call conflates its arguments and
// their pointees (returned borrows, writes through `&mut` arguments). An indirect write
// (`*r = v`, `r.f = v`, `(*r).f = v` through references) may define every local of its place's
// slot class: the may-defs a sparse engine needs. The crosscheck asks the dense pass's write
// log to stay inside them (a missed may-def = an unsound sparse accept).
class MayDefs {
  public:
    MayDefs(const Function& function, const Program& program);
    // sp6h (sp6 §7): the locals of the indirect Assign `st`'s slot class (none: not indirect).
    void slot_members(const Stmt& st, std::vector<int>& out);
    // sp6h: the locals of `symbol`'s class and of every class its references reach (a call's
    // writes through `&mut` arguments and their pointees).
    void reach_members(int symbol, std::vector<int>& out);
    // Every symbol a statement names (its place, right side, match bindings).
    static void named(const Expr& e, std::vector<int>& out);

  private:
    const Program& program;
    std::vector<uint32_t> parent, size;
    std::vector<int32_t> pointee;
    std::unordered_map<int, uint32_t> nodes;
    // Borrowing parameters (their referents live outside the body) + raw pointer bindings.
    std::vector<int> parameters;
    std::unordered_map<const Stmt*, int32_t> slots;          // indirect Assign -> its place's class
    std::unordered_map<uint32_t, std::vector<int>> members_; // class root -> its locals (lazy)

    void append_members(uint32_t root, std::vector<int>& out);

    uint32_t find(uint32_t x);
    int32_t fresh();
    int32_t node(int symbol);
    // Steensgaard join: unify two classes and, recursively, their pointees.
    int32_t unify(int32_t a, int32_t b);
    int32_t deref(int32_t c);
    static bool owner(const Expr& e);
    // The class whose storage `place` designates.
    int32_t address(const Expr& e);
    // The class `e`'s references may point to (-1: none seen).
    int32_t value(const Expr& e);
    // A binding of `symbol` from `source`'s references; a borrowed scrutinee may bind either
    // a reference into the referent or a payload copy.
    void bind(int symbol, int32_t source, bool borrowed);
    static bool indirect(const Expr& e);
    void statement(const Stmt& st);
};
// sp6h (sp6 §7, D166): static defs, one CSR row per forward-graph step + one per block branch:
// the symbols a step may define = the symbols it names (place, right side, temporaries,
// binding / if-let / arm symbols), the closing scope's list (Close), the slot class of an
// indirect Assign place and, for each call, the classes its arguments' references reach (M).
// Conservative (I6): a write outside its row is a sparse-engine hole (CROSSCHECK E9000), a row
// wider than the writes only costs precision. Built off the meter, CROSSCHECK only (sp6i
// reads the rows for owners); freed with the forward pass.
class StaticDefs {
  public:
    StaticDefs(MayDefs& classes, const borrow_cfg::Forward& graph, bool skip_m);
    // Block `block`'s step `index` (index == its step count: the branch).
    bool contains(uint32_t block, size_t index, int symbol) const {
        const size_t at = first_row[block] + index;
        return std::binary_search(defs.begin() + offsets[at], defs.begin() + offsets[at + 1],
                                  symbol);
    }
    size_t size() const {
        return defs.size();
    }
    // Every symbol block `block`'s rows name (steps + branch; may repeat).
    template <class F> void each_symbol(uint32_t block, F&& f) const {
        const size_t end = block + 1 < first_row.size() ? first_row[block + 1] : offsets.size() - 1;
        for (size_t row = first_row[block]; row < end; ++row) {
            for (uint32_t i = offsets[row]; i < offsets[row + 1]; ++i) {
                f(defs[i]);
            }
        }
    }

  private:
    std::vector<uint32_t> first_row, offsets;
    std::vector<int> defs;

    void add(std::vector<int>& row) {
        std::sort(row.begin(), row.end());
        row.erase(std::unique(row.begin(), row.end()), row.end());
        offsets.push_back(static_cast<uint32_t>(defs.size()));
        defs.insert(defs.end(), row.begin(), row.end());
    }
    // The statement's own expressions (a compound statement's branch: its condition / scrutinee).
    static void statement(MayDefs& classes, const Stmt& st, std::vector<int>& row, bool skip_m);
    static void expression(MayDefs& classes, const Expr& e, std::vector<int>& row, bool skip_m) {
        MayDefs::named(e, row);
        if (!skip_m) {
            calls(classes, e, row);
        }
    }
    static void calls(MayDefs& classes, const Expr& e, std::vector<int>& row);
};

// sp6i slice 2 (sp6 §8, D167, D422): shared loop-head phis. The loop forest over the forward
// graph (borrow_ssa.cpp's union-find: a head's first predecessor is its entry edge, inner heads
// have larger indexes) laid out so each loop is one contiguous position range, and per symbol
// the sorted positions of the blocks whose static-defs rows name it. A head h shares its phi of
// symbol s with its parent p's when every def of s in p lies in h (equal def counts) and h's
// exit reaches p's one latch on a straight path (no branch, no other loop: so that path holds
// no def of s and every value h's back edges bring reaches p's back edge). Then h's phi equals
// p's (h's entry = p's entry + h's back-edge values, which p's latch already carries). The
// owner is the outermost head reached that way; it only needs the counts of h and its top-level
// loop (equal -> every loop in between has the same defs). O(blocks + defs) to build (charged),
// O(log defs) per query.
class ShareForest {
  public:
    static constexpr uint32_t none = UINT32_MAX;
    ShareForest(const borrow_cfg::Forward& graph, const StaticDefs& defs);
    // The symbols head `h` anticipates a phi for (none: null).
    const std::vector<int>* owned(uint32_t h) const {
        const auto found = owned_.find(h);
        return found == owned_.end() ? nullptr : &found->second;
    }
    // The head whose (head, s) phi head `h` joins s into (h itself when it does not share).
    uint32_t owner(uint32_t h, int symbol) const;
    uint64_t units = 0; // build work, charged by the caller

  private:
    std::vector<uint32_t> parent_, position_, low_, high_, top_, link_top_;
    std::vector<bool> head_;
    std::unordered_map<int, std::vector<uint32_t>> positions_;
    std::unordered_map<uint32_t, std::vector<int>> owned_;

    uint32_t defs_in(const std::vector<uint32_t>& at, uint32_t loop) const {
        return static_cast<uint32_t>(std::upper_bound(at.begin(), at.end(), high_[loop]) -
                                     std::lower_bound(at.begin(), at.end(), low_[loop]));
    }
    // h's exit block reaches p's only latch through blocks of p itself, one successor each.
    bool linked(const borrow_cfg::Forward& graph, const std::vector<uint32_t>& innermost,
                uint32_t h, uint32_t p);
};

} // namespace crux::borrow_internal

#endif  // AGNI_SRC_BORROW_STATIC_DEFS_H_
