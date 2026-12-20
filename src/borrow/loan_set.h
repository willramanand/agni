#ifndef AGNI_SRC_BORROW_LOAN_SET_H_
#define AGNI_SRC_BORROW_LOAN_SET_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "borrow/options.h"
#include "borrow/places.h"
#include "borrow_place.hpp"
#include "borrow_sparse.hpp"
#include "source/span.h"

namespace crux {
struct Stmt;
}

namespace crux::borrow_internal {

// Interned sets (history.md#borrow-sparse sp2, D172): the body's pools, installed by
// BorrowChecker::run for the analysis of one body (thread-local: bodies may be checked on several
// threads).
inline borrow_place::IdPool*& id_pool() {
    thread_local borrow_place::IdPool* pool = nullptr;
    return pool;
}
inline borrow_place::IdPool& ids() {
    if (!id_pool()) {
        throw std::logic_error("internal error: interned id set used outside a borrow-check run");
    }
    return *id_pool();
}

// A hash-consed set of ints (loan ids, local symbols): copy and == are O(1), unions memoized.
class IdSet {
    borrow_place::IdPool::Id id = 0;

  public:
    class Iterator {
        borrow_place::IdPool::Iterator at;

      public:
        using value_type = int;
        using difference_type = std::ptrdiff_t;
        using reference = int;
        using pointer = void;
        using iterator_category = std::forward_iterator_tag;
        Iterator() = default;
        explicit Iterator(borrow_place::IdPool::Iterator at) : at(std::move(at)) {}
        int operator*() const {
            return at.key();
        }
        Iterator& operator++() {
            ++at;
            return *this;
        }
        bool operator==(const Iterator&) const = default;
    };
    IdSet() = default;
    IdSet(std::initializer_list<int> items) {
        for (int item : items) {
            insert(item);
        }
    }
    Iterator begin() const {
        return id ? Iterator(borrow_place::IdPool::Iterator(&ids(), id)) : Iterator();
    }
    Iterator end() const {
        return {};
    }
    void insert(int value) {
        id = ids().insert(id, value, {});
    }
    bool contains(int value) const {
        return id != 0 && ids().contains(id, value);
    }
    size_t size() const {
        return id ? ids().size(id) : 0;
    }
    bool empty() const {
        return id == 0;
    }
    void clear() {
        id = 0;
    }
    void merge(const IdSet& other) {
        id = ids().unite(id, other.id);
    }
    IdSet minus(const IdSet& other) const {
        IdSet result;
        result.id = id ? ids().minus(id, other.id) : 0;
        return result;
    }
    borrow_place::IdPool::Id raw() const {
        return id;
    }
    bool operator==(const IdSet&) const = default;
    // Lexicographic over the ascending elements: the order of the sorted vector it replaced.
    bool operator<(const IdSet& other) const {
        if (id == other.id) {
            return false;
        }
        return std::lexicographical_compare(begin(), end(), other.begin(), other.end());
    }
};

struct Reference {
    int loan;
    IdSet permits;
    // Position of the pointer inside the carried value, independent of its referent path.
    Projection at = {};
    bool operator==(const Reference&) const = default;
    bool operator<(const Reference& other) const {
        if (loan != other.loan) {
            return loan < other.loan;
        }
        return at != other.at ? at < other.at : permits < other.permits;
    }
};

struct ReferenceTraits {
    static size_t hash(const Reference& reference) {
        size_t hash =
            borrow_place::mix(static_cast<size_t>(reference.loan), reference.permits.raw());
        for (size_t field : reference.at) {
            hash = borrow_place::mix(hash, field);
        }
        return hash;
    }
    static uint64_t words(const Reference& reference) {
        return reference.at.size();
    }
};
using LoanPool = borrow_place::SetPool<Reference, ReferenceTraits>;
inline LoanPool*& loan_pool() {
    thread_local LoanPool* pool = nullptr;
    return pool;
}
inline LoanPool& loan_sets() {
    if (!loan_pool()) {
        throw std::logic_error("internal error: interned loan set used outside a borrow-check run");
    }
    return *loan_pool();
}

// The references a value carries (D172 `LoanSet`): hash-consed, keyed by loan, iterated in (loan,
// at, permits) order like the sorted vector it replaced. Copy / == O(1), union memoized and
// metered.
class LoanSet {
    LoanPool::Id id = 0;

