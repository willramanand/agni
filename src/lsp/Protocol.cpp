// Protocol helpers.
#include "lsp/Protocol.hpp"

#include <optional>
#include <string>
#include <utility>

#include "lsp/Transport.hpp"
#include "protocol/Json.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
auto ErrorResponse(const Json& id, int code, const std::string& message) -> Json
{
    return Json::Object()
        .Set("jsonrpc", Json::String("2.0"))
        .Set("id", id)
        .Set("error", Json::Object().Set("code", Json::Number(code)).Set("message", Json::String(message)));
}
auto ResultResponse(const Json& id, Json result) -> Json
{
    return Json::Object().Set("jsonrpc", Json::String("2.0")).Set("id", id).Set("result", std::move(result));
}
auto Notification(const std::string& method, Json params) -> Json
{
    return Json::Object()
        .Set("jsonrpc", Json::String("2.0"))
        .Set("method", Json::String(method))
        .Set("params", std::move(params));
}
void ShowMessage(int type, const std::string& message)
{
    Send(Notification("window/showMessage",
                      Json::Object().Set("type", Json::Number(type)).Set("message", Json::String(message))));
}
auto TargetSetting(const Json* settings) -> const std::string*
{
    if (!settings || !settings->IsObject())
    {
        return nullptr;
    }
    if (const auto* flat = settings->StringAt("agni.target"))
    {
        return flat;
    }
    if (const auto* agni = settings->Get("agni"); agni && agni->IsObject())
    {
        if (const auto* nested = agni->StringAt("target"))
        {
            return nested;
        }
    }
    return settings->StringAt("target");
}
auto TestingSetting(const Json* settings) -> bool
{
    if (!settings || !settings->IsObject())
    {
        return false;
    }
    if (const auto* flat = settings->Get("agni.testing"))
    {
        return flat->AsBoolean();
    }
    if (const auto* agni = settings->Get("agni"); agni && agni->IsObject())
    {
        if (const auto* nested = agni->Get("testing"))
        {
            return nested->AsBoolean();
        }
    }
    return false;
}
auto InlayHintSetting(const Json* settings, const std::string& key) -> std::optional<bool>
{
    if (!settings || !settings->IsObject())
    {
        return {};
    }
    const auto k_Boolean = [](const Json* value) -> std::optional<bool>
    {
        if (value && value->IsBoolean())
        {
            return value->AsBoolean();
        }
        return {};
    };
    if (const auto k_Flat = k_Boolean(settings->Get("agni.inlayHints." + key)))
    {
        return k_Flat;
    }
    if (const auto* agni = settings->Get("agni"); agni && agni->IsObject())
    {
        if (const auto* nested = agni->Get("inlayHints"); nested && nested->IsObject())
        {
            if (const auto k_Result = k_Boolean(nested->Get(key)))
            {
                return k_Result;
            }
        }
    }
    const auto* hints = settings->Get("inlayHints");
    return hints && hints->IsObject() ? k_Boolean(hints->Get(key)) : std::nullopt;
}
} // namespace Agni::Lsp
