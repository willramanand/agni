#include "Utf8.h"

#include <array>
#include <fstream>
#include <vector>

// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    if (argc != 3)
    {
        return 2;
    }
    std::ifstream input(argv[1], std::ios::binary);
    std::ofstream output(argv[2], std::ios::binary);
    if (!input || !output)
    {
        return 3;
    }
    int failure = 0;
    int length = 0;
    while ((length = input.get()) != std::ifstream::traits_type::eof())
    {
        const auto k_Amount = static_cast<size_t>(length);
        std::vector<char> raw(k_Amount);
        if (k_Amount > 0 && !input.read(raw.data(), static_cast<std::streamsize>(k_Amount)))
        {
            failure = 4;
            break;
        }
        std::vector<unsigned char> bytes(k_Amount);
        for (size_t i = 0; i < k_Amount; ++i)
        {
            bytes[i] = static_cast<unsigned char>(raw[i]);
        }
        const auto k_Validation = crux_utf8_validate(bytes.data(), k_Amount);
        const std::array<char, 3> k_Result{static_cast<char>(k_Validation.valid),
                                           static_cast<char>(k_Validation.scalar_count),
                                           static_cast<char>(k_Validation.error_offset)};
        if (!output.write(k_Result.data(), static_cast<std::streamsize>(k_Result.size())))
        {
            failure = 5;
            break;
        }
    }
    const bool k_Failed = input.bad() || !output.flush();
    input.close();
    output.close();
    return failure != 0 ? failure : k_Failed || !output ? 6 : 0;
}
