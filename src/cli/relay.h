#ifndef AGNI_SRC_CLI_RELAY_H_
#define AGNI_SRC_CLI_RELAY_H_

#include <iosfwd>
#include <string>

namespace Agni::cli {
void Relay(std::ostream& stream, const std::string& text);
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_RELAY_H_
