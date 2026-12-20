#ifndef AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_READER_INTERNAL_HPP_
#define AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_READER_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "cache/snapshot/syntax_codec.h"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni::syntax_codec_internal {

class CodecReader {
 public:
  const uint8_t* ptr_ = nullptr;
  const uint8_t* end_ = nullptr;
  size_t source_size_ = SIZE_MAX;
  bool failed_ = false;
  size_t depth_ = 0;
  uint64_t node_count_ = 0;
  std::vector<std::string> strings_;
  std::vector<std::optional<TypeName>> type_names_;
  std::vector<Expr*> expr_by_id_;
  std::vector<Stmt*> stmt_by_id_;
  std::vector<MatchArm*> arm_by_id_;

  CodecReader(const char* data, size_t size, size_t src_size) noexcept
      : ptr_(reinterpret_cast<const uint8_t*>(data)),
        end_(reinterpret_cast<const uint8_t*>(data) + size),
        source_size_(src_size) {}

  [[nodiscard]] size_t Remaining() const noexcept {
    return static_cast<size_t>(end_ - ptr_);
  }

  void Fail() noexcept { failed_ = true; }

  bool CountNode() noexcept {
    if (failed_ || node_count_ >= kAstCodecMaxNodes) {
      failed_ = true;
      return false;
    }
    ++node_count_;
    return true;
  }

  struct DepthGuard {
    CodecReader& r;
    bool ok = false;
    explicit DepthGuard(CodecReader& reader) noexcept : r(reader) {
      if (!r.failed_ && r.depth_ < kAstCodecMaxDepth) {
        ++r.depth_;
        ok = true;
      } else {
        r.failed_ = true;
      }
    }
    ~DepthGuard() {
      if (ok) {
        --r.depth_;
      }
    }
  };

  uint8_t ReadU8() noexcept {
    if (failed_ || Remaining() < 1) {
      failed_ = true;
      return 0;
    }
    return *ptr_++;
  }

  bool ReadBool() noexcept {
    const uint8_t v = ReadU8();
    if (v > 1) {
      failed_ = true;
      return false;
    }
    return v == 1;
  }

  uint16_t ReadU16() noexcept {
    if (failed_ || Remaining() < 2) {
      failed_ = true;
      return 0;
    }
    const uint16_t v =
        static_cast<uint16_t>(static_cast<uint32_t>(ptr_[0]) |
                              (static_cast<uint32_t>(ptr_[1]) << 8u));
    ptr_ += 2;
    return v;
  }

  uint32_t ReadU32() noexcept {
    if (failed_ || Remaining() < 4) {
      failed_ = true;
      return 0;
    }
    const uint32_t v = static_cast<uint32_t>(ptr_[0]) |
                       (static_cast<uint32_t>(ptr_[1]) << 8u) |
                       (static_cast<uint32_t>(ptr_[2]) << 16u) |
                       (static_cast<uint32_t>(ptr_[3]) << 24u);
    ptr_ += 4;
    return v;
  }

  uint64_t ReadU64() noexcept {
    if (failed_ || Remaining() < 8) {
      failed_ = true;
      return 0;
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) {
      v |= static_cast<uint64_t>(ptr_[i]) << (8u * i);
    }
    ptr_ += 8;
    return v;
  }

  uint64_t ReadVarUint() noexcept {
    uint64_t result = 0;
    unsigned shift = 0;
    while (true) {
      if (failed_ || Remaining() < 1 || shift >= 64) {
        failed_ = true;
        return 0;
      }
      const uint8_t byte = *ptr_++;
      if (shift == 63 && byte > 1) {
        failed_ = true;
        return 0;
      }
      result |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
      if ((byte & 0x80u) == 0) {
        return result;
      }
      shift += 7;
    }
  }

  int64_t ReadVarInt() noexcept {
    const uint64_t zz = ReadVarUint();
    return static_cast<int64_t>((zz >> 1u) ^ (~(zz & 1u) + 1u));
  }

  double ReadF64() noexcept {
    const uint64_t bits = ReadU64();
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
  }