  public:
    using iterator = LoanPool::Iterator;
    iterator begin() const {
        return id ? iterator(&loan_sets(), id) : iterator();
    }
    iterator end() const {
        return {};
    }
    size_t size() const {
        return id ? loan_sets().size(id) : 0;
    }
    bool empty() const {
        return id == 0;
    }
    // The interned set's id: equal sets, equal keys (the sp6e1 region table hash-conses by it).
    LoanPool::Id key() const {
        return id;
    }
    void clear() {
        id = 0;
    }
    void insert(const Reference& reference) {
        id = loan_sets().insert(id, reference.loan, reference);
    }
    void merge(const LoanSet& other) {
        id = loan_sets().unite(id, other.id);
    }
    bool operator==(const LoanSet&) const = default;
};
// The empty set, for `region_checks ? set.check() : no_loans()` (a reference, no copy).
inline const LoanSet& no_loans() {
    static const LoanSet empty;
    return empty;
}

// sp6e2 (history.md#borrow-sparse sp6 §1): the body's loan regions, owned by its checker and
// installed by BorrowChecker::run while the sparse engine runs it (thread-local like the pools).
// Null under the dense engine: every RefSet is then eager.
struct RegionOps {
    static void unite(LoanSet& mine, const LoanSet& theirs) {
        mine.merge(theirs);
    }
    static uint64_t key(const LoanSet& refs) {
        return refs.key();
    }
};
using RefRegions = borrow_sparse::Regions<LoanSet, RegionOps>;
inline RefRegions*& ref_regions() {
    thread_local RefRegions* table = nullptr;
    return table;
}
// sp6e3 (history.md#borrow-sparse sp6 §2): keyed joins. While `forward` joins a block's entry under
// the sparse engine it names the block (and whether it is a loop head); join_local names the slot
// (the symbol) and join_deferred a defer site's argument (a negative slot, numbered per body),
// so RefSet::join makes the (block, slot) phi instead of a pair union: a loop head's phi gains
// subs in place and its handle stays the same round to round.
struct JoinKey {
    uint32_t block = 0;
    bool head = false;
    std::optional<int> slot; // set only inside one local / argument join
    // sp6i (D422): at a loop head, the head whose phi a local slot joins into (shared phis);
    // unset = the block itself. A plain function + context (no std::function per slot join);
    // it gets this key, so the context never points back at it.
    uint32_t (*owner)(const void*, const JoinKey&, int) = nullptr;
    const void* owner_context = nullptr;
    std::map<std::pair<const Stmt*, size_t>, int> arguments;
    int argument_slot(const Stmt* site, size_t index) {
        auto [found, fresh] =
            arguments.try_emplace({site, index}, -1 - static_cast<int>(arguments.size()));
        return found->second;
    }
};
inline JoinKey*& join_key() {
    thread_local JoinKey* key = nullptr;
    return key;
}
// Names `key`'s slot for one join (nothing when no keyed join is running).
struct JoinSlot {
    JoinKey* key = join_key();
    explicit JoinSlot(int slot) {
        if (key) {
            key->slot = slot;
        }
    }
    JoinSlot(const JoinSlot&) = delete;
    JoinSlot& operator=(const JoinSlot&) = delete;
    ~JoinSlot() {
        if (key) {
            key->slot.reset();
        }
    }
};

// A value's references (sp6a, D160 region-dense). Every use goes through an accessor named after
// its sp6 tag (history.md#borrow-sparse Notes `### sp6a`), so the region engine can change each
// kind separately:
//   Copy / Join: copy, ==, empty, clear, join (handle operations).
//   Def: add + def() (places, reborrows, projections, field writes: materialized).
//   Check: check() (store, active, escape checks: materialized; phase-2 queries from sp6f).
//   Message: message() (certain / may wording: materialized; replay only from sp6f).
// sp6e2: under the sparse engine (a region table installed) a RefSet is a handle into it (null =
// empty): copy = handle copy, clear = null, join = the pair union memo, add = the base of the
// materialized set + the reference. Def / Check / Message materialize (phase-1 snapshot,
// charged; D408: a region under a phi is memoized per table version, hit = 1 unit). sp6e3: a
// block entry join is the keyed (block, slot) phi (`JoinKey`), so loop-head handles stay put
// and == is handle identity. Dense / default: eager (`loans_`),
// behaviour as before.
class RefSet {
    LoanSet loans_;                       // eager (no region table)
    RefRegions::Handle region_ = nullptr; // symbolic (region table installed)

