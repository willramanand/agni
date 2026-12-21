// Protocol helpers.
#include "lsp/Protocol.hpp"

#include <optional>
#include <string>
#include <utility>

#include "lsp/Transport.hpp"
#include "protocol/Json.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
Json ErrorResponse(const Json& id, int code, const std::string& message) {
  return Json::Object()
      .Set("jsonrpc", Json::String("2.0"))
      .Set("id", id)
      .Set("error", Json::Object()
                        .Set("code", Json::Number(code))
                        .Set("message", Json::String(message)));
}
Json ResultResponse(const Json& id, Json result) {
  return Json::Object()
      .Set("jsonrpc", Json::String("2.0"))
      .Set("id", id)
      .Set("result", std::move(result));
}
Json Notification(const std::string& method, Json params) {
  return Json::Object()
      .Set("jsonrpc", Json::String("2.0"))
      .Set("method", Json::String(method))
      .Set("params", std::move(params));
}
void ShowMessage(int type, const std::string& message) {
  Send(Notification("window/showMessage",
                    Json::Object()
                        .Set("type", Json::Number(type))
                        .Set("message", Json::String(message))));
}
const std::string* TargetSetting(const Json* settings) {
  if (!settings || !settings->IsObject()) {
    return nullptr;
  }
  if (const auto* flat = settings->StringAt("agni.target")) {
    return flat;
  }
  if (const auto* agni = settings->Get("agni"); agni && agni->IsObject()) {
    if (const auto* nested = agni->StringAt("target")) {
      return nested;
    }
  }
  return settings->StringAt("target");
}
bool TestingSetting(const Json* settings) {
  if (!settings || !settings->IsObject()) {
    return false;
  }
  if (const auto* flat = settings->Get("agni.testing")) {
    return flat->AsBoolean();
  }
  if (const auto* agni = settings->Get("agni"); agni && agni->IsObject()) {
    if (const auto* nested = agni->Get("testing")) {
      return nested->AsBoolean();
    }
  }
  return false;
}
std::optional<bool> InlayHintSetting(const Json* settings,
                                     const std::string& key) {
  if (!settings || !settings->IsObject()) {
    return {};
  }
  const auto boolean = [](const Json* value) -> std::optional<bool> {
    if (value && value->IsBoolean()) {
      return value->AsBoolean();
    }
    return {};
  };
  if (const auto flat = boolean(settings->Get("agni.inlayHints." + key))) {
    return flat;
  }
  if (const auto* agni = settings->Get("agni"); agni && agni->IsObject()) {
    if (const auto* nested = agni->Get("inlayHints");
        nested && nested->IsObject()) {
      if (const auto result = boolean(nested->Get(key))) {
        return result;
      }
    }
  }
  const auto* hints = settings->Get("inlayHints");
  return hints && hints->IsObject() ? boolean(hints->Get(key)) : std::nullopt;
}
}  // namespace Agni::lsp
