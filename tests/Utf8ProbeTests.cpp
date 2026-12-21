#include "Utf8.h"

#include <array>
#include <cstdio>
#include <memory>

namespace
{
auto OpenFile(const char* path, const char* mode) -> std::FILE*
{
#ifdef _WIN32
    std::FILE* result = nullptr;
    return fopen_s(&result, path, mode) == 0 ? result : nullptr;
#else
    return std::fopen(path, mode);
#endif
}
} // namespace
// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    if (argc != 3)
    {
        return 2;
    }
    std::unique_ptr<std::FILE, decltype(&std::fclose)> input(OpenFile(argv[1], "rb"), &std::fclose);
    std::unique_ptr<std::FILE, decltype(&std::fclose)> output(OpenFile(argv[2], "wb"), &std::fclose);
    if (!input || !output)
    {
        return 3;
    }
    int failure = 0;
    int length = 0;
    while ((length = std::fgetc(input.get())) != EOF)
    {
        const auto k_Amount = static_cast<size_t>(length);
        const auto k_Bytes = std::make_unique<unsigned char[]>(k_Amount != 0 ? k_Amount : 1);
        if (std::fread(k_Bytes.get(), 1, k_Amount, input.get()) != k_Amount)
        {
            failure = 4;
            break;
        }
        const auto k_Validation = crux_utf8_validate(k_Bytes.get(), k_Amount);
        const std::array<unsigned char, 3> k_Result{static_cast<unsigned char>(k_Validation.valid),
                                                    static_cast<unsigned char>(k_Validation.scalar_count),
                                                    static_cast<unsigned char>(k_Validation.error_offset)};
        if (std::fwrite(k_Result.data(), 1, k_Result.size(), output.get()) != k_Result.size())
        {
            failure = 5;
            break;
        }
    }
    const bool k_Failed = std::ferror(input.get()) != 0 || std::fflush(output.get()) != 0;
    const int k_InputClosed = std::fclose(input.release());
    const int k_OutputClosed = std::fclose(output.release());
    return failure != 0 ? failure : k_Failed || k_InputClosed != 0 || k_OutputClosed != 0 ? 6 : 0;
}
