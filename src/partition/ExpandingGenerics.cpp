#include "partition/ExpandingGenerics.hpp"

#include <cstddef>
#include <map>
#include <set>
#include <unordered_set>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/InstanceWalk.hpp"

namespace Agni {

namespace {
void CollectParameters(const Function& f, const Type& t,
                       std::set<size_t>& out) {
  if (t.m_Form == Type::Form::Parameter) {
    for (size_t i = 0; i < f.m_Generics.size(); ++i) {
      if (f.m_Generics[i].m_Name == t.m_Name) {
        out.insert(i);
      }
    }
  }
  if (t.m_Element) {
    CollectParameters(f, *t.m_Element, out);
  }
  if (t.m_Error) {
    CollectParameters(f, *t.m_Error, out);
  }
  if (t.m_Params) {
    for (const auto& p : *t.m_Params) {
      CollectParameters(f, p, out);
    }
  }
}
}  // namespace
// D117 fast path: the generic fns on an expanding cycle (ECMA-335 II.9.2):
// nodes are (fn, type parameter); a call `g<.., A_j, ..>` in f's body links (f,
// i) -> (g, j) for each parameter i that A_j mentions, expanding when A_j is
// not the bare parameter. A cycle through an expanding edge instantiates
// forever (every call in a body is instantiated), so its fns fail at once
// (E0002) instead of after type_nesting_limit clones.
std::unordered_set<const Function*> ExpandingGenerics(const Program& program) {
  using Node = std::pair<const Function*, size_t>;
  std::map<Node, std::vector<std::pair<Node, bool>>> edges;
  for (const auto& unit : program.m_Units) {
    auto add_edges = [&](const Function& f) {
      if (f.m_Generics.empty() || !f.m_Body) {
        return;
      }
      auto visit = [&](const Expr& e) {
        if (!e.m_InstanceCall) {
          return;
        }
        const auto& call = *e.m_InstanceCall;
        for (size_t j = 0; j < call.m_Args.size(); ++j) {
          std::set<size_t> mentioned;
          CollectParameters(f, call.m_Args[j], mentioned);
          for (size_t i : mentioned) {
            edges[{&f, i}].push_back(
                {{call.m_Generic, j}, call.m_Args[j].m_Form != Type::Form::Parameter});
          }
        }
      };
      WalkStmt(*f.m_Body, visit);
    };
    for (const auto& f : unit->m_Module.m_Functions) {
      add_edges(f);
    }
    for (const auto& fp : unit->m_Module.m_SynthesizedMethods) {
      add_edges(*fp);
    }
  }
  std::unordered_set<const Function*> expanding;
  for (const auto& [from, out] : edges) {
    for (const auto& [to, grows] : out) {
      if (!grows) {
        continue;
      }
      // Does `to` reach `from`?
      std::set<Node> seen{to};
      std::vector<Node> stack{to};
      bool cycle = false;
      while (!stack.empty() && !cycle) {
        const Node at = stack.back();
        stack.pop_back();
        cycle = at == from;
        if (const auto next = edges.find(at); !cycle && next != edges.end()) {
          for (const auto& edge : next->second) {
            if (seen.insert(edge.first).second) {
              stack.push_back(edge.first);
            }
          }
        }
      }
      if (cycle) {
        expanding.insert(from.first);
      }
    }
  }
  return expanding;
}

}  // namespace Agni
