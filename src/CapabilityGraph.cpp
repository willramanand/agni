#include "CapabilityGraph.hpp"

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

namespace Agni
{

using namespace CapabilityDetail;

auto InstanceLinearRoot(const Structure& instance, bool declaredLinear) -> bool
{
    return DeriveLinearRoot(instance, declaredLinear);
}

void SettleInstanceTraits(Structure const& instance, bool noPadding, bool strictPromises)
{
    SettleInstanceTraitsImpl(instance, *instance.m_Type.m_Traits, noPadding, strictPromises);
}

void SettleInstanceTraits(Enumeration const& instance, bool strictPromises)
{
    SettleInstanceTraitsImpl(instance, *instance.m_Type.m_Traits, false, strictPromises);
}

void SettleFields(Structure const& structure, bool noPadding, bool strictPromises)
{
    SettleTraitsDirect(*structure.m_Type.m_Traits, structure, false, noPadding, strictPromises);
    ApplyInstanceOverrides(*structure.m_Type.m_Traits, structure);
}

auto MarkerOverrideIsRedundant(const Structure& item, CapProp prop) -> bool
{
    return MarkerOverrideIsRedundantImpl(item, prop);
}

auto MarkerOverrideIsRedundant(const Enumeration& item, CapProp prop) -> bool
{
    return MarkerOverrideIsRedundantImpl(item, prop);
}

void CapabilityGraph::Add(Structure& structure, bool interior, bool noPadding)
{
    m_Entries.push_back({&structure, interior, noPadding});
}

void CapabilityGraph::Add(Enumeration& enumeration)
{
    m_Entries.push_back({&enumeration, false, false});
}

auto CapabilityGraph::Settle() const -> CapabilityGraph::Work
{
    Work work;
    work.m_Nodes = m_Entries.size();
    work.m_PropNodes = m_Entries.size() * k_SolverProps;
    if (m_Entries.empty())
    {
        return work;
    }

    std::unordered_map<const TypeTraits*, size_t> writers;
    writers.reserve(m_Entries.size());
    for (size_t id = 0; id < m_Entries.size(); ++id)
    {
        const auto& entry = m_Entries[id];
        std::visit(
            [&](auto* item)
            {
                const auto k_Inserted = writers.emplace(item->m_Type.m_Traits.get(), id).second;
                assert(k_Inserted);
                (void)k_Inserted;
                SeedItem(*item, entry.m_Interior, entry.m_NoPadding);
            },
            entry.m_Item);
    }

    std::vector<PropNode> pnodes(work.m_PropNodes);
    std::vector<ItemNode> inodes(work.m_Nodes);
    auto addPropEdge = [&](size_t fromV, size_t toV)
    {
        if (fromV == toV)
        {
            return;
        }
        auto& inp = pnodes[fromV];
        if (inp.m_LastReader != toV)
        {
            inp.m_LastReader = toV;
            pnodes[toV].m_Inputs.push_back(fromV);
            inp.m_Readers.push_back(toV);
            ++work.m_PropEdges;
        }
        const size_t k_FromItem = fromV / k_SolverProps;
        const size_t k_ToItem = toV / k_SolverProps;
        if (k_FromItem != k_ToItem)
        {
            auto& iInp = inodes[k_FromItem];
            if (iInp.m_LastReader != k_ToItem)
            {
                iInp.m_LastReader = k_ToItem;
                inodes[k_ToItem].m_Inputs.push_back(k_FromItem);
                iInp.m_Readers.push_back(k_ToItem);
                ++work.m_Edges;
            }
        }
    };

    auto addTypeEdges = [&](const Type& type, size_t readerId, CapProp readerProp, CapProp queryProp)
    {
        const size_t k_ToV = PropVertex(readerId, readerProp);
        WalkTypeProp(
            type, queryProp,
            [&](const Type& nominal, CapProp targetProp)
            {
                if (!nominal.m_Traits)
                {
                    return;
                }
                const auto k_Wit = writers.find(nominal.m_Traits.get());
                if (k_Wit == writers.end())
                {
                    return;
                }
                if (targetProp == CapProp::LoanDrop)
                {
                    addPropEdge(PropVertex(k_Wit->second, CapProp::Borrows), k_ToV);
                    addPropEdge(PropVertex(k_Wit->second, CapProp::LoanDrop), k_ToV);
                }
                else if (targetProp != CapProp::NullableZeroValid)
                {
                    addPropEdge(PropVertex(k_Wit->second, targetProp), k_ToV);
                }
            },
            [](const Type&, CapProp)
            {
            });
    };

    for (size_t id = 0; id < m_Entries.size(); ++id)
    {
        std::visit(
            [&](auto* item)
            {
                const auto* root = RootDecl(*item);
                const auto& traits = *item->m_Type.m_Traits;

                // Intra-item property dependencies.
                addPropEdge(PropVertex(id, CapProp::LinearRoot), PropVertex(id, CapProp::Linear));
                addPropEdge(PropVertex(id, CapProp::LinearRoot), PropVertex(id, CapProp::Copyable));
                if constexpr (requires { item->m_Tuple; })
                {
                    if (item->m_Tuple)
                    {
                        addPropEdge(PropVertex(id, CapProp::Borrows), PropVertex(id, CapProp::ReloadSafe));
                        EachField(*item,
                                  [&](const Type& f)
                                  {
                                      addTypeEdges(f, id, CapProp::Borrows, CapProp::Borrows);
                                  });
                    }
                }

                // LinearRoot & ReleasedLinear instance_args edges.
                if (item->m_InstanceOf)
                {
                    const auto& declared = item->m_InstanceOf->m_Generics;
                    for (size_t i = 0; i < declared.size() && i < item->m_InstanceArgs.size(); ++i)
                    {
                        if (declared[i].m_Linear)
                        {
                            addTypeEdges(item->m_InstanceArgs[i], id, CapProp::LinearRoot, CapProp::Linear);
                        }
                        if (traits.m_Destructor && !IsViewType(*item) && !traits.m_NeverDrops)
                        {
                            addTypeEdges(item->m_InstanceArgs[i], id, CapProp::ReleasedLinear, CapProp::ReleasedLinear);
                        }
                    }
                }

                // Field edges per property.
                EachField(*item,
                          [&](const Type& f)
                          {
                              addTypeEdges(f, id, CapProp::Copyable, CapProp::Copyable);
                              if (!traits.m_NeverDrops)
                              {
                                  addTypeEdges(f, id, CapProp::Cleanup, CapProp::Cleanup);
                                  if (DropFnReleases(traits, f))
                                  {
                                      addTypeEdges(f, id, CapProp::ReleasedLinear, CapProp::Linear);
                                  }
                                  else
                                  {
                                      addTypeEdges(f, id, CapProp::Linear, CapProp::Linear);
                                  }
                                  addTypeEdges(f, id, CapProp::ReleasedLinear, CapProp::ReleasedLinear);
                                  addTypeEdges(f, id, CapProp::LoanDrop, CapProp::LoanDrop);
                              }
                              addTypeEdges(f, id, CapProp::Results, CapProp::Results);
                              addTypeEdges(f, id, CapProp::Interior, CapProp::Interior);
                              addTypeEdges(f, id, CapProp::MutableBorrows, CapProp::MutableBorrows);
                              addTypeEdges(f, id, CapProp::Plain, CapProp::Plain);
                              addTypeEdges(f, id, CapProp::ZeroValid, CapProp::ZeroValid);
                          });

                // Marker edges (Share, Transfer, ReloadSafe).
                auto const k_AddOverrideEdges = [&](CapProp readerProp, const std::vector<uint8_t>& needs)
                {
                    static constexpr std::pair<CapProp, uint8_t> k_Table[] = {
                        {CapProp::Share, k_MarkerNeedShare},           {CapProp::Transfer, k_MarkerNeedTransfer},
                        {CapProp::ReloadSafe, k_MarkerNeedReloadSafe}, {CapProp::Copyable, k_MarkerNeedCopy},
                        {CapProp::Plain, k_MarkerNeedPlain},
                    };
                    for (size_t i = 0; i < needs.size() && i < item->m_InstanceArgs.size(); ++i)
                    {
                        for (const auto& [k_ReqProp, k_Bit] : k_Table)
                        {
                            if (needs[i] & k_Bit)
                            {
                                addTypeEdges(item->m_InstanceArgs[i], id, readerProp, k_ReqProp);
                            }
                        }
                    }
                };
                if (m_StrictPromises && root->m_PublicSymbol && !IsTupleDecl(*root) && item->m_InstanceOf)
                {
                    if (root->m_PromisedCopy && !root->m_CopyNeeds.empty())
                    {
                        k_AddOverrideEdges(CapProp::Copyable, root->m_CopyNeeds);
                    }
                    else if (!root->m_PromisedCopy && root->m_PromisedPlain && !root->m_PlainNeeds.empty())
                    {
                        k_AddOverrideEdges(CapProp::Copyable, root->m_PlainNeeds);
                    }
                    if (root->m_PromisedPlain && !root->m_PlainNeeds.empty())
                    {
                        k_AddOverrideEdges(CapProp::Plain, root->m_PlainNeeds);
                    }
                }

                if constexpr (requires { item->m_AsyncFn; })
                {
                    if (root->m_AsyncFn)
                    {
                        for (size_t i = 0; i < root->m_AsyncFn->m_Parameters.size(); ++i)
                        {
                            const Type* pt = &root->m_AsyncFn->m_Parameters[i].m_Type;
                            if (item->m_InstanceOf)
                            {
                                if (!item->m_AsyncSlots.empty() && i >= item->m_AsyncSlots.size())
                                {
                                    continue;
                                }
                                const size_t k_Idx = item->m_AsyncSlots.empty() ? i : item->m_AsyncSlots[i].m_Value;
                                if (k_Idx < item->m_Fields.size())
                                {
                                    pt = &item->m_Fields[k_Idx].m_Type;
                                }
                            }
                            addTypeEdges(*pt, id, CapProp::Share, CapProp::Share);
                            addTypeEdges(*pt, id, CapProp::Transfer, CapProp::Transfer);
                        }
                    }
                    else
                    {
                        if (root->m_UnsafeShare)
                        {
                            k_AddOverrideEdges(CapProp::Share, root->m_ShareNeeds);
                        }
                        else
                        {
                            EachField(*item,
                                      [&](const Type& f)
                                      {
                                          addTypeEdges(f, id, CapProp::Share, CapProp::Share);
                                      });
                        }
                        if (root->m_UnsafeTransfer)
                        {
                            k_AddOverrideEdges(CapProp::Transfer, root->m_TransferNeeds);
                        }
                        else
                        {
                            EachField(*item,
                                      [&](const Type& f)
                                      {
                                          addTypeEdges(f, id, CapProp::Transfer, CapProp::Transfer);
                                      });
                        }
                    }
                }
                else
                {
                    if (root->m_UnsafeShare)
                    {
                        k_AddOverrideEdges(CapProp::Share, root->m_ShareNeeds);
                    }
                    else
                    {
                        EachField(*item,
                                  [&](const Type& f)
                                  {
                                      addTypeEdges(f, id, CapProp::Share, CapProp::Share);
                                  });
                    }
                    if (root->m_UnsafeTransfer)
                    {
                        k_AddOverrideEdges(CapProp::Transfer, root->m_TransferNeeds);
                    }
                    else
                    {
                        EachField(*item,
                                  [&](const Type& f)
                                  {
                                      addTypeEdges(f, id, CapProp::Transfer, CapProp::Transfer);
                                  });
                    }
                }

                if (root->m_UnsafeReloadSafe)
                {
                    k_AddOverrideEdges(CapProp::ReloadSafe, root->m_ReloadSafeNeeds);
                }
                else
                {
                    EachField(*item,
                              [&](const Type& f)
                              {
                                  addTypeEdges(f, id, CapProp::ReloadSafe, CapProp::ReloadSafe);
                              });
                }
            },
            m_Entries[id].m_Item);
    }

    work.m_Components = CountItemComponents(inodes);

    const auto k_POrder = PostorderReaders(pnodes);
    struct QueueEntry
    {
        size_t m_V = 0;
        size_t m_Wave = 0;
    };
    std::vector<QueueEntry> queue;
    std::vector<size_t> itemLastWave(m_Entries.size(), SIZE_MAX);
    size_t nextWave = 0;

    for (const size_t k_RootV : std::views::reverse(k_POrder))
    {
        if (pnodes[k_RootV].m_Component != 0)
        {
            continue;
        }
        ++work.m_PropComponents;
        const size_t k_BaseWave = nextWave;
        size_t maxWave = k_BaseWave;
        auto const k_Enqueue = [&](size_t v, size_t w)
        {
            pnodes[v].m_Component = work.m_PropComponents;
            pnodes[v].m_Queued = true;
            queue.push_back({v, w});
            if (w > maxWave)
            {
                maxWave = w;
            }
        };
        queue.clear();
        k_Enqueue(k_RootV, k_BaseWave);
        for (size_t i = 0; i < queue.size(); ++i)
        {
            for (const size_t k_Inp : pnodes[queue[i].m_V].m_Inputs)
            {
                if (pnodes[k_Inp].m_Component == 0)
                {
                    k_Enqueue(k_Inp, k_BaseWave);
                }
            }
        }
        // Within an SCC, group item evaluation waves across inter-item edges so
        // acyclic passes count 1 evaluation/item and intra-item prop updates stay in the same wave.
        for (size_t head = 0; head < queue.size(); ++head)
        {
            const auto [k_V, k_W] = queue[head];
            pnodes[k_V].m_Queued = false;
            const size_t k_Id = k_V / k_SolverProps;
            const auto k_Prop = static_cast<CapProp>(k_V % k_SolverProps);
            if (k_Prop == CapProp::NullableZeroValid)
            {
                continue;
            }
            ++work.m_PropEvaluations;
            if (k_W == k_BaseWave)
            {
                if (itemLastWave[k_Id] == SIZE_MAX)
                {
                    itemLastWave[k_Id] = k_W;
                    ++work.m_Evaluations;
                }
            }
            else if (itemLastWave[k_Id] != k_W)
            {
                itemLastWave[k_Id] = k_W;
                ++work.m_Evaluations;
            }
            const auto& entry = m_Entries[k_Id];
            const bool k_Changed = std::visit(
                [&](auto* item)
                {
                    return EvaluateProp(*item, k_Prop, entry.m_Interior, entry.m_NoPadding, m_StrictPromises);
                },
                entry.m_Item);
            if (k_Changed)
            {
                for (const size_t k_Reader : pnodes[k_V].m_Readers)
                {
                    if (pnodes[k_Reader].m_Component == work.m_PropComponents && !pnodes[k_Reader].m_Queued)
                    {
                        const size_t k_Rw = (k_Reader / k_SolverProps == k_Id) ? k_W : (k_W + 1);
                        k_Enqueue(k_Reader, k_Rw);
                    }
                }
            }
        }
        nextWave = maxWave + 1;
    }

    if (m_FormulaGraph)
    {
        std::vector<std::variant<Structure*, Enumeration*>> items;
        items.reserve(m_Entries.size());
        for (const auto& e : m_Entries)
        {
            items.push_back(e.m_Item);
        }
        BuildTemplateFormulas(items, writers, m_FormulaGraph, m_StrictPromises);
        work.m_FormulaNodes = m_FormulaGraph->m_Nodes.size();
        work.m_FormulaEdges = m_FormulaGraph->UniqueEdges();
    }

    return work;
}
} // namespace Agni
