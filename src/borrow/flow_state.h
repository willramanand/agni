#ifndef AGNI_SRC_BORROW_FLOW_STATE_H_
#define AGNI_SRC_BORROW_FLOW_STATE_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow/loan_set.h"
#include "borrow/options.h"
#include "borrow/places.h"
#include "borrow/work.h"
#include "borrow_sparse.hpp"
#include "borrow_view.hpp"
#include "model/type.h"
#include "source/span.h"

namespace crux {
struct Stmt;
}

namespace crux::borrow_internal {

// These small analysis sets move without allocating, including with MSVC's debug STL.
template <class T> class Facts {
    std::vector<T> values;

  public:
    Facts() = default;
    Facts(std::initializer_list<T> items) {
        insert(items.begin(), items.end());
    }
    void insert(const T& value) {
        auto at = std::lower_bound(values.begin(), values.end(), value);
        if (at == values.end() || *at != value) {
            values.insert(at, value);
        }
    }
    template <class Iterator> void insert(Iterator first, const Iterator& last) {
        for (; first != last; ++first) {
            insert(*first);
        }
    }
    bool contains(const T& value) const {
        return std::binary_search(values.begin(), values.end(), value);
    }
    auto begin() const {
        return values.begin();
    }
    auto end() const {
        return values.end();
    }
    auto rbegin() const {
        return values.rbegin();
    }
    bool empty() const {
        return values.empty();
    }
    size_t size() const {
        return values.size();
    }
    void clear() {
        values.clear();
    }
    template <class Predicate> void erase_if(Predicate predicate) {
        std::erase_if(values, predicate);
    }
    // Union in one linear pass (insert() per element is a vector insertion each).
    void merge(const Facts& other) {
        std::vector<T> joined;
        joined.reserve(values.size() + other.values.size());
        std::set_union(values.begin(), values.end(), other.values.begin(), other.values.end(),
                       std::back_inserter(joined));
        values = std::move(joined);
    }
    bool operator==(const Facts&) const = default;
    bool operator<(const Facts& other) const {
        return values < other.values;
    }
};

inline bool within(const Projection& path, const Projection& prefix) {
    return path.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
}

void replace(Facts<Projection>& paths, const Projection& prefix,
             const Facts<Projection>& replacement);

struct Value {
    RefSet references;
    Facts<int> absences;
    Facts<int> moves;
    Facts<Projection> results;
    std::vector<std::pair<Projection, Facts<size_t>>> tags;
    bool terminal = true;
    bool operator==(const Value&) const = default;
    bool present() const {
        return terminal || (!absences.empty() && *absences.rbegin() > 0);
    }
};

inline const Facts<size_t>* tags_at(const Value& value, const Projection& prefix) {
    for (const auto& [path, tags] : value.tags) {
        if (path == prefix) {
            return &tags;
        }
    }
    return nullptr;
}
inline bool may_tag(const Value& value, const Projection& prefix, size_t tag) {
    auto tags = tags_at(value, prefix);
    return !tags || tags->contains(tag);
}
void set_tags(Value& value, const Projection& prefix, Facts<size_t> tags);
void refresh_presence(Value& value, const Type& type);
bool certain_reference(const Value& value, const Reference& reference);

Value basic_value(const Type& type);

// Words in a set of result positions (projection paths): what building them writes.
inline uint64_t words(const Facts<Projection>& paths) {
    uint64_t total = 0;
    for (const auto& path : paths) {
        total += 1 + path.size();
    }
    return total;
}

// Facts a value carries: what copying, joining or comparing it walks.
// The references are one interned set (one word); joining them is metered by the pool (D172).
inline uint64_t facts(const Value& value) {
    uint64_t total = 2 + value.absences.size() + value.moves.size() + value.results.size();
    for (const auto& [path, tags] : value.tags) {
        total += 1 + path.size() + tags.size();
    }
    return total;
}

Value unite(Value a, const Value& b);

// D110: a field moved out of a local (a pure field path below it), on every incoming path
// (`certain`) or on some only. `span` is one move site, for the diagnostic note.
struct MovedField {
    Projection path;
    bool certain = true;
    Span span;
    bool operator==(const MovedField& other) const {
        return path == other.path && certain == other.certain && span.start == other.span.start &&
               span.end == other.span.end;
    }
};
inline bool prefix_of(const Projection& prefix, const Projection& path) {
    return prefix.size() <= path.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
}

// R3d.5 (D260): a `move` of a whole local reaching here, for the E0201 / E0203 "moved here"
// note. Display only: never part of state equality, so fixpoints compare exactly as before.
struct MoveSite {
    Span span;
    bool inferred_capture = false;
    bool operator==(const MoveSite&) const {
        return true;
    }
};
struct Local {
    enum Status { Ready, Moved, MaybeMoved } status = Ready;
    Type type;
    Value value;
    int scope = 0;
    // A fallible Task local can still receive an output through an executor's
    // registered pointer. Nonnegative values identify that executor's local.
    static constexpr int unknown_executor = -2, idle = -1;
    int task_executor = unknown_executor;
    Facts<Projection> pending_results;
    // Sorted by path. One path never nests another (moving x.a requires all of x.a) except
    // after a join, where x.a from one side and x.a.b from the other are both kept.
    std::vector<MovedField> moved_fields;
    MoveSite move_site = {};
    bool operator==(const Local&) const = default;
};
inline uint64_t facts(const Local& local) {
    return 1 + facts(local.value) + local.pending_results.size() + local.moved_fields.size();
}
// Lower bound of `path` in a sorted moved-field list: `path` itself when it is moved, else the
// first moved path under it (all of them are contiguous from here), else a later entry or end.
inline std::vector<MovedField>::const_iterator moved_at(const std::vector<MovedField>& moved,
                                                 const Projection& path) {
    return std::lower_bound(
        moved.begin(), moved.end(), path,
        [](const MovedField& field, const Projection& key) { return field.path < key; });
}
inline std::vector<MovedField>::iterator moved_at(std::vector<MovedField>& moved, const Projection& path) {
    return std::lower_bound(
        moved.begin(), moved.end(), path,
        [](const MovedField& field, const Projection& key) { return field.path < key; });
}
// Join of two locals' moved fields: a path moved on one side only becomes "maybe moved". Entries
// of the two sides may nest (x.a on one, x.a.b on the other): both are kept, each checked. When
// both sides moved the same paths (a branch that moved nothing new) only the flags change, in
// place: no copy of every path.
void unite(std::vector<MovedField>& a, const std::vector<MovedField>& b);

// Persistent map symbol -> Local (D105): a 16-way trie whose nodes and leaves are shared between
// states. Copying a State is O(1); a write copies only the path to its leaf (when shared); joins
// and comparisons skip every subtree both sides share, so their work follows what differs.
class Locals {
    struct Node {
        std::array<std::shared_ptr<Node>, 16> child;
        std::shared_ptr<Local> leaf; // height 0 only
    };
    std::shared_ptr<Node> root;
    int height = 1; // keys < 16^height

