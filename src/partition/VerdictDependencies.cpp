#include "partition/VerdictDependencies.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "partition/VerdictFields.hpp"

namespace Agni {

namespace {
struct Components {
  std::vector<std::vector<size_t>> members;
  std::vector<size_t> membership;
};

// Iterative Tarjan traversal. Components are emitted in reverse topological
// order, so outgoing dependencies are available before each caller.
Components FindComponents(size_t n,
                          std::span<const std::vector<size_t>> callees) {
  std::vector<int64_t> disc(n, -1);
  std::vector<int64_t> low(n, 0);
  std::vector<uint8_t> on_stack(n, 0);
  std::vector<size_t> tarjan_stack;
  tarjan_stack.reserve(n);
  std::vector<std::vector<size_t>> sccs;
  std::vector<size_t> scc_of(n, SIZE_MAX);
  struct TarjanFrame {
    size_t u;
    size_t next_edge;
  };
  std::vector<TarjanFrame> dfs;
  dfs.reserve(n);
  int64_t next_disc = 0;

  for (size_t root = 0; root < n; ++root) {
    if (disc[root] != -1) {
      continue;
    }
    disc[root] = low[root] = next_disc++;
    tarjan_stack.push_back(root);
    on_stack[root] = 1;
    dfs.push_back({root, 0});

    while (!dfs.empty()) {
      auto& top = dfs.back();
      const size_t u = top.u;
      const size_t deg = u < callees.size() ? callees[u].size() : 0;
      if (top.next_edge < deg) {
        const size_t c = callees[u][top.next_edge++];
        if (c >= n || c == u) {
          continue;
        }
        if (disc[c] == -1) {
          disc[c] = low[c] = next_disc++;
          tarjan_stack.push_back(c);
          on_stack[c] = 1;
          dfs.push_back({c, 0});
        } else if (on_stack[c]) {
          low[u] = std::min(low[u], disc[c]);
        }
        continue;
      }
      if (low[u] == disc[u]) {
        const size_t cid = sccs.size();
        sccs.emplace_back();
        auto& comp = sccs.back();
        while (true) {
          const size_t w = tarjan_stack.back();
          tarjan_stack.pop_back();
          on_stack[w] = 0;
          scc_of[w] = cid;
          comp.push_back(w);
          if (w == u) {
            break;
          }
        }
      }
      dfs.pop_back();
      if (!dfs.empty()) {
        low[dfs.back().u] = std::min(low[dfs.back().u], low[u]);
      }
    }
  }

  return {std::move(sccs), std::move(scc_of)};
}

void Canonicalize(std::vector<Digest>& deps) {
  std::sort(deps.begin(), deps.end(), [](const Digest& a, const Digest& b) {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
  });
  deps.erase(std::unique(deps.begin(), deps.end(),
                         [](const Digest& a, const Digest& b) {
                           return DigestEqual(a, b);
                         }),
             deps.end());
}
}  // namespace

Digest InstanceVerdictKeyInputs::CombinedKey(const Digest& secret) const {
  Hasher hasher(secret);
  hasher.Update("crux-instance-verdict-key-1\n");
  hasher.UpdateField(instance_id);
  const auto append_digest = [&](const Digest& digest) {
    hasher.UpdateField(std::string_view(
        reinterpret_cast<const char*>(digest.data()), digest.size()));
  };
  append_digest(slot_digest);
  append_digest(template_digest);
  append_digest(substitution_digest);
  append_digest(layout_digest);
  append_digest(impl_digest);
  append_digest(const_digest);
  append_digest(receiver_result_digest);
  std::vector<Digest> deps = dep_keys;
  std::sort(deps.begin(), deps.end(), [](const Digest& a, const Digest& b) {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
  });
  hasher.UpdateField(std::to_string(deps.size()));
  for (const auto& dep : deps) {
    append_digest(dep);
  }
  return hasher.GetDigest();
}

std::vector<Digest> ComputeVerdictKeys(
    const Digest& secret, std::span<InstanceVerdictKeyInputs> key_inputs,
    std::span<const std::vector<size_t>> callees) {
  const size_t n = key_inputs.size();
  const auto [sccs, scc_of] = FindComponents(n, callees);
  std::vector<Digest> final_keys(n);
  for (size_t cid = 0; cid < sccs.size(); ++cid) {
    const auto& comp = sccs[cid];
    for (const size_t u : comp) {
      if (u < callees.size()) {
        for (const size_t c : callees[u]) {
          if (c < n && scc_of[c] != cid) {
            key_inputs[u].dep_keys.push_back(final_keys[c]);
          }
        }
        Canonicalize(key_inputs[u].dep_keys);
      }
    }
    if (comp.size() == 1) {
      const size_t u = comp[0];
      final_keys[u] = key_inputs[u].CombinedKey(secret);
      continue;
    }
    std::vector<size_t> ordered = comp;
    std::sort(ordered.begin(), ordered.end(), [&](size_t a, size_t b) {
      return key_inputs[a].instance_id < key_inputs[b].instance_id;
    });
    Hasher h_scc(secret);
    h_scc.Update("iver-scc-1\n");
    VerdictU64(h_scc, ordered.size());
    for (const size_t u : ordered) {
      const Digest base_u = key_inputs[u].CombinedKey(secret);
      VerdictField(h_scc, key_inputs[u].instance_id);
      h_scc.Update(base_u.data(), base_u.size());
    }
    const Digest scc_digest = h_scc.GetDigest();
    for (const size_t u : comp) {
      key_inputs[u].dep_keys.push_back(scc_digest);
      Canonicalize(key_inputs[u].dep_keys);
      final_keys[u] = key_inputs[u].CombinedKey(secret);
    }
  }

  return final_keys;
}

}  // namespace Agni
