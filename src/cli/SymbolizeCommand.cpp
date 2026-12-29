#include "cli/SymbolizeCommand.hpp"

#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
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
    std::ifstream file;
    if (argc == 4)
    {
        file.open(argv[3], std::ios::binary);
        if (!file)
        {
            std::cerr << Agni::k_ToolName << ": error: cannot read " << argv[3] << '\n';
            return 1;
        }
    }
    std::istream& in = argc == 4 ? static_cast<std::istream&>(file) : std::cin;
    std::array<char, 65536> chunk{};
    while (in)
    {
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        log.append(chunk.data(), static_cast<std::size_t>(in.gcount()));
        if (log.size() > SymbolizeLimits::k_Log)
        {
            std::cerr << Agni::k_ToolName << ": error: log over " << (SymbolizeLimits::k_Log >> 20U) << " MiB\n";
            return 1;
        }
    }
    std::string warning;
    std::cout << SymbolizeLog(std::filesystem::path(argv[2]), log, warning);
    std::cout.flush();
    if (!warning.empty())
    {
        std::cerr << Agni::k_ToolName << ": warning: " << warning << '\n';
    }
    return 0;
}
} // namespace Agni::Cli