    LoanSet loans() const {
        const RefRegions* table = ref_regions();
        return table ? table->materialize(region_) : loans_;
    }
    // The symbolic invariant empty() and == rely on: null = empty, a non-null region holds a
    // loan (base() makes none for an empty set; unions / phis only join non-null handles).
    // Checked off the meter under CROSSCHECK (an uncached walk per call).
    void verify() const {
        static const bool on =
            ReadCrosscheck();
        const RefRegions* table = ref_regions();
        if (on && region_ && table && !table->holds_loans(region_)) {
            throw std::logic_error("internal error: a non-null loan region holds no loans");
        }
    }

  public:
    bool empty() const {
        verify();
        return !region_ && loans_.empty();
    }
    void clear() {
        loans_.clear();
        region_ = nullptr;
    }
    void join(const RefSet& other);
    void add(const Reference& reference) {
        if (RefRegions* table = ref_regions()) {
            LoanSet loans = table->materialize(region_);
            loans.insert(reference);
            region_ = table->base(loans);
        } else {
            loans_.insert(reference);
        }
    }
    // sp6i (D422): an owner head's first run puts its anticipated (head, slot) phi here.
    void anticipate(uint32_t head, int slot) {
        if (RefRegions* table = ref_regions(); table && region_) {
            region_ = table->anticipate({head, slot}, region_);
        }
    }
    LoanSet def() const {
        return loans();
    }
    LoanSet check() const {
        return loans();
    }
    LoanSet message() const {
        return loans();
    }
    // D410: the same loans as an eager set (handle materialized), valid with or without a
    // region table installed; the oracle-first crosscheck compares and seeds with these.
    // sp6f H side (D414): the region handle (null when eager or empty), for memos keyed by it.
    RefRegions::Handle region() const {
        return region_;
    }
    RefSet frozen() const {
        RefSet result;
        const RefRegions* table = ref_regions();
        result.loans_ = table && region_ ? table->materialize(region_) : loans_;
        return result;
    }
    bool operator==(const RefSet& other) const {
        verify();
        other.verify();
        // Symbolic: handle identity only (I1; sp6e3 dropped D406's materialized compare). A phi
        // that grew in place compares equal to its old self: phase 2 finds the stale outs.
        return region_ == other.region_ && loans_ == other.loans_;
    }
};

inline void note_holder(const RefSet& refs, int key, NoteSite site) {
    if (site == skipped_note_site()) {
        return;
    }
    if (const RefRegions* table = ref_regions()) {
        table->note_holder(refs.region(), key);
    }
}

struct Loan {
    Path path;
    bool mut;
    Span span;
    bool handle_read = false;
    // CX-688: a shared loan on a raw pointer's place taken by `&*p` / `&mut *p` (D662). It
    // stands for the untracked pointee: a deref through it reaches the pointee place below it
    // (referent_path), exclusive for `&mut *p` (`anchor_mut`; `let s = &mut *p; f(s)`).
    bool anchor = false, anchor_mut = false;
    // A returned &R anchors every shared borrow its referent carries.
    bool shared_record = false;
};
// The place a dereference through `loan` (id `id`) reaches, and whether it may be taken
// exclusively: the loan's own place, or for a raw-pointer anchor its pointee (CX-688).
inline Path referent_path(const Loan& loan, int id) {
    Path path = loan.path;
    if (loan.anchor) {
        path.fields.push_back(pointee_origin + static_cast<size_t>(id));
    }
    return path;
}
inline bool referent_mut(const Loan& loan) {
    return loan.anchor ? loan.anchor_mut : loan.mut;
}
struct Access {
    Path path;
    IdSet permits;
    bool mut = true, certain = true;
    int ignore_local = -1;
    std::optional<size_t> held_limit = {};
    bool handle_read = false;
    // sp6g2: the loans of the references this place was reached through (`permits` = the union
    // of their permits), the direct parents of a loan taken here (the C side's child edges).
    IdSet parents = {};
};

} // namespace crux::borrow_internal

#endif  // AGNI_SRC_BORROW_LOAN_SET_H_
