#include "abi/CallingConvention.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

auto main() -> int
{
    constexpr std::array<std::string_view, 5> k_Names{"C", "sysv64", "win64", "efiapi", "vectorcall"};
    for (std::uint8_t index = 0; index < k_Names.size(); ++index)
    {
        const auto k_Name = k_Names[index];
        const auto k_Result = crux::parse_abi(k_Name);
        if (!k_Result || static_cast<std::uint8_t>(*k_Result) != index || crux::abi_name(*k_Result) != k_Name)
        {
            return 1;
        }

        for (std::size_t length = 0; length < k_Name.size(); ++length)
        {
            if (crux::parse_abi(k_Name.substr(0, length)))
            {
                return 2;
            }
        }
    }

    constexpr std::array<std::string_view, 7> k_Invalid{
        "", "c", "C ", "sysV64", "WIN64", "vectorcallx", std::string_view{"C\0", 2}};
    for (const auto k_Name : k_Invalid)
    {
        if (crux::parse_abi(k_Name))
        {
            return 3;
        }
    }

    return 0;
}
