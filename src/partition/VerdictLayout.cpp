#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/Hash.hpp"
#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/VerdictContract.hpp"
#include "partition/VerdictFields.hpp"

namespace Agni {

namespace verdict_internal {
void HashLayoutAndCaps(const Program& program, Hasher& h, const Type& t,
                       std::unordered_set<std::string>& seen_nominals,
                       int depth) {
  if (depth > 32) {
    return;
  }
  HashTypeStructural(h, t, depth);
  if (CanQueryStorageLayout(program, t, depth)) {
    const StorageLayout lay = storage_layout(program, t);
    VerdictU64(h, lay.m_Size);
    VerdictU64(h, lay.m_Align);
  }
  if (t.m_Form == Type::Form::Named && !t.m_Name.Empty()) {
    const std::string key = t.m_Name.Str();
    if (seen_nominals.insert(key).second) {
      if (program.m_NominalLayouts) {
        if (const auto lit = program.m_NominalLayouts->find(t.m_Name);
            lit != program.m_NominalLayouts->end()) {
          VerdictU64(h, lit->second.m_Size);
          VerdictU64(h, lit->second.m_Align);
        }
      }
      if (program.m_Structures) {
        if (const auto sit = program.m_Structures->find(t.m_Name);
            sit != program.m_Structures->end()) {
          const Structure& st = *sit->second;
          uint64_t sflags = 0;
          sflags |= (st.m_CLayout ? 1ull : 0ull) << 0;
          sflags |= (st.m_CUnion ? 1ull : 0ull) << 1;
          sflags |= (st.m_RefStruct ? 1ull : 0ull) << 2;
          sflags |= (st.m_Linear ? 1ull : 0ull) << 3;
          sflags |= (st.m_Tuple ? 1ull : 0ull) << 4;
          sflags |= (st.m_Distinct ? 1ull : 0ull) << 5;
          sflags |= (st.m_CEnum ? 1ull : 0ull) << 6;
          sflags |= (st.m_COpaque ? 1ull : 0ull) << 7;
          sflags |= (st.m_ClosureMutable ? 1ull : 0ull) << 8;
          sflags |= (st.m_ClosureOnce ? 1ull : 0ull) << 9;
          sflags |= (st.m_UnsafeShare ? 1ull : 0ull) << 10;
          sflags |= (st.m_UnsafeTransfer ? 1ull : 0ull) << 11;
          sflags |= (st.m_UnsafeReloadSafe ? 1ull : 0ull) << 12;
          sflags |= (st.m_PromisedCopy ? 1ull : 0ull) << 13;
          sflags |= (st.m_PromisedPlain ? 1ull : 0ull) << 14;
          sflags |= (st.m_NotCopy ? 1ull : 0ull) << 15;
          VerdictU64(h, sflags);
          VerdictU64(h, st.m_Fields.size());
          for (const auto& field : st.m_Fields) {
            VerdictField(h, field.m_Name);
            HashLayoutAndCaps(program, h, field.m_Type, seen_nominals, depth + 1);
          }
          VerdictU64(h, st.m_AsyncSlots.size());
          VerdictU64(h, st.m_AsyncStates);
        }
      }
      if (program.m_Enumerations) {
        if (const auto eit = program.m_Enumerations->find(t.m_Name);
            eit != program.m_Enumerations->end()) {
          const Enumeration& en = *eit->second;
          VerdictU64(h, en.m_Variants.size());
          for (const auto& var : en.m_Variants) {
            VerdictField(h, var.m_Name);
            VerdictU64(h, var.m_Fields.size());
            for (const auto& field : var.m_Fields) {
              VerdictField(h, field.m_Name);
              HashLayoutAndCaps(program, h, field.m_Type, seen_nominals,
                                depth + 1);
            }
          }
        }
      }
    }
  }
  if (t.m_Element) {
    HashLayoutAndCaps(program, h, *t.m_Element, seen_nominals, depth + 1);
  }
  if (t.m_Error) {
    HashLayoutAndCaps(program, h, *t.m_Error, seen_nominals, depth + 1);
  }
  if (t.m_Params) {
    for (const auto& p : *t.m_Params) {
      HashLayoutAndCaps(program, h, p, seen_nominals, depth + 1);
    }
  }
}

void HashConformanceFor(
    const Program& program, const Interface& iface, const Type& target,
    const std::unordered_map<std::string_view, size_t>& fn_unit_map,
    Hasher& h) {
  VerdictField(h, iface.m_ModuleName);
  VerdictField(h, iface.m_Name);
  std::vector<std::string> candidate_keys;
  candidate_keys.push_back(target.m_Name.Str());
  if (program.m_Structures) {
    if (const auto sit = program.m_Structures->find(target.m_Name);
        sit != program.m_Structures->end() && sit->second->m_InstanceOf) {
      candidate_keys.push_back(sit->second->m_InstanceOf->m_Type.m_Name.Str());
    }
  }
  if (program.m_Enumerations) {
    if (const auto eit = program.m_Enumerations->find(target.m_Name);
        eit != program.m_Enumerations->end() && eit->second->m_InstanceOf) {
      candidate_keys.push_back(eit->second->m_InstanceOf->m_Type.m_Name.Str());
    }
  }
  std::sort(candidate_keys.begin(), candidate_keys.end());
  candidate_keys.erase(
      std::unique(candidate_keys.begin(), candidate_keys.end()),
      candidate_keys.end());

  for (const auto& ckey : candidate_keys) {
    const auto conf_it = program.m_Conformances.find({&iface, ckey});
    VerdictU64(h, conf_it != program.m_Conformances.end() ? 1u : 0u);
    if (const auto at_it = program.m_AssociatedTypes.find({&iface, ckey});
        at_it != program.m_AssociatedTypes.end()) {
      VerdictU64(h, at_it->second.size());
      for (const auto& [aname, atype] : at_it->second) {
        VerdictField(h, aname);
        HashTypeStructural(h, atype);
      }
    }
    if (const auto ac_it = program.m_AssociatedConsts.find({&iface, ckey});
        ac_it != program.m_AssociatedConsts.end()) {
      VerdictU64(h, ac_it->second.size());
      for (const auto& [cname, cptr] : ac_it->second) {
        VerdictField(h, cname);
        if (cptr) {
          VerdictField(h, cptr->m_LinkName);
          if (cptr->m_Expr) {
            HashWideConst(h, cptr->m_Expr->m_Constant);
          }
        }
      }
    }
    for (const auto& req : iface.m_Requirements) {
      auto lo = program.m_ConformanceMethods.lower_bound(
          std::tuple<const Interface*, std::string, std::string, std::string>{
              &iface, ckey, "", req.m_Name});
      for (auto it = lo;
           it != program.m_ConformanceMethods.end() &&
           std::get<0>(it->first) == &iface && std::get<1>(it->first) == ckey;
           ++it) {
        if (std::get<3>(it->first) != req.m_Name) {
          continue;
        }
        VerdictField(h, std::get<2>(it->first));
        VerdictField(h, req.m_Name);
        if (const Function* mf = it->second.first) {
          HashFnContract(h, *mf);
          const auto u_it = fn_unit_map.find(mf->m_LinkName);
          if (u_it != fn_unit_map.end()) {
            HashFnSourceOrAst(program, u_it->second, *mf, h);
          }
        }
      }
    }
  }
}
}  // namespace verdict_internal

}  // namespace Agni
