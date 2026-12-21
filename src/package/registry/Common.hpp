#ifndef AGNI_SRC_PACKAGE_REGISTRY_COMMON_HPP_
#define AGNI_SRC_PACKAGE_REGISTRY_COMMON_HPP_

#include <expected>
#include <string>
#include <string_view>

#include "package/Error.hpp"

namespace Agni::project::registry_internal {

[[nodiscard]] inline std::unexpected<Error> reg_error(const std::string& code,
                                                      const std::string& message) {
    return std::unexpected<Error>(Error(code, message));
}
std::string shown(std::string_view text);
bool is_lower_hex64(std::string_view text);
bool valid_bearer_token_syntax(std::string_view token);
std::string url_decode(std::string_view in);
std::string url_encode(std::string_view in);

} // namespace Agni::project::registry_internal

#endif // AGNI_SRC_PACKAGE_REGISTRY_COMMON_HPP_
