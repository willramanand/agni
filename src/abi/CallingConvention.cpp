#include "abi/CallingConvention.hpp"

#include <initializer_list>

namespace Agni
{
[[nodiscard]]
auto AbiName(Abi abi) noexcept -> const char*
{
    switch (abi)
    {
    case Abi::C:
        return "C";
    case Abi::SysV64:
        return "sysv64";
    case Abi::Win64:
        return "win64";
    case Abi::EfiApi:
        return "efiapi";
    case Abi::VectorCall:
        return "vectorcall";
    }
    return "C";
}
[[nodiscard]]
auto ParseAbi(std::string_view name) noexcept -> std::optional<Abi>
{
    for (const Abi k_Convention : {Abi::C, Abi::SysV64, Abi::Win64, Abi::EfiApi, Abi::VectorCall})
    {
        if (name == AbiName(k_Convention))
        {
            return k_Convention;
        }
    }
    return std::nullopt;
}
} // namespace Agni
