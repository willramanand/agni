#include <array>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "base/Hash.hpp"
#include "partition/VerdictDependencies.hpp"

namespace
{
auto Fixture() -> std::vector<Agni::InstanceVerdictKeyInputs>
{
    std::vector<Agni::InstanceVerdictKeyInputs> inputs(5);
    size_t i = 0;
    for (const char* name : {"a", "b", "c", "d", "e"})
    {
        auto& input = inputs[i++];
        input.m_InstanceId = name;
        input.m_SlotDigest = Agni::HashBytes("slot");
        input.m_TemplateDigest = Agni::HashBytes(name);
        input.m_SubstitutionDigest = Agni::HashBytes("substitution");
        input.m_LayoutDigest = Agni::HashBytes("layout");
        input.m_ImplDigest = Agni::HashBytes("impl");
        input.m_ConstDigest = Agni::HashBytes("const");
        input.m_ReceiverResultDigest = Agni::HashBytes("receiver");
    }
    return inputs;
}

void CheckDependencies()
{
    const std::vector<std::vector<size_t>> k_Edges{{1, 2, 1}, {2}, {1, 3}, {3}, {}};

    // Captured from the original key computation before moving it. The graph
    // covers a duplicate edge, mutual recursion, a self-call and a disconnected
    // node. Each input field has a distinct value to catch encoding changes.
    constexpr std::array<std::string_view, 5> k_Expected{
        "85e40cb30d78c016677699b6b7bfe6ef5af2a047f11554d8d479a65395cbead5",
        "33e4331a0b8578824d7c997d7069ccdb36aacc46366dee0086e95dfdd30911a2",
        "349f4f16a76749470317be32261ff2c1ec4a7991317d31ed69222754aa25e824",
        "ec19c9ef9e8a9a08ef38e0566bf98c222e98426b5b68130a9d5b9bfc6eef17a3",
        "d4eceb83ffbbbe597b82b91a89ddcabb4f6f33da8965d9bee6baa4c07f6e0648",
    };
    const auto k_Secret = Agni::HashBytes("fixture");
    auto inputs = Fixture();
    const auto k_Keys = Agni::ComputeVerdictKeys(k_Secret, inputs, k_Edges);
    if (k_Keys.size() != k_Expected.size())
    {
        throw std::runtime_error("verdict count");
    }
    for (size_t i = 0; i < k_Keys.size(); ++i)
    {
        if (Agni::ToHex(k_Keys[i]) != k_Expected[i])
        {
            throw std::runtime_error("pre-split key bytes");
        }
    }
    if (inputs[0].m_DepKeys.size() != 2 || inputs[1].m_DepKeys.size() != 1 || inputs[2].m_DepKeys.size() != 2 ||
        !inputs[3].m_DepKeys.empty() || !inputs[4].m_DepKeys.empty())
    {
        throw std::runtime_error("component dependency count");
    }

    auto reordered = k_Edges;
    reordered[0] = {2, 1};
    auto same = Fixture();
    if (Agni::ComputeVerdictKeys(k_Secret, same, reordered) != k_Keys)
    {
        throw std::runtime_error("duplicate and reordered calls");
    }

    auto edited = Fixture();
    edited[3].m_LayoutDigest = Agni::HashBytes("changed");
    const auto k_Changed = Agni::ComputeVerdictKeys(k_Secret, edited, k_Edges);
    // Leaf, cycle and root change together. The disconnected node stays fixed.
    for (size_t i = 0; i < 4; ++i)
    {
        if (k_Keys[i] == k_Changed[i])
        {
            throw std::runtime_error("leaf invalidation");
        }
    }
    if (k_Keys[4] != k_Changed[4])
    {
        throw std::runtime_error("unrelated instance invalidated");
    }
}

} // namespace

auto main() -> int
try
{
    CheckDependencies();
    return 0;
}
catch (const std::exception& error)
{
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
