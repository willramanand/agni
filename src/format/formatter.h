#ifndef AGNI_SRC_FORMAT_FORMATTER_H_
#define AGNI_SRC_FORMAT_FORMATTER_H_

#include <filesystem>
#include <stdexcept>
#include <string>
#include <utility>

#include "source/source_file.h"

namespace crux {
struct FormatOptions {
  size_t indent_width = 4;
  size_t line_width = 100;
  bool use_tabs = false;
  enum Braces { kAttached, kNextLine } braces = kAttached;
  enum Wrapping { kWidth, kPreserve, kAlways } wrapping = kWidth;
  enum Commas { kKeep, kMultiline } commas = kKeep;
  // Auto = the first line end outside comments in the input (LF when there is
  // none), D206.
  enum Newline { kAuto, kLf, kCrlf } newline = kAuto;
};
struct FormatConfiguration {
  FormatOptions options;
  std::filesystem::path path;
};
struct FormatError : std::runtime_error {
  std::string code;
  FormatError(std::string code, const std::string& message)
      : std::runtime_error(message), code(std::move(code)) {}
};
FormatConfiguration ReadFormatConfiguration(
    const std::filesystem::path& logical_file,
    const std::filesystem::path& explicit_config = {});
// Parses syntax only. On failure Source retains diagnostics and no edit is
// returned.
std::string FormatSource(Source& source, const FormatOptions& options = {});
int RunFormatter(int argc, char** argv);
}  // namespace crux

#endif  // AGNI_SRC_FORMAT_FORMATTER_H_
