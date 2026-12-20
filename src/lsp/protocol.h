#ifndef AGNI_SRC_LSP_PROTOCOL_H_
#define AGNI_SRC_LSP_PROTOCOL_H_

// Protocol helpers.
#include <optional>
#include <string>

#include "protocol/Json.hpp"

namespace crux::lsp {
Agni::Protocol::Json ErrorResponse(const Agni::Protocol::Json& id, int code,
                                   const std::string& message);
Agni::Protocol::Json ResultResponse(const Agni::Protocol::Json& id,
                                    Agni::Protocol::Json result);
Agni::Protocol::Json Notification(const std::string& method,
                                  Agni::Protocol::Json params);
void ShowMessage(int type, const std::string& message);
enum : int {
  kParseError = -32700,
  kInvalidRequest = -32600,
  kMethodNotFound = -32601,
  kInvalidParams = -32602,
  kServerNotInitialized = -32002,
  kRequestCancelled = -32800,
  kRequestFailed = -32803,
};
const std::string* TargetSetting(const Agni::Protocol::Json* settings);
// `agni.testing: true` (flat or nested): enables the test-only requests (D216).
bool TestingSetting(const Agni::Protocol::Json* settings);
// One inlay hint switch (D221): `agni.inlayHints.<key>` flat, nested under
// `agni`, or a bare `inlayHints` object. Empty when the settings do not name it
// (the current value stays).
std::optional<bool> InlayHintSetting(const Agni::Protocol::Json* settings,
                                     const std::string& key);
}  // namespace crux::lsp

#endif  // AGNI_SRC_LSP_PROTOCOL_H_
