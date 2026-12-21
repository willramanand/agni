#include "partition/VerdictDependencies.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "partition/VerdictFields.hpp"

namespace Agni
{

namespace
{
struct Components
{
    std::vector<std::vector<size_t>> m_Members;
    std::vector<size_t> m_Membership;
};

// Iterative Tarjan traversal. Components are emitted in reverse topological
// order, so outgoing dependencies are available before each caller.
auto FindComponents(size_t n, std::span<const std::vector<size_t>> callees) -> Components
{
    std::vector<int64_t> disc(n, -1);
    std::vector<int64_t> low(n, 0);
    std::vector<uint8_t> onStack(n, 0);
    std::vector<size_t> tarjanStack;
    tarjanStack.reserve(n);
    std::vector<std::vector<size_t>> sccs;
    std::vector<size_t> sccOf(n, SIZE_MAX);
    struct TarjanFrame
    {
        size_t m_U;
        size_t m_NextEdge;
    };
    std::vector<TarjanFrame> dfs;
    dfs.reserve(n);
    int64_t nextDisc = 0;

    for (size_t root = 0; root < n; ++root)
    {
        if (disc[root] != -1)
        {
            continue;
        }
        disc[root] = low[root] = nextDisc++;
        tarjanStack.push_back(root);
        onStack[root] = 1;
        dfs.push_back({root, 0});

        while (!dfs.empty())
        {
            auto& top = dfs.back();
            const size_t k_U = top.m_U;
            const size_t k_Deg = k_U < callees.size() ? callees[k_U].size() : 0;
            if (top.m_NextEdge < k_Deg)
            {
                const size_t k_C = callees[k_U][top.m_NextEdge++];
                if (k_C >= n || k_C == k_U)
                {
                    continue;
                }
                if (disc[k_C] == -1)
                {
                    disc[k_C] = low[k_C] = nextDisc++;
                    tarjanStack.push_back(k_C);
                    onStack[k_C] = 1;
                    dfs.push_back({k_C, 0});
                }
                else if (onStack[k_C])
                {
                    low[k_U] = std::min(low[k_U], disc[k_C]);
                }
                continue;
            }
            if (low[k_U] == disc[k_U])
            {
                const size_t k_Cid = sccs.size();
                sccs.emplace_back();
                auto& comp = sccs.back();
                while (true)
                {
                    const size_t k_W = tarjanStack.back();
                    tarjanStack.pop_back();
                    onStack[k_W] = 0;
                    sccOf[k_W] = k_Cid;
                    comp.push_back(k_W);
                    if (k_W == k_U)
                    {
                        break;
                    }
                }
            }
            dfs.pop_back();
            if (!dfs.empty())
            {
                low[dfs.back().m_U] = std::min(low[dfs.back().m_U], low[k_U]);
            }
        }
    }

    return {std::move(sccs), std::move(sccOf)};
}

void Canonicalize(std::vector<Digest>& deps)
{
    std::sort(deps.begin(), deps.end(),
              [](const Digest& a, const Digest& b)
              {
                  return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
              });
    deps.erase(std::unique(deps.begin(), deps.end(),
                           [](const Digest& a, const Digest& b)
                           {
                               return DigestEqual(a, b);
                           }),
               deps.end());
}
} // namespace

auto InstanceVerdictKeyInputs::CombinedKey(const Digest& secret) const -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-instance-verdict-key-1\n");
    hasher.UpdateField(m_InstanceId);
    const auto k_AppendDigest = [&](const Digest& digest)
    {
        std::array<char, std::tuple_size_v<Digest>> bytes{};
        std::memcpy(bytes.data(), digest.data(), digest.size());
        hasher.UpdateField(std::string_view(bytes.data(), bytes.size()));
    };
    k_AppendDigest(m_SlotDigest);
    k_AppendDigest(m_TemplateDigest);
    k_AppendDigest(m_SubstitutionDigest);
    k_AppendDigest(m_LayoutDigest);
    k_AppendDigest(m_ImplDigest);
    k_AppendDigest(m_ConstDigest);
    k_AppendDigest(m_ReceiverResultDigest);
    std::vector<Digest> deps = m_DepKeys;
    std::sort(deps.begin(), deps.end(),
              [](const Digest& a, const Digest& b)
              {
                  return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
              });
    hasher.UpdateField(std::to_string(deps.size()));
    for (const auto& dep : deps)
    {
        k_AppendDigest(dep);
    }
    return hasher.GetDigest();
}

auto ComputeVerdictKeys(const Digest& secret, std::span<InstanceVerdictKeyInputs> inputs,
                        std::span<const std::vector<size_t>> callees) -> std::vector<Digest>
{
    const size_t k_N = inputs.size();
    const auto [k_Sccs, k_SccOf] = FindComponents(k_N, callees);
    std::vector<Digest> finalKeys(k_N);
    for (size_t cid = 0; cid < k_Sccs.size(); ++cid)
    {
        const auto& comp = k_Sccs[cid];
        for (const size_t k_U : comp)
        {
            if (k_U < callees.size())
            {
                for (const size_t k_C : callees[k_U])
                {
                    if (k_C < k_N && k_SccOf[k_C] != cid)
                    {
                        inputs[k_U].m_DepKeys.push_back(finalKeys[k_C]);
                    }
                }
                Canonicalize(inputs[k_U].m_DepKeys);
            }
        }
        if (comp.size() == 1)
        {
            const size_t k_U = comp[0];
            finalKeys[k_U] = inputs[k_U].CombinedKey(secret);
            continue;
        }
        std::vector<size_t> ordered = comp;
        std::sort(ordered.begin(), ordered.end(),
                  [&](size_t a, size_t b)
                  {
                      return inputs[a].m_InstanceId < inputs[b].m_InstanceId;
                  });
        Hasher hScc(secret);
        hScc.Update("iver-scc-1\n");
        VerdictU64(hScc, ordered.size());
        for (const size_t k_U : ordered)
        {
            const Digest k_BaseU = inputs[k_U].CombinedKey(secret);
            VerdictField(hScc, inputs[k_U].m_InstanceId);
            hScc.Update(k_BaseU.data(), k_BaseU.size());
        }
        const Digest k_SccDigest = hScc.GetDigest();
        for (const size_t k_U : comp)
        {
            inputs[k_U].m_DepKeys.push_back(k_SccDigest);
            Canonicalize(inputs[k_U].m_DepKeys);
            finalKeys[k_U] = inputs[k_U].CombinedKey(secret);
        }
    }

    return finalKeys;
}

} // namespace Agni
