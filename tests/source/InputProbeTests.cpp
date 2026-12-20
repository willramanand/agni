#include "source/InputProbe.hpp"

#include <type_traits>

namespace {
using Agni::InputProbe;

static_assert(std::is_aggregate_v<InputProbe>);
static_assert(std::is_same_v<std::underlying_type_t<InputProbe::Kind>, char>);
// The no-op manifest writes the kind as one character.
static_assert(InputProbe::Exists == 'e' && InputProbe::Regular == 'r' &&
              InputProbe::Directory == 'd' && InputProbe::Canonical == 'c' &&
              InputProbe::WeaklyCanonical == 'w' &&
              InputProbe::Equivalent == 'q' && InputProbe::DirListing == 'l');
}  // namespace

int main() {
  const InputProbe probe{InputProbe::Equivalent, "left", "right", "1"};
  auto other = probe;
  other.result = "0";
  return probe.path == "left" && probe.other == "right" &&
                 probe.result == "1" && probe != other
             ? 0
             : 1;
}
