#include "cache/snapshot/syntax_codec.h"

#include <string_view>

#include "base/digest.h"
#include "hash.hpp"

namespace crux {

namespace {

constexpr std::string_view kAstCodecChecksumDomain =
    "agni-ast-codec-blake3-v1\n";

}  // namespace

Digest ast_codec_checksum(std::string_view prefix20, std::string_view payload) {
  Hasher h;
  h.update(kAstCodecChecksumDomain).update(prefix20).update(payload);
  return h.digest();
}

}  // namespace crux
