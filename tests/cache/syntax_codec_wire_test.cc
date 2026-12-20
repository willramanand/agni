#include <cstddef>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>

#include "cache/snapshot/syntax_codec.h"
#include "model/function.h"
#include "model/module.h"
#include "model/type.h"

namespace {
static_assert(crux::ast_codec_version == 6);

// Captured from the version 6 writer at 127d6316c. Decoding this record
// independently of the current encoder guards field order and framing.
constexpr unsigned char kVersion6[] = {
    0x43, 0x4c, 0x58, 0x41, 0x30, 0x31, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x69, 0x00, 0x00, 0x00, 0xe1, 0x04, 0xe9, 0x9c,
    0x03, 0x79, 0x42, 0x06, 0x5f, 0xdc, 0x19, 0x34, 0x6d, 0x9f, 0xe4, 0x66,
    0xfd, 0x81, 0x7e, 0x93, 0x08, 0xeb, 0xe6, 0x2c, 0x7b, 0x85, 0x0a, 0xe5,
    0x15, 0xdd, 0x40, 0x58, 0x04, 0x07, 0x66, 0x69, 0x78, 0x74, 0x75, 0x72,
    0x65, 0x06, 0x61, 0x6e, 0x73, 0x77, 0x65, 0x72, 0x00, 0x03, 0x69, 0x33,
    0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x02, 0x00, 0x00,
    0x02, 0x02, 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x18, 0x04, 0x00, 0x08, 0x4b, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00};

void Require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

void CheckWireFormat() {
  const std::string_view wire(reinterpret_cast<const char*>(kVersion6),
                              sizeof kVersion6);
  crux::Module decoded;
  Require(crux::decode_module_ast(wire, 24, decoded), "existing syntax record");
  Require(decoded.name == "fixture" && decoded.functions.size() == 1 &&
              decoded.functions.front().name == "answer" &&
              decoded.functions.front().public_symbol &&
              decoded.functions.front().span.start == 11 &&
              decoded.functions.front().span.end == 24 &&
              decoded.functions.front().result.name == "i32",
          "decoded module fields");

  crux::Module module;
  module.name = "fixture";
  auto& fn = module.functions.emplace_back();
  fn.name = "answer";
  fn.public_symbol = true;
  fn.span = {11, 24};
  fn.result = crux::Type{"i32"};
  const auto encoded = crux::encode_module_ast(module);
  Require(encoded && encoded->bytes == wire && encoded->node_count == 1 &&
              encoded->string_count == 4,
          "syntax record changed");

  for (size_t end = 0; end < wire.size(); ++end) {
    Require(!crux::decode_module_ast(wire.substr(0, end), 24, decoded),
            "truncated syntax record");
  }
  Require(!crux::decode_module_ast(wire, 23, decoded), "span beyond source");
  Require(!crux::decode_module_ast(std::string(wire) + "!", 24, decoded),
          "trailing syntax bytes");
}
}  // namespace

int main() try {
  CheckWireFormat();
  return 0;
} catch (const std::exception& error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
