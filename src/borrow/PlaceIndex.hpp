#pragma once

// Interned borrow-analysis facts (history.md#borrow-sparse sp2, D172):
// hash-consed sets of loans / permits and the per-body place index. Every table
// here belongs to one body's analysis (BorrowChecker owns it, so it is freed
// with the body) and grows only through metered operations: each node built,
// each memo probe and each place-trie step charges the work meter, so a table's
// size is bounded by the body's units (budget O(source), D107).

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Undo.hpp"
#include "borrow/Work.hpp"

namespace Agni::BorrowPlace
{

using Charge = void (*)(uint64_t);

inline auto Mix(size_t seed, size_t value) -> size_t
{
    return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6u) + (seed >> 2u));
}

// Placeholder item of a plain key set: one per key.
struct NoItem
{
    auto operator==(const NoItem&) const -> bool = default;
    auto operator<(const NoItem&) const -> bool
    {
        return false;
    }
};
struct NoItemTraits
{
    static auto Hash(const NoItem&) -> size_t
    {
        return 0;
    }
    static auto Words(const NoItem&) -> uint64_t
    {
        return 0;
    }
};

// Hash-consed big-endian Patricia trees over non-negative int keys (Okasaki &
// Gill 1998). A key carries a sorted bucket of items (one NoItem for a plain
// set), so in-order traversal yields (key, item) ascending: the order of a
// sorted vector of the same elements. Equal sets are the same node id
// (canonical shape + hash-consing), so copy and == are O(1); union and
// difference memoize per node pair, so re-joining states that share structure
// costs what differs. Id 0 is the empty set.
template <class Item, class Traits>
class SetPool
{
public:
    using Id = uint32_t;
    struct Node
    {
        uint32_t m_Prefix = 0; // leaf: the key; branch: the bits above `mask`
        uint32_t m_Mask = 0;   // 0 = leaf; else the branching bit
        Id m_Left = 0, m_Right = 0;
        uint64_t m_Size = 0;
        size_t m_Hash = 0;
        std::vector<Item> m_Bucket; // leaf only, sorted, non-empty
    };

    explicit SetPool(Charge charge) : m_Charge(charge), m_Interned(16, Hasher{this}, Equal{this})
    {
        m_Nodes.emplace_back(); // id 0: empty
    }
    SetPool(const SetPool&) = delete;
    auto operator=(const SetPool&) -> SetPool& = delete;

