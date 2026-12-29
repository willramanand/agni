#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "borrow/options/BorrowOptions.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/Places.hpp"
#include "borrow/Sparse.hpp"
#include "borrow/Work.hpp"
#include "source/Span.hpp"

namespace Agni
{
struct Stmt;
}

namespace Agni::BorrowInternal
{

// Interned sets (history.md#borrow-sparse sp2, D172): the body's pools,
// installed by BorrowChecker::run for the analysis of one body (thread-local:
// bodies may be checked on several threads).
inline auto IdPool() -> BorrowPlace::IdPool*&
{
    thread_local BorrowPlace::IdPool* pool = nullptr;
    return pool;
}
inline auto Ids() -> BorrowPlace::IdPool&
{
    if (!IdPool())
    {
        FatalBorrowError("internal error: interned id set used outside a borrow-check run");
    }
    return *IdPool();
}

// A hash-consed set of ints (loan ids, local symbols): copy and == are O(1),
// unions memoized.
class IdSet
{
    BorrowPlace::IdPool::Id m_Id = 0;

public:
    class Iterator
    {
        BorrowPlace::IdPool::Iterator m_At;

    public:
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using value_type = int;
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using difference_type = std::ptrdiff_t;
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using reference = int;
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using pointer = void;
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using iterator_category = std::forward_iterator_tag;
        Iterator() = default;
        explicit Iterator(BorrowPlace::IdPool::Iterator at) : m_At(std::move(at))
        {
        }
        auto operator*() const -> int
        {
            return m_At.Key();
        }
        auto operator++() -> Iterator&
        {
            ++m_At;
            return *this;
        }
        auto operator==(const Iterator&) const -> bool = default;
    };
    IdSet() = default;
    IdSet(std::initializer_list<int> items)
    {
        for (const int k_Item : items)
        {
            Insert(k_Item);
        }
    }
    [[nodiscard]]
    // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range customization point.
    auto begin() const -> Iterator
    {
        return m_Id ? Iterator(BorrowPlace::IdPool::Iterator(&Ids(), m_Id)) : Iterator();
    }
    [[nodiscard]]
    // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range customization point.
    auto end() const -> Iterator
    {
        return {};
    }
    void Insert(int value)
    {
        m_Id = Ids().Insert(m_Id, value, {});
    }
    [[nodiscard]]
    auto Contains(int value) const -> bool
    {
        return m_Id != 0 && Ids().Contains(m_Id, value);
    }
    [[nodiscard]]
    auto Size() const -> size_t
    {
        return m_Id ? Ids().Size(m_Id) : 0;
    }
    [[nodiscard]]
    auto Empty() const -> bool
    {
        return m_Id == 0;
    }
    void Clear()
    {
        m_Id = 0;
    }
    void Merge(const IdSet& other)
    {
        m_Id = Ids().Unite(m_Id, other.m_Id);
    }
    [[nodiscard]]
    auto Minus(const IdSet& other) const -> IdSet
    {
        IdSet result;
        result.m_Id = m_Id ? Ids().Minus(m_Id, other.m_Id) : 0;
        return result;
    }
    [[nodiscard]]
    auto Raw() const -> BorrowPlace::IdPool::Id
    {
        return m_Id;
    }
    auto operator==(const IdSet&) const -> bool = default;
    // Lexicographic over the ascending elements: the order of the sorted vector
    // it replaced.
    auto operator<(const IdSet& other) const -> bool
    {
        if (m_Id == other.m_Id)
        {
            return false;
        }
        return std::lexicographical_compare(begin(), end(), other.begin(), other.end());
    }
};

struct Reference
{
    int m_Loan = 0;
    IdSet m_Permits;
    // Position of the pointer inside the carried value, independent of its
    // referent path.
    Projection m_At = {};
    auto operator==(const Reference&) const -> bool = default;
    auto operator<(const Reference& other) const -> bool
    {
        if (m_Loan != other.m_Loan)
        {
            return m_Loan < other.m_Loan;
        }
        return m_At != other.m_At ? m_At < other.m_At : m_Permits < other.m_Permits;
    }
};

struct ReferenceTraits
{
    static auto Hash(const Reference& reference) -> size_t
    {
        size_t hash = BorrowPlace::Mix(static_cast<size_t>(reference.m_Loan), reference.m_Permits.Raw());
        for (const size_t k_Field : reference.m_At)
        {
            hash = BorrowPlace::Mix(hash, k_Field);
        }
        return hash;
    }
    static auto Words(const Reference& reference) -> uint64_t
    {
        return reference.m_At.size();
    }
};
using LoanPool = BorrowPlace::SetPool<Reference, ReferenceTraits>;
inline auto CurrentLoanPool() -> LoanPool*&
{
    thread_local LoanPool* pool = nullptr;
    return pool;
}
inline auto LoanSets() -> LoanPool&
{
    if (!CurrentLoanPool())
    {
        FatalBorrowError("internal error: interned loan set used outside a borrow-check run");
    }
    return *CurrentLoanPool();
}

// The references a value carries (D172 `LoanSet`): hash-consed, keyed by loan,
// iterated in (loan, at, permits) order like the sorted vector it replaced.
// Copy / == O(1), union memoized and metered.
class LoanSet
{
    LoanPool::Id m_Id = 0;

public:
    using Iterator = LoanPool::Iterator;
    [[nodiscard]]
    // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range customization point.
    auto begin() const -> Iterator
    {
        return m_Id ? Iterator(&LoanSets(), m_Id) : Iterator();
    }
    [[nodiscard]]
    // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range customization point.
    auto end() const -> Iterator
    {
        return {};
    }
    [[nodiscard]]
    auto Size() const -> size_t
    {
        return m_Id ? LoanSets().Size(m_Id) : 0;
    }
    [[nodiscard]]
    auto Empty() const -> bool
    {
        return m_Id == 0;
    }
    // The interned set's id: equal sets, equal keys (the sp6e1 region table
    // hash-conses by it).
    [[nodiscard]]
    auto Key() const -> LoanPool::Id
    {
        return m_Id;
    }
    void Clear()
    {
        m_Id = 0;
    }
    void Insert(const Reference& reference)
    {
        m_Id = LoanSets().Insert(m_Id, reference.m_Loan, reference);
    }
    void Merge(const LoanSet& other)
    {
        m_Id = LoanSets().Unite(m_Id, other.m_Id);
    }
    auto operator==(const LoanSet&) const -> bool = default;
};
// The empty set, for `region_checks ? set.check() : no_loans()` (a reference,
// no copy).
inline auto NoLoans() -> const LoanSet&
{
    static const LoanSet k_Empty;
    return k_Empty;
}

// sp6e2 (history.md#borrow-sparse sp6 §1): the body's loan regions, owned by
// its checker and installed by BorrowChecker::run while the sparse engine runs
// it (thread-local like the pools). Null under the dense engine: every RefSet
// is then eager.
struct RegionOps
{
    static void Unite(LoanSet& mine, const LoanSet& theirs)
    {
        mine.Merge(theirs);
    }
    static auto Key(const LoanSet& refs) -> uint64_t
    {
        return refs.Key();
    }
};
using RefRegions = BorrowSparse::Regions<LoanSet, RegionOps>;
struct RegionContext
{
    RefRegions* m_Table = nullptr;
    bool m_Crosscheck = false;
    Agni::Borrow::NoteSite m_SkippedSite = Agni::Borrow::NoteSite::None;
};

inline auto CurrentRegions() -> RegionContext&
{
    thread_local RegionContext context;
    return context;
}

inline auto CurrentRefRegions() -> RefRegions*&
{
    return CurrentRegions().m_Table;
}
// sp6e3 (history.md#borrow-sparse sp6 §2): keyed joins. While `forward` joins a
// block's entry under the sparse engine it names the block (and whether it is a
// loop head); join_local names the slot (the symbol) and join_deferred a defer
// site's argument (a negative slot, numbered per body), so RefSet::join makes
// the (block, slot) phi instead of a pair union: a loop head's phi gains subs
// in place and its handle stays the same round to round.
struct JoinKey
{
    uint32_t m_Block = 0;
    bool m_Head = false;
    std::optional<int> m_Slot; // set only inside one local / argument join
    // sp6i (D422): at a loop head, the head whose phi a local slot joins into
    // (shared phis); unset = the block itself. A plain function + context (no
    // std::function per slot join); it gets this key, so the context never points
    // back at it.
    uint32_t (*m_Owner)(const void*, const JoinKey&, int) = nullptr;
    const void* m_OwnerContext = nullptr;
    std::map<std::pair<const Stmt*, size_t>, int> m_Arguments;
    auto ArgumentSlot(const Stmt* site, size_t index) -> int
    {
        auto [found, fresh] = m_Arguments.try_emplace({site, index}, -1 - static_cast<int>(m_Arguments.size()));
        return found->second;
    }
};
inline auto CurrentJoinKey() -> JoinKey*&
{
    thread_local JoinKey* key = nullptr;
    return key;
}
// Names `key`'s slot for one join (nothing when no keyed join is running).
struct JoinSlot
{
    JoinKey* m_Key = CurrentJoinKey();
    explicit JoinSlot(int slot)
    {
        if (m_Key)
        {
            m_Key->m_Slot = slot;
        }
    }
    JoinSlot(const JoinSlot&) = delete;
    auto operator=(const JoinSlot&) -> JoinSlot& = delete;
    ~JoinSlot()
    {
        if (m_Key)
        {
            m_Key->m_Slot.reset();
        }
    }
};

// A value's references (sp6a, D160 region-dense). Every use goes through an
// accessor named after its sp6 tag (history.md#borrow-sparse Notes `### sp6a`),
// so the region engine can change each kind separately:
//   Copy / Join: copy, ==, empty, clear, join (handle operations).
//   Def: add + def() (places, reborrows, projections, field writes:
//   materialized). Check: check() (store, active, escape checks: materialized;
//   phase-2 queries from sp6f). Message: message() (certain / may wording:
//   materialized; replay only from sp6f).
// sp6e2: under the sparse engine (a region table installed) a RefSet is a
// handle into it (null = empty): copy = handle copy, clear = null, join = the
// pair union memo, add = the base of the materialized set + the reference. Def
// / Check / Message materialize (phase-1 snapshot, charged; D408: a region
// under a phi is memoized per table version, hit = 1 unit). sp6e3: a block
// entry join is the keyed (block, slot) phi (`JoinKey`), so loop-head handles
// stay put and == is handle identity. Dense / default: eager (`loans_`),
// behaviour as before.
class RefSet
{
    LoanSet m_Loans;                       // eager (no region table)
    RefRegions::Handle m_Region = nullptr; // symbolic (region table installed)

