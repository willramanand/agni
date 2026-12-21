#include "cache/snapshot/SyntaxCodec.hpp"

#include <string_view>

#include "base/Digest.hpp"
#include "base/Hash.hpp"

namespace Agni {

namespace {

constexpr std::string_view kAstCodecChecksumDomain =
    "agni-ast-codec-blake3-v1\n";

}  // namespace

Digest AstCodecChecksum(std::string_view prefix20, std::string_view payload) {
  Hasher h;
  h.Update(kAstCodecChecksumDomain).Update(prefix20).Update(payload);
  return h.GetDigest();
}

}  // namespace Agni
