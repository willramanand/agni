#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace crux {
struct Type;

// Rules for the bits describing the storage of a value. A nominal type
// reads the declaration's current traits, including tuples, closures and
// operations. The caller owns the lifetime of this derivation.
enum class StorageRule : uint8_t { Nominal, Parameter, Copy, Exclusive, Owner, Element, Both };

// Leaf rules for the full capability bitset (markers, Plain, zero-validity, borrows, storage).
enum class CapLeafRule : uint8_t {
    Nominal,
    Optional,
    SharedRef,
    MutRef,
    Owner,
    Result,
    Array,
    Parameter,
    RawPointer,
    Interface,
    FnPointer,
    Tuple
};

enum class CapProp : uint8_t {
    Copyable = 0,
    Cleanup = 1,
    Results = 2,
    Linear = 3,
    ReleasedLinear = 4,
    Interior = 5,
    Borrows = 6,
    MutableBorrows = 7,
    LoanDrop = 8,
    Share = 9,
    Transfer = 10,
    ReloadSafe = 11,
    Plain = 12,
    ZeroValid = 13,
    NullableZeroValid = 14,
    LinearRoot = 15,
    Count = 16
};

inline constexpr size_t kCapPropCount = static_cast<size_t>(CapProp::Count);

struct Caps {
    bool copyable : 1 = true;
    bool cleanup : 1 = false;
    bool results : 1 = false;
    bool linear : 1 = false;
    bool released_linear : 1 = false;
    bool interior : 1 = false;
    bool borrows : 1 = false;
    bool mutable_borrows : 1 = false;
    bool loan_drop : 1 = false;
    bool share : 1 = true;
    bool transfer : 1 = true;
    bool reload_safe : 1 = true;
    bool plain : 1 = false;
    bool zero_valid : 1 = false;
    bool nullable_zero_valid : 1 = false;

    static constexpr Caps aggregate(bool destructor, bool linear_root) {
        Caps c;
        c.copyable = !destructor && !linear_root;
        c.cleanup = destructor;
        c.linear = linear_root;
        return c;
    }

    constexpr bool get(CapProp prop) const noexcept {
        switch (prop) {
        case CapProp::Copyable:
            return copyable;
        case CapProp::Cleanup:
            return cleanup;
        case CapProp::Results:
            return results;
        case CapProp::Linear:
            return linear;
        case CapProp::ReleasedLinear:
            return released_linear;
        case CapProp::Interior:
            return interior;
        case CapProp::Borrows:
            return borrows;
        case CapProp::MutableBorrows:
            return mutable_borrows;
        case CapProp::LoanDrop:
            return loan_drop;
        case CapProp::Share:
            return share;
        case CapProp::Transfer:
            return transfer;
        case CapProp::ReloadSafe:
            return reload_safe;
        case CapProp::Plain:
            return plain;
        case CapProp::ZeroValid:
            return zero_valid;
        case CapProp::NullableZeroValid:
            return nullable_zero_valid;
        case CapProp::LinearRoot:
        case CapProp::Count:
            return false;
        }
        return false;
    }

    constexpr void set(CapProp prop, bool value) noexcept {
        switch (prop) {
        case CapProp::Copyable:
            copyable = value;
            return;
        case CapProp::Cleanup:
            cleanup = value;
            return;
        case CapProp::Results:
            results = value;
            return;
        case CapProp::Linear:
            linear = value;
            return;
        case CapProp::ReleasedLinear:
            released_linear = value;
            return;
        case CapProp::Interior:
            interior = value;
            return;
        case CapProp::Borrows:
            borrows = value;
            return;
        case CapProp::MutableBorrows:
            mutable_borrows = value;
            return;
        case CapProp::LoanDrop:
            loan_drop = value;
            return;
        case CapProp::Share:
            share = value;
            return;
        case CapProp::Transfer:
            transfer = value;
            return;
        case CapProp::ReloadSafe:
            reload_safe = value;
            return;
        case CapProp::Plain:
            plain = value;
            return;
        case CapProp::ZeroValid:
            zero_valid = value;
            return;
        case CapProp::NullableZeroValid:
            nullable_zero_valid = value;
            return;
        case CapProp::LinearRoot:
        case CapProp::Count:
            return;
        }
    }

    // Copy requires every stored part to copy. Cleanup needs only one.
    // Stop when further parts cannot change either answer.
    void include(const Type& field);

    // Combine child capabilities for one composite Type node without re-walking children.
    static Caps combine(const Type& type, const Caps* element_caps, const Caps* error_caps);

    // Evaluate full capability bitset for any Type.
    static Caps of(const Type& type);
};

// Monotone boolean DAG node for generic template capability formulas over argument properties.
struct CapFormulaNode {
    enum Op : uint8_t {
        ConstFalse = 0,
        ConstTrue = 1,
        Param = 2,
        ParamIsOptional = 3,
        ParamNotOptional = 4,
        ParamNotLinear = 5,
        And = 6,
        Or = 7,
    };
    Op op = ConstFalse;
    uint8_t prop = 0;
    uint16_t param_index = 0;
    uint32_t lhs = 0;
    uint32_t rhs = 0;
};

// Hash-consed shared formula DAG across a Program or validated snapshot.
class CapFormulaGraph {
    struct NodeKey {
        uint8_t op = 0;
        uint8_t prop = 0;
        uint16_t param_index = 0;
        uint32_t lhs = 0;
        uint32_t rhs = 0;
        bool operator==(const NodeKey&) const = default;
    };
    struct NodeKeyHash {
        size_t operator()(const NodeKey& k) const noexcept {
            uint64_t h = static_cast<uint64_t>(k.op) | (static_cast<uint64_t>(k.prop) << 8) |
                         (static_cast<uint64_t>(k.param_index) << 16) |
                         (static_cast<uint64_t>(k.lhs) << 32);
            h ^= static_cast<uint64_t>(k.rhs) * 0x9e3779b97f4a7c15ULL;
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };
    std::unordered_map<NodeKey, uint32_t, NodeKeyHash> intern_map;

  public:
    static constexpr uint32_t kFalse = 0;
    static constexpr uint32_t kTrue = 1;
    std::vector<CapFormulaNode> nodes;

    CapFormulaGraph();
    uint32_t make_param(uint16_t param_index, CapProp prop);
    uint32_t make_param_opt(uint16_t param_index, bool is_opt);
    uint32_t make_param_not_linear(uint16_t param_index);
    uint32_t make_and(uint32_t a, uint32_t b);
    uint32_t make_or(uint32_t a, uint32_t b);
    uint32_t intern_node(const CapFormulaNode& node);

    uint32_t substitute(const CapFormulaGraph& src, uint32_t id,
                        const std::vector<std::array<uint32_t, kCapPropCount>>& arg_formulas,
                        const std::vector<uint32_t>& arg_is_opt,
                        const std::vector<uint32_t>& arg_not_opt,
                        std::unordered_map<uint32_t, uint32_t>& memo);

    bool eval(uint32_t id, const std::vector<Caps>& arg_caps,
              const std::vector<uint8_t>& arg_is_opt, std::vector<uint8_t>& memo,
              size_t* eval_count = nullptr) const;

    size_t unique_edges() const noexcept;
};

struct CapFormulas {
    bool valid = false;
    std::shared_ptr<const CapFormulaGraph> graph;
    std::array<uint32_t, kCapPropCount> props{};

    std::array<bool, kCapPropCount> eval_all(const std::vector<Type>& args,
                                             size_t* eval_count = nullptr) const;
    std::string canonical_text() const;
};
} // namespace crux
