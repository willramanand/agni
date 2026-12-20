#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Agni
{

// Shared by checking, exported surfaces and serialized snapshot contexts.
inline constexpr bool k_StrictCapabilityPromises = true;

struct Type;

// Rules for the bits describing the storage of a value. A nominal type
// reads the declaration's current traits, including tuples, closures and
// operations. The caller owns the lifetime of this derivation.
enum class StorageRule : uint8_t
{
    Nominal,
    Parameter,
    Copy,
    Exclusive,
    Owner,
    Element,
    Both
};

// Leaf rules for the full capability bitset (markers, Plain, zero-validity,
// borrows, storage).
enum class CapLeafRule : uint8_t
{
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

enum class CapProp : uint8_t
{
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

inline constexpr size_t k_CapPropCount = static_cast<size_t>(CapProp::Count);

struct Caps
{
    bool m_Copyable : 1 = true;
    bool m_Cleanup : 1 = false;
    bool m_Results : 1 = false;
    bool m_Linear : 1 = false;
    bool m_ReleasedLinear : 1 = false;
    bool m_Interior : 1 = false;
    bool m_Borrows : 1 = false;
    bool m_MutableBorrows : 1 = false;
    bool m_LoanDrop : 1 = false;
    bool m_Share : 1 = true;
    bool m_Transfer : 1 = true;
    bool m_ReloadSafe : 1 = true;
    bool m_Plain : 1 = false;
    bool m_ZeroValid : 1 = false;
    bool m_NullableZeroValid : 1 = false;

    static constexpr auto Aggregate(bool destructor, bool linearRoot) -> Caps
    {
        Caps c;
        c.m_Copyable = !destructor && !linearRoot;
        c.m_Cleanup = destructor;
        c.m_Linear = linearRoot;
        return c;
    }

    [[nodiscard]]
    constexpr auto Get(CapProp prop) const noexcept -> bool
    {
        switch (prop)
        {
        case CapProp::Copyable:
            return m_Copyable;
        case CapProp::Cleanup:
            return m_Cleanup;
        case CapProp::Results:
            return m_Results;
        case CapProp::Linear:
            return m_Linear;
        case CapProp::ReleasedLinear:
            return m_ReleasedLinear;
        case CapProp::Interior:
            return m_Interior;
        case CapProp::Borrows:
            return m_Borrows;
        case CapProp::MutableBorrows:
            return m_MutableBorrows;
        case CapProp::LoanDrop:
            return m_LoanDrop;
        case CapProp::Share:
            return m_Share;
        case CapProp::Transfer:
            return m_Transfer;
        case CapProp::ReloadSafe:
            return m_ReloadSafe;
        case CapProp::Plain:
            return m_Plain;
        case CapProp::ZeroValid:
            return m_ZeroValid;
        case CapProp::NullableZeroValid:
            return m_NullableZeroValid;
        case CapProp::LinearRoot:
        case CapProp::Count:
            return false;
        }
        return false;
    }

    constexpr void Set(CapProp prop, bool value) noexcept
    {
        switch (prop)
        {
        case CapProp::Copyable:
            m_Copyable = value;
            return;
        case CapProp::Cleanup:
            m_Cleanup = value;
            return;
        case CapProp::Results:
            m_Results = value;
            return;
        case CapProp::Linear:
            m_Linear = value;
            return;
        case CapProp::ReleasedLinear:
            m_ReleasedLinear = value;
            return;
        case CapProp::Interior:
            m_Interior = value;
            return;
        case CapProp::Borrows:
            m_Borrows = value;
            return;
        case CapProp::MutableBorrows:
            m_MutableBorrows = value;
            return;
        case CapProp::LoanDrop:
            m_LoanDrop = value;
            return;
        case CapProp::Share:
            m_Share = value;
            return;
        case CapProp::Transfer:
            m_Transfer = value;
            return;
        case CapProp::ReloadSafe:
            m_ReloadSafe = value;
            return;
        case CapProp::Plain:
            m_Plain = value;
            return;
        case CapProp::ZeroValid:
            m_ZeroValid = value;
            return;
        case CapProp::NullableZeroValid:
            m_NullableZeroValid = value;
            return;
        case CapProp::LinearRoot:
        case CapProp::Count:
            return;
        }
    }

    // Copy requires every stored part to copy. Cleanup needs only one.
    // Stop when further parts cannot change either answer.
    void Include(const Type& field);

    // Combine child capabilities for one composite Type node without re-walking
    // children.
    static auto Combine(const Type& type, const Caps* elementCaps, const Caps* errorCaps) -> Caps;

    // Evaluate full capability bitset for any Type.
    static auto Of(const Type& type) -> Caps;
};

// Monotone boolean DAG node for generic template capability formulas over
// argument properties.
struct CapFormulaNode
{
    enum class Op : uint8_t
    {
        ConstFalse = 0,
        ConstTrue = 1,
        Param = 2,
        ParamIsOptional = 3,
        ParamNotOptional = 4,
        ParamNotLinear = 5,
        And = 6,
        Or = 7,
    };
    Op m_Op = Op::ConstFalse;
    uint8_t m_Prop = 0;
    uint16_t m_ParamIndex = 0;
    uint32_t m_Lhs = 0;
    uint32_t m_Rhs = 0;
};

// Hash-consed shared formula DAG across a Program or validated snapshot.
class CapFormulaGraph
{
    struct NodeKey
    {
        uint8_t m_Op = 0;
        uint8_t m_Prop = 0;
        uint16_t m_ParamIndex = 0;
        uint32_t m_Lhs = 0;
        uint32_t m_Rhs = 0;
        auto operator==(const NodeKey&) const -> bool = default;
    };
    struct NodeKeyHash
    {
        auto operator()(const NodeKey& k) const noexcept -> size_t
        {
            uint64_t h = static_cast<uint64_t>(k.m_Op) | (static_cast<uint64_t>(k.m_Prop) << 8U) |
                         (static_cast<uint64_t>(k.m_ParamIndex) << 16U) | (static_cast<uint64_t>(k.m_Lhs) << 32U);
            h ^= static_cast<uint64_t>(k.m_Rhs) * 0x9e3779b97f4a7c15ULL;
            h ^= h >> 33U;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33U;
            return static_cast<size_t>(h);
        }
    };
    std::unordered_map<NodeKey, uint32_t, NodeKeyHash> m_InternMap;

public:
    static constexpr uint32_t k_False = 0;
    static constexpr uint32_t k_True = 1;
    std::vector<CapFormulaNode> m_Nodes;

    CapFormulaGraph();
    auto MakeParam(uint16_t paramIndex, CapProp prop) -> uint32_t;
    auto MakeParamOpt(uint16_t paramIndex, bool isOpt) -> uint32_t;
    auto MakeParamNotLinear(uint16_t paramIndex) -> uint32_t;
    auto MakeAnd(uint32_t a, uint32_t b) -> uint32_t;
    auto MakeOr(uint32_t a, uint32_t b) -> uint32_t;
    auto InternNode(const CapFormulaNode& node) -> uint32_t;

    auto Substitute(const CapFormulaGraph& src, uint32_t id,
                    const std::vector<std::array<uint32_t, k_CapPropCount>>& argFormulas,
                    const std::vector<uint32_t>& argIsOpt, const std::vector<uint32_t>& argNotOpt,
                    std::unordered_map<uint32_t, uint32_t>& memo) -> uint32_t;

    auto Eval(uint32_t id, const std::vector<Caps>& argCaps, const std::vector<uint8_t>& argIsOpt,
              std::vector<uint8_t>& memo, size_t* evalCount = nullptr) const -> bool;

    [[nodiscard]]
    auto UniqueEdges() const noexcept -> size_t;
};

struct CapFormulas
{
    bool m_Valid = false;
    std::shared_ptr<const CapFormulaGraph> m_Graph;
    std::array<uint32_t, k_CapPropCount> m_Props{};

    auto EvalAll(const std::vector<Type>& args, size_t* evalCount = nullptr) const -> std::array<bool, k_CapPropCount>;
    [[nodiscard]]
    auto CanonicalText() const -> std::string;
};

} // namespace Agni
