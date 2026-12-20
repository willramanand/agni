#ifndef AGNI_SRC_PROTOCOL_JSON_STRING_H_
#define AGNI_SRC_PROTOCOL_JSON_STRING_H_

#include <string>

namespace crux {

// Append one quoted JSON string. The input must be distinct from the output.
void AppendJsonString(std::string& out, const std::string& value);
std::string JsonString(const std::string& value);

}  // namespace crux

#endif  // AGNI_SRC_PROTOCOL_JSON_STRING_H_
