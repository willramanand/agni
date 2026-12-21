#ifndef AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_WRITER_INTERNAL_HPP_
#define AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_WRITER_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni::syntax_codec_internal {

inline void AppendU32Le(std::string& out, uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFFu));
  out.push_back(static_cast<char>((v >> 8u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 16u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 24u) & 0xFFu));
}

inline void AppendU64Le(std::string& out, uint64_t v) {
  for (unsigned i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((v >> (8u * i)) & 0xFFu));
  }
}

class CodecWriter {
 public:
  std::string buf_;
  std::vector<std::string> strings_;
  StringUnorderedMap<uint32_t> str_index_;
  std::unordered_map<const Expr*, uint32_t> expr_ids_;
  std::unordered_map<const Stmt*, uint32_t> stmt_ids_;
  std::unordered_map<const MatchArm*, uint32_t> arm_ids_;
  uint32_t next_expr_id_ = 0;
  uint32_t next_stmt_id_ = 0;
  uint32_t next_arm_id_ = 0;
  uint64_t node_count_ = 0;
  size_t depth_ = 0;
  bool failed_ = false;

  void Fail() noexcept { failed_ = true; }

  bool CountNode() noexcept {
    if (failed_ || node_count_ >= kAstCodecMaxNodes) {
      failed_ = true;
      return false;
    }
    ++node_count_;
    return true;
  }

  uint32_t RegisterExpr(const Expr* e) {
    const uint32_t id = next_expr_id_++;
    expr_ids_.emplace(e, id);
    return id;
  }

  uint32_t RegisterStmt(const Stmt* s) {
    const uint32_t id = next_stmt_id_++;
    stmt_ids_.emplace(s, id);
    return id;
  }

  uint32_t RegisterArm(const MatchArm* arm) {
    const uint32_t id = next_arm_id_++;
    arm_ids_.emplace(arm, id);
    return id;
  }

  uint32_t Intern(std::string_view s) {
    if (failed_ || s.size() > kAstCodecMaxStringBytes) {
      failed_ = true;
      return 0;
    }
    if (const auto it = str_index_.find(s); it != str_index_.end()) {
      return it->second;
    }
    if (strings_.size() >= kAstCodecMaxStrings) {
      failed_ = true;
      return 0;
    }
    const auto id = static_cast<uint32_t>(strings_.size());
    strings_.emplace_back(s);
    str_index_.emplace(strings_.back(), id);
    return id;
  }

  void CheckBufLimit() noexcept {
    if (!failed_ && buf_.size() > kAstCodecMaxBytes) {
      failed_ = true;
    }
  }

  void WriteU8(uint8_t v) {
    if (failed_) {
      return;
    }
    buf_.push_back(static_cast<char>(v));
    CheckBufLimit();
  }

  void WriteBool(bool v) { WriteU8(v ? 1u : 0u); }

  void WriteU16(uint16_t v) {
    if (failed_) {
      return;
    }
    buf_.push_back(static_cast<char>(v & 0xFFu));
    buf_.push_back(static_cast<char>((v >> 8u) & 0xFFu));
    CheckBufLimit();
  }

  void WriteU32(uint32_t v) {
    if (failed_) {
      return;
    }
    AppendU32Le(buf_, v);
    CheckBufLimit();
  }

  void WriteU64(uint64_t v) {
    if (failed_) {
      return;
    }
    AppendU64Le(buf_, v);
    CheckBufLimit();
  }

  void WriteVarUint(uint64_t v) {
    if (failed_) {
      return;
    }
    while (v >= 0x80u) {
      buf_.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
      v >>= 7u;
    }
    buf_.push_back(static_cast<char>(v));
    CheckBufLimit();
  }

  void WriteVarInt(int64_t v) {
    const uint64_t uv = static_cast<uint64_t>(v);
    const uint64_t zz = (uv << 1u) ^ static_cast<uint64_t>(v >> 63);
    WriteVarUint(zz);
  }

