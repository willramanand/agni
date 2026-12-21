#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>

#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeIdentity.hpp"
#include "Target.hpp"

namespace
{
using Id = std::pair<uint64_t, uint64_t>;

void Check(const Agni::Program& program, const Agni::Type& t, Id typeId, Id layoutId, std::string_view link)
{
    if (Agni::ReflectTypeId(t) != typeId || Agni::ReflectLayoutId(program, t) != layoutId ||
        Agni::InstanceLinkName("g", {t}) != link)
    {
        std::fprintf(stderr, "persisted type identity, layout identity or instance name changed\n");
        std::exit(1);
    }
}
} // namespace

auto main() -> int
{
    const Agni::Program k_Program;
    const Agni::Type k_I32("i32");
    Check(k_Program, k_I32, {10816382634647037579ULL, 10757461820333443655ULL},
          {16194321632619750743ULL, 4065327146287113602ULL}, "g$g6a5cefbd1fc6e307f2979053189c190a");
    Check(k_Program, Agni::Type::Array(k_I32, 4), {14188872847944433472ULL, 14426093535395840948ULL},
          {9443358098441955432ULL, 17355071647451480066ULL}, "g$g8496c362f5c52a266e55c3a595e953c0");
    // A function pointer's result alone cannot distinguish its signature.
    Check(k_Program, Agni::Type::FunctionPointer({}, k_I32, false, false, Agni::Abi::C),
          {2537525408089894173ULL, 13571849991693197402ULL}, {15243327462991141435ULL, 13483281406921559697ULL},
          "g$g7c65ac9d82e0fb0124fd8414c59195f1");
    Check(k_Program, Agni::Type::FunctionPointer({k_I32}, k_I32, false, false, Agni::Abi::C),
          {15626051448833104127ULL, 12727146193753723263ULL}, {17537937502593327262ULL, 3957795304659709546ULL},
          "g$g536c30427f447c29660ee787070cdcc6");
    return 0;
}