    [[nodiscard]]
    auto NodeAt(Id id) const -> const Node&
    {
        return m_Nodes[id];
    }
    [[nodiscard]]
    auto Size(Id id) const -> uint64_t
    {
        return m_Nodes[id].m_Size;
    }
    auto Leaf(int key, std::vector<Item> bucket) -> Id
    {
        if (key < 0)
        {
            Agni::BorrowInternal::FatalBorrowError("internal error: negative key in an interned borrow set");
        }
        Node candidate;
        candidate.m_Prefix = static_cast<uint32_t>(key);
        candidate.m_Size = bucket.size();
        candidate.m_Bucket = std::move(bucket);
        size_t hash = Mix(0x51ed27, candidate.m_Prefix);
        uint64_t words = 1;
        for (const auto& item : candidate.m_Bucket)
        {
            hash = Mix(hash, Traits::Hash(item));
            words += 1 + Traits::Words(item);
        }
        candidate.m_Hash = hash;
        m_Charge(words);
        return Intern(std::move(candidate));
    }
    auto Insert(Id set, int key, Item item) -> Id
    {
        std::vector<Item> bucket;
        bucket.push_back(std::move(item));
        return Unite(set, Leaf(key, std::move(bucket)));
    }
    [[nodiscard]]
    auto Contains(Id set, int key) const -> bool
    {
        const auto k_K = static_cast<uint32_t>(key);
        while (set != 0)
        {
            const auto& n = m_Nodes[set];
            if (n.m_Mask == 0)
            {
                return n.m_Prefix == k_K;
            }
            if (!Match(k_K, n.m_Prefix, n.m_Mask))
            {
                return false;
            }
            set = (k_K & n.m_Mask) == 0 ? n.m_Left : n.m_Right;
        }
        return false;
    }
    auto Unite(Id a, Id b) -> Id
    {
        if (a == b || b == 0)
        {
            return a;
        }
        if (a == 0)
        {
            return b;
        }
        const auto k_Key = a < b ? std::pair{a, b} : std::pair{b, a};
        // A memo hit is O(1) and only reached from a charged miss (at most two
        // each) or a charged caller: a unit per miss bounds the whole walk.
        if (const auto k_Found = m_Unions.find(k_Key); k_Found != m_Unions.end())
        {
            return k_Found->second;
        }
        m_Charge(1);
        const Id k_Result = Merge(a, b);
        BorrowUndo::NoteFill(m_Unions, k_Key);
        m_Unions.emplace(k_Key, k_Result);
        return k_Result;
    }
    // a minus the keys of b (b's items are ignored: whole keys leave). One pool
    // only: the memo key is the id pair, so both sides must be ids of this pool.
    auto Minus(Id a, Id b) -> Id
    {
        if (a == 0 || b == 0)
        {
            return a;
        }
        if (a == b)
        {
            return 0;
        }
        const uint64_t k_Key = (static_cast<uint64_t>(a) << 32u) | b;
        if (const auto k_Found = m_Differences.find(k_Key); k_Found != m_Differences.end())
        {
            return k_Found->second;
        }
        m_Charge(1);
        const Id k_Result = Subtract(a, b);
        BorrowUndo::NoteFill(m_Differences, k_Key);
        m_Differences.emplace(k_Key, k_Result);
        return k_Result;
    }
    // Calls f(key, item) in ascending order; iterative (the depth is at most 33
    // nodes).
    template <class F>
    void ForEach(Id set, F&& f) const
    {
        if (set == 0)
        {
            return;
        }
        std::vector<Id> stack{set};
        while (!stack.empty())
        {
            const auto& n = m_Nodes[stack.back()];
            stack.pop_back();
            if (n.mask == 0)
            {
                for (const auto& item : n.bucket)
                {
                    f(static_cast<int>(n.prefix), item);
                }
            }
            else
            {
                stack.push_back(n.right);
                stack.push_back(n.left);
            }
        }
    }
    // Ascending (key, item) iterator: a stack of at most 33 node ids.
    class Iterator
    {
        const SetPool* m_Pool = nullptr;
        std::vector<Id> m_Stack;
        Id m_LeafId = 0;
        size_t m_Index = 0;
        void Descend()
        {
            while (!m_Stack.empty())
            {
                const Id k_Id = m_Stack.back();
                m_Stack.pop_back();
                const auto& n = m_Pool->m_Nodes[k_Id];
                if (n.m_Mask == 0)
                {
                    m_LeafId = k_Id;
                    m_Index = 0;
                    return;
                }
                m_Stack.push_back(n.m_Right);
                m_Stack.push_back(n.m_Left);
            }
            m_LeafId = 0;
        }

    public:
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using value_type = Item;
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using difference_type = std::ptrdiff_t;
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using reference = const Item&;
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using pointer = const Item*;
        // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ iterator customization point.
        using iterator_category = std::forward_iterator_tag;
        Iterator() = default;
        Iterator(const SetPool* pool, Id set) : m_Pool(pool)
        {
            if (set != 0)
            {
                m_Stack.push_back(set);
                Descend();
            }
        }
        auto operator*() const -> const Item&
        {
            return m_Pool->m_Nodes[m_LeafId].m_Bucket[m_Index];
        }
        auto operator->() const -> const Item*
        {
            return &**this;
        }
        [[nodiscard]]
        auto Key() const -> int
        {
            return static_cast<int>(m_Pool->m_Nodes[m_LeafId].m_Prefix);
        }
        auto operator++() -> Iterator&
        {
            if (++m_Index == m_Pool->m_Nodes[m_LeafId].m_Bucket.size())
            {
                Descend();
            }
            return *this;
        }
        auto operator++(int) -> Iterator
        {
            auto old = *this;
            ++*this;
            return old;
        }
        auto operator==(const Iterator& other) const -> bool
        {
            return m_LeafId == other.m_LeafId && (m_LeafId == 0 || m_Index == other.m_Index);
        }
    };
    // Security test hook: interned nodes + memo entries (all freed with the
    // pool).
    [[nodiscard]]
    auto Footprint() const -> size_t
    {
        return m_Nodes.size() + m_Unions.size() + m_Differences.size();
    }

private:
    struct Hasher
    {
        const SetPool* m_Pool;
        auto operator()(Id id) const -> size_t
        {
            return m_Pool->m_Nodes[id].m_Hash;
        }
    };
    struct Equal
    {
        const SetPool* m_Pool;
        auto operator()(Id a, Id b) const -> bool
        {
            const auto& x = m_Pool->m_Nodes[a];
            const auto& y = m_Pool->m_Nodes[b];
            return x.m_Hash == y.m_Hash && x.m_Prefix == y.m_Prefix && x.m_Mask == y.m_Mask && x.m_Left == y.m_Left &&
                   x.m_Right == y.m_Right && x.m_Bucket == y.m_Bucket;
        }
    };
    struct PairHash
    {
        auto operator()(const std::pair<Id, Id>& key) const -> size_t
        {
            return Mix(key.first, key.second);
        }
    };

