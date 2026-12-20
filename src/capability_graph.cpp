#include "capability_graph.hpp"

#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "sema/capability/InstanceTraits.hpp"
#include "sema/capability/TemplateFormulas.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace Agni {

using namespace CapabilityDetail;

bool instance_linear_root(const Structure& instance, bool declared_linear) {
    return DeriveLinearRoot(instance, declared_linear);
}

void settle_instance_traits(Structure& instance, bool no_padding, bool strict_promises) {
    SettleInstanceTraitsImpl(instance, *instance.m_Type.m_Traits, no_padding, strict_promises);
}

void settle_instance_traits(Enumeration& instance, bool strict_promises) {
    SettleInstanceTraitsImpl(instance, *instance.m_Type.m_Traits, false, strict_promises);
}

void settle_fields(Structure& structure, bool no_padding, bool strict_promises) {
    SettleTraitsDirect(*structure.m_Type.m_Traits, structure, false, no_padding, strict_promises);
    ApplyInstanceOverrides(*structure.m_Type.m_Traits, structure);
}

bool marker_override_is_redundant(const Structure& item, CapProp prop) {
    return MarkerOverrideIsRedundantImpl(item, prop);
}

bool marker_override_is_redundant(const Enumeration& item, CapProp prop) {
    return MarkerOverrideIsRedundantImpl(item, prop);
}


void CapabilityGraph::add(Structure& structure, bool interior, bool no_padding) {
    entries.push_back({&structure, interior, no_padding});
}

void CapabilityGraph::add(Enumeration& enumeration) {
    entries.push_back({&enumeration, false, false});
}