    static Node& own(std::shared_ptr<Node>& node) {
        if (!node) {
            node = std::make_shared<Node>();
        } else if (node.use_count() > 1) {
            node = std::make_shared<Node>(*node);
        }
        return *node;
    }
    static size_t digit(int key, int level) {
        return (static_cast<uint32_t>(key) >> (4 * level)) & 15U;
    }
    void grow(int to) {
        for (; height < to; ++height) {
            if (root) {
                auto parent = std::make_shared<Node>();
                parent->child[0] = std::move(root);
                root = std::move(parent);
            }
        }
    }
    static int height_for(int key) {
        int needed = 1;
        while (needed < 8 &&
               (static_cast<uint64_t>(static_cast<uint32_t>(key)) >> (4 * needed)) != 0) {
            ++needed;
        }
        return needed;
    }
    const Node* leaf_node(int key) const {
        if (key < 0 || height_for(key) > height) {
            return nullptr;
        }
        const Node* node = root.get();
        for (int level = height - 1; node && level >= 0; --level) {
            node = node->child[digit(key, level)].get();
        }
        return node;
    }
    template <class F> static void visit(const Node* node, int level, uint32_t key, F& f) {
        if (!node) {
            return;
        }
        if (level < 0) {
            f(static_cast<int>(key), *node->leaf);
            return;
        }
        for (uint32_t d = 0; d < 16; ++d) {
            visit(node->child[d].get(), level - 1, key | (d << (4 * level)), f);
        }
    }
    static bool erase(std::shared_ptr<Node>& node, int key, int level) {
        if (level < 0) {
            node.reset();
            return true;
        }
        auto& child = own(node).child[digit(key, level)];
        if (!erase(child, key, level - 1)) {
            return false;
        }
        for (const auto& c : node->child) {
            if (c) {
                return false;
            }
        }
        node.reset();
        return true;
    }
    template <class Join>
    static void merge(std::shared_ptr<Node>& a, const std::shared_ptr<Node>& b, int level,
                      uint32_t key, Join& join) {
        if (a == b || !b) {
            return;
        }
        if (!a) {
            charge(1);
            a = b;
            return;
        }
        if (level < 0) {
            if (a->leaf != b->leaf) {
                if (ref_regions() && *a->leaf == *b->leaf) {
                    // sp6i (D423): an equal leaf keeps its node, so loop states keep sharing
                    // it (the identity merge skips); charged as equal() charges a leaf.
                    charge(facts(*b->leaf));
                    return;
                }
                auto& node = own(a);
                if (node.leaf.use_count() > 1) {
                    node.leaf = std::make_shared<Local>(*node.leaf);
                }
                join(static_cast<int>(key), *node.leaf, *b->leaf);
            }
            return;
        }
        auto& node = own(a);
        for (uint32_t d = 0; d < 16; ++d) {
            merge(node.child[d], b->child[d], level - 1, key | (d << (4 * level)), join);
        }
    }
    static bool equal(const Node* a, const Node* b, int level) {
        if (a == b) {
            return true;
        }
        if (!a || !b) {
            return false;
        }
        if (level < 0) {
            if (a->leaf == b->leaf) {
                return true;
            }
            charge(facts(*b->leaf));
            return *a->leaf == *b->leaf;
        }
        for (size_t d = 0; d < 16; ++d) {
            if (!equal(a->child[d].get(), b->child[d].get(), level - 1)) {
                return false;
            }
        }
        return true;
    }

