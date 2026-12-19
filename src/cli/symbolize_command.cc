#include "cli/symbolize_command.h"

#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>  // IWYU pragma: keep
#include <stdio.h>
#endif
#include "project.hpp"
#include "support/tool_name.h"

namespace crux::cli {
int RunSymbolizeCommand(int argc, const char* const* argv) {
  // H1.6 (D85): `agni symbolize <exe> [<log>]` (log default stdin) ->
  // symbolized log.
  if (argc < 3 || argc > 4) {
    std::cerr << "usage: " << crux::tool_name << " symbolize <exe> [<log>]\n";
    return 2;
  }
  try {
    // H1.6b (D524): the log is bounded (file or stdin), read in chunks up to
    // the cap. Bytes in, bytes out: non-frame lines (CRLF included) pass
    // through unchanged.
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::string log;
    std::ifstream file;
    if (argc == 4) {
      file.open(argv[3], std::ios::binary);
      if (!file) {
        throw std::runtime_error(std::string("cannot read ") + argv[3]);
      }
    }
    std::istream& in = argc == 4 ? static_cast<std::istream&>(file) : std::cin;
    std::array<char, 65536> chunk{};
    while (in) {
      in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
      log.append(chunk.data(), static_cast<std::size_t>(in.gcount()));
      if (log.size() > project::symbolize_limits::log) {
        throw std::runtime_error(
            "log over " + std::to_string(project::symbolize_limits::log >> 20) +
            " MiB");
      }
    }
    std::string warning;
    std::cout << project::symbolize_log(std::filesystem::path(argv[2]), log,
                                        warning);
    std::cout.flush();
    if (!warning.empty()) {
      std::cerr << crux::tool_name << ": warning: " << warning << '\n';
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << crux::tool_name << ": error: " << error.what() << '\n';
    return 1;
  }
}
}  // namespace crux::cli
