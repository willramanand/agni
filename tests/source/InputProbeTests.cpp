#include "source/InputProbe.hpp"

#include <type_traits>
#include <utility>

namespace
{
using Agni::InputProbe;

static_assert(std::is_aggregate_v<InputProbe>);
static_assert(std::is_same_v<std::underlying_type_t<InputProbe::Kind>, char>);
// The no-op manifest writes the kind as one character.
static_assert(std::to_underlying(InputProbe::Kind::Exists) == 'e' &&
              std::to_underlying(InputProbe::Kind::Regular) == 'r' &&
              std::to_underlying(InputProbe::Kind::Directory) == 'd' &&
              std::to_underlying(InputProbe::Kind::Canonical) == 'c' &&
              std::to_underlying(InputProbe::Kind::WeaklyCanonical) == 'w' &&
              std::to_underlying(InputProbe::Kind::Equivalent) == 'q' &&
              std::to_underlying(InputProbe::Kind::DirListing) == 'l');
} // namespace

auto main() -> int
{
    const InputProbe k_Probe{InputProbe::Kind::Equivalent, "left", "right", "1"};
    auto other = k_Probe;
    other.m_Result = "0";
    return k_Probe.m_Path == "left" && k_Probe.m_Other == "right" && k_Probe.m_Result == "1" && k_Probe != other ? 0
                                                                                                                 : 1;
}
