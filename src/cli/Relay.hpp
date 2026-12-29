#pragma once

#include <iosfwd>
#include <string>

namespace Agni::Cli
{
void Relay(std::ostream& stream, const std::string& text);
} // namespace Agni::Cli
