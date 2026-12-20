#ifndef AGNI_SRC_LSP_PROTOCOL_H_
#define AGNI_SRC_LSP_PROTOCOL_H_

// Protocol helpers.
#include <optional>
#include <string>

#include "protocol/json.h"

namespace crux::lsp {
Json ErrorResponse(const Json& id, int code, const std::string& message);
Json ResultResponse(const Json& id, Json result);
Json Notification(const std::string& method, Json params);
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
const std::string* TargetSetting(const Json* settings);
// `agni.testing: true` (flat or nested): enables the test-only requests (D216).
bool TestingSetting(const Json* settings);
// One inlay hint switch (D221): `agni.inlayHints.<key>` flat, nested under
// `agni`, or a bare `inlayHints` object. Empty when the settings do not name it
// (the current value stays).
std::optional<bool> InlayHintSetting(const Json* settings,
                                       const std::string& key);
}  // namespace crux::lsp

#endif  // AGNI_SRC_LSP_PROTOCOL_H_
