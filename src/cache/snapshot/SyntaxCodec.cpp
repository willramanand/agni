#include "cache/snapshot/SyntaxCodec.hpp"

#include <string_view>

#include "base/Digest.hpp"
#include "base/Hash.hpp"

namespace Agni
{

namespace
{

constexpr std::string_view k_AstCodecChecksumDomain = "agni-ast-codec-blake3-v1\n";

} // namespace

auto AstCodecChecksum(std::string_view prefix20, std::string_view payload) -> Digest
{
    Hasher h;
    h.Update(k_AstCodecChecksumDomain).Update(prefix20).Update(payload);
    return h.GetDigest();
}

} // namespace Agni
