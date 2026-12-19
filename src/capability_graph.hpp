#pragma once

#include "language/capabilities.h"

#include <cstddef>
#include <memory>
#include <variant>
#include <vector>

namespace crux {
struct Structure;
struct Enumeration;

// Signatures need provisional answers. Instances made later, including
// generated closures and tuples, use the same field rules.
bool instance_linear_root(const Structure& instance, bool declared_linear);
void settle_instance_traits(Structure& instance, bool no_padding = false,
                            bool strict_promises = false);
void settle_instance_traits(Enumeration& instance, bool strict_promises = false);
void settle_fields(Structure& structure, bool no_padding = false, bool strict_promises = false);
bool marker_override_is_redundant(const Structure& item, CapProp prop);
bool marker_override_is_redundant(const Enumeration& item, CapProp prop);
bool strict_capability_promises_enabled();
bool preview_capability_promises_enabled();

// One signature phase, after layout validation and before body workers.
// The program owns the declaration and canonical specialization objects.
class CapabilityGraph {
    struct Entry {
        std::variant<Structure*, Enumeration*> item;
        bool interior;
        bool no_padding;
    };
    std::vector<Entry> entries;
    std::shared_ptr<CapFormulaGraph> formula_graph;
    bool strict_promises = false;

  public:
    struct Work {
        size_t nodes = 0;
        size_t edges = 0;
        size_t components = 0;
        size_t evaluations = 0;
        size_t prop_nodes = 0;
        size_t prop_edges = 0;
        size_t prop_components = 0;
        size_t prop_evaluations = 0;
        size_t formula_nodes = 0;
        size_t formula_edges = 0;
    };

    void set_formula_graph(std::shared_ptr<CapFormulaGraph> graph) {
        formula_graph = std::move(graph);
    }
    void set_strict_promises(bool strict) noexcept {
        strict_promises = strict;
    }
    void add(Structure& structure, bool interior = false, bool no_padding = false);
    void add(Enumeration& enumeration);
    Work settle() const;
};
} // namespace crux
