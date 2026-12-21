#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

#include "base/Digest.hpp"
#include "cache/snapshot/SyntaxReaderInternal.hpp"
#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Arena.hpp"
#include "model/Module.hpp"

namespace Agni {

namespace {

uint32_t ReadU32LeRaw(const char* p) noexcept {
  return static_cast<uint32_t>(static_cast<unsigned char>(p[0])) |
         (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8u) |
         (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16u) |
         (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24u);
}

bool CtDigestEqual(const uint8_t* a, const Digest& b) noexcept {
  uint8_t diff = 0;
  for (size_t i = 0; i < b.size(); ++i) {
    diff |= static_cast<uint8_t>(a[i] ^ b[i]);
  }
  return diff == 0;
}

}  // namespace

bool DecodeModuleAst(std::string_view bytes, size_t source_size, Module& out) {
  out = Module{};
  if (bytes.size() < kAstCodecHeaderBytes) {
    return false;
  }
  if (std::memcmp(bytes.data(), kAstCodecMagic, sizeof(kAstCodecMagic)) != 0) {
    return false;
  }
  const uint32_t version = ReadU32LeRaw(bytes.data() + 8);
  const uint32_t flags = ReadU32LeRaw(bytes.data() + 12);
  const uint32_t payload_bytes = ReadU32LeRaw(bytes.data() + 16);
  if (version != kAstCodecVersion || flags != 0 ||
      payload_bytes > kAstCodecMaxBytes ||
      bytes.size() !=
          kAstCodecHeaderBytes + static_cast<size_t>(payload_bytes)) {
    return false;
  }

  const std::string_view prefix = bytes.substr(0, kAstCodecPrefixBytes);
  const std::string_view payload(bytes.data() + kAstCodecHeaderBytes,
                                 payload_bytes);
  const Digest expected = AstCodecChecksum(prefix, payload);
  const auto* actual =
      reinterpret_cast<const uint8_t*>(bytes.data() + kAstCodecPrefixBytes);
  if (!CtDigestEqual(actual, expected)) {
    return false;
  }

  syntax_codec_internal::CodecReader reader(payload.data(), payload.size(),
                                            source_size);
  if (!reader.ReadStringTable()) {
    return false;
  }

  Module decoded;
  EnsureArena(decoded);
  {
    AstArenaScope scope(decoded.m_Arena.get());
    syntax_codec_internal::AstDecoder dec{reader};
    dec.ReadModule(decoded);
  }
  if (reader.failed_ || reader.Remaining() != 0) {
    return false;
  }
  out = std::move(decoded);
  return true;
}

}  // namespace Agni