  size_t Count(size_t max_items, size_t min_bytes_per_item = 1) noexcept {
    const uint64_t n = ReadVarUint();
    if (failed_ || n > max_items ||
        (min_bytes_per_item > 0 && n > Remaining() / min_bytes_per_item)) {
      failed_ = true;
      return 0;
    }
    return static_cast<size_t>(n);
  }

  bool ReadStringTable() {
    const size_t n = Count(kAstCodecMaxStrings, 1);
    if (failed_) {
      return false;
    }
    strings_.resize(n);
    type_names_.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t slen = Count(kAstCodecMaxStringBytes, 1);
      if (failed_) {
        return false;
      }
      strings_[i].assign(reinterpret_cast<const char*>(ptr_), slen);
      ptr_ += slen;
    }
    return !failed_;
  }

  std::string ReadString() {
    const uint64_t idx = ReadVarUint();
    if (failed_ || idx >= strings_.size()) {
      failed_ = true;
      return {};
    }
    return strings_[static_cast<size_t>(idx)];
  }

  TypeName ReadTypeName() {
    const uint64_t idx = ReadVarUint();
    if (failed_ || idx >= strings_.size()) {
      failed_ = true;
      return TypeName::void_name();
    }
    auto& slot = type_names_[static_cast<size_t>(idx)];
    if (!slot) {
      slot = TypeName(strings_[static_cast<size_t>(idx)]);
    }
    return *slot;
  }

  Span ReadSpan() noexcept {
    Span s;
    const uint64_t st = ReadVarUint();
    const uint64_t en = ReadVarUint();
    if (failed_ || st > en || en > source_size_) {
      failed_ = true;
      return {};
    }
    s.m_Start = static_cast<size_t>(st);
    s.m_End = static_cast<size_t>(en);
    return s;
  }

  Wide ReadWide() noexcept {
    const uint8_t tag = ReadU8();
    if (failed_) {
      return 0;
    }
    if (tag == 0) {
      return static_cast<Wide>(ReadVarInt());
    }
    if (tag == 1) {
      using UWide = unsigned _BitInt(256);
      UWide uw = 0;
      for (unsigned k = 0; k < 4; ++k) {
        uw |= static_cast<UWide>(ReadU64()) << (k * 64u);
      }
      return static_cast<Wide>(uw);
    }
    failed_ = true;
    return 0;
  }

  WideConstant ReadWideConst() {
    const uint8_t present = ReadU8();
    if (failed_) {
      return {};
    }
    if (present == 0) {
      return {};
    }
    if (present == 1) {
      return WideConstant(ReadWide());
    }
    failed_ = true;
    return {};
  }
};

struct AstDecoder {
  CodecReader& r;

  void ReadTargetPred(TargetPredicate& p);
  void ReadTargetPreds(std::vector<TargetPredicate>& out);
  void ReadBuiltinAnn(BuiltinAnnotation& a);
  void ReadBuiltinAnns(std::vector<BuiltinAnnotation>& out);
  std::shared_ptr<Expr> ReadSharedExpr();
  void ReadUserAnn(UserAnnotation& u);
  void ReadUserAnns(std::vector<UserAnnotation>& out);
  std::shared_ptr<const TypeArguments> ReadTypeArgs();
  void ReadType(Type& t);
  void ReadOptType(OptionalType& ot);
  void ReadGenericParam(GenericParam& g);
  void ReadGenericParams(std::vector<GenericParam>& out);

  AstPtr<Expr> ReadOptExpr();
  AstPtr<Stmt> ReadOptStmt();
  void ReadMatchPattern(MatchPattern& p);
  void ReadMatchArm(MatchArm& arm);
  void ReadExpr(Expr& e);
  void ReadStmt(Stmt& s);

  void ReadReceiverView(ReceiverView& rv);
  void ReadFunction(Function& f);

  void ReadField(Field& f);
  void ReadAssocType(AssociatedType& at);
  void ReadModule(Module& m);
};

}  // namespace Agni::syntax_codec_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_READER_INTERNAL_HPP_
