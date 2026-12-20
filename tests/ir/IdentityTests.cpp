#include <cstdint>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeIdentity.hpp"
#include "target.hpp"

namespace
{
using Id = std::pair<uint64_t, uint64_t>;

void Check(const Agni::Program& program, const Agni::Type& t, Id typeId, Id layoutId, std::string_view link)
{
    if (Agni::ReflectTypeId(t) != typeId || Agni::ReflectLayoutId(program, t) != layoutId ||
        Agni::InstanceLinkName("g", {t}) != link)
    {
        throw std::runtime_error("persisted type identity, layout identity or instance name changed");
    }
}
} // namespace

auto main() -> int
try
{
    const Agni::Program k_Program;
    const Agni::Type k_I32("i32");
    Check(k_Program, k_I32, {8355482236823524862ULL, 6640224164678962392ULL},
          {18282849069349834942ULL, 7560061637741010874ULL}, "g$g676112f8951b98780f0a9b0d7c4c393f");
    Check(k_Program, Agni::Type::Array(k_I32, 4), {17906965997012034516ULL, 3758147976573728644ULL},
          {8302565376328585932ULL, 16363121330794628147ULL}, "g$gcb1fa8a27ea12f0727aa8068e0a44021");
    // A function pointer's result alone cannot distinguish its signature.
    Check(k_Program, Agni::Type::FunctionPointer({}, k_I32, false, false, Agni::Abi::C),
          {2855513171919605352ULL, 18374127352522003232ULL}, {838849030970339037ULL, 1924281366994899876ULL},
          "g$g9ddc8e2c5b3d555e87db35d5e0aa367a");
    Check(k_Program, Agni::Type::FunctionPointer({k_I32}, k_I32, false, false, Agni::Abi::C),
          {6298787451436821283ULL, 10784211657386018713ULL}, {11893453867683328553ULL, 11243727141899329237ULL},
          "g$g8ccdb96986861ce6a7bc0ac629059574");
    return 0;
}
catch (const std::exception& e)
{
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
