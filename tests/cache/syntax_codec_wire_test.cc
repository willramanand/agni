#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

#include "cache/snapshot/syntax_codec.h"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"

namespace {
static_assert(Agni::kAstCodecVersion == 6);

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

bool Require(bool ok, const char* message) {
  if (!ok) {
    std::fprintf(stderr, "%s\n", message);
    return false;
  }
  return true;
}

bool CheckWireFormat() {
  const std::string_view wire(reinterpret_cast<const char*>(kVersion6),
                              sizeof kVersion6);
  Agni::Module decoded;
  if (!Require(Agni::DecodeModuleAst(wire, 24, decoded),
               "existing syntax record")) {
    return false;
  }
  if (!Require(decoded.name == "fixture" && decoded.functions.size() == 1 &&
                   decoded.functions.front().name == "answer" &&
                   decoded.functions.front().public_symbol &&
                   decoded.functions.front().span.m_Start == 11 &&
                   decoded.functions.front().span.m_End == 24 &&
                   decoded.functions.front().result.name == "i32",
               "decoded module fields")) {
    return false;
  }

  Agni::Module module;
  module.name = "fixture";
  auto& fn = module.functions.emplace_back();
  fn.name = "answer";
  fn.public_symbol = true;
  fn.span = {11, 24};
  fn.result = Agni::Type{"i32"};
  const auto encoded = Agni::EncodeModuleAst(module);
  if (!Require(encoded && encoded->bytes == wire && encoded->node_count == 1 &&
                   encoded->string_count == 4,
               "syntax record changed")) {
    return false;
  }

  for (size_t end = 0; end < wire.size(); ++end) {
    if (!Require(!Agni::DecodeModuleAst(wire.substr(0, end), 24, decoded),
                 "truncated syntax record")) {
      return false;
    }
  }
  if (!Require(!Agni::DecodeModuleAst(wire, 23, decoded),
               "span beyond source")) {
    return false;
  }
  return Require(!Agni::DecodeModuleAst(std::string(wire) + "!", 24, decoded),
                 "trailing syntax bytes");
}
}  // namespace

int main() { return CheckWireFormat() ? 0 : 1; }
