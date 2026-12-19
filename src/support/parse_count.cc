#include "support/parse_count.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace crux {

std::optional<size_t> parse_count(const std::string& text) {
    if (text.empty()) {
        return std::nullopt;
    }
    size_t value = 0;
    for (char c : text) {
        const auto digit = static_cast<size_t>(c - '0');
        if (c < '0' || c > '9' || value > (SIZE_MAX - digit) / 10) {
            return std::nullopt;
        }
        value = value * 10 + digit;
    }
    return value;
}

} // namespace crux
