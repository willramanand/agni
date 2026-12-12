#pragma once

#include <cstddef>
#include <variant>
#include <vector>

namespace crux {
struct Structure;
struct Enumeration;

// Signatures need provisional answers. Instances made later, including
// generated closures and tuples, use the same field rules.
bool instance_linear_root(const Structure& instance, bool declared_linear);
void settle_instance_traits(Structure& instance);
void settle_instance_traits(Enumeration& instance);
void settle_fields(Structure& structure);

// One signature phase, after layout validation and before body workers.
// The program owns the declaration and canonical specialization objects.
class CapabilityGraph {
    struct Entry {
        std::variant<Structure*, Enumeration*> item;
        bool interior;
    };
    std::vector<Entry> entries;

  public:
    struct Work {
        size_t nodes = 0;
        size_t edges = 0;
        size_t components = 0;
        size_t evaluations = 0;
    };

    void add(Structure& structure, bool interior = false);
    void add(Enumeration& enumeration);
    Work settle() const;
};
} // namespace crux