    static auto Match(uint32_t key, uint32_t prefix, uint32_t mask) -> bool
    {
        const uint64_t k_High = ~((static_cast<uint64_t>(mask) << 1u) - 1u);
        return (key & k_High) == prefix;
    }
    static auto PrefixAbove(uint32_t key, uint32_t mask) -> uint32_t
    {
        const uint64_t k_High = ~((static_cast<uint64_t>(mask) << 1u) - 1u);
        return static_cast<uint32_t>(key & k_High);
    }
    auto Intern(Node candidate) -> Id
    {
        if (m_Nodes.size() >= UINT32_MAX)
        {
            Agni::BorrowInternal::FatalBorrowError("internal error: interned borrow set ids exhausted");
        }
        m_Nodes.push_back(std::move(candidate));
        const Id k_Id = static_cast<Id>(m_Nodes.size() - 1);
        auto [found, inserted] = m_Interned.insert(k_Id);
        if (!inserted)
        {
            m_Nodes.pop_back();
            return *found;
        }
        return k_Id;
    }
    auto Branch(uint32_t prefix, uint32_t mask, Id left, Id right) -> Id
    {
        if (left == 0)
        {
            return right;
        }
        if (right == 0)
        {
            return left;
        }
        // Uncharged: only merge / subtract call it, once per charged memo miss.
        Node candidate;
        candidate.m_Prefix = prefix;
        candidate.m_Mask = mask;
        candidate.m_Left = left;
        candidate.m_Right = right;
        candidate.m_Size = m_Nodes[left].m_Size + m_Nodes[right].m_Size;
        candidate.m_Hash = Mix(Mix(Mix(Mix(0x7a3c, prefix), mask), left), right);
        return Intern(std::move(candidate));
    }
    auto Join(uint32_t pa, Id a, uint32_t pb, Id b) -> Id
    {
        const uint32_t k_Mask = std::bit_floor(pa ^ pb);
        const uint32_t k_Prefix = PrefixAbove(pa, k_Mask);
        return (pa & k_Mask) == 0 ? Branch(k_Prefix, k_Mask, a, b) : Branch(k_Prefix, k_Mask, b, a);
    }
    auto Merge(Id a, Id b) -> Id
    {
        // Recursive calls append nodes (the vector may move): read the fields
        // first.
        const auto& na = m_Nodes[a];
        const auto& nb = m_Nodes[b];
        if (na.m_Mask == 0 && nb.m_Mask == 0)
        {
            if (na.m_Prefix != nb.m_Prefix)
            {
                return Join(na.m_Prefix, a, nb.m_Prefix, b);
            }
            // The bucket union reads every item of both sides: |A| + |B| (+ their
            // words), not 1.
            uint64_t words = 0;
            for (const auto* side : {&na.m_Bucket, &nb.m_Bucket})
            {
                for (const auto& item : *side)
                {
                    words += 1 + Traits::Words(item);
                }
            }
            m_Charge(words);
            std::vector<Item> bucket;
            bucket.reserve(na.m_Bucket.size() + nb.m_Bucket.size());
            std::set_union(na.m_Bucket.begin(), na.m_Bucket.end(), nb.m_Bucket.begin(), nb.m_Bucket.end(),
                           std::back_inserter(bucket));
            if (bucket.size() == na.m_Bucket.size())
            {
                return a;
            }
            if (bucket.size() == nb.m_Bucket.size())
            {
                return b;
            }
            return Leaf(static_cast<int>(na.m_Prefix), std::move(bucket));
        }
        const uint32_t k_Pa = na.m_Prefix;
        const uint32_t k_Ma = na.m_Mask;
        const uint32_t k_Pb = nb.m_Prefix;
        const uint32_t k_Mb = nb.m_Mask;
        const Id k_Al = na.m_Left;
        const Id k_Ar = na.m_Right;
        const Id k_Bl = nb.m_Left;
        const Id k_Br = nb.m_Right;
        // A leaf's mask 0 ranks below every branch bit.
        if (k_Ma == k_Mb && k_Pa == k_Pb)
        {
            const Id k_Left = Unite(k_Al, k_Bl);
            return Branch(k_Pa, k_Ma, k_Left, Unite(k_Ar, k_Br));
        }
        if (k_Ma > k_Mb && Match(k_Pb, k_Pa, k_Ma))
        {
            return (k_Pb & k_Ma) == 0 ? Branch(k_Pa, k_Ma, Unite(k_Al, b), k_Ar)
                                      : Branch(k_Pa, k_Ma, k_Al, Unite(k_Ar, b));
        }
        if (k_Mb > k_Ma && Match(k_Pa, k_Pb, k_Mb))
        {
            return (k_Pa & k_Mb) == 0 ? Branch(k_Pb, k_Mb, Unite(a, k_Bl), k_Br)
                                      : Branch(k_Pb, k_Mb, k_Bl, Unite(a, k_Br));
        }
        return Join(k_Pa, a, k_Pb, b);
    }
    auto Subtract(Id a, Id b) -> Id
    {
        // Copy the fields before recursion appends nodes.
        const auto& na = m_Nodes[a];
        const auto& nb = m_Nodes[b];
        const uint32_t k_Pa = na.m_Prefix;
        const uint32_t k_Ma = na.m_Mask;
        const uint32_t k_Pb = nb.m_Prefix;
        const uint32_t k_Mb = nb.m_Mask;
        const Id k_Al = na.m_Left;
        const Id k_Ar = na.m_Right;
        const Id k_Bl = nb.m_Left;
        const Id k_Br = nb.m_Right;
        if (k_Ma == 0)
        {
            return Contains(b, static_cast<int>(k_Pa)) ? 0 : a;
        }
        if (k_Mb == 0)
        {
            if (!Match(k_Pb, k_Pa, k_Ma))
            {
                return a;
            }
            return (k_Pb & k_Ma) == 0 ? Branch(k_Pa, k_Ma, Minus(k_Al, b), k_Ar)
                                      : Branch(k_Pa, k_Ma, k_Al, Minus(k_Ar, b));
        }
        if (k_Ma == k_Mb && k_Pa == k_Pb)
        {
            const Id k_Left = Minus(k_Al, k_Bl);
            return Branch(k_Pa, k_Ma, k_Left, Minus(k_Ar, k_Br));
        }
        if (k_Ma > k_Mb && Match(k_Pb, k_Pa, k_Ma))
        {
            return (k_Pb & k_Ma) == 0 ? Branch(k_Pa, k_Ma, Minus(k_Al, b), k_Ar)
                                      : Branch(k_Pa, k_Ma, k_Al, Minus(k_Ar, b));
        }
        if (k_Mb > k_Ma && Match(k_Pa, k_Pb, k_Mb))
        {
            return Minus(a, (k_Pa & k_Mb) == 0 ? k_Bl : k_Br);
        }
        return a;
    }

