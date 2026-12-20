#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Places.hpp"
#include "borrow/Sparse.hpp"
#include "borrow/View.hpp"
#include "borrow/Work.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{
struct Stmt;
}

namespace Agni::BorrowInternal
{

// These small analysis sets move without allocating, including with MSVC's
// debug STL.
template <class T>
class Facts
{
    std::vector<T> m_Values;

public:
    Facts() = default;
    Facts(std::initializer_list<T> items)
    {
        Insert(items.begin(), items.end());
    }
    void Insert(const T& value)
    {
        const auto k_At = std::lower_bound(m_Values.begin(), m_Values.end(), value);
        if (k_At == m_Values.end() || *k_At != value)
        {
            m_Values.insert(k_At, value);
        }
    }
    template <class Iterator>
    void Insert(Iterator first, const Iterator& last)
    {
        for (; first != last; ++first)
        {
            Insert(*first);
        }
    }
    [[nodiscard]]
    auto Contains(const T& value) const -> bool
    {
        return std::binary_search(m_Values.begin(), m_Values.end(), value);
    }
    [[nodiscard]]
    // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range customization point.
    auto begin() const
    {
        return m_Values.begin();
    }
    [[nodiscard]]
    // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range customization point.
    auto end() const
    {
        return m_Values.end();
    }
    [[nodiscard]]
    // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range customization point.
    auto rbegin() const
    {
        return m_Values.rbegin();
    }
    [[nodiscard]]
    auto Empty() const -> bool
    {
        return m_Values.empty();
    }
    [[nodiscard]]
    auto Size() const -> size_t
    {
        return m_Values.size();
    }
    void Clear()
    {
        m_Values.clear();
    }
    template <class Predicate>
    void EraseIf(Predicate predicate)
    {
        std::erase_if(m_Values, predicate);
    }
    // Union in one linear pass (insert() per element is a vector insertion each).
    void Merge(const Facts& other)
    {
        std::vector<T> joined;
        joined.reserve(m_Values.size() + other.m_Values.size());
        std::set_union(m_Values.begin(), m_Values.end(), other.m_Values.begin(), other.m_Values.end(),
                       std::back_inserter(joined));
        m_Values = std::move(joined);
    }
    auto operator==(const Facts&) const -> bool = default;
    auto operator<(const Facts& other) const -> bool
    {
        return m_Values < other.m_Values;
    }
};

inline auto Within(const Projection& path, const Projection& prefix) -> bool
{
    return path.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
}

void Replace(Facts<Projection>& paths, const Projection& prefix, const Facts<Projection>& replacement);

struct Value
{
    RefSet m_References;
    Facts<int> m_Absences;
    Facts<int> m_Moves;
    Facts<Projection> m_Results;
    std::vector<std::pair<Projection, Facts<size_t>>> m_Tags;
    bool m_Terminal = true;
    auto operator==(const Value&) const -> bool = default;
    [[nodiscard]]
    auto Present() const -> bool
    {
        return m_Terminal || (!m_Absences.Empty() && *m_Absences.rbegin() > 0);
    }
};

inline auto TagsAt(const Value& value, const Projection& prefix) -> const Facts<size_t>*
{
    for (const auto& [k_Path, k_Tags] : value.m_Tags)
    {
        if (k_Path == prefix)
        {
            return &k_Tags;
        }
    }
    return nullptr;
}
inline auto MayTag(const Value& value, const Projection& prefix, size_t tag) -> bool
{
    auto tags = TagsAt(value, prefix);
    return !tags || tags->Contains(tag);
}
void SetTags(Value& value, const Projection& prefix, Facts<size_t> tags);
void RefreshPresence(Value& value, const Type& type);
auto CertainReference(const Value& value, const Reference& reference) -> bool;

auto BasicValue(const Type& type) -> Value;

// Words in a set of result positions (projection paths): what building them
// writes.
inline auto Words(const Facts<Projection>& paths) -> uint64_t
{
    uint64_t total = 0;
    for (const auto& path : paths)
    {
        total += 1 + path.size();
    }
    return total;
}

// Facts a value carries: what copying, joining or comparing it walks.
// The references are one interned set (one word); joining them is metered by
// the pool (D172).
inline auto FactCount(const Value& value) -> uint64_t
{
    uint64_t total = 2 + value.m_Absences.Size() + value.m_Moves.Size() + value.m_Results.Size();
    for (const auto& [k_Path, k_Tags] : value.m_Tags)
    {
        total += 1 + k_Path.size() + k_Tags.Size();
    }
    return total;
}

auto Unite(Value a, const Value& b) -> Value;

// D110: a field moved out of a local (a pure field path below it), on every
// incoming path
// (`certain`) or on some only. `span` is one move site, for the diagnostic
// note.
struct MovedField
{
    Projection m_Path;
    bool m_Certain = true;
    Span m_Span;
    auto operator==(const MovedField& other) const -> bool
    {
        return m_Path == other.m_Path && m_Certain == other.m_Certain && m_Span.m_Start == other.m_Span.m_Start &&
               m_Span.m_End == other.m_Span.m_End;
    }
};
inline auto PrefixOf(const Projection& prefix, const Projection& path) -> bool
{
    return prefix.size() <= path.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
}

// R3d.5 (D260): a `move` of a whole local reaching here, for the E0201 / E0203
// "moved here" note. Display only: never part of state equality, so fixpoints
// compare exactly as before.
struct MoveSite
{
    Span m_Span;
    bool m_InferredCapture = false;
    auto operator==(const MoveSite&) const -> bool
    {
        return true;
    }
};
struct Local
{
    enum class Status : uint8_t
    {
        Ready,
        Moved,
        MaybeMoved
    } m_Status = Status::Ready;
    Type m_Type;
    Value m_Value;
    int m_Scope = 0;
    // A fallible Task local can still receive an output through an executor's
    // registered pointer. Nonnegative values identify that executor's local.
    static constexpr int k_UnknownExecutor = -2, k_Idle = -1;
    int m_TaskExecutor = k_UnknownExecutor;
    Facts<Projection> m_PendingResults;
    // Sorted by path. One path never nests another (moving x.a requires all of
    // x.a) except after a join, where x.a from one side and x.a.b from the other
    // are both kept.
    std::vector<MovedField> m_MovedFields;
    MoveSite m_MoveSite = {};
    auto operator==(const Local&) const -> bool = default;
};
inline auto FactCount(const Local& local) -> uint64_t
{
    return 1 + FactCount(local.m_Value) + local.m_PendingResults.Size() + local.m_MovedFields.size();
}
// Lower bound of `path` in a sorted moved-field list: `path` itself when it is
// moved, else the first moved path under it (all of them are contiguous from
// here), else a later entry or end.
inline auto MovedAt(const std::vector<MovedField>& moved, const Projection& path)
    -> std::vector<MovedField>::const_iterator
{
    return std::lower_bound(moved.begin(), moved.end(), path,
                            [](const MovedField& field, const Projection& key)
                            {
                                return field.m_Path < key;
                            });
}
inline auto MovedAt(std::vector<MovedField>& moved, const Projection& path) -> std::vector<MovedField>::iterator
{
    return std::lower_bound(moved.begin(), moved.end(), path,
                            [](const MovedField& field, const Projection& key)
                            {
                                return field.m_Path < key;
                            });
}
// Join of two locals' moved fields: a path moved on one side only becomes
// "maybe moved". Entries of the two sides may nest (x.a on one, x.a.b on the
// other): both are kept, each checked. When both sides moved the same paths (a
// branch that moved nothing new) only the flags change, in place: no copy of
// every path.
void Unite(std::vector<MovedField>& a, const std::vector<MovedField>& b);

// Persistent map symbol -> Local (D105): a 16-way trie whose nodes and leaves
// are shared between states. Copying a State is O(1); a write copies only the
// path to its leaf (when shared); joins and comparisons skip every subtree both
// sides share, so their work follows what differs.
class Locals
{
    struct Node
    {
        std::array<std::shared_ptr<Node>, 16> m_Child;
        std::shared_ptr<Local> m_Leaf; // height 0 only
    };
    std::shared_ptr<Node> m_Root;
    int m_Height = 1; // keys < 16^height

