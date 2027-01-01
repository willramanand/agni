#include <algorithm>
#include <cctype>
#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "analysis/Recheck.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni
{

void ForgetRootChecking(Program& program)
{
    if (program.m_Units.empty() || !program.m_Structures || !program.m_Enumerations)
    {
        return;
    }
    const auto& name = program.m_Units[0]->m_Module.m_Name;
    std::vector<std::string> dropped;
    std::set<const Enumeration*> kept;
    // R4c c5: an instance the root made may name root templates or root argument
    // types. When any instance is the root's (or names the root module), drop
    // them all and let the recheck fall back to a full check. Otherwise every
    // instance is one the other units made (their templates and arguments; a full
    // check makes them alike): they stay, so a root importing a module with
    // generic code (std::memory's Uninit<T>) keeps its rechecks. A root lookup of
    // a kept parametric one forces the full check (make_instance: its parameter
    // leaves are another unit's).
    const std::string k_Prefix = name + ".";
    const auto k_NamesRoot = [&](std::string_view text)
    {
        for (size_t at = text.find(k_Prefix); at != std::string_view::npos; at = text.find(k_Prefix, at + 1))
        {
            const char k_Before = at ? text[at - 1] : ' ';
            if (!std::isalnum(static_cast<unsigned char>(k_Before)) && k_Before != '_' && k_Before != '.')
            {
                return true;
            }
        }
        return false;
    };
    // R4d d3: the root's closure environments are remade when their literal
    // checks again; the other units keep theirs (their checked ASTs still name
    // them).
    std::erase_if(program.m_ClosureEnvironments,
                  [&](const auto& env)
                  {
                      if (env->m_ModuleName != name)
                      {
                          return false;
                      }
                      const auto& key = env->m_Type.m_Name.Str();
                      dropped.push_back(key);
                      program.m_Structures->erase(key);
                      return true;
                  });
    // Phase 4A: selectively drop ONLY root-only instances (`!non_root_used`)
    // without discarding non-root instances or forcing a full recheck! Any
    // instance used by a non-root unit that does not name the root stays alive;
    // only the (DAG-impossible) case where a non-root unit used an instance
    // naming the root falls back to dropping all instances
    // (`instances_forgotten`).
    const auto k_PoisonedShared = [&](const auto& instance)
    {
        return instance->m_NonRootUsed && k_NamesRoot(instance->m_Type.m_Name.Str());
    };
    if (std::any_of(program.m_StructureInstances.begin(), program.m_StructureInstances.end(), k_PoisonedShared) ||
        std::any_of(program.m_EnumerationInstances.begin(), program.m_EnumerationInstances.end(), k_PoisonedShared) ||
        std::any_of(program.m_TupleStructures.begin(), program.m_TupleStructures.end(), k_PoisonedShared))
    {
        program.m_InstancesForgotten = true;
        for (const auto& instance : program.m_StructureInstances)
        {
            dropped.push_back(instance->m_Type.m_Name.Str());
            program.m_Structures->erase(instance->m_Type.m_Name.Str());
        }
        for (const auto& instance : program.m_EnumerationInstances)
        {
            dropped.push_back(instance->m_Type.m_Name.Str());
            program.m_Enumerations->erase(instance->m_Type.m_Name.Str());
        }
        for (const auto& tuple : program.m_TupleStructures)
        {
            dropped.push_back(tuple->m_Type.m_Name.Str());
            program.m_Structures->erase(tuple->m_Type.m_Name.Str());
        }
        program.m_StructureInstances.clear();
        program.m_EnumerationInstances.clear();
        program.m_TupleStructures.clear();
    }
    else
    {
        const auto k_DropRootOnly = [&](auto& vec, auto& map)
        {
            std::erase_if(vec,
                          [&](const auto& instance)
                          {
                              if (!instance->m_NonRootUsed)
                              {
                                  dropped.push_back(instance->m_Type.m_Name.Str());
                                  map->erase(instance->m_Type.m_Name.Str());
                                  return true;
                              }
                              // Kept because a non-root unit depends on it (and it does not name
                              // root).
                              instance->m_RootMade = false;
                              return false;
                          });
        };
        k_DropRootOnly(program.m_StructureInstances, program.m_Structures);
        k_DropRootOnly(program.m_EnumerationInstances, program.m_Enumerations);
        k_DropRootOnly(program.m_TupleStructures, program.m_Structures);
    }
    // Remove root const_functions entries before units[0]->module is replaced.
    if (!program.m_ConstFunctions.empty())
    {
        const auto& rootFns = program.m_Units[0]->m_Module.m_Functions;
        std::unordered_set<const Function*> rootFnPtrs;
        rootFnPtrs.reserve(rootFns.size());
        for (const auto& fn : rootFns)
        {
            rootFnPtrs.insert(&fn);
        }
        std::erase_if(program.m_ConstFunctions,
                      [&](const auto& entry)
                      {
                          return rootFnPtrs.contains(entry.second);
                      });
    }
    // The kept instances' names stay spent; the recheck's new ones add to them.
    program.m_InstanceNameBytes = 0;
    for (const auto& instance : program.m_StructureInstances)
    {
        program.m_InstanceNameBytes += instance->m_Type.m_Name.Str().size();
    }
    for (const auto& instance : program.m_EnumerationInstances)
    {
        program.m_InstanceNameBytes += instance->m_Type.m_Name.Str().size();
    }
    for (const auto& tuple : program.m_TupleStructures)
    {
        program.m_InstanceNameBytes += tuple->m_Type.m_Name.Str().size();
    }
    program.m_CheckingUnit = nullptr;
    // The root's impls registered methods on other units' structs and
    // conformances naming them (or its own interfaces): the new root registers
    // its impls again.
    const Module* rootModule = &program.m_Units[0]->m_Module;
    for (const auto& [k_Unused, k_Structure] : *program.m_Structures)
    {
        if (k_Structure->m_InterfaceMethods)
        {
            std::erase_if(*k_Structure->m_InterfaceMethods,
                          [&](const auto& entry)
                          {
                              return entry.second.second == rootModule;
                          });
        }
    }
    for (const auto& key : program.m_RootConformances)
    {
        program.m_Conformances.erase(key);
        program.m_ConformanceConditions.erase(key);
    }
    program.m_RootConformances.clear();
    for (const auto& key : program.m_RootAssociatedTypes)
    {
        program.m_AssociatedTypes.erase(key);
    }
    program.m_RootAssociatedTypes.clear();
    for (const auto& key : program.m_RootAssociatedConsts)
    {
        program.m_AssociatedConsts.erase(key);
    }
    program.m_RootAssociatedConsts.clear();
    // Clear transient check queues so zero stale Unit*/TypeAlias*/instance
    // entries survive.
    program.m_InstanceBoundChecks.clear();
    program.m_AliasBoundChecks.clear();
    program.m_DeferredStorage.clear();
    program.m_DeferredCopy.clear();
    program.m_DeferredBounds.clear();
    program.m_UnsettledInstances.clear();
    program.m_InstanceNesting = 0;
    program.m_TemplateFields = 0;
    program.m_TypeParameters = nullptr;
    std::erase_if(program.m_ResultShapes,
                  [&](const std::unique_ptr<Enumeration>& shape)
                  {
                      shape->m_RootSeen = false;
                      const bool k_MentionsRoot = k_NamesRoot(shape->m_Name);
                      const bool k_FromPostCheck = shape->m_PostCheckOnly;
                      if (shape->m_ModuleName != name && !k_MentionsRoot && !k_FromPostCheck)
                      {
                          return false;
                      }
                      if (shape->m_ModuleName == name && !k_MentionsRoot && !k_FromPostCheck &&
                          shape->m_ImportPhase != Program::k_PhaseNever)
                      {
                          shape->m_Reclaim = true; // D242: the new root must create it again, alike
                          kept.insert(shape.get());
                          return false;
                      }
                      dropped.push_back(shape->m_Name);
                      program.m_Enumerations->erase(shape->m_Name);
                      return true;
                  });
    std::erase_if(*program.m_Structures,
                  [&](const auto& entry)
                  {
                      if (entry.second->m_ModuleName != name)
                      {
                          return false;
                      }
                      dropped.push_back(entry.first);
                      return true;
                  });
    std::erase_if(*program.m_Enumerations,
                  [&](const auto& entry)
                  {
                      if (entry.second->m_ModuleName != name || kept.contains(entry.second))
                      {
                          return false;
                      }
                      dropped.push_back(entry.first);
                      return true;
                  });
    // IS1 A2 (debt :555): entries naming a root interface (its address dies with
    // the old root), a root target, any dropped root-only instance or post-check
    // result shape, or made by the root's conformances go too, whoever added
    // them.
    std::unordered_set<std::string> droppedSet(dropped.begin(), dropped.end());
    std::set<const Interface*> rootInterfaces;
    for (const auto& interface : rootModule->m_Interfaces)
    {
        rootInterfaces.insert(&interface);
    }
    const auto k_StaleTarget = [&](const Interface* interface, const std::string& target)
    {
        const auto k_Dot = target.rfind('.');
        return rootInterfaces.contains(interface) ||
               (k_Dot != std::string::npos && std::string_view(target).substr(0, k_Dot) == name) ||
               k_NamesRoot(target) || droppedSet.contains(target);
    };
    std::erase_if(program.m_Conformances,
                  [&](const auto& key)
                  {
                      return k_StaleTarget(key.first, key.second);
                  });
    std::erase_if(program.m_ConformanceConditions,
                  [&](const auto& entry)
                  {
                      return k_StaleTarget(entry.first.first, entry.first.second);
                  });
    std::erase_if(program.m_AssociatedTypes,
                  [&](const auto& entry)
                  {
                      return k_StaleTarget(entry.first.first, entry.first.second);
                  });
    std::erase_if(program.m_AssociatedConsts,
                  [&](const auto& entry)
                  {
                      return k_StaleTarget(entry.first.first, entry.first.second);
                  });
    std::erase_if(program.m_ConformanceMethods,
                  [&](const auto& entry)
                  {
                      const auto& [interface, target, arguments, method] = entry.first;
                      return k_StaleTarget(interface, target) || entry.second.second == rootModule;
                  });
    // IS1 A3: statement / list homes the root declared (or naming root parts /
    // dropped instances).
    std::erase_if(program.m_ConformanceHomes,
                  [&](const auto& entry)
                  {
                      const auto& [interface, target, arguments] = entry.first;
                      return k_StaleTarget(interface, target) || entry.second == rootModule;
                  });
    for (const auto& key : dropped)
    {
        if (program.m_NominalLayouts)
        {
            program.m_NominalLayouts->erase(key);
        }
        if (program.m_NominalDepths)
        {
            program.m_NominalDepths->erase(key);
        }
    }
    program.m_NominalContainsArray.reset();
    program.m_ResultPositionMemo.reset();
    program.m_TypeFacts.reset();
    program.m_DeepInterfaceHashes.reset();
    program.m_InterfaceSurfaces.reset();
    program.m_AliasResultPositions -= std::min(program.m_AliasResultPositions, program.m_RootResultPositions);
    program.m_RootResultPositions = 0;
    program.m_TraitsFinal = false;
    program.m_PhasesComplete = false;
    program.m_CheckingPhase = Program::k_PhaseOther;
    program.m_TypeNesting = 0;
    program.m_AliasLevel = 0;
    program.m_AliasTargetsResolving = 0;
    program.m_Navigating = false;
}

} // namespace Agni
