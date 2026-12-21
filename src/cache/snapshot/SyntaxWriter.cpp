#include <cstdint>
#include <optional>
#include <string>

#include "base/Digest.hpp"
#include "cache/snapshot/SyntaxWriterInternal.hpp"
#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Module.hpp"

namespace Agni {

std::optional<EncodedModuleAst> EncodeModuleAst(const Module& module) {
  syntax_codec_internal::CodecWriter writer;
  syntax_codec_internal::AstEncoder enc{writer};
  enc.WriteModule(module);
  auto payload = writer.BuildPayload();
  if (!payload) {
    return std::nullopt;
  }

  std::string prefix;
  prefix.reserve(kAstCodecPrefixBytes);
  prefix.append(kAstCodecMagic, sizeof(kAstCodecMagic));
  syntax_codec_internal::AppendU32Le(prefix, kAstCodecVersion);
  syntax_codec_internal::AppendU32Le(prefix, 0);  // reserved flags
  syntax_codec_internal::AppendU32Le(prefix, static_cast<uint32_t>(payload->size()));

  const Digest csum = AstCodecChecksum(prefix, *payload);

  EncodedModuleAst out;
  out.node_count = writer.node_count_;
  out.string_count = writer.strings_.size();
  out.bytes.reserve(kAstCodecHeaderBytes + payload->size());
  out.bytes.append(prefix);
  out.bytes.append(reinterpret_cast<const char*>(csum.data()), csum.size());
  out.bytes.append(*payload);
  return out;
}

}  // namespace Agni
