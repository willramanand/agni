#ifndef AGNI_SRC_CLI_RELAY_H_
#define AGNI_SRC_CLI_RELAY_H_

#include <iosfwd>
#include <string>

namespace crux::cli {
void Relay(std::ostream& stream, const std::string& text);
}  // namespace crux::cli

#endif  // AGNI_SRC_CLI_RELAY_H_