    Charge m_Charge;
    // A deque: an iterator hands out references to bucket items while the loop
    // body interns more.
    std::deque<Node> m_Nodes;
    std::unordered_set<Id, Hasher, Equal> m_Interned;
    std::unordered_map<std::pair<Id, Id>, Id, PairHash> m_Unions;
    std::unordered_map<uint64_t, Id> m_Differences;
};

using IdPool = SetPool<NoItem, NoItemTraits>;

// Root of a place: a local's storage, the referent of a reference parameter or
// a global (its link name interned per body), as one int key (kind in the low
// two bits), so root tables are id-keyed instead of keyed by "local:N" /
// "parameter:N" / "global:name" strings.
struct Root
{
    uint64_t m_Key = 0;
    static auto Local(int symbol) -> Root
    {
        return Make(symbol, 0);
    }
    static auto Parameter(int symbol) -> Root
    {
        return Make(symbol, 1);
    }
    static auto Global(int index) -> Root
    {
        return Make(index, 2);
    }
    [[nodiscard]]
    auto IsLocal() const -> bool
    {
        return (m_Key & 3u) == 0;
    }
    [[nodiscard]]
    auto IsParameter() const -> bool
    {
        return (m_Key & 3u) == 1;
    }
    [[nodiscard]]
    auto Symbol() const -> int
    {
        return static_cast<int>(static_cast<uint32_t>(m_Key >> 2u));
    }
    static auto Make(int symbol, uint64_t kind) -> Root
    {
        return {(static_cast<uint64_t>(static_cast<uint32_t>(symbol)) << 2u) | kind};
    }
    auto operator==(const Root&) const -> bool = default;
    auto operator<(const Root& other) const -> bool
    {
        return m_Key < other.m_Key;
    }
};
struct RootHash
{
    auto operator()(const Root& root) const -> size_t
    {
        return std::hash<uint64_t>{}(root.m_Key);
    }
};

