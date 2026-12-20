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
#include "ir/data_layout.h"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "partition/instance_queries.h"
#include "partition/verdict_contract.h"
#include "partition/verdict_fields.h"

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
    VerdictU64(h, lay.size);
    VerdictU64(h, lay.align);
  }
  if (t.form == Type::Named && !t.name.empty()) {
    const std::string key = t.name.str();
    if (seen_nominals.insert(key).second) {
      if (program.nominal_layouts) {
        if (const auto lit = program.nominal_layouts->find(t.name);
            lit != program.nominal_layouts->end()) {
          VerdictU64(h, lit->second.size);
          VerdictU64(h, lit->second.align);
        }
      }
      if (program.structures) {
        if (const auto sit = program.structures->find(t.name);
            sit != program.structures->end()) {
          const Structure& st = *sit->second;
          uint64_t sflags = 0;
          sflags |= (st.c_layout ? 1ull : 0ull) << 0;
          sflags |= (st.c_union ? 1ull : 0ull) << 1;
          sflags |= (st.ref_struct ? 1ull : 0ull) << 2;
          sflags |= (st.linear ? 1ull : 0ull) << 3;
          sflags |= (st.tuple ? 1ull : 0ull) << 4;
          sflags |= (st.distinct ? 1ull : 0ull) << 5;
          sflags |= (st.c_enum ? 1ull : 0ull) << 6;
          sflags |= (st.c_opaque ? 1ull : 0ull) << 7;
          sflags |= (st.closure_mutable ? 1ull : 0ull) << 8;
          sflags |= (st.closure_once ? 1ull : 0ull) << 9;
          sflags |= (st.unsafe_share ? 1ull : 0ull) << 10;
          sflags |= (st.unsafe_transfer ? 1ull : 0ull) << 11;
          sflags |= (st.unsafe_reload_safe ? 1ull : 0ull) << 12;
          sflags |= (st.promised_copy ? 1ull : 0ull) << 13;
          sflags |= (st.promised_plain ? 1ull : 0ull) << 14;
          sflags |= (st.not_copy ? 1ull : 0ull) << 15;
          VerdictU64(h, sflags);
          VerdictU64(h, st.fields.size());
          for (const auto& field : st.fields) {
            VerdictField(h, field.name);
            HashLayoutAndCaps(program, h, field.type, seen_nominals, depth + 1);
          }
          VerdictU64(h, st.async_slots.size());
          VerdictU64(h, st.async_states);
        }
      }
      if (program.enumerations) {
        if (const auto eit = program.enumerations->find(t.name);
            eit != program.enumerations->end()) {
          const Enumeration& en = *eit->second;
          VerdictU64(h, en.variants.size());
          for (const auto& var : en.variants) {
            VerdictField(h, var.name);
            VerdictU64(h, var.fields.size());
            for (const auto& field : var.fields) {
              VerdictField(h, field.name);
              HashLayoutAndCaps(program, h, field.type, seen_nominals,
                                depth + 1);
            }
          }
        }
      }
    }
  }
  if (t.element) {
    HashLayoutAndCaps(program, h, *t.element, seen_nominals, depth + 1);
  }
  if (t.error) {
    HashLayoutAndCaps(program, h, *t.error, seen_nominals, depth + 1);
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      HashLayoutAndCaps(program, h, p, seen_nominals, depth + 1);
    }
  }
}

void HashConformanceFor(
    const Program& program, const Interface& iface, const Type& target,
    const std::unordered_map<std::string_view, size_t>& fn_unit_map,
    Hasher& h) {
  VerdictField(h, iface.module_name);
  VerdictField(h, iface.name);
  std::vector<std::string> candidate_keys;
  candidate_keys.push_back(target.name.str());
  if (program.structures) {
    if (const auto sit = program.structures->find(target.name);
        sit != program.structures->end() && sit->second->instance_of) {
      candidate_keys.push_back(sit->second->instance_of->type.name.str());
    }
  }
  if (program.enumerations) {
    if (const auto eit = program.enumerations->find(target.name);
        eit != program.enumerations->end() && eit->second->instance_of) {
      candidate_keys.push_back(eit->second->instance_of->type.name.str());
    }
  }
  std::sort(candidate_keys.begin(), candidate_keys.end());
  candidate_keys.erase(
      std::unique(candidate_keys.begin(), candidate_keys.end()),
      candidate_keys.end());

  for (const auto& ckey : candidate_keys) {
    const auto conf_it = program.conformances.find({&iface, ckey});
    VerdictU64(h, conf_it != program.conformances.end() ? 1u : 0u);
    if (const auto at_it = program.associated_types.find({&iface, ckey});
        at_it != program.associated_types.end()) {
      VerdictU64(h, at_it->second.size());
      for (const auto& [aname, atype] : at_it->second) {
        VerdictField(h, aname);
        HashTypeStructural(h, atype);
      }
    }
    if (const auto ac_it = program.associated_consts.find({&iface, ckey});
        ac_it != program.associated_consts.end()) {
      VerdictU64(h, ac_it->second.size());
      for (const auto& [cname, cptr] : ac_it->second) {
        VerdictField(h, cname);
        if (cptr) {
          VerdictField(h, cptr->link_name);
          if (cptr->expr) {
            HashWideConst(h, cptr->expr->constant);
          }
        }
      }
    }
    for (const auto& req : iface.requirements) {
      auto lo = program.conformance_methods.lower_bound(
          std::tuple<const Interface*, std::string, std::string, std::string>{
              &iface, ckey, "", req.name});
      for (auto it = lo;
           it != program.conformance_methods.end() &&
           std::get<0>(it->first) == &iface && std::get<1>(it->first) == ckey;
           ++it) {
        if (std::get<3>(it->first) != req.name) {
          continue;
        }
        VerdictField(h, std::get<2>(it->first));
        VerdictField(h, req.name);
        if (const Function* mf = it->second.first) {
          HashFnContract(h, *mf);
          const auto u_it = fn_unit_map.find(mf->link_name);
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
