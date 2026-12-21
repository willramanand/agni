#ifndef AGNI_SRC_PACKAGE_REGISTRY_COMMON_HPP_
#define AGNI_SRC_PACKAGE_REGISTRY_COMMON_HPP_

#include <expected>
#include <string>
#include <string_view>

#include "package/Error.hpp"

namespace Agni::Project::RegistryInternal
{

[[nodiscard]]
inline auto RegError(const std::string& code, const std::string& message) -> std::unexpected<Error>
{
    return std::unexpected<Error>(Error(code, message));
}
auto Shown(std::string_view text) -> std::string;
auto IsLowerHex64(std::string_view text) -> bool;
auto ValidBearerTokenSyntax(std::string_view token) -> bool;
auto UrlDecode(std::string_view in) -> std::string;
auto UrlEncode(std::string_view in) -> std::string;

} // namespace Agni::Project::RegistryInternal

#endif // AGNI_SRC_PACKAGE_REGISTRY_COMMON_HPP_
