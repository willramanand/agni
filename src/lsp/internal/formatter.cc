#include "format/formatter.h"

#include <exception>
#include <optional>
#include <string>

#include "diagnostics/stop.h"
#include "lsp/documents.h"
#include "lsp/positions.h"
#include "lsp/protocol.h"
#include "lsp/server.h"
#include "source/source_file.h"

namespace crux::lsp {
// Shared formatter; unsafe or unsupported input yields no edits and a message.
std::optional<std::string> Server::Formatted(const Document& document) {
  try {
    auto configuration = ReadFormatConfiguration(document.path);
    if (!configuration) {
      ShowMessage(2, "Agni formatting refused (" + configuration.error().code +
                         "): " + configuration.error().message);
      return {};
    }
    Source source{DisplayPath(document.path), document.text, {}};
    auto formatted = FormatSource(source, configuration->options);
    if (!formatted) {
      if (formatted.error().code == "FMT0003") {
        ShowMessage(
            2,
            "Agni formatting refused: the document has syntax the formatter "
            "cannot safely preserve; no edits were made");
      } else if (formatted.error().code == "FMT0002") {
        ShowMessage(2,
                    "Agni formatting refused: " + formatted.error().message);
      } else {
        ShowMessage(2, "Agni formatting refused (" + formatted.error().code +
                           "): " + formatted.error().message);
      }
      return {};
    }
    return std::move(*formatted);
  } catch (const Stop&) {
    ShowMessage(
        2,
        "Agni formatting refused: the document has syntax the formatter "
        "cannot safely preserve; no edits were made");
  } catch (const std::exception& error) {
    ShowMessage(2, std::string("Agni formatting refused: ") + error.what());
  }
  return {};
}
}  // namespace crux::lsp
