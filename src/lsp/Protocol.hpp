#pragma once

// Protocol helpers.
#include <optional>
#include <string>

#include "protocol/Json.hpp"

namespace Agni::Lsp
{
auto ErrorResponse(const Agni::Protocol::Json& id, int code, const std::string& message) -> Agni::Protocol::Json;
auto ResultResponse(const Agni::Protocol::Json& id, Agni::Protocol::Json result) -> Agni::Protocol::Json;
auto Notification(const std::string& method, Agni::Protocol::Json params) -> Agni::Protocol::Json;
void ShowMessage(int type, const std::string& message);
enum class ProtocolError : int
{
    ParseError = -32700,
    InvalidRequest = -32600,
    MethodNotFound = -32601,
    InvalidParams = -32602,
    ServerNotInitialized = -32002,
    RequestCancelled = -32800,
    RequestFailed = -32803,
};
auto TargetSetting(const Agni::Protocol::Json* settings) -> const std::string*;
// `agni.testing: true` (flat or nested): enables the test-only requests (D216).
auto TestingSetting(const Agni::Protocol::Json* settings) -> bool;
// One inlay hint switch (D221): `agni.inlayHints.<key>` flat, nested under
// `agni`, or a bare `inlayHints` object. Empty when the settings do not name it
// (the current value stays).
auto InlayHintSetting(const Agni::Protocol::Json* settings, const std::string& key) -> std::optional<bool>;
} // namespace Agni::Lsp
