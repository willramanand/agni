#include <array>
#include <cstddef>
#include <cstdio>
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

auto Fail(const char* message) -> bool
{
    std::fprintf(stderr, "%s\n", message);
    return false;
}

auto CheckDependencies() -> bool
{
    const std::vector<std::vector<size_t>> k_Edges{{1, 2, 1}, {2}, {1, 3}, {3}, {}};

    // Captured from the original key computation before moving it. The graph
    // covers a duplicate edge, mutual recursion, a self-call and a disconnected
    // node. Each input field has a distinct value to catch encoding changes.
    constexpr std::array<std::string_view, 5> k_Expected{
        "7f7b15ec566ba7fcb7f4e99078140bb7c2c289b88464e5f713a61118bd0731fd",
        "e173f587ca1b9ce3eb2335b7d2306989b07c4600076bce6dc2f4f3ef43799956",
        "b63611874ee81a653272a104c4b1cc596dcaa4fccab80f25d131d165faf3f7c3",
        "c0d84905cbe4f3727ece752a58c558221a8d576a1f6d88ce1e6eaf2be4d3e4ab",
        "b77ad8f706541edd87d6551cef9d1c86e35541ac07259d0be4d56c505659af71",
    };
    const auto k_Secret = Agni::HashBytes("fixture");
    auto inputs = Fixture();
    const auto k_Keys = Agni::ComputeVerdictKeys(k_Secret, inputs, k_Edges);
    if (k_Keys.size() != k_Expected.size())
    {
        return Fail("verdict count");
    }
    for (size_t i = 0; i < k_Keys.size(); ++i)
    {
        if (Agni::ToHex(k_Keys[i]) != k_Expected[i])
        {
            return Fail("pre-split key bytes");
        }
    }
    if (inputs[0].m_DepKeys.size() != 2 || inputs[1].m_DepKeys.size() != 1 || inputs[2].m_DepKeys.size() != 2 ||
        !inputs[3].m_DepKeys.empty() || !inputs[4].m_DepKeys.empty())
    {
        return Fail("component dependency count");
    }

    auto reordered = k_Edges;
    reordered[0] = {2, 1};
    auto same = Fixture();
    if (Agni::ComputeVerdictKeys(k_Secret, same, reordered) != k_Keys)
    {
        return Fail("duplicate and reordered calls");
    }

    auto edited = Fixture();
    edited[3].m_LayoutDigest = Agni::HashBytes("changed");
    const auto k_Changed = Agni::ComputeVerdictKeys(k_Secret, edited, k_Edges);
    // Leaf, cycle and root change together. The disconnected node stays fixed.
    for (size_t i = 0; i < 4; ++i)
    {
        if (k_Keys[i] == k_Changed[i])
        {
            return Fail("leaf invalidation");
        }
    }
    if (k_Keys[4] != k_Changed[4])
    {
        return Fail("unrelated instance invalidated");
    }
    return true;
}

} // namespace

auto main() -> int
{
    if (!CheckDependencies())
    {
        return 1;
    }
    return 0;
}