// Per-body place trie (D172): one node per (root, field path) a loan was taken
// on. Each node counts the loans {all, exclusive} at it and in its subtree, and
// the subtree loans below its returned-origin children, so "may any loan of
// this kind overlap the place?" (the rule of `overlaps` in borrow/places.cc:
// prefixes, extensions and differing returned origins) is O(path length), not a
// scan of the root's loans.
class PlaceIndex
{
public:
    using IsOrigin = bool (*)(size_t);
    PlaceIndex(Charge charge, IsOrigin origin) : m_Charge(charge), m_Origin(origin)
    {
    }
    // Returns the node of (root, fields), creating the missing path (one unit per
    // field).
    auto AddLoan(Root root, const std::vector<size_t>& fields, bool exclusive) -> uint32_t;
    // Loans of the kind (all, or exclusive only) that overlap (root, fields).
    [[nodiscard]]
    auto Overlapping(Root root, const std::vector<size_t>& fields, bool exclusiveOnly) const -> uint64_t;
    // Any loan ever taken on this root.
    [[nodiscard]]
    auto Loaned(Root root) const -> bool
    {
        return m_Roots.contains(root);
    }
    [[nodiscard]]
    auto Footprint() const -> size_t
    {
        return m_Nodes.size() + m_Edges.size();
    }

private:
    struct Count
    {
        uint64_t m_All = 0, m_Exclusive = 0;
        [[nodiscard]]
        auto Of(bool exclusiveOnly) const -> uint64_t
        {
            return exclusiveOnly ? m_Exclusive : m_All;
        }
        void Add(bool isExclusive)
        {
            ++m_All;
            m_Exclusive += isExclusive ? 1 : 0;
        }
    };
    struct Node
    {
        uint32_t m_Parent = UINT32_MAX;
        size_t m_Label = 0;
        bool m_OriginLabel = false;
        Count m_At, m_Subtree, m_OriginChildren;
    };
    // (parent node, label) -> child node: one map for the trie, so a node stays a
    // plain value.
    struct Edge
    {
        uint32_t m_Parent;
        size_t m_Label;
        auto operator==(const Edge&) const -> bool = default;
    };
    struct EdgeHash
    {
        auto operator()(const Edge& edge) const noexcept -> size_t
        {
            return Mix(edge.m_Parent, edge.m_Label);
        }
    };
    [[nodiscard]]
    auto Child(uint32_t parent, size_t label) const -> uint32_t
    {
        const auto k_Found = m_Edges.find({parent, label});
        return k_Found == m_Edges.end() ? UINT32_MAX : k_Found->second;
    }
    Charge m_Charge;
    IsOrigin m_Origin;
    std::vector<Node> m_Nodes;
    std::unordered_map<Root, uint32_t, RootHash> m_Roots;
    std::unordered_map<Edge, uint32_t, EdgeHash> m_Edges;
};

} // namespace Agni::BorrowPlace
