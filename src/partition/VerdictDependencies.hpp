#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "base/Digest.hpp"

namespace Agni
{

struct InstanceVerdictKeyInputs
{
    std::string m_InstanceId;
    Digest m_SlotDigest{};
    Digest m_TemplateDigest{};
    Digest m_SubstitutionDigest{};
    Digest m_LayoutDigest{};
    Digest m_ImplDigest{};
    Digest m_ConstDigest{};
    Digest m_ReceiverResultDigest{};
    std::vector<Digest> m_DepKeys;

    [[nodiscard]]
    auto CombinedKey(const Digest& secret) const -> Digest;
};

// Propagate callee identities in dependency order. Each recursive component
// shares one identity. Its callers inherit changes to any of its members.
// The canonicalized dependencies in inputs are also written to the record.
auto ComputeVerdictKeys(const Digest& secret, std::span<InstanceVerdictKeyInputs> inputs,
                        std::span<const std::vector<size_t>> callees) -> std::vector<Digest>;

} // namespace Agni