  void WriteF64(double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    WriteU64(bits);
  }

  void WriteString(std::string_view s) { WriteVarUint(Intern(s)); }

  void WriteSpan(const Span& s) {
    WriteVarUint(s.m_Start);
    WriteVarUint(s.m_End);
  }

  void VecSize(size_t n) {
    if (n > kAstCodecMaxVecItems) {
      failed_ = true;
      return;
    }
    WriteVarUint(n);
  }

  void WriteWide(const Wide& w) {
    if (w >= static_cast<Wide>(INT64_MIN) &&
        w <= static_cast<Wide>(INT64_MAX)) {
      WriteU8(0);
      WriteVarInt(static_cast<int64_t>(w));
    } else {
      WriteU8(1);
      using UWide = unsigned _BitInt(256);
      const UWide uw = static_cast<UWide>(w);
      for (unsigned k = 0; k < 4; ++k) {
        WriteU64(static_cast<uint64_t>(uw >> (k * 64u)));
      }
    }
  }

  void WriteWideConst(const WideConstant& c) {
    if (!c) {
      WriteU8(0);
    } else {
      WriteU8(1);
      WriteWide(*c);
    }
  }

  struct DepthGuard {
    CodecWriter& w;
    bool ok = false;
    explicit DepthGuard(CodecWriter& writer) noexcept : w(writer) {
      if (!w.failed_ && w.depth_ < kAstCodecMaxDepth) {
        ++w.depth_;
        ok = true;
      } else {
        w.failed_ = true;
      }
    }
    ~DepthGuard() {
      if (ok) {
        --w.depth_;
      }
    }
  };

  std::optional<std::string> BuildPayload() const {
    if (failed_ || strings_.size() > kAstCodecMaxStrings) {
      return std::nullopt;
    }
    std::string hdr;
    auto push_varu = [&](uint64_t v) {
      while (v >= 0x80u) {
        hdr.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
        v >>= 7u;
      }
      hdr.push_back(static_cast<char>(v));
    };
    push_varu(strings_.size());
    for (const auto& s : strings_) {
      if (s.size() > kAstCodecMaxStringBytes) {
        return std::nullopt;
      }
      push_varu(s.size());
      hdr.append(s);
      if (hdr.size() + buf_.size() > kAstCodecMaxBytes) {
        return std::nullopt;
      }
    }
    std::string payload;
    payload.reserve(hdr.size() + buf_.size());
    payload.append(hdr);
    payload.append(buf_);
    if (payload.size() > kAstCodecMaxBytes) {
      return std::nullopt;
    }
    return payload;
  }
};

struct AstEncoder {
  CodecWriter& w;

  void WriteTargetPred(const TargetPredicate& p);
  void WriteTargetPreds(const std::vector<TargetPredicate>& v);
  void WriteBuiltinAnn(const BuiltinAnnotation& a);
  void WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v);
  void WriteUserAnn(const UserAnnotation& u);
  void WriteUserAnns(const std::vector<UserAnnotation>& v);
  void WriteTypeArg(const TypeArgument& a);
  void WriteTypeArgs(const TypeArguments& args);
  void WriteType(const Type& t);
  void WriteOptType(const OptionalType& ot);
  void WriteGenericParam(const GenericParam& g);
  void WriteGenericParams(const std::vector<GenericParam>& gs);

  void WriteOptExpr(const Expr* e);
  void WriteOptStmt(const Stmt* s);
  void WriteMatchPattern(const MatchPattern& p);
  void WriteMatchArm(const MatchArm& arm);
  void WriteExpr(const Expr& e);
  void WriteStmt(const Stmt& s);

  void WriteReceiverView(const ReceiverView& rv);
  void WriteFunction(const Function& f);

  void WriteField(const Field& f);
  void WriteAssocType(const AssociatedType& at);
  void WriteModule(const Module& m);
};

}  // namespace Agni::syntax_codec_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_WRITER_INTERNAL_HPP_
