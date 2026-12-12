#include "capability_graph.hpp"

#include "crux.hpp"

#include <algorithm>
#include <cassert>
#include <ranges>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux {
namespace {
// RF2.d.6 F-044 (D1092): a struct with a `drop fn` does not inherit linearity from an optional
// field (`cmd: Cmd?`): the drop fn can end it (`memory::replace(&mut self.cmd, null)`), and the
// drop glue stops with P0009 if it is still set afterwards. Non-optional linear fields still
// make the struct linear (a `&mut self` drop fn cannot consume them).
static bool drop_fn_releases(const TypeTraits& traits, const Type& field) {
    return traits.destructor && !traits.enumeration && field.form == Type::Optional;
}
template <typename Item, typename Visit> void each_field(const Item& item, const Visit& visit) {
    if constexpr (requires { item.fields; }) {
        for (const auto& field : item.fields) {
            visit(field.type);
        }
    } else {
        for (const auto& variant : item.variants) {
            for (const auto& field : variant.fields) {
                visit(field.type);
            }
        }
    }
}

template <typename Item> void settle_traits(TypeTraits& traits, const Item& item) {
    // c5 slice 5: an instance of a template with a destructor runs it (drop glue per instance).
    auto storage = Caps::aggregate(traits.destructor, traits.linear_root);
    traits.results = false;
    traits.linear = traits.linear_root;
    traits.released_linear = false;
    traits.interior = traits.interior_root;
    traits.mutable_borrows = false;
    traits.loan_drop = false;
    each_field(item, [&](const Type& t) {
        traits.mutable_borrows = traits.mutable_borrows || t.contains_mutable_borrow();
        traits.loan_drop = traits.loan_drop || (!traits.never_drops && t.drop_reads_loans());
        if (traits.never_drops) {
            storage.copyable = storage.copyable && t.copyable();
        } else {
            storage.include(t);
        }
        traits.results = traits.results || t.contains_result();
        traits.linear = traits.linear || (!traits.never_drops && t.contains_linear() &&
                                          !drop_fn_releases(traits, t));
        traits.released_linear =
            traits.released_linear ||
            (!traits.never_drops && ((t.contains_linear() && drop_fn_releases(traits, t)) ||
                                     t.contains_released_linear()));
        traits.interior = traits.interior || t.contains_interior_mut();
    });
    traits.copyable = storage.copyable;
    traits.cleanup = storage.cleanup;
}
// Struct-instance traits the fields alone do not tell, applied after every settle_traits of an
// instance (make_instance and the signature-phase fixpoint alike): a once-closure env never
// copies; an operation (R9 s5) never copies and drops its frame, whose fields are only the
// borrowed parameters until it is laid out.
static void apply_instance_overrides(TypeTraits& traits, const Structure& template_struct) {
    if (template_struct.closure_once) {
        traits.copyable = false;
    }
    if (template_struct.async_fn) {
        traits.copyable = false;
        traits.cleanup = true;
        // Like a non-generic frame, a generated instance owns its rollback.
        // A substituted linear T adds no second obligation on the operation.
        traits.released_linear = true;
        traits.linear_root = false;
        traits.linear = false;
    }
}
// DF.4a (spec 9 Linear): an instance of a `linear struct` (`declared_linear`), or one whose
// `<linear T>` argument is linear whether or not a field holds it (D869), is itself linear.
template <typename Instance>
bool derive_linear_root(const Instance& instance, bool declared_linear) {
    // RF2.d.6 F-044 (D1093): a `ref struct` / `ref enum` borrows rather than owns, so its
    // `<linear T>` argument alone does not make it linear (`MutexGuard<T>` over a linear T is a
    // view of the mutex); a field holding a linear value by value still does.
    if constexpr (requires { instance.instance_of->ref_struct; }) {
        // A generated closure inherits all parameters in scope, even those
        // absent from its captures. Its fields carry the actual obligations.
        if (instance.instance_of->closure) {
            return declared_linear;
        }
        // D589: a sealed uninitialized slot may be empty. Its element becomes
        // an owned value only when the caller takes it out with assume_init.
        if (instance.instance_of->ref_struct || instance.type.traits->never_drops) {
            return declared_linear;
        }
    } else {
        if (instance.instance_of->ref_enum) {
            return declared_linear;
        }
    }
    const auto& declared = instance.instance_of->generics;
    for (size_t i = 0; i < declared.size() && i < instance.instance_args.size(); ++i) {
        if (declared[i].linear && instance.instance_args[i].contains_linear()) {
            return true;
        }
    }
    return declared_linear;
}
// A destructor can own elements through a raw allocation or uninitialized
// storage. Its fields alone cannot tell whether it must run. Borrowing views
// still inherit cleanup duties from any fields they hold by value.
template <typename Instance>
void settle_instance_traits(const Instance& instance, TypeTraits& traits) {
    const auto& declaration = *instance.instance_of;
    traits.destructor = declaration.destructor != nullptr;
    traits.linear_root = derive_linear_root(instance, declaration.linear);
    bool view;
    if constexpr (requires { instance.fields; }) {
        view = declaration.ref_struct;
        settle_traits(traits, instance);
        apply_instance_overrides(traits, declaration);
    } else {
        view = declaration.ref_enum;
        traits.enumeration = true;
        settle_traits(traits, instance);
    }
    if (traits.destructor && !view && !traits.never_drops) {
        traits.released_linear =
            traits.released_linear ||
            std::ranges::any_of(instance.instance_args, &Type::contains_released_linear);
    }
}

// Only these outputs participate in the fixed point. Declaration metadata,
// parameter bounds and hydrated values outside the graph are inputs.
template <typename Item> void seed(Item& item) {
    auto& traits = *item.type.traits;
    if (item.instance_of) {
        traits.destructor = item.instance_of->destructor != nullptr;
    }
    if constexpr (requires { item.tuple; }) {
        if (item.tuple) {
            traits.borrows = false;
        }
    }
    traits.copyable = true;
    traits.cleanup = false;
    traits.linear_root = false;
    traits.linear = false;
    traits.released_linear = false;
    traits.loan_drop = false;
    traits.results = false;
    traits.interior = false;
    traits.mutable_borrows = false;
}

template <typename Item> bool evaluate(Item& item, bool interior) {
    auto& current = *item.type.traits;
    // Read the previous value even through a self edge. Commit the whole
    // transfer at once so a field cannot observe a half-reset set of bits.
    auto next = current;
    if (item.instance_of) {
        settle_instance_traits(item, next);
    } else {
        next.linear_root = item.linear;
        if constexpr (requires { item.tuple; }) {
            if (item.tuple) {
                next.borrows = std::ranges::any_of(
                    item.fields, [](const Field& field) { return field.type.contains_borrow(); });
                item.ref_struct = next.borrows;
            }
        }
        settle_traits(next, item);
        next.interior = next.interior || interior;
    }
    const bool changed = current.copyable != next.copyable || current.cleanup != next.cleanup ||
                         current.results != next.results || current.interior != next.interior ||
                         current.loan_drop != next.loan_drop || current.linear != next.linear ||
                         current.released_linear != next.released_linear ||
                         current.linear_root != next.linear_root ||
                         current.borrows != next.borrows ||
                         current.mutable_borrows != next.mutable_borrows;
    current = next;
    return changed;
}

struct Node {
    std::vector<size_t> inputs, readers;
    size_t last_reader = SIZE_MAX;
    bool visited = false;
    size_t component = 0;
    bool queued = false;
};

// Walk the union of the field queries' paths. Raw pointers and function
// pointers stop every query. Even a reference can carry a mutable borrow.
// Named types read their own record. Instance arguments enter separately
// because linear roots and destructor duties can outlive a phantom argument.
struct Inputs {
    std::unordered_map<const TypeTraits*, size_t> writers;
    std::unordered_set<const Type*> expanded;
    std::vector<const Type*> pending;