CapabilityGraph::Work CapabilityGraph::settle() const {
    Work work;
    work.nodes = entries.size();
    work.prop_nodes = entries.size() * k_SolverProps;
    if (entries.empty()) {
        return work;
    }

    std::unordered_map<const TypeTraits*, size_t> writers;
    writers.reserve(entries.size());
    for (size_t id = 0; id < entries.size(); ++id) {
        const auto& entry = entries[id];
        std::visit(
            [&](auto* item) {
                const auto inserted = writers.emplace(item->m_Type.m_Traits.get(), id).second;
                assert(inserted);
                (void)inserted;
                SeedItem(*item, entry.interior, entry.no_padding);
            },
            entry.item);
    }

    std::vector<PropNode> pnodes(work.prop_nodes);
    std::vector<ItemNode> inodes(work.nodes);
    auto add_prop_edge = [&](size_t from_v, size_t to_v) {
        if (from_v == to_v) {
            return;
        }
        auto& inp = pnodes[from_v];
        if (inp.m_LastReader != to_v) {
            inp.m_LastReader = to_v;
            pnodes[to_v].m_Inputs.push_back(from_v);
            inp.m_Readers.push_back(to_v);
            ++work.prop_edges;
        }
        const size_t from_item = from_v / k_SolverProps;
        const size_t to_item = to_v / k_SolverProps;
        if (from_item != to_item) {
            auto& i_inp = inodes[from_item];
            if (i_inp.m_LastReader != to_item) {
                i_inp.m_LastReader = to_item;
                inodes[to_item].m_Inputs.push_back(from_item);
                i_inp.m_Readers.push_back(to_item);
                ++work.edges;
            }
        }
    };

    auto add_type_edges = [&](const Type& type, size_t reader_id, CapProp reader_prop,
                              CapProp query_prop) {
        const size_t to_v = PropVertex(reader_id, reader_prop);
        WalkTypeProp(
            type, query_prop,
            [&](const Type& nominal, CapProp target_prop) {
                if (!nominal.m_Traits) {
                    return;
                }
                const auto wit = writers.find(nominal.m_Traits.get());
                if (wit == writers.end()) {
                    return;
                }
                if (target_prop == CapProp::LoanDrop) {
                    add_prop_edge(PropVertex(wit->second, CapProp::Borrows), to_v);
                    add_prop_edge(PropVertex(wit->second, CapProp::LoanDrop), to_v);
                } else if (target_prop != CapProp::NullableZeroValid) {
                    add_prop_edge(PropVertex(wit->second, target_prop), to_v);
                }
            },
            [](const Type&, CapProp) {});
    };

    for (size_t id = 0; id < entries.size(); ++id) {
        std::visit(
            [&](auto* item) {
                const auto* root = RootDecl(*item);
                const auto& traits = *item->m_Type.m_Traits;

                // Intra-item property dependencies.
                add_prop_edge(PropVertex(id, CapProp::LinearRoot),
                              PropVertex(id, CapProp::Linear));
                add_prop_edge(PropVertex(id, CapProp::LinearRoot),
                              PropVertex(id, CapProp::Copyable));
                if constexpr (requires { item->m_Tuple; }) {
                    if (item->m_Tuple) {
                        add_prop_edge(PropVertex(id, CapProp::Borrows),
                                      PropVertex(id, CapProp::ReloadSafe));
                        EachField(*item, [&](const Type& f) {
                            add_type_edges(f, id, CapProp::Borrows, CapProp::Borrows);
                        });
                    }
                }

                // LinearRoot & ReleasedLinear instance_args edges.
                if (item->m_InstanceOf) {
                    const auto& declared = item->m_InstanceOf->m_Generics;
                    for (size_t i = 0; i < declared.size() && i < item->m_InstanceArgs.size(); ++i) {
                        if (declared[i].m_Linear) {
                            add_type_edges(item->m_InstanceArgs[i], id, CapProp::LinearRoot,
                                           CapProp::Linear);
                        }
                        if (traits.m_Destructor && !IsViewType(*item) && !traits.m_NeverDrops) {
                            add_type_edges(item->m_InstanceArgs[i], id, CapProp::ReleasedLinear,
                                           CapProp::ReleasedLinear);
                        }
                    }
                }

                // Field edges per property.
                EachField(*item, [&](const Type& f) {
                    add_type_edges(f, id, CapProp::Copyable, CapProp::Copyable);
                    if (!traits.m_NeverDrops) {
                        add_type_edges(f, id, CapProp::Cleanup, CapProp::Cleanup);
                        if (DropFnReleases(traits, f)) {
                            add_type_edges(f, id, CapProp::ReleasedLinear, CapProp::Linear);
                        } else {
                            add_type_edges(f, id, CapProp::Linear, CapProp::Linear);
                        }
                        add_type_edges(f, id, CapProp::ReleasedLinear, CapProp::ReleasedLinear);
                        add_type_edges(f, id, CapProp::LoanDrop, CapProp::LoanDrop);
                    }
                    add_type_edges(f, id, CapProp::Results, CapProp::Results);
                    add_type_edges(f, id, CapProp::Interior, CapProp::Interior);
                    add_type_edges(f, id, CapProp::MutableBorrows, CapProp::MutableBorrows);
                    add_type_edges(f, id, CapProp::Plain, CapProp::Plain);
                    add_type_edges(f, id, CapProp::ZeroValid, CapProp::ZeroValid);
                });

                // Marker edges (Share, Transfer, ReloadSafe).
                auto add_override_edges = [&](CapProp reader_prop,
                                              const std::vector<uint8_t>& needs) {
                    static constexpr std::pair<CapProp, uint8_t> table[] = {
                        {CapProp::Share, k_MarkerNeedShare},
                        {CapProp::Transfer, k_MarkerNeedTransfer},
                        {CapProp::ReloadSafe, k_MarkerNeedReloadSafe},
                        {CapProp::Copyable, k_MarkerNeedCopy},
                        {CapProp::Plain, k_MarkerNeedPlain},
                    };
                    for (size_t i = 0; i < needs.size() && i < item->m_InstanceArgs.size(); ++i) {
                        for (const auto& [req_prop, bit] : table) {
                            if (needs[i] & bit) {
                                add_type_edges(item->m_InstanceArgs[i], id, reader_prop, req_prop);
                            }
                        }
                    }
                };
                if (strict_promises && root->m_PublicSymbol && !IsTupleDecl(*root) &&
                    item->m_InstanceOf) {
                    if (root->m_PromisedCopy && !root->m_CopyNeeds.empty()) {
                        add_override_edges(CapProp::Copyable, root->m_CopyNeeds);
                    } else if (!root->m_PromisedCopy && root->m_PromisedPlain &&
                               !root->m_PlainNeeds.empty()) {
                        add_override_edges(CapProp::Copyable, root->m_PlainNeeds);
                    }
                    if (root->m_PromisedPlain && !root->m_PlainNeeds.empty()) {
                        add_override_edges(CapProp::Plain, root->m_PlainNeeds);
                    }
                }

                if constexpr (requires { item->m_AsyncFn; }) {
                    if (root->m_AsyncFn) {
                        for (size_t i = 0; i < root->m_AsyncFn->m_Parameters.size(); ++i) {
                            const Type* pt = &root->m_AsyncFn->m_Parameters[i].m_Type;
                            if (item->m_InstanceOf) {
                                if (!item->m_AsyncSlots.empty() && i >= item->m_AsyncSlots.size()) {
                                    continue;
                                }
                                const size_t idx =
                                    item->m_AsyncSlots.empty() ? i : item->m_AsyncSlots[i].m_Value;
                                if (idx < item->m_Fields.size()) {
                                    pt = &item->m_Fields[idx].m_Type;
                                }
                            }
                            add_type_edges(*pt, id, CapProp::Share, CapProp::Share);
                            add_type_edges(*pt, id, CapProp::Transfer, CapProp::Transfer);
                        }
                    } else {
                        if (root->m_UnsafeShare) {
                            add_override_edges(CapProp::Share, root->m_ShareNeeds);
                        } else {
                            EachField(*item, [&](const Type& f) {
                                add_type_edges(f, id, CapProp::Share, CapProp::Share);
                            });
                        }
                        if (root->m_UnsafeTransfer) {
                            add_override_edges(CapProp::Transfer, root->m_TransferNeeds);
                        } else {
                            EachField(*item, [&](const Type& f) {
                                add_type_edges(f, id, CapProp::Transfer, CapProp::Transfer);
                            });
                        }
                    }
                } else {
                    if (root->m_UnsafeShare) {
                        add_override_edges(CapProp::Share, root->m_ShareNeeds);
                    } else {
                        EachField(*item, [&](const Type& f) {
                            add_type_edges(f, id, CapProp::Share, CapProp::Share);
                        });
                    }
                    if (root->m_UnsafeTransfer) {
                        add_override_edges(CapProp::Transfer, root->m_TransferNeeds);
                    } else {
                        EachField(*item, [&](const Type& f) {
                            add_type_edges(f, id, CapProp::Transfer, CapProp::Transfer);
                        });
                    }
                }

                if (root->m_UnsafeReloadSafe) {
                    add_override_edges(CapProp::ReloadSafe, root->m_ReloadSafeNeeds);
                } else {
                    EachField(*item, [&](const Type& f) {
                        add_type_edges(f, id, CapProp::ReloadSafe, CapProp::ReloadSafe);
                    });
                }
            },
            entries[id].item);
    }

    work.components = CountItemComponents(inodes);

    const auto p_order = PostorderReaders(pnodes);
    struct QueueEntry {
        size_t v = 0;
        size_t wave = 0;
    };
    std::vector<QueueEntry> queue;
    std::vector<size_t> item_last_wave(entries.size(), SIZE_MAX);
    size_t next_wave = 0;

    for (const size_t root_v : std::views::reverse(p_order)) {
        if (pnodes[root_v].m_Component != 0) {
            continue;
        }
        ++work.prop_components;
        const size_t base_wave = next_wave;
        size_t max_wave = base_wave;
        auto enqueue = [&](size_t v, size_t w) {
            pnodes[v].m_Component = work.prop_components;
            pnodes[v].m_Queued = true;
            queue.push_back({v, w});
            if (w > max_wave) {
                max_wave = w;
            }
        };
        queue.clear();
        enqueue(root_v, base_wave);
        for (size_t i = 0; i < queue.size(); ++i) {
            for (const size_t inp : pnodes[queue[i].v].m_Inputs) {
                if (pnodes[inp].m_Component == 0) {
                    enqueue(inp, base_wave);
                }
            }
        }
        // Within an SCC, group item evaluation waves across inter-item edges so
        // acyclic passes count 1 evaluation/item and intra-item prop updates stay in the same wave.
        for (size_t i = 0; i < queue.size(); ++i) {
            const auto [v, w] = queue[i];
            pnodes[v].m_Queued = false;
            const size_t id = v / k_SolverProps;
            const CapProp prop = static_cast<CapProp>(v % k_SolverProps);
            if (prop == CapProp::NullableZeroValid) {
                continue;
            }
            ++work.prop_evaluations;
            if (w == base_wave) {
                if (item_last_wave[id] == SIZE_MAX) {
                    item_last_wave[id] = w;
                    ++work.evaluations;
                }
            } else if (item_last_wave[id] != w) {
                item_last_wave[id] = w;
                ++work.evaluations;
            }
            const auto& entry = entries[id];
            const bool changed = std::visit(
                [&](auto* item) {
                    return EvaluateProp(*item, prop, entry.interior, entry.no_padding,
                                         strict_promises);
                },
                entry.item);
            if (changed) {
                for (const size_t reader : pnodes[v].m_Readers) {
                    if (pnodes[reader].m_Component == work.prop_components &&
                        !pnodes[reader].m_Queued) {
                        const size_t rw = (reader / k_SolverProps == id) ? w : (w + 1);
                        enqueue(reader, rw);
                    }
                }
            }
        }
        next_wave = max_wave + 1;
    }

    if (formula_graph) {
        std::vector<std::variant<Structure*, Enumeration*>> items;
        items.reserve(entries.size());
        for (const auto& e : entries) {
            items.push_back(e.item);
        }
        BuildTemplateFormulas(items, writers, formula_graph, strict_promises);
        work.formula_nodes = formula_graph->m_Nodes.size();
        work.formula_edges = formula_graph->UniqueEdges();
    }

    return work;
}
} // namespace Agni
