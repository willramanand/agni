#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "model/Program.hpp"
#include "partition/Reachability.hpp"

namespace Agni::CacheInternal
{

auto PartitionCompilerFingerprint(const Program& program) -> std::string;
auto UnitPlacementDigest(const Digest& secret, const Program& program, size_t index,
                         const SummaryReachMap* summaryReach) -> Digest;
auto DigestFromRaw(std::string_view raw) -> Digest;

} // namespace Agni::CacheInternal