    template <typename Item> void collect(const Item& item, std::vector<Node>& nodes, size_t id) {
        expanded.clear();
        each_field(item, [&](const Type& field) { pending.push_back(&field); });
        if (item.instance_of) {
            for (const auto& arg : item.instance_args) {
                pending.push_back(&arg);
            }
        }
        while (!pending.empty()) {
            const auto* part = pending.back();
            pending.pop_back();
            if (part->pointer() || part->fn_pointer()) {
                continue;
            }
            if (part->traits) {
                const auto writer = writers.find(part->traits.get());
                if (writer != writers.end()) {
                    auto& input = nodes[writer->second];
                    if (input.last_reader != id) {
                        input.last_reader = id;
                        nodes[id].inputs.push_back(writer->second);
                        input.readers.push_back(id);
                    }
                }
            }
            if ((part->element || part->error || part->form == Type::Tuple) &&
                !expanded.insert(part).second) {
                continue;
            }
            if (part->element) {
                pending.push_back(part->element.get());
            }
            if (part->error) {
                pending.push_back(part->error.get());
            }
            if (part->form == Type::Tuple && part->params) {
                for (const auto& member : *part->params) {
                    pending.push_back(&member);
                }
            }
        }
    }
};

// Kosaraju, first on reverse edges. The second walk can then solve inputs
// before their readers. Keep both walks off the compiler's call stack.
std::vector<size_t> reader_postorder(std::vector<Node>& nodes) {
    struct Frame {
        size_t id, next;
    };
    std::vector<Frame> stack;
    std::vector<size_t> order;
    order.reserve(nodes.size());
    for (size_t id = 0; id < nodes.size(); ++id) {
        if (nodes[id].visited) {
            continue;
        }
        nodes[id].visited = true;
        stack.push_back({id, 0});
        while (!stack.empty()) {
            auto& [current, next] = stack.back();
            const auto& readers = nodes[current].readers;
            if (next == readers.size()) {
                order.push_back(current);
                stack.pop_back();
            } else {
                const size_t reader = readers[next++];
                if (!nodes[reader].visited) {
                    nodes[reader].visited = true;
                    stack.push_back({reader, 0});
                }
            }
        }
    }
    return order;
}
} // namespace