    static auto Own(std::shared_ptr<Node>& node) -> Node&
    {
        if (!node)
        {
            node = std::make_shared<Node>();
        }
        else if (node.use_count() > 1)
        {
            node = std::make_shared<Node>(*node);
        }
        return *node;
    }
    static auto Digit(int key, int level) -> size_t
    {
        return (static_cast<uint32_t>(key) >> static_cast<unsigned>(4 * level)) & 15U;
    }
    void Grow(int to)
    {
        for (; m_Height < to; ++m_Height)
        {
            if (m_Root)
            {
                auto parent = std::make_shared<Node>();
                parent->m_Child[0] = std::move(m_Root);
                m_Root = std::move(parent);
            }
        }
    }
    static auto HeightFor(int key) -> int
    {
        int needed = 1;
        while (needed < 8 &&
               (static_cast<uint64_t>(static_cast<uint32_t>(key)) >> static_cast<unsigned>(4 * needed)) != 0)
        {
            ++needed;
        }
        return needed;
    }
    [[nodiscard]]
    auto LeafNode(int key) const -> const Node*
    {
        if (key < 0 || HeightFor(key) > m_Height)
        {
            return nullptr;
        }
        const Node* node = m_Root.get();
        for (int level = m_Height - 1; node && level >= 0; --level)
        {
            node = node->m_Child[Digit(key, level)].get();
        }
        return node;
    }
    template <class F>
    static void Visit(const Node* node, int level, uint32_t key, F& f)
    {
        if (!node)
        {
            return;
        }
        if (level < 0)
        {
            f(static_cast<int>(key), *node->m_Leaf);
            return;
        }
        for (uint32_t d = 0; d < 16; ++d)
        {
            Visit(node->m_Child[d].get(), level - 1, key | (d << static_cast<unsigned>(4 * level)), f);
        }
    }
    static auto Erase(std::shared_ptr<Node>& node, int key, int level) -> bool
    {
        if (level < 0)
        {
            node.reset();
            return true;
        }
        auto& child = Own(node).m_Child[Digit(key, level)];
        if (!Erase(child, key, level - 1))
        {
            return false;
        }
        for (const auto& c : node->m_Child)
        {
            if (c)
            {
                return false;
            }
        }
        node.reset();
        return true;
    }
    template <class Join>
    static void Merge(std::shared_ptr<Node>& a, const std::shared_ptr<Node>& b, int level, uint32_t key, Join& join)
    {
        if (a == b || !b)
        {
            return;
        }
        if (!a)
        {
            Charge(1);
            a = b;
            return;
        }
        if (level < 0)
        {
            if (a->m_Leaf != b->m_Leaf)
            {
                if (CurrentRefRegions() && *a->m_Leaf == *b->m_Leaf)
                {
                    // sp6i (D423): an equal leaf keeps its node, so loop states keep
                    // sharing it (the identity merge skips); charged as equal() charges a
                    // leaf.
                    Charge(FactCount(*b->m_Leaf));
                    return;
                }
                auto& node = Own(a);
                if (node.m_Leaf.use_count() > 1)
                {
                    node.m_Leaf = std::make_shared<Local>(*node.m_Leaf);
                }
                join(static_cast<int>(key), *node.m_Leaf, *b->m_Leaf);
            }
            return;
        }
        auto& node = Own(a);
        for (uint32_t d = 0; d < 16; ++d)
        {
            Merge(node.m_Child[d], b->m_Child[d], level - 1, key | (d << static_cast<unsigned>(4 * level)), join);
        }
    }
    static auto Equal(const Node* a, const Node* b, int level) -> bool
    {
        if (a == b)
        {
            return true;
        }
        if (!a || !b)
        {
            return false;
        }
        if (level < 0)
        {
            if (a->m_Leaf == b->m_Leaf)
            {
                return true;
            }
            Charge(FactCount(*b->m_Leaf));
            return *a->m_Leaf == *b->m_Leaf;
        }
        for (size_t d = 0; d < 16; ++d)
        {
            if (!Equal(a->m_Child[d].get(), b->m_Child[d].get(), level - 1))
            {
                return false;
            }
        }
        return true;
    }

public:
    [[nodiscard]]
    auto Find(int key) const -> const Local*
    {
        const Node* node = LeafNode(key);
        return node ? node->m_Leaf.get() : nullptr;
    }
    [[nodiscard]]
    auto Contains(int key) const -> bool
    {
        return Find(key) != nullptr;
    }
    // Read access: no copy.
    [[nodiscard]]
    auto At(int key) const -> const Local&
    {
        const Local* local = Find(key);
        if (!local)
        {
            FatalBorrowError("internal error: missing local in borrow checking");
        }
        return *local;
    }
    // Mutable access: copies the shared path and leaf first.
    auto At(int key) -> Local&
    {
        if (!Contains(key))
        {
            FatalBorrowError("internal error: missing local in borrow checking");
        }
        std::shared_ptr<Node>* node = &m_Root;
        for (int level = m_Height - 1; level >= 0; --level)
        {
            node = &Own(*node).m_Child[Digit(key, level)];
        }
        auto& leaf = Own(*node).m_Leaf;
        if (leaf.use_count() > 1)
        {
            leaf = std::make_shared<Local>(*leaf);
        }
        return *leaf;
    }
    void Set(int key, Local local)
    {
        if (key < 0)
        {
            FatalBorrowError("internal error: negative local symbol in borrow checking");
        }
        Grow(HeightFor(key));
        std::shared_ptr<Node>* node = &m_Root;
        for (int level = m_Height - 1; level >= 0; --level)
        {
            node = &Own(*node).m_Child[Digit(key, level)];
        }
        Own(*node).m_Leaf = std::make_shared<Local>(std::move(local));
    }
    void Erase(int key)
    {
        if (Contains(key))
        {
            Erase(m_Root, key, m_Height - 1);
        }
    }
    // Calls f(symbol, local) in symbol order.
    template <class F>
    void ForEach(F f) const
    {
        Visit(m_Root.get(), m_Height - 1, 0, f);
    }
    // Joins b into this map: shared subtrees are skipped, subtrees only b has are
    // shared in (one unit each), and join(symbol, mine, theirs) runs on each pair
    // of distinct leaves (sp6d3: the symbol lets the sparse engine mask a side's
    // stale references, D186).
    template <class Join>
    void Merge(const Locals& b, Join join)
    {
        Locals other = b;
        const int k_To = std::max(m_Height, other.m_Height);
        Grow(k_To);
        other.Grow(k_To);
        Merge(m_Root, other.m_Root, m_Height - 1, 0, join);
    }
    auto operator==(const Locals& b) const -> bool
    {
        if (m_Root == b.m_Root && m_Height == b.m_Height)
        {
            return true;
        }
        Locals mine = *this;
        Locals other = b;
        const int k_To = std::max(m_Height, other.m_Height);
        mine.Grow(k_To);
        other.Grow(k_To);
        return Equal(mine.m_Root.get(), other.m_Root.get(), k_To - 1);
    }
};

// A statement temporary's loans: one reference, or (D165, sparse engine) one
// retained value whose references (its RefSet handle) are all held; such a
// reference is certain iff `certain` and certain_reference(value, it), computed
// where the live loans are read.
struct Held
{
    Reference m_Reference;
    bool m_Certain = false;
    std::optional<Value> m_Value = {};
    auto operator==(const Held&) const -> bool = default;
};
struct Deferred
{
    const Stmt* m_Site;
    int m_Scope;
    std::vector<Value> m_Arguments;
    bool m_Certain = true;
    auto operator==(const Deferred&) const -> bool = default;
};
inline auto FactCount(const Deferred& action) -> uint64_t
{
    uint64_t total = 1;
    for (const auto& argument : action.m_Arguments)
    {
        total += FactCount(argument);
    }
    return total;
}
// The dense flow state behind the rule code's view (borrow/view.h, sp4 D156).
struct StateTraits
{
    using Locals = BorrowInternal::Locals;
    using Local = BorrowInternal::Local;
    using Ids = IdSet;
    using Held = BorrowInternal::Held;
    using Deferred = BorrowInternal::Deferred;
    static void Charge(uint64_t units)
    {
        BorrowInternal::Charge(units);
    }
    static auto Facts(const Deferred& action) -> uint64_t
    {
        return BorrowInternal::FactCount(action);
    }
    static void JoinDeferred(std::vector<Deferred>& a, const std::vector<Deferred>& b)
    {
        // Sites are unique within one state: match them through an index, linear in
        // the list.
        std::unordered_map<const Stmt*, size_t> inA;
        std::unordered_map<const Stmt*, size_t> inB;
        for (size_t i = 0; i < a.size(); ++i)
        {
            inA.emplace(a[i].m_Site, i);
        }
        for (size_t i = 0; i < b.size(); ++i)
        {
            inB.emplace(b[i].m_Site, i);
        }
        for (auto& action : a)
        {
            if (!inB.contains(action.m_Site))
            {
                action.m_Certain = false;
            }
        }
        for (const auto& action : b)
        {
            const auto k_Found = inA.find(action.m_Site);
            if (k_Found == inA.end())
            {
                auto conditional = action;
                conditional.m_Certain = false;
                a.push_back(std::move(conditional));
            }
            else
            {
                auto& target = a[k_Found->second];
                target.m_Certain = target.m_Certain && action.m_Certain;
                for (size_t i = 0; i < action.m_Arguments.size(); ++i)
                {
                    JoinKey* key = CurrentJoinKey();
                    const JoinSlot k_Slot(key ? key->ArgumentSlot(action.m_Site, i) : 0);
                    target.m_Arguments[i] = Unite(std::move(target.m_Arguments[i]), action.m_Arguments[i]);
                    NoteHolder(target.m_Arguments[i].m_References, RefRegions::k_Deferred,
                               Agni::Borrow::NoteSite::JoinDeferred);
                }
            }
        }
    }
    static void Wrote(int id)
    {
        BorrowSparse::Wrote(id);
    }
    // D186: stale references are masked only under the sparse engine.
    static auto Masked() -> bool
    {
        return StaleMasked();
    }
    static auto HasRefs(const Local& local) -> bool
    {
        return !local.m_Value.m_References.Empty();
    }
    static void DropRefs(Local& local)
    {
        local.m_Value.m_References.Clear();
    }
    static void Revived()
    {
        ++ReviveCount();
    }
    static void JoinLocal(int id, Local& mine, const Local& theirs)
    {
        const JoinSlot k_Slot(id);
        JoinLocal(mine, theirs);
        NoteHolder(mine.m_Value.m_References, id,
                   Agni::Borrow::NoteSite::JoinLocal); // the joined handle (keyed phi / union)
    }
    static void JoinLocal(Local& mine, const Local& theirs)
    {
        if (mine.m_TaskExecutor != theirs.m_TaskExecutor)
        {
            mine.m_TaskExecutor = Local::k_UnknownExecutor;
        }
        if (mine.m_Status != theirs.m_Status)
        {
            mine.m_Status = Local::Status::MaybeMoved;
        }
        if (mine.m_MoveSite.m_Span.m_End == 0)
        { // R3d.5: keep a move site from either side
            mine.m_MoveSite = theirs.m_MoveSite;
        }
        mine.m_Value = Unite(std::move(mine.m_Value), theirs.m_Value);
        mine.m_PendingResults.Insert(theirs.m_PendingResults.begin(), theirs.m_PendingResults.end());
        if (!mine.m_MovedFields.empty() || !theirs.m_MovedFields.empty())
        {
            Charge(mine.m_MovedFields.size() + theirs.m_MovedFields.size());
            Unite(mine.m_MovedFields, theirs.m_MovedFields);
        }
    }
};
using State = BorrowView::Dense<StateTraits>;
auto Unite(State a, const State& b) -> State;

} // namespace Agni::BorrowInternal
