#include "format/Formatter.hpp"

#include <optional>
#include <string>

#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "source/SourceFile.hpp"

namespace Agni::lsp {
// Shared formatter; unsafe or unsupported input yields no edits and a message.
std::optional<std::string> Server::Formatted(const Document& document) {
  auto configuration = ReadFormatConfiguration(document.path);
  if (!configuration) {
    ShowMessage(2, "Agni formatting refused (" + configuration.error().m_Code +
                       "): " + configuration.error().m_Message);
    return {};
  }
  Source source{DisplayPath(document.path), document.text, {}};
  auto formatted = FormatSource(source, configuration->m_Options);
  if (!formatted) {
    if (formatted.error().m_Code == "FMT0003") {
      ShowMessage(
          2,
          "Agni formatting refused: the document has syntax the formatter "
          "cannot safely preserve; no edits were made");
    } else if (formatted.error().m_Code == "FMT0002") {
      ShowMessage(2,
                  "Agni formatting refused: " + formatted.error().m_Message);
    } else {
      ShowMessage(2, "Agni formatting refused (" + formatted.error().m_Code +
                         "): " + formatted.error().m_Message);
    }
    return {};
  }
  return std::move(*formatted);
}
}  // namespace Agni::lsp