bool instance_linear_root(const Structure& instance, bool declared_linear) {
    return derive_linear_root(instance, declared_linear);
}

void settle_instance_traits(Structure& instance) {
    settle_instance_traits(instance, *instance.type.traits);
}

void settle_instance_traits(Enumeration& instance) {
    settle_instance_traits(instance, *instance.type.traits);
}

void settle_fields(Structure& structure) {
    settle_traits(*structure.type.traits, structure);
}

void CapabilityGraph::add(Structure& structure, bool interior) {
    entries.push_back({&structure, interior});
}

void CapabilityGraph::add(Enumeration& enumeration) {
    entries.push_back({&enumeration, false});
}

CapabilityGraph::Work CapabilityGraph::settle() const {
    Work work;
    work.nodes = entries.size();
    std::vector<Node> nodes(work.nodes);
    {
        // Each resolved declaration or instance owns a fresh writable
        // record. Match reads to those writes only for this phase. Equal
        // spellings or interned snapshot values do not identify nodes.
        Inputs inputs;
        inputs.writers.reserve(work.nodes);
        for (size_t id = 0; id < work.nodes; ++id) {
            std::visit(
                [&](auto* item) {
                    const auto inserted =
                        inputs.writers.emplace(item->type.traits.get(), id).second;
                    assert(inserted);
                    (void)inserted;
                    seed(*item);
                },
                entries[id].item);
        }
        for (size_t id = 0; id < work.nodes; ++id) {
            std::visit([&](auto* item) { inputs.collect(*item, nodes, id); }, entries[id].item);
            work.edges += nodes[id].inputs.size();
        }
    }
    const auto order = reader_postorder(nodes);
    std::vector<size_t> queue;
    for (const size_t root : std::views::reverse(order)) {
        if (nodes[root].component != 0) {
            continue;
        }
        ++work.components;
        auto enqueue = [&](size_t id) {
            nodes[id].component = work.components;
            nodes[id].queued = true;
            queue.push_back(id);
        };
        queue.clear();
        enqueue(root);
        for (size_t i = 0; i < queue.size(); ++i) {
            for (size_t input : nodes[queue[i]].inputs) {
                if (nodes[input].component == 0) {
                    enqueue(input);
                }
            }
        }
        // Acyclic nodes run once. Only a change within a component can
        // invalidate a reader that has already run.
        for (size_t i = 0; i < queue.size(); ++i) {
            const size_t id = queue[i];
            nodes[id].queued = false;
            const auto& entry = entries[id];
            ++work.evaluations;
            if (std::visit([&](auto* item) { return evaluate(*item, entry.interior); },
                           entry.item)) {
                for (size_t reader : nodes[id].readers) {
                    if (nodes[reader].component == work.components && !nodes[reader].queued) {
                        enqueue(reader);
                    }
                }
            }
        }
    }
    return work;
}
} // namespace crux
