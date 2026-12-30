#include "partition/CodegenUnits.hpp"

#include <algorithm>
#include <cstddef>
#include <span>
#include <utility>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
// D36: the source size one bucket covers.
constexpr size_t k_BucketBytes = 65536;
auto ExpandedFunction(const Reachability* reach, const Function& f) -> const Function*
{
    if (reach)
    {
        if (const auto k_It = reach->m_ExpandedNonGeneric.find(&f); k_It != reach->m_ExpandedNonGeneric.end())
        {
            return k_It->second;
        }
    }
    return &f;
}

void AssignFunctions(std::span<Cgu> units, std::span<const Function* const> liveFns, const Reachability* reach)
{
    const size_t k_Index = units.front().m_Unit;
    const size_t k_Buckets = units.size();
    if (k_Buckets == 1)
    {
        for (const Function* f : liveFns)
        {
            units.front().m_Fns.push_back({k_Index, ExpandedFunction(reach, *f)});
            if (f->m_AsyncPoll)
            {
                units.front().m_Fns.push_back({k_Index, f->m_AsyncPoll});
            }
        }
    }
    else
    {
        // R10.3: greedy LPT bin-packing by function source span weight across
        // `buckets` keeps bucketed units balanced while preserving declaration
        // order inside each bucket.
        struct BucketItem
        {
            const Function* m_Fn;
            const Function* m_Poll;
            size_t m_Order;
            size_t m_Weight;
        };
        std::vector<BucketItem> items;
        items.reserve(liveFns.size());
        const auto k_SpanWeight = [](const Function& f) -> size_t
        {
            return f.m_Span.m_End > f.m_Span.m_Start ? f.m_Span.m_End - f.m_Span.m_Start : 0;
        };
        for (const Function* f : liveFns)
        {
            size_t w = k_SpanWeight(*f) + 64;
            if (f->m_AsyncPoll)
            {
                w += k_SpanWeight(*f->m_AsyncPoll);
            }
            items.push_back({ExpandedFunction(reach, *f), f->m_AsyncPoll, items.size(), w});
        }
        std::vector<size_t> order(items.size());
        for (size_t i = 0; i < items.size(); ++i)
        {
            order[i] = i;
        }
        std::sort(order.begin(), order.end(),
                  [&](size_t a, size_t b)
                  {
                      if (items[a].m_Weight != items[b].m_Weight)
                      {
                          return items[a].m_Weight > items[b].m_Weight;
                      }
                      return items[a].m_Order < items[b].m_Order;
                  });
        std::vector<size_t> bucketWeights(k_Buckets, 0);
        std::vector<size_t> assigned(items.size(), 0);
        for (const size_t k_I : order)
        {
            const auto k_Best = std::min_element(bucketWeights.begin(), bucketWeights.end());
            const size_t k_Bucket = static_cast<size_t>(k_Best - bucketWeights.begin());
            assigned[k_I] = k_Bucket;
            bucketWeights[k_Bucket] += items[k_I].m_Weight;
        }
        for (size_t i = 0; i < items.size(); ++i)
        {
            auto& dest = units[assigned[i]].m_Fns;
            dest.push_back({k_Index, items[i].m_Fn});
            if (items[i].m_Poll)
            {
                dest.push_back({k_Index, items[i].m_Poll});
            }
        }
    }
}

} // namespace

