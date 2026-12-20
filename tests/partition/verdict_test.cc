#include <array>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "hash.hpp"
#include "partition/verdict_dependencies.h"

namespace {
std::vector<crux::InstanceVerdictKeyInputs> Fixture() {
  std::vector<crux::InstanceVerdictKeyInputs> inputs(5);
  size_t i = 0;
  for (const char* name : {"a", "b", "c", "d", "e"}) {
    auto& input = inputs[i++];
    input.instance_id = name;
    input.slot_digest = crux::hash_bytes("slot");
    input.template_digest = crux::hash_bytes(name);
    input.substitution_digest = crux::hash_bytes("substitution");
    input.layout_digest = crux::hash_bytes("layout");
    input.impl_digest = crux::hash_bytes("impl");
    input.const_digest = crux::hash_bytes("const");
    input.receiver_result_digest = crux::hash_bytes("receiver");
  }
  return inputs;
}

void CheckDependencies() {
  const std::vector<std::vector<size_t>> edges{{1, 2, 1}, {2}, {1, 3}, {3}, {}};

  // Captured from the original key computation before moving it. The graph
  // covers a duplicate edge, mutual recursion, a self-call and a disconnected
  // node. Each input field has a distinct value to catch encoding changes.
  constexpr std::array<std::string_view, 5> kExpected{
      "85e40cb30d78c016677699b6b7bfe6ef5af2a047f11554d8d479a65395cbead5",
      "33e4331a0b8578824d7c997d7069ccdb36aacc46366dee0086e95dfdd30911a2",
      "349f4f16a76749470317be32261ff2c1ec4a7991317d31ed69222754aa25e824",
      "ec19c9ef9e8a9a08ef38e0566bf98c222e98426b5b68130a9d5b9bfc6eef17a3",
      "d4eceb83ffbbbe597b82b91a89ddcabb4f6f33da8965d9bee6baa4c07f6e0648",
  };
  const auto secret = crux::hash_bytes("fixture");
  auto inputs = Fixture();
  const auto keys = crux::ComputeVerdictKeys(secret, inputs, edges);
  if (keys.size() != kExpected.size()) {
    throw std::runtime_error("verdict count");
  }
  for (size_t i = 0; i < keys.size(); ++i) {
    if (crux::to_hex(keys[i]) != kExpected[i]) {
      throw std::runtime_error("pre-split key bytes");
    }
  }
  if (inputs[0].dep_keys.size() != 2 || inputs[1].dep_keys.size() != 1 ||
      inputs[2].dep_keys.size() != 2 || !inputs[3].dep_keys.empty() ||
      !inputs[4].dep_keys.empty()) {
    throw std::runtime_error("component dependency count");
  }

  auto reordered = edges;
  reordered[0] = {2, 1};
  auto same = Fixture();
  if (crux::ComputeVerdictKeys(secret, same, reordered) != keys) {
    throw std::runtime_error("duplicate and reordered calls");
  }

  auto edited = Fixture();
  edited[3].layout_digest = crux::hash_bytes("changed");
  const auto changed = crux::ComputeVerdictKeys(secret, edited, edges);
  // Leaf, cycle and root change together. The disconnected node stays fixed.
  for (size_t i = 0; i < 4; ++i) {
    if (keys[i] == changed[i]) {
      throw std::runtime_error("leaf invalidation");
    }
  }
  if (keys[4] != changed[4]) {
    throw std::runtime_error("unrelated instance invalidated");
  }
}

}  // namespace

int main() try {
  CheckDependencies();
  return 0;
} catch (const std::exception& error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
