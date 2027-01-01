#include "cli/SymbolizeCommand.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h> // IWYU pragma: keep
#include <stdio.h>
#endif
#include "cli/SymbolizeSupport.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
auto RunSymbolizeCommand(int argc, const char* const* argv) -> int
{
    // H1.6 (D85): `agni symbolize <exe> [<log>]` (log default stdin) ->
    // symbolized log.
    if (argc < 3 || argc > 4)
    {
        std::cerr << "usage: " << Agni::k_ToolName << " symbolize <exe> [<log>]\n";
        return 2;
    }
    // H1.6b (D524): the log is bounded (file or stdin), read in chunks up to
    // the cap. Bytes in, bytes out: non-frame lines (CRLF included) pass
    // through unchanged.
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::string log;
    std::array<char, 65536> chunk{};
    const auto k_AppendChunk = [&](const char* data, std::size_t count) -> bool
    {
        log.append(data, count);
        if (log.size() > SymbolizeLimits::k_Log)
        {
            std::cerr << Agni::k_ToolName << ": error: log over " << (SymbolizeLimits::k_Log >> 20U) << " MiB\n";
            return false;
        }
        return true;
    };
    if (argc == 4)
    {
        const auto k_OpenRead = [](const char* path) -> std::unique_ptr<std::FILE, decltype(&std::fclose)>
        {
#ifdef _WIN32
            std::FILE* rawFile = nullptr;
            if (fopen_s(&rawFile, path, "rb") != 0)
            {
                return {nullptr, &std::fclose};
            }
            return {rawFile, &std::fclose};
#else
            return {std::fopen(path, "rb"), &std::fclose};
#endif
        };
        const auto k_File = k_OpenRead(argv[3]);
        if (!k_File)
        {
            std::cerr << Agni::k_ToolName << ": error: cannot read " << argv[3] << '\n';
            return 1;
        }
        for (;;)
        {
            const std::size_t k_Want = std::min(chunk.size(), SymbolizeLimits::k_Log + 1 - log.size());
            const std::size_t k_Count = std::fread(chunk.data(), 1, k_Want, k_File.get());
            if (k_Count > 0 && !k_AppendChunk(chunk.data(), k_Count))
            {
                return 1;
            }
            if (std::ferror(k_File.get()))
            {
                std::cerr << Agni::k_ToolName << ": error: cannot read " << argv[3] << '\n';
                return 1;
            }
            if (k_Count < k_Want || std::feof(k_File.get()))
            {
                break;
            }
        }
    }
    else
    {
        while (std::cin)
        {
            const std::size_t k_Want = std::min(chunk.size(), SymbolizeLimits::k_Log + 1 - log.size());
            std::cin.read(chunk.data(), static_cast<std::streamsize>(k_Want));
            const auto k_Count = static_cast<std::size_t>(std::cin.gcount());
            if (k_Count > 0 && !k_AppendChunk(chunk.data(), k_Count))
            {
                return 1;
            }
        }
        if (std::cin.bad() || (std::cin.fail() && !std::cin.eof()) || std::ferror(stdin))
        {
            std::cerr << Agni::k_ToolName << ": error: cannot read stdin\n";
            return 1;
        }
    }
    std::string warning;
    std::cout << SymbolizeLog(std::filesystem::path(argv[2]), log, warning);
    std::cout.flush();
    const bool k_StdoutFailed = !std::cout;
    if (!warning.empty())
    {
        std::cerr << Agni::k_ToolName << ": warning: " << warning << '\n';
    }
    if (k_StdoutFailed)
    {
        std::cerr << Agni::k_ToolName << ": error: cannot write symbolized output\n";
        return 1;
    }
    return 0;
}
} // namespace Agni::Cli
