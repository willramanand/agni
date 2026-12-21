#pragma once

#include <iosfwd>
#include <string>

namespace Agni::cli {
void Relay(std::ostream& stream, const std::string& text);
}  // namespace Agni::cli
