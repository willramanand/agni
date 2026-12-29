#pragma once

#include "language/Capabilities.hpp"

#include <cstddef>
#include <memory>
#include <variant>
#include <vector>

namespace Agni
{
struct Structure;
struct Enumeration;

// Signatures need provisional answers. Instances made later, including
// generated closures and tuples, use the same field rules.
auto InstanceLinearRoot(const Structure& instance, bool declaredLinear) -> bool;
void SettleInstanceTraits(Structure const& instance, bool noPadding = false, bool strictPromises = false);
void SettleInstanceTraits(Enumeration const& instance, bool strictPromises = false);
void SettleFields(Structure const& structure, bool noPadding = false, bool strictPromises = false);
auto MarkerOverrideIsRedundant(const Structure& item, CapProp prop) -> bool;
auto MarkerOverrideIsRedundant(const Enumeration& item, CapProp prop) -> bool;

// One signature phase, after layout validation and before body workers.
// The program owns the declaration and canonical specialization objects.
class CapabilityGraph
{
    struct Entry
    {
        std::variant<Structure*, Enumeration*> m_Item;
        bool m_Interior = false;
        bool m_NoPadding = false;
    };
    std::vector<Entry> m_Entries;
    std::shared_ptr<CapFormulaGraph> m_FormulaGraph;
    bool m_StrictPromises = false;

public:
    struct Work
    {
        size_t m_Nodes = 0;
        size_t m_Edges = 0;
        size_t m_Components = 0;
        size_t m_Evaluations = 0;
        size_t m_PropNodes = 0;
        size_t m_PropEdges = 0;
        size_t m_PropComponents = 0;
        size_t m_PropEvaluations = 0;
        size_t m_FormulaNodes = 0;
        size_t m_FormulaEdges = 0;
    };

    void SetFormulaGraph(std::shared_ptr<CapFormulaGraph> graph)
    {
        m_FormulaGraph = std::move(graph);
    }
    void SetStrictPromises(bool strict) noexcept
    {
        m_StrictPromises = strict;
    }
    void Add(Structure& structure, bool interior = false, bool noPadding = false);
    void Add(Enumeration& enumeration);
    [[nodiscard]]
    auto Settle() const -> Work;
};
} // namespace Agni