    [[nodiscard]]
    auto Loans() const -> LoanSet
    {
        const RefRegions* table = CurrentRefRegions();
        return table ? table->Materialize(m_Region) : m_Loans;
    }
    // The symbolic invariant empty() and == rely on: null = empty, a non-null
    // region holds a loan (base() makes none for an empty set; unions / phis only
    // join non-null handles). Checked off the meter under CROSSCHECK (an uncached
    // walk per call).
    void Verify() const
    {
        const bool k_On = CurrentRegions().m_Crosscheck;
        const RefRegions* table = CurrentRefRegions();
        if (k_On && m_Region && table && !table->HoldsLoans(m_Region))
        {
            FatalBorrowError("internal error: a non-null loan region holds no loans");
        }
    }

public:
    [[nodiscard]]
    auto Empty() const -> bool
    {
        Verify();
        return !m_Region && m_Loans.Empty();
    }
    void Clear()
    {
        m_Loans.Clear();
        m_Region = nullptr;
    }
    void Join(const RefSet& other);
    void Add(const Reference& reference)
    {
        if (RefRegions* table = CurrentRefRegions())
        {
            LoanSet loans = table->Materialize(m_Region);
            loans.Insert(reference);
            m_Region = table->Base(loans);
        }
        else
        {
            m_Loans.Insert(reference);
        }
    }
    // sp6i (D422): an owner head's first run puts its anticipated (head, slot)
    // phi here.
    void Anticipate(uint32_t head, int slot)
    {
        if (RefRegions* table = CurrentRefRegions(); table && m_Region)
        {
            m_Region = table->Anticipate({head, slot}, m_Region);
        }
    }
    [[nodiscard]]
    auto Def() const -> LoanSet
    {
        return Loans();
    }
    [[nodiscard]]
    auto Check() const -> LoanSet
    {
        return Loans();
    }
    [[nodiscard]]
    auto Message() const -> LoanSet
    {
        return Loans();
    }
    // D410: the same loans as an eager set (handle materialized), valid with or
    // without a region table installed; the oracle-first crosscheck compares and
    // seeds with these. sp6f H side (D414): the region handle (null when eager or
    // empty), for memos keyed by it.
    [[nodiscard]]
    auto Region() const -> RefRegions::Handle
    {
        return m_Region;
    }
    [[nodiscard]]
    auto Frozen() const -> RefSet
    {
        RefSet result;
        const RefRegions* table = CurrentRefRegions();
        result.m_Loans = table && m_Region ? table->Materialize(m_Region) : m_Loans;
        return result;
    }
    auto operator==(const RefSet& other) const -> bool
    {
        Verify();
        other.Verify();
        // Symbolic: handle identity only (I1; sp6e3 dropped D406's materialized
        // compare). A phi that grew in place compares equal to its old self: phase
        // 2 finds the stale outs.
        return m_Region == other.m_Region && m_Loans == other.m_Loans;
    }
};

inline void NoteHolder(const RefSet& refs, int key, Agni::Borrow::NoteSite site)
{
    if (site == CurrentRegions().m_SkippedSite)
    {
        return;
    }
    if (const RefRegions* table = CurrentRefRegions())
    {
        table->NoteHolder(refs.Region(), key);
    }
}

struct Loan
{
    Path m_Path;
    bool m_Mut = false;
    Span m_Span;
    bool m_HandleRead = false;
    // CX-688: a shared loan on a raw pointer's place taken by `&*p` / `&mut *p`
    // (D662). It stands for the untracked pointee: a deref through it reaches the
    // pointee place below it (referent_path), exclusive for `&mut *p`
    // (`anchor_mut`; `let s = &mut *p; f(s)`).
    bool m_Anchor = false, m_AnchorMut = false;
    // A returned &R anchors every shared borrow its referent carries.
    bool m_SharedRecord = false;
};
// The place a dereference through `loan` (id `id`) reaches, and whether it may
// be taken exclusively: the loan's own place, or for a raw-pointer anchor its
// pointee (CX-688).
inline auto ReferentPath(const Loan& loan, int id) -> Path
{
    Path path = loan.m_Path;
    if (loan.m_Anchor)
    {
        path.m_Fields.push_back(k_PointeeOrigin + static_cast<size_t>(id));
    }
    return path;
}
inline auto ReferentMut(const Loan& loan) -> bool
{
    return loan.m_Anchor ? loan.m_AnchorMut : loan.m_Mut;
}
struct Access
{
    Path m_Path;
    IdSet m_Permits;
    bool m_Mut = true, m_Certain = true;
    int m_IgnoreLocal = -1;
    std::optional<size_t> m_HeldLimit = {};
    bool m_HandleRead = false;
    // sp6g2: the loans of the references this place was reached through
    // (`permits` = the union of their permits), the direct parents of a loan
    // taken here (the C side's child edges).
    IdSet m_Parents = {};
};

} // namespace Agni::BorrowInternal