void PopulateMemoryNames(const Program& program, Partition& result)
{
    const auto k_IsMemory = [&](const Type& type) -> bool
    {
        if (type.m_Form == Type::Form::Array)
        {
            return type.m_Length != Type::k_Unsized;
        }
        if (type.NullNiche())
        {
            return false;
        }
        if (type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Result)
        {
            return true;
        }
        return type.m_Form == Type::Form::Named && result.m_MemoryNames.contains(type.m_Name.Str());
    };
    const size_t k_Est = (program.m_Structures ? program.m_Structures->size() : 0) +
                         (program.m_Enumerations ? program.m_Enumerations->size() : 0);
    result.m_MemoryNames.reserve(k_Est);
    if (program.m_Structures)
    {
        for (const auto& entry : *program.m_Structures)
        {
            if (!entry.second->m_Distinct)
            {
                result.m_MemoryNames.insert(entry.first);
            }
        }
    }
    if (program.m_Enumerations)
    {
        for (const auto& entry : *program.m_Enumerations)
        {
            if (!entry.second->HasBackingInt())
            {
                result.m_MemoryNames.insert(entry.first);
            }
        }
    }
    if (program.m_Structures)
    {
        for (bool changed = true; changed;)
        {
            changed = false;
            for (const auto& entry : *program.m_Structures)
            {
                if (entry.second->m_Distinct && !result.m_MemoryNames.contains(entry.first) &&
                    k_IsMemory(entry.second->m_Fields[0].m_Type))
                {
                    result.m_MemoryNames.insert(entry.first);
                    changed = true;
                }
            }
        }
    }
}

void MarkConformanceExports(const Program& program, Partition& result)
{
    // R4d d1: a vtable (emitted in whichever CGU coerces `&T` to `&I`) points at
    // T's conformance methods, so they are `hidden`. The set depends only on the
    // conformance's own unit, so a cached object of that unit stays valid.
    for (const auto& [k_Key, k_Met] : program.m_ConformanceMethods)
    {
        if (k_Met.first && k_Met.first->m_Generics.empty())
        {
            result.m_Exported.insert(k_Met.first);
        }
    }
    for (const auto& unit : program.m_Units)
    {
        for (const auto& f : unit->m_Module.m_Functions)
        {
            if (f.m_ConformanceStatement && f.m_Generics.empty())
            {
                result.m_Exported.insert(&f);
            }
        }
        for (const auto& fp : unit->m_Module.m_SynthesizedMethods)
        {
            if (fp->m_ConformanceStatement && fp->m_Generics.empty())
            {
                result.m_Exported.insert(fp.get());
            }
        }
    }
}

void InitializePartition(const Program& program, Partition& result, PartitionStrategy strategy,
                         InstancePlacement placement)
{
    result.m_InstancesOwned = strategy != PartitionStrategy::WholeProgram && placement == InstancePlacement::Owned;
    result.m_CrossUnitInline = strategy == PartitionStrategy::CrossUnit;
    result.m_CrossUnitBudget = {};
    size_t estFns = 0;
    size_t estConsts = 0;
    size_t estGlobals = 0;
    for (const auto& unit : program.m_Units)
    {
        estFns += unit->m_Module.m_Functions.size() + unit->m_Module.m_SynthesizedMethods.size();
        estConsts += unit->m_Module.m_Constants.size();
        estGlobals += unit->m_Module.m_Globals.size();
    }
    result.m_Functions.reserve(estFns);
    if (strategy == PartitionStrategy::CrossUnit)
    {
        result.m_FunctionUnits.reserve(estFns);
    }
    result.m_Constants.reserve(estConsts);
    result.m_Statics.reserve(estGlobals);
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        const auto& unit = program.m_Units[index];
        const auto k_AddFn = [&](const Function& f)
        {
            if (!f.m_Generics.empty())
            {
                return; // D115: generic bodies lower per instance (R4c c4)
            }
            result.m_Functions.emplace(f.m_LinkName, &f);
            if (strategy == PartitionStrategy::CrossUnit)
            {
                result.m_FunctionUnits.emplace(&f, index);
            }
            if (f.m_AsyncPoll)
            {
                // R9 step 4: an async fn's state-machine poll lowers beside it.
                result.m_Functions.emplace(f.m_AsyncPoll->m_LinkName, f.m_AsyncPoll);
            }
        };
        for (const auto& f : unit->m_Module.m_Functions)
        {
            k_AddFn(f);
        }
        for (const auto& fp : unit->m_Module.m_SynthesizedMethods)
        {
            k_AddFn(*fp);
        }
        for (const auto& c : unit->m_Module.m_Constants)
        {
            result.m_Constants.emplace(c.m_LinkName, &c);
        }
        for (const auto& g : unit->m_Module.m_Globals)
        {
            if (g.m_CExtern)
            {
                result.m_ForeignGlobals.emplace(g.m_LinkName.empty() ? g.m_Name : g.m_LinkName, &g);
            }
            if (g.m_IsStatic)
            {
                result.m_Statics.emplace(g.m_LinkName, &g);
            }
        }
    }
}