  public:
    const Local* find(int key) const {
        const Node* node = leaf_node(key);
        return node ? node->leaf.get() : nullptr;
    }
    bool contains(int key) const {
        return find(key) != nullptr;
    }
    // Read access: no copy.
    const Local& at(int key) const {
        const Local* local = find(key);
        if (!local) {
            throw std::out_of_range("internal error: missing local in borrow checking");
        }
        return *local;
    }
    // Mutable access: copies the shared path and leaf first.
    Local& at(int key) {
        if (!contains(key)) {
            throw std::out_of_range("internal error: missing local in borrow checking");
        }
        std::shared_ptr<Node>* node = &root;
        for (int level = height - 1; level >= 0; --level) {
            node = &own(*node).child[digit(key, level)];
        }
        auto& leaf = own(*node).leaf;
        if (leaf.use_count() > 1) {
            leaf = std::make_shared<Local>(*leaf);
        }
        return *leaf;
    }
    void set(int key, Local local) {
        if (key < 0) {
            throw std::logic_error("internal error: negative local symbol in borrow checking");
        }
        grow(height_for(key));
        std::shared_ptr<Node>* node = &root;
        for (int level = height - 1; level >= 0; --level) {
            node = &own(*node).child[digit(key, level)];
        }
        own(*node).leaf = std::make_shared<Local>(std::move(local));
    }
    void erase(int key) {
        if (contains(key)) {
            erase(root, key, height - 1);
        }
    }
    // Calls f(symbol, local) in symbol order.
    template <class F> void for_each(F f) const {
        visit(root.get(), height - 1, 0, f);
    }
    // Joins b into this map: shared subtrees are skipped, subtrees only b has are shared in (one
    // unit each), and join(symbol, mine, theirs) runs on each pair of distinct leaves (sp6d3:
    // the symbol lets the sparse engine mask a side's stale references, D186).
    template <class Join> void merge(const Locals& b, Join join) {
        Locals other = b;
        const int to = std::max(height, other.height);
        grow(to);
        other.grow(to);
        merge(root, other.root, height - 1, 0, join);
    }
    bool operator==(const Locals& b) const {
        if (root == b.root && height == b.height) {
            return true;
        }
        Locals mine = *this, other = b;
        const int to = std::max(height, other.height);
        mine.grow(to);
        other.grow(to);
        return equal(mine.root.get(), other.root.get(), to - 1);
    }
};

// A statement temporary's loans: one reference, or (D165, sparse engine) one retained value
// whose references (its RefSet handle) are all held; such a reference is certain iff `certain`
// and certain_reference(value, it), computed where the live loans are read.
struct Held {
    Reference reference;
    bool certain;
    std::optional<Value> value = {};
    bool operator==(const Held&) const = default;
};
struct Deferred {
    const Stmt* site;
    int scope;
    std::vector<Value> arguments;
    bool certain = true;
    bool operator==(const Deferred&) const = default;
};
inline uint64_t facts(const Deferred& action) {
    uint64_t total = 1;
    for (const auto& argument : action.arguments) {
        total += facts(argument);
    }
    return total;
}
// The dense flow state behind the rule code's view (borrow_view.hpp, sp4 D156).
struct StateTraits {
    using Locals = borrow_internal::Locals;
    using Local = borrow_internal::Local;
    using Ids = IdSet;
    using Held = borrow_internal::Held;
    using Deferred = borrow_internal::Deferred;
    static void charge(uint64_t units) {
        borrow_internal::charge(units);
    }
    static uint64_t facts(const Deferred& action) {
        return borrow_internal::facts(action);
    }
    static void join_deferred(std::vector<Deferred>& a, const std::vector<Deferred>& b) {
        // Sites are unique within one state: match them through an index, linear in the list.
        std::unordered_map<const Stmt*, size_t> in_a, in_b;
        for (size_t i = 0; i < a.size(); ++i) {
            in_a.emplace(a[i].site, i);
        }
        for (size_t i = 0; i < b.size(); ++i) {
            in_b.emplace(b[i].site, i);
        }
        for (auto& action : a) {
            if (!in_b.contains(action.site)) {
                action.certain = false;
            }
        }
        for (const auto& action : b) {
            auto found = in_a.find(action.site);
            if (found == in_a.end()) {
                auto conditional = action;
                conditional.certain = false;
                a.push_back(std::move(conditional));
            } else {
                auto& target = a[found->second];
                target.certain = target.certain && action.certain;
                for (size_t i = 0; i < action.arguments.size(); ++i) {
                    JoinKey* key = join_key();
                    const JoinSlot slot(key ? key->argument_slot(action.site, i) : 0);
                    target.arguments[i] =
                        unite(std::move(target.arguments[i]), action.arguments[i]);
                    note_holder(target.arguments[i].references, RefRegions::kDeferred,
                                NoteSite::join_deferred);
                }
            }
        }
    }
    static void wrote(int id) {
        borrow_sparse::wrote(id);
    }
    // D186: stale references are masked only under the sparse engine.
    static bool masked() {
        return stale_masked();
    }
    static bool has_refs(const Local& local) {
        return !local.value.references.empty();
    }
    static void drop_refs(Local& local) {
        local.value.references.clear();
    }
    static void revived() {
        ++revive_count();
    }
    static void join_local(int id, Local& mine, const Local& theirs) {
        const JoinSlot slot(id);
        join_local(mine, theirs);
        note_holder(mine.value.references, id,
                    NoteSite::join_local); // the joined handle (keyed phi / union)
    }
    static void join_local(Local& mine, const Local& theirs) {
        if (mine.task_executor != theirs.task_executor) {
            mine.task_executor = Local::unknown_executor;
        }
        if (mine.status != theirs.status) {
            mine.status = Local::MaybeMoved;
        }
        if (mine.move_site.span.end == 0) { // R3d.5: keep a move site from either side
            mine.move_site = theirs.move_site;
        }
        mine.value = unite(std::move(mine.value), theirs.value);
        mine.pending_results.insert(theirs.pending_results.begin(), theirs.pending_results.end());
        if (!mine.moved_fields.empty() || !theirs.moved_fields.empty()) {
            charge(mine.moved_fields.size() + theirs.moved_fields.size());
            unite(mine.moved_fields, theirs.moved_fields);
        }
    }
};
using State = borrow_view::Dense<StateTraits>;
State unite(State a, const State& b);

} // namespace crux::borrow_internal

#endif  // AGNI_SRC_BORROW_FLOW_STATE_H_
