#include "abi/CallingConvention.hpp"

#include <initializer_list>

namespace crux {
const char* abi_name(Abi abi) {
    switch (abi) {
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
std::optional<Abi> parse_abi(std::string_view name) {
    for (const Abi abi : {Abi::C, Abi::SysV64, Abi::Win64, Abi::EfiApi, Abi::VectorCall}) {
        if (name == abi_name(abi)) {
            return abi;
        }
    }
    return std::nullopt;
}
} // namespace crux