void DiscardPartitionReplay(const Program& program, Partition& result, PartitionStrategy strategy,
                            InstancePlacement placement)
{
    // Concrete generic async frames live in Program, but their async_fn
    // points into the partition. A failed replay can leave even a partially
    // transformed frame behind. Restore the template-only state before
    // normal reachability walks the operation types again.
    if (program.m_PartitionMutatedAsync)
    {
        for (const auto& op : program.m_StructureInstances)
        {
            if (op->m_InstanceOf && op->m_InstanceOf->m_AsyncFn && op->m_AsyncFn)
            {
                op->m_AsyncFn = nullptr;
                op->m_AsyncSlots.clear();
                op->m_AsyncStates = 0;
                op->m_Fields.clear();
            }
        }
    }
    result = Partition{};
    InitializePartition(program, result, strategy, placement);
}

void BuildCodegenUnits(const Program& program, Partition& result, PartitionStrategy strategy, const Reachability* reach)
{
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        const auto& mod = program.m_Units[index]->m_Module;
        for (const auto& f : mod.m_Functions)
        {
            if (f.m_CAbi == Function::CAbi::Extern && (!reach || reach->m_ReachableExternFunctions.contains(&f)))
            {
                result.m_ReachedExternFunctions.emplace_back(index, &f);
            }
        }
        for (const auto& g : mod.m_Globals)
        {
            if (g.m_CExtern && (!reach || reach->m_ReachableExternGlobals.contains(&g)))
            {
                result.m_ReachedExternGlobals.emplace_back(index, &g);
            }
        }
    }

    const auto k_FnKept = [&](const Function& f)
    {
        return f.m_Generics.empty() && (!reach || reach->m_ReachableFunctions.contains(&f));
    };
    if (strategy == PartitionStrategy::WholeProgram)
    {
        Cgu whole;
        whole.m_WholeProgram = true;
        whole.m_Entry = true;
        whole.m_Statics = !reach || !reach->m_ReachableStatics.empty();
        for (const size_t k_Index : program.m_Order)
        {
            for (const auto& f : program.m_Units[k_Index]->m_Module.m_Functions)
            {
                if (!k_FnKept(f))
                {
                    continue;
                }
                whole.m_Fns.push_back({k_Index, ExpandedFunction(reach, f)});
                if (f.m_AsyncPoll)
                {
                    whole.m_Fns.push_back({k_Index, f.m_AsyncPoll});
                }
            }
            for (const auto& fp : program.m_Units[k_Index]->m_Module.m_SynthesizedMethods)
            {
                if (!k_FnKept(*fp))
                {
                    continue;
                }
                whole.m_Fns.push_back({k_Index, ExpandedFunction(reach, *fp)});
                if (fp->m_AsyncPoll)
                {
                    whole.m_Fns.push_back({k_Index, fp->m_AsyncPoll});
                }
            }
        }
        result.m_Cgus.push_back(std::move(whole));
        return;
    }

    result.m_Cgus.reserve(program.m_Order.size());
    if (strategy == PartitionStrategy::CrossUnit)
    {
        result.m_UnitBuckets.assign(program.m_Units.size(), 1);
        // G0.3 A3: a single-file build gives the root and its modules an empty
        // package id, so only std is not the root there.
        result.m_UnitOrigins.resize(program.m_Units.size(), CopyOrigin::Root);
        for (size_t index = 0; index < program.m_Units.size(); ++index)
        {
            const auto& unit = *program.m_Units[index];
            result.m_UnitOrigins[index] = unit.m_ShippedStd                        ? CopyOrigin::Standard
                                          : SamePackage(unit, *program.m_Units[0]) ? CopyOrigin::Root
                                                                                   : CopyOrigin::Dependency;
        }
    }
    for (const size_t k_Index : program.m_Order)
    {
        const auto& unit = *program.m_Units[k_Index];
        const auto& functions = unit.m_Module.m_Functions;
        const bool k_HasStatic =
            std::any_of(unit.m_Module.m_Globals.begin(), unit.m_Module.m_Globals.end(),
                        [&](const auto& g)
                        {
                            return g.m_IsStatic && (!reach || reach->m_ReachableStatics.contains(&g));
                        });
        std::vector<const Function*> liveFns;
        liveFns.reserve(functions.size() + unit.m_Module.m_SynthesizedMethods.size());
        for (const auto& f : functions)
        {
            if (k_FnKept(f))
            {
                liveFns.push_back(&f);
            }
        }
        for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
        {
            if (k_FnKept(*fp))
            {
                liveFns.push_back(fp.get());
            }
        }
        if (reach && k_Index != 0 && liveFns.empty() && !k_HasStatic)
        {
            continue;
        }
        // D36: round the unit size up to a whole number of buckets.
        const size_t k_Bytes = unit.m_Source->m_Text.size();
        const size_t k_Buckets = std::max<size_t>(1, k_Bytes == 0 ? 0 : (k_Bytes - 1) / k_BucketBytes + 1);
        const size_t k_First = result.m_Cgus.size();
        if (strategy == PartitionStrategy::CrossUnit)
        {
            result.m_UnitBuckets[k_Index] = k_Buckets;
        }
        for (size_t bucket = 0; bucket < k_Buckets; ++bucket)
        {
            Cgu cgu;
            cgu.m_Unit = k_Index;
            cgu.m_Bucket = bucket;
            cgu.m_Buckets = k_Buckets;
            result.m_Cgus.push_back(std::move(cgu));
        }
        AssignFunctions(std::span<Cgu>(result.m_Cgus).subspan(k_First, k_Buckets), liveFns, reach);
        if (k_Buckets > 1)
        {
            const bool k_KeepEmptyZero =
                reach ? (k_Index == 0 || k_HasStatic)
                      : ((functions.empty() && unit.m_Module.m_SynthesizedMethods.empty()) || k_HasStatic);
            const auto k_Begin = result.m_Cgus.begin() + static_cast<std::ptrdiff_t>(k_First);
            const auto k_Kept = std::remove_if(k_Begin, result.m_Cgus.end(),
                                               [&](const Cgu& cgu)
                                               {
                                                   return cgu.m_Fns.empty() && (!k_KeepEmptyZero || cgu.m_Bucket != 0);
                                               });
            result.m_Cgus.erase(k_Kept, result.m_Cgus.end());
        }
        if (k_First < result.m_Cgus.size())
        {
            result.m_Cgus[k_First].m_Statics = reach ? k_HasStatic : true;
        }
    }
    // The entry point (and the fault hooks) go to the first CGU of unit 0.
    for (auto& cgu : result.m_Cgus)
    {
        if (cgu.m_Unit == 0)
        {
            cgu.m_Entry = true;
            break;
        }
    }
}

void IndexPlacedInstances(Partition& result)
{
    for (size_t i = 0; i < result.m_Instances.size(); ++i)
    {
        result.m_FunctionUnits.emplace(result.m_Instances[i].get(), result.m_InstanceUnits[i]);
        result.m_InstanceIndices.emplace(result.m_Instances[i].get(), i);
    }
}

} // namespace Agni
