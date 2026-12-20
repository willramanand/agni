#include <cstdint>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "model/link_name.h"
#include "model/program.h"
#include "model/type.h"
#include "model/type_identity.h"
#include "target.hpp"

namespace {
using Id = std::pair<uint64_t, uint64_t>;

void Check(const crux::Program& program, const crux::Type& t, Id type_id,
           Id layout_id, std::string_view link) {
  if (crux::ReflectTypeId(t) != type_id ||
      crux::ReflectLayoutId(program, t) != layout_id ||
      crux::instance_link_name("g", {t}) != link) {
    throw std::runtime_error(
        "persisted type identity, layout identity or instance name changed");
  }
}
}  // namespace

int main() try {
  crux::Program program;
  const crux::Type i32("i32");
  Check(program, i32, {8355482236823524862ULL, 6640224164678962392ULL},
        {18282849069349834942ULL, 7560061637741010874ULL},
        "g$g676112f8951b98780f0a9b0d7c4c393f");
  Check(program, crux::Type::array(i32, 4),
        {17906965997012034516ULL, 3758147976573728644ULL},
        {8302565376328585932ULL, 16363121330794628147ULL},
        "g$gcb1fa8a27ea12f0727aa8068e0a44021");
  // A function pointer's result alone cannot distinguish its signature.
  Check(program,
        crux::Type::function_pointer({}, i32, false, false, crux::Abi::C),
        {2855513171919605352ULL, 18374127352522003232ULL},
        {838849030970339037ULL, 1924281366994899876ULL},
        "g$g9ddc8e2c5b3d555e87db35d5e0aa367a");
  Check(program,
        crux::Type::function_pointer({i32}, i32, false, false, crux::Abi::C),
        {6298787451436821283ULL, 10784211657386018713ULL},
        {11893453867683328553ULL, 11243727141899329237ULL},
        "g$g8ccdb96986861ce6a7bc0ac629059574");
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
