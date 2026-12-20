#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "cache/snapshot/syntax_codec.h"
#include "cache/snapshot/syntax_traits.h"
#include "language/builtin_roles.h"
#include "language/lang_items.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/type_name.h"
#include "model/wide_constant.h"
#include "source/span.h"
#include "target.hpp"

namespace crux {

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

using syntax_codec_internal::UnpackTraits;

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
    if (failed_ || node_count_ >= ast_codec_max_nodes) {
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
      if (!r.failed_ && r.depth_ < ast_codec_max_depth) {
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
    const size_t n = Count(ast_codec_max_strings, 1);
    if (failed_) {
      return false;
    }
    strings_.resize(n);
    type_names_.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t slen = Count(ast_codec_max_string_bytes, 1);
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
    s.start = static_cast<size_t>(st);
    s.end = static_cast<size_t>(en);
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

  void ReadTargetPred(TargetPredicate& p) {
    const CodecReader::DepthGuard dg(r);
    if (!dg.ok || !r.CountNode()) {
      return;
    }
    const uint8_t kind_raw = r.ReadU8();
    if (r.failed_ || kind_raw > static_cast<uint8_t>(TargetPredicate::Not)) {
      r.Fail();
      return;
    }
    p.kind = static_cast<TargetPredicate::Kind>(kind_raw);
    p.predicate = r.ReadString();
    p.value = r.ReadString();
    p.span = r.ReadSpan();
    const size_t n = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    p.children.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadTargetPred(p.children[i]);
      if (r.failed_) {
        return;
      }
    }
  }

  void ReadTargetPreds(std::vector<TargetPredicate>& out) {
    const size_t n = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadTargetPred(out[i]);
      if (r.failed_) {
        return;
      }
    }
  }

  void ReadBuiltinAnn(BuiltinAnnotation& a) {
    a.space = r.ReadString();
    a.name = r.ReadString();
    if (r.ReadBool()) {
      a.number = r.ReadVarUint();
    } else {
      a.number.reset();
    }
    if (r.ReadBool()) {
      a.text = r.ReadString();
    } else {
      a.text.reset();
    }
    a.span = r.ReadSpan();
    const size_t mn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    a.more_texts.resize(mn);
    for (size_t i = 0; i < mn; ++i) {
      a.more_texts[i] = r.ReadString();
    }
    if (r.ReadBool()) {
      a.constant = r.ReadString();
    } else {
      a.constant.reset();
    }
    a.constant_span = r.ReadSpan();
  }

  void ReadBuiltinAnns(std::vector<BuiltinAnnotation>& out) {
    const size_t n = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadBuiltinAnn(out[i]);
      if (r.failed_) {
        return;
      }
    }
  }

  std::shared_ptr<Expr> ReadSharedExpr() {
    const AstArenaPauseGuard pause;
    auto e = std::make_shared<Expr>();
    ReadExpr(*e);
    if (r.failed_) {
      return nullptr;
    }
    return e;
  }

  void ReadUserAnn(UserAnnotation& u) {
    u.path = r.ReadString();
    const size_t sn = r.Count(ast_codec_max_vec_items, 2);
    if (r.failed_) {
      return;
    }
    u.segment_spans.resize(sn);
    for (size_t i = 0; i < sn; ++i) {
      u.segment_spans[i] = r.ReadSpan();
    }
    u.path_span = r.ReadSpan();
    u.span = r.ReadSpan();
    if (r.ReadBool()) {
      u.init = ReadSharedExpr();
    } else {
      u.init.reset();
    }
    u.resolved_struct = r.ReadString();
    u.canonical_value = r.ReadString();
    u.display_value = r.ReadString();
    if (r.ReadBool()) {
      u.evaluated = ReadSharedExpr();
    } else {
      u.evaluated.reset();
    }
  }

  void ReadUserAnns(std::vector<UserAnnotation>& out) {
    const size_t n = r.Count(ast_codec_max_vec_items, 8);
    if (r.failed_) {
      return;
    }
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadUserAnn(out[i]);
      if (r.failed_) {
        return;
      }
    }
  }

  std::shared_ptr<const TypeArguments> ReadTypeArgs() {
    const size_t n = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return nullptr;
    }
    auto out = std::make_shared<TypeArguments>(n);
    for (size_t i = 0; i < n; ++i) {
      auto& a = (*out)[i];
      ReadType(a.type);
      if (r.ReadBool()) {
        a.value = ReadSharedExpr();
      }
      a.span = r.ReadSpan();
      a.resolved = r.ReadBool();
      if (r.failed_) {
        return nullptr;
      }
    }
    return out;
  }

  void ReadType(Type& t) {
    const CodecReader::DepthGuard dg(r);
    if (!dg.ok || !r.CountNode()) {
      return;
    }
    const uint16_t flags = r.ReadU16();
    if (r.failed_) {
      return;
    }
    const uint8_t form_raw = static_cast<uint8_t>(flags & 0x0Fu);
    if (form_raw > static_cast<uint8_t>(Type::Tuple)) {
      r.Fail();
      return;
    }
    t.form = static_cast<Type::Form>(form_raw);
    t.self_spelled = (flags & (1u << 4)) != 0;
    t.name = r.ReadTypeName();
    if (flags & (1u << 14)) {
      t.parameter_scope = r.ReadString();
    }
    t.length = (flags & (1u << 5)) != 0 ? r.ReadVarUint() : 0;
    if (flags & (1u << 6)) {
      t.length_text = r.ReadString();
    }
    if (flags & (1u << 7)) {
      t.spelling = r.ReadString();
    }
    if (flags & (1u << 8)) {
      t.length_expr = ReadSharedExpr();
    }
    if (flags & (1u << 9)) {
      auto el = std::make_shared<Type>();
      ReadType(*el);
      t.element = std::move(el);
    }
    if (flags & (1u << 10)) {
      auto er = std::make_shared<Type>();
      ReadType(*er);
      t.error = std::move(er);
    }
    if (flags & (1u << 11)) {
      const uint64_t packed = r.ReadVarUint();
      if (r.failed_ ||
          (packed >> 20u) > static_cast<uint64_t>(LiteralRole::WText)) {
        r.Fail();
        return;
      }
      t.traits = std::make_shared<TypeTraits>(
          UnpackTraits(static_cast<uint32_t>(packed)));
    }
    if (flags & (1u << 12)) {
      t.args = ReadTypeArgs();
    }
    if (flags & (1u << 13)) {
      const size_t pn = r.Count(ast_codec_max_vec_items, 3);
      if (r.failed_) {
        return;
      }
      auto ps = std::make_shared<std::vector<Type>>(pn);
      for (size_t i = 0; i < pn; ++i) {
        ReadType((*ps)[i]);
        if (r.failed_) {
          return;
        }
      }
      t.params = std::move(ps);
    }
  }

  void ReadOptType(OptionalType& ot) {
    if (r.ReadBool()) {
      Type t;
      ReadType(t);
      ot = std::move(t);
    } else {
      ot.reset();
    }
  }

  void ReadGenericParam(GenericParam& g) {
    const CodecReader::DepthGuard dg(r);
    if (!dg.ok || !r.CountNode()) {
      return;
    }
    g.name = r.ReadString();
    g.span = r.ReadSpan();
    const size_t bn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    g.bounds.resize(bn);
    for (size_t i = 0; i < bn; ++i) {
      g.bounds[i] = r.ReadString();
    }
    ReadOptType(g.const_type);
    const uint32_t flags = r.ReadU32();
    g.linear = (flags & (1u << 0)) != 0;
    g.ref = (flags & (1u << 1)) != 0;
    g.copy_bound = (flags & (1u << 2)) != 0;
    g.linear_bound = (flags & (1u << 3)) != 0;
    g.plain_bound = (flags & (1u << 4)) != 0;
    g.share_bound = (flags & (1u << 5)) != 0;
    g.transfer_bound = (flags & (1u << 6)) != 0;
    g.reload_safe_bound = (flags & (1u << 7)) != 0;
    g.record_bound = (flags & (1u << 8)) != 0;
    g.enum_bound = (flags & (1u << 9)) != 0;
    g.fn_bound_mutable = (flags & (1u << 10)) != 0;
    g.fn_bound_once = (flags & (1u << 11)) != 0;
    g.requires_result_free = (flags & (1u << 12)) != 0;
    g.requires_shared_borrows = (flags & (1u << 13)) != 0;
    g.no_drop_bound = (flags & (1u << 14)) != 0;
    g.owned_bound = (flags & (1u << 15)) != 0;
    g.fn_bound_lending = (flags & (1u << 16)) != 0;
    ReadOptType(g.default_type);
    ReadType(g.type);
    const size_t ban = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    g.bound_args.resize(ban);
    for (size_t i = 0; i < ban; ++i) {
      if (r.ReadBool()) {
        g.bound_args[i] = ReadTypeArgs();
      }
    }
    const size_t ian = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    g.interface_args.resize(ian);
    for (size_t i = 0; i < ian; ++i) {
      const size_t tn = r.Count(ast_codec_max_vec_items, 3);
      if (r.failed_) {
        return;
      }
      g.interface_args[i].resize(tn);
      for (size_t j = 0; j < tn; ++j) {
        ReadType(g.interface_args[i][j]);
      }
    }
    ReadOptType(g.fn_bound);
    ReadOptType(g.fn_signature);
    const size_t pn = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    g.projections.resize(pn);
    for (size_t i = 0; i < pn; ++i) {
      ReadGenericParam(g.projections[i]);
      if (r.failed_) {
        return;
      }
    }
  }

  void ReadGenericParams(std::vector<GenericParam>& out) {
    const size_t n = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadGenericParam(out[i]);
      if (r.failed_) {
        return;
      }
    }
  }

  AstPtr<Expr> ReadOptExpr() {
    if (!r.ReadBool() || r.failed_) {
      return nullptr;
    }
    auto e = make_expr<Expr>();
    ReadExpr(*e);
    return e;
  }

  AstPtr<Stmt> ReadOptStmt() {
    if (!r.ReadBool() || r.failed_) {
      return nullptr;
    }
    auto s = make_stmt<Stmt>();
    ReadStmt(*s);
    return s;
  }

  void ReadMatchPattern(MatchPattern& p) {
    const CodecReader::DepthGuard dg(r);
    if (!dg.ok || !r.CountNode()) {
      return;
    }
    const uint8_t kind_raw = r.ReadU8();
    if (r.failed_ ||
        kind_raw > static_cast<uint8_t>(MatchPattern::Kind::Variant)) {
      r.Fail();
      return;
    }
    p.kind = static_cast<MatchPattern::Kind>(kind_raw);
    p.span = r.ReadSpan();
    p.name = r.ReadString();
    ReadOptType(p.struct_type);
    const size_t en = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    p.entries.resize(en);
    for (size_t i = 0; i < en; ++i) {
      p.entries[i].key = r.ReadString();
      p.entries[i].span = r.ReadSpan();
      if (r.ReadBool()) {
        p.entries[i].sub = std::make_shared<MatchPattern>();
        ReadMatchPattern(*p.entries[i].sub);
      }
    }
    const size_t vn = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    p.values.resize(vn);
    for (size_t i = 0; i < vn; ++i) {
      p.values[i].low = ReadOptExpr();
      p.values[i].high = ReadOptExpr();
      p.values[i].span = r.ReadSpan();
      p.values[i].exclusive = r.ReadBool();
    }
    p.bool_val = r.ReadBool();
    p.arity = static_cast<size_t>(r.ReadVarUint());
    p.rest = r.ReadBool();
  }

  void ReadMatchArm(MatchArm& arm) {
    const CodecReader::DepthGuard dg(r);
    if (!dg.ok || !r.CountNode()) {
      return;
    }
    r.arm_by_id_.push_back(&arm);
    arm.span = r.ReadSpan();
    arm.variant = r.ReadString();
    const size_t fn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    arm.fields.resize(fn);
    for (size_t i = 0; i < fn; ++i) {
      arm.fields[i] = r.ReadString();
    }
    const size_t bn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    arm.bindings.resize(bn);
    for (size_t i = 0; i < bn; ++i) {
      arm.bindings[i] = r.ReadString();
    }
    const size_t fin = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    arm.field_indices.resize(fin);
    for (size_t i = 0; i < fin; ++i) {
      arm.field_indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
    const size_t sn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    arm.symbols.resize(sn);
    for (size_t i = 0; i < sn; ++i) {
      arm.symbols[i] = static_cast<int>(r.ReadVarInt());
    }
    const size_t tn = r.Count(ast_codec_max_vec_items, 3);
    if (r.failed_) {
      return;
    }
    arm.types.resize(tn);
    for (size_t i = 0; i < tn; ++i) {
      ReadType(arm.types[i]);
    }
    arm.variant_index = static_cast<size_t>(r.ReadVarUint());
    const uint8_t flags = r.ReadU8();
    arm.wildcard = (flags & (1u << 0)) != 0;
    arm.terminates = (flags & (1u << 1)) != 0;
    arm.positional = (flags & (1u << 2)) != 0;
    arm.is_struct_pattern = (flags & (1u << 3)) != 0;
    const size_t vn = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    arm.values.resize(vn);
    for (size_t i = 0; i < vn; ++i) {
      arm.values[i].low = ReadOptExpr();
      arm.values[i].high = ReadOptExpr();
      arm.values[i].span = r.ReadSpan();
      arm.values[i].exclusive = r.ReadBool();
    }
    if (r.ReadBool()) {
      arm.pattern = std::make_shared<MatchPattern>();
      ReadMatchPattern(*arm.pattern);
    }
    const size_t ppn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    arm.payload_patterns.resize(ppn);
    for (size_t i = 0; i < ppn; ++i) {
      if (r.ReadBool()) {
        arm.payload_patterns[i] = std::make_shared<MatchPattern>();
        ReadMatchPattern(*arm.payload_patterns[i]);
      }
    }
    arm.or_group = static_cast<uint32_t>(r.ReadVarUint());
    const size_t altn = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    arm.alternatives.resize(altn);
    for (size_t i = 0; i < altn; ++i) {
      auto& alt = arm.alternatives[i];
      alt.span = r.ReadSpan();
      alt.variant = r.ReadString();
      const size_t afn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      alt.fields.resize(afn);
      for (size_t j = 0; j < afn; ++j) {
        alt.fields[j] = r.ReadString();
      }
      const size_t abn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      alt.bindings.resize(abn);
      for (size_t j = 0; j < abn; ++j) {
        alt.bindings[j] = r.ReadString();
      }
      const size_t apn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      alt.payload_patterns.resize(apn);
      for (size_t j = 0; j < apn; ++j) {
        if (r.ReadBool()) {
          alt.payload_patterns[j] = std::make_shared<MatchPattern>();
          ReadMatchPattern(*alt.payload_patterns[j]);
        }
      }
      alt.positional = r.ReadBool();
      if (r.failed_) {
        return;
      }
    }
    arm.guard = ReadOptExpr();
    arm.expr = ReadOptExpr();
    arm.body = ReadOptStmt();
    ReadTargetPreds(arm.target_conditions);
  }

  void ReadExpr(Expr& e) {
    const CodecReader::DepthGuard dg(r);
    if (!dg.ok || !r.CountNode()) {
      return;
    }
    r.expr_by_id_.push_back(&e);
    const uint8_t kind_raw = r.ReadU8();
    const uint8_t lit_raw = r.ReadU8();
    if (r.failed_ || kind_raw > static_cast<uint8_t>(Expr::PointerMethod) ||
        lit_raw > static_cast<uint8_t>(Expr::Literal::DirEntries)) {
      r.Fail();
      return;
    }
    e.kind = static_cast<Expr::Kind>(kind_raw);
    e.literal = static_cast<Expr::Literal>(lit_raw);
    e.span = r.ReadSpan();
    e.text = r.ReadString();
    const uint32_t flags = r.ReadU32();
    auto get_bit = [&](unsigned bit) noexcept {
      return (flags & (uint32_t{1} << bit)) != 0;
    };
    e.parenthesized = get_bit(0);
    e.raw_value_read = get_bit(1);
    e.range_index = get_bit(2);
    e.rest_defaults = get_bit(3);
    e.type_args_on_type = get_bit(4);
    e.self_spelled = get_bit(5);
    e.params_pack = get_bit(6);
    e.borrow_carried = get_bit(7);
    e.is_place = get_bit(8);
    e.mutable_place = get_bit(9);
    e.redundant_cast = get_bit(11);
    e.union_member = get_bit(12);
    e.terminates = get_bit(13);
    e.statement_match = get_bit(14);
    e.operands_first = get_bit(15);
    e.fresh_loan = get_bit(16);
    e.carried_view = get_bit(17);
    e.store_result = get_bit(18);
    e.moves_opaque_inputs = get_bit(19);
    e.scoped_spawn = get_bit(20);
    e.interpolation = get_bit(21);
    e.prechecked = get_bit(22);
    e.result_constructor = get_bit(23);
    e.layout_query = get_bit(24);
    e.embed_pending = get_bit(25);
    e.autoref = get_bit(26);

    const uint16_t ext = r.ReadU16();
    ReadType(e.type);

    if (ext & (1u << 0)) {
      const size_t an = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      e.args.reserve(an);
      for (size_t i = 0; i < an; ++i) {
        e.args.push_back(ReadOptExpr());
        if (r.failed_) {
          return;
        }
      }
    }
    if (ext & (1u << 1)) {
      const size_t mn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      e.arms.reserve(mn);
      for (size_t i = 0; i < mn; ++i) {
        if (r.ReadBool()) {
          auto arm = make_match_arm<MatchArm>();
          ReadMatchArm(*arm);
          e.arms.push_back(std::move(arm));
        } else {
          e.arms.push_back(nullptr);
        }
        if (r.failed_) {
          return;
        }
      }
    }
    if (ext & (1u << 2)) {
      e.count = ReadSharedExpr();
    }
    if (ext & (1u << 3)) {
      Type ct;
      ReadType(ct);
      e.cast_type = std::move(ct);
    }
    if (ext & (1u << 4)) {
      e.constant = r.ReadWideConst();
    }
    if (ext & (1u << 5)) {
      e.floating_constant = r.ReadF64();
    }
    if (ext & (1u << 6)) {
      e.symbol = static_cast<int>(r.ReadVarInt());
      e.dyn_slot = static_cast<int>(r.ReadVarInt());
      e.wrap = static_cast<int>(r.ReadVarInt());
    }
    if (ext & (1u << 7)) {
      e.link_name = r.ReadString();
    }
    if (ext & (1u << 8)) {
      e.type_args = ReadTypeArgs();
    }
    if (ext & (1u << 9)) {
      const size_t ban = r.Count(ast_codec_max_vec_items, 3);
      if (r.failed_) {
        return;
      }
      auto ba = std::make_shared<std::vector<Type>>(ban);
      for (size_t i = 0; i < ban; ++i) {
        ReadType((*ba)[i]);
        if (r.failed_) {
          return;
        }
      }
      e.bound_arguments = std::move(ba);
    }
    if (ext & (1u << 10)) {
      if (r.ReadBool()) {
        e.borrow_source = static_cast<size_t>(r.ReadVarUint());
      }
      const size_t bfn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      e.borrow_field.resize(bfn);
      for (size_t i = 0; i < bfn; ++i) {
        e.borrow_field[i] = static_cast<size_t>(r.ReadVarUint());
      }
      if (r.ReadBool()) {
        const size_t bsmn = r.Count(ast_codec_max_vec_items, 1);
        if (r.failed_) {
          return;
        }
        auto bsm = std::make_shared<std::vector<size_t>>(bsmn);
        for (size_t i = 0; i < bsmn; ++i) {
          (*bsm)[i] = static_cast<size_t>(r.ReadVarUint());
        }
        e.borrow_sources_more = std::move(bsm);
      }
    }
    if (ext & (1u << 11)) {
      e.packed_align = r.ReadVarUint();
      e.bit_width = r.ReadVarUint();
      e.tree_depth = static_cast<size_t>(r.ReadVarUint());
      e.module_segments = static_cast<size_t>(r.ReadVarUint());
    }
    if (ext & (1u << 12)) {
      const size_t fnn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      e.field_names.resize(fnn);
      for (size_t i = 0; i < fnn; ++i) {
        e.field_names[i] = r.ReadString();
      }
      const size_t fin = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      e.field_indices.resize(fin);
      for (size_t i = 0; i < fin; ++i) {
        e.field_indices[i] = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }

  void ReadStmt(Stmt& s) {
    const CodecReader::DepthGuard dg(r);
    if (!dg.ok || !r.CountNode()) {
      return;
    }
    r.stmt_by_id_.push_back(&s);
    const uint8_t kind_raw = r.ReadU8();
    if (r.failed_ || kind_raw > static_cast<uint8_t>(Stmt::ConstFor)) {
      r.Fail();
      return;
    }
    s.kind = static_cast<Stmt::Kind>(kind_raw);
    const uint16_t flags = r.ReadU16();
    s.mutable_binding = (flags & (1u << 0)) != 0;
    s.value_first = (flags & (1u << 1)) != 0;
    s.unsafe_block = (flags & (1u << 2)) != 0;
    s.if_let_pattern = (flags & (1u << 3)) != 0;
    s.range_for = (flags & (1u << 4)) != 0;
    s.for_in = (flags & (1u << 5)) != 0;
    s.for_exclusive = (flags & (1u << 6)) != 0;
    s.for_enumerate = (flags & (1u << 7)) != 0;
    s.destructure_part = (flags & (1u << 8)) != 0;
    s.destructure_end = (flags & (1u << 9)) != 0;
    s.async_let = (flags & (1u << 14)) != 0;
    s.consume_self = (flags & (1u << 15)) != 0;
    s.span = r.ReadSpan();
    s.symbol = static_cast<int>(r.ReadVarInt());
    s.loop_depth = static_cast<int>(r.ReadVarInt());
    s.name = r.ReadString();
    if (flags & (1u << 13)) {
      s.op = r.ReadString();
      s.label = r.ReadString();
    }
    if (flags & (1u << 10)) {
      auto d = std::make_shared<Stmt::Destructure>();
      ReadType(d->type);
      const size_t fn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      d->fields.resize(fn);
      for (size_t i = 0; i < fn; ++i) {
        d->fields[i] = r.ReadString();
      }
      const size_t nn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      d->names.resize(nn);
      for (size_t i = 0; i < nn; ++i) {
        d->names[i] = r.ReadString();
      }
      const size_t sn = r.Count(ast_codec_max_vec_items, 2);
      if (r.failed_) {
        return;
      }
      d->spans.resize(sn);
      for (size_t i = 0; i < sn; ++i) {
        d->spans[i] = r.ReadSpan();
      }
      const size_t in = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      d->indices.resize(in);
      for (size_t i = 0; i < in; ++i) {
        d->indices[i] = static_cast<size_t>(r.ReadVarUint());
      }
      d->arity = static_cast<size_t>(r.ReadVarUint());
      d->rest = r.ReadBool();
      d->tuple = r.ReadBool();
      d->allow_ref = r.ReadBool();
      s.destructure = std::move(d);
    }
    if (flags & (1u << 11)) {
      auto cf = std::make_shared<Stmt::ConstForInfo>();
      const uint8_t cf_kind = r.ReadU8();
      if (r.failed_ ||
          cf_kind > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig)) {
        r.Fail();
        return;
      }
      cf->kind = static_cast<Stmt::ConstForInfo::Kind>(cf_kind);
      cf->var_name = r.ReadString();
      cf->var_span = r.ReadSpan();
      cf->param_name = r.ReadString();
      ReadGenericParams(cf->bounds);
      const size_t ptn = r.Count(ast_codec_max_vec_items, 3);
      if (r.failed_) {
        return;
      }
      cf->prefix_types.resize(ptn);
      for (size_t i = 0; i < ptn; ++i) {
        ReadType(cf->prefix_types[i]);
      }
      ReadType(cf->target_type);
      ReadType(cf->field_type);
      cf->parent_variant_symbol = static_cast<int>(r.ReadVarInt());
      s.const_for = std::move(cf);
    }
    if (flags & (1u << 12)) {
      Type ann;
      ReadType(ann);
      s.annotation = std::move(ann);
    }
    ReadType(s.type);
    s.expr = ReadOptExpr();
    s.condition = ReadOptExpr();
    s.place = ReadOptExpr();
    const size_t stn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    s.statements.reserve(stn);
    for (size_t i = 0; i < stn; ++i) {
      s.statements.push_back(ReadOptStmt());
      if (r.failed_) {
        return;
      }
    }
    s.body = ReadOptStmt();
    s.otherwise = ReadOptStmt();
    s.init = ReadOptStmt();
    s.increment = ReadOptStmt();
  }

  void ReadReceiverView(ReceiverView& rv) {
    rv.active = r.ReadBool();
    const size_t n = r.Count(ast_codec_max_vec_items, 3);
    if (r.failed_) {
      return;
    }
    rv.entries.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& e = rv.entries[i];
      const size_t fnn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      e.field_names.resize(fnn);
      for (size_t j = 0; j < fnn; ++j) {
        e.field_names[j] = r.ReadString();
      }
      const size_t fin = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      e.field_indices.resize(fin);
      for (size_t j = 0; j < fin; ++j) {
        e.field_indices[j] = static_cast<size_t>(r.ReadVarUint());
      }
      e.exclusive = r.ReadBool();
      e.span = r.ReadSpan();
    }
  }

  void ReadFunction(Function& f) {
    f.name = r.ReadString();
    f.link_name = r.ReadString();
    ReadBuiltinAnns(f.annotations);
    ReadUserAnns(f.user_annotations);
    f.inline_hint = r.ReadString();
    f.destructor_target = r.ReadString();
    f.borrow_from = r.ReadString();
    const size_t bffn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.borrow_from_fields.resize(bffn);
    for (size_t i = 0; i < bffn; ++i) {
      f.borrow_from_fields[i] = r.ReadString();
    }
    const size_t bfn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.borrow_field.resize(bfn);
    for (size_t i = 0; i < bfn; ++i) {
      f.borrow_field[i] = static_cast<size_t>(r.ReadVarUint());
    }
    const uint8_t abi_raw = r.ReadU8();
    if (r.failed_ || abi_raw > static_cast<uint8_t>(Abi::VectorCall)) {
      r.Fail();
      return;
    }
    f.abi = static_cast<Abi>(abi_raw);
    f.dyn_slot = static_cast<int>(r.ReadVarInt());
    if (r.ReadBool()) {
      f.borrow_source = static_cast<size_t>(r.ReadVarUint());
    }
    const size_t bfmn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.borrow_from_more.resize(bfmn);
    for (size_t i = 0; i < bfmn; ++i) {
      f.borrow_from_more[i] = r.ReadString();
    }
    if (r.ReadBool()) {
      const size_t bsmn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      auto bsm = std::make_shared<std::vector<size_t>>(bsmn);
      for (size_t i = 0; i < bsmn; ++i) {
        (*bsm)[i] = static_cast<size_t>(r.ReadVarUint());
      }
      f.borrow_sources_more = std::move(bsm);
    }
    f.receiver_view_span = r.ReadSpan();
    const size_t rven = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.receiver_view_entries.resize(rven);
    for (size_t i = 0; i < rven; ++i) {
      f.receiver_view_entries[i] = r.ReadString();
    }
    ReadReceiverView(f.exported_receiver_view);
    ReadReceiverView(f.inferred_receiver_view);
    f.span = r.ReadSpan();

    const uint64_t flags = r.ReadVarUint();
    auto get_bit = [&](unsigned bit) noexcept {
      return (flags & (uint64_t{1} << bit)) != 0;
    };
    f.borrow_carried = get_bit(0);
    f.c_variadic = get_bit(1);
    f.public_symbol = get_bit(2);
    f.receiver = get_bit(3);
    f.linear_consumer = get_bit(4);
    f.fresh_loan = get_bit(5);
    f.carried_view = get_bit(6);
    f.foreign_symbol = get_bit(7);
    f.foreign_table = get_bit(8);
    f.store_result = get_bit(10);
    f.scoped_spawn = get_bit(11);
    f.scope_entry = get_bit(12);
    f.scope_body = get_bit(13);
    f.unsafe_function = get_bit(14);
    f.const_fn = get_bit(15);
    f.const_ready = get_bit(16);
    f.package_only = get_bit(17);
    f.never_result = get_bit(18);
    f.instance = get_bit(19);
    f.body_portable = get_bit(20);
    f.summary_skipped = get_bit(21);
    f.poisoned = get_bit(22);
    f.sealed_builtin = get_bit(23);
    f.builtin = get_bit(24);
    f.default_body_template = get_bit(25);
    f.default_needs_record = get_bit(26);
    f.default_needs_enum = get_bit(27);
    f.has_default_body = get_bit(28);
    f.placeholder = get_bit(29);
    f.partial_body = get_bit(30);
    f.expression_body = get_bit(31);
    f.closure = get_bit(32);
    f.closure_scanned = get_bit(33);
    f.closure_rewritten = get_bit(34);
    f.receiver_view_written = get_bit(35);
    f.test = get_bit(36);
    f.test_serial = get_bit(37);
    f.bench = get_bit(38);
    f.panic_hook = get_bit(39);
    f.async_function = get_bit(40);
    f.infer_closure_result = get_bit(42);

    const uint8_t cabi_raw = r.ReadU8();
    if (r.failed_ || cabi_raw > static_cast<uint8_t>(Function::CAbi::Local)) {
      r.Fail();
      return;
    }
    f.c_abi = static_cast<Function::CAbi>(cabi_raw);
    f.reflect_slot = r.ReadU8();
    f.builtin_slot = r.ReadU8();
    if (r.failed_ || f.reflect_slot > reflect_items.size() ||
        f.builtin_slot > builtin_roles.size()) {
      r.Fail();
      return;
    }

    const size_t tfn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.target_features.resize(tfn);
    for (size_t i = 0; i < tfn; ++i) {
      f.target_features[i] = r.ReadString();
    }
    const size_t itfn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.inherited_target_features.resize(itfn);
    for (size_t i = 0; i < itfn; ++i) {
      f.inherited_target_features[i] = r.ReadString();
    }
    ReadGenericParams(f.generics);
    ReadGenericParams(f.owner_bounds);
    f.owner_bounds_span = r.ReadSpan();
    f.owner_generics = static_cast<size_t>(r.ReadVarUint());
    ReadOptType(f.method_type);
    if (r.ReadBool()) {
      f.conformance_statement = static_cast<size_t>(r.ReadVarUint());
    }
    const size_t ain = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.also_implements.resize(ain);
    for (size_t i = 0; i < ain; ++i) {
      f.also_implements[i] = static_cast<size_t>(r.ReadVarUint());
    }
    ReadOptType(f.receiver_path);
    ReadOptType(f.conformance_qualifier);
    if (r.ReadBool()) {
      const size_t ban = r.Count(ast_codec_max_vec_items, 3);
      if (r.failed_) {
        return;
      }
      auto ba = std::make_shared<std::vector<Type>>(ban);
      for (size_t i = 0; i < ban; ++i) {
        ReadType((*ba)[i]);
        if (r.failed_) {
          return;
        }
      }
      f.bound_arguments = std::move(ba);
    }
    ReadType(f.result);
    const size_t pn = r.Count(ast_codec_max_vec_items, 6);
    if (r.failed_) {
      return;
    }
    f.parameters.resize(pn);
    for (size_t i = 0; i < pn; ++i) {
      auto& p = f.parameters[i];
      p.name = r.ReadString();
      ReadType(p.type);
      p.span = r.ReadSpan();
      p.mutable_binding = r.ReadBool();
      p.symbol = static_cast<int>(r.ReadVarInt());
      p.raw_address = r.ReadBool();
      p.params = r.ReadBool();
      p.pinning = r.ReadBool();
      if (r.failed_) {
        return;
      }
    }
    const size_t rpn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.replaces_parameters.resize(rpn);
    for (size_t i = 0; i < rpn; ++i) {
      f.replaces_parameters[i] = r.ReadBool();
    }
    const size_t rsn = r.Count(ast_codec_max_vec_items, 2);
    if (r.failed_) {
      return;
    }
    f.replacement_spans.resize(rsn);
    for (size_t i = 0; i < rsn; ++i) {
      f.replacement_spans[i] = r.ReadSpan();
    }
    const size_t rcn = r.Count(ast_codec_max_vec_items, 5);
    if (r.failed_) {
      return;
    }
    f.replacement_calls.resize(rcn);
    for (size_t i = 0; i < rcn; ++i) {
      f.replacement_calls[i].callee = r.ReadString();
      f.replacement_calls[i].callee_parameter =
          static_cast<size_t>(r.ReadVarUint());
      f.replacement_calls[i].parameter = static_cast<size_t>(r.ReadVarUint());
      f.replacement_calls[i].span = r.ReadSpan();
    }
    f.body = ReadOptStmt();
    f.lazy_body = r.ReadSpan();
    ReadTargetPreds(f.target_conditions);
    const size_t con = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.closure_outer.resize(con);
    for (size_t i = 0; i < con; ++i) {
      f.closure_outer[i] = r.ReadString();
    }
    const size_t cmn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.closure_moves.resize(cmn);
    for (size_t i = 0; i < cmn; ++i) {
      f.closure_moves[i] = r.ReadString();
    }
    const size_t ccn = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    f.closure_captures.resize(ccn);
    for (size_t i = 0; i < ccn; ++i) {
      auto& c = f.closure_captures[i];
      c.name = r.ReadString();
      const uint8_t cbits = r.ReadU8();
      c.assigned = (cbits & (1u << 0)) != 0;
      c.receiver = (cbits & (1u << 1)) != 0;
      c.called = (cbits & (1u << 2)) != 0;
      c.by_copy = (cbits & (1u << 3)) != 0;
      c.written_through = (cbits & (1u << 4)) != 0;
      c.moved = (cbits & (1u << 5)) != 0;
      c.consumed = (cbits & (1u << 6)) != 0;
      c.reborrow = r.ReadU8();
      const size_t mn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      c.methods.resize(mn);
      for (size_t j = 0; j < mn; ++j) {
        c.methods[j] = r.ReadString();
      }
      const size_t psn = r.Count(ast_codec_max_vec_items, 2);
      if (r.failed_) {
        return;
      }
      c.passed.resize(psn);
      for (size_t j = 0; j < psn; ++j) {
        c.passed[j].first = r.ReadString();
        c.passed[j].second = static_cast<size_t>(r.ReadVarUint());
      }
    }
    const size_t pmn = r.Count(ast_codec_max_vec_items, 2);
    if (r.failed_) {
      return;
    }
    f.partial_moves.resize(pmn);
    for (size_t i = 0; i < pmn; ++i) {
      f.partial_moves[i].first = static_cast<int>(r.ReadVarInt());
      const size_t idxn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      f.partial_moves[i].second.resize(idxn);
      for (size_t j = 0; j < idxn; ++j) {
        f.partial_moves[i].second[j] = static_cast<size_t>(r.ReadVarUint());
      }
    }
    f.doc = r.ReadSpan();
    f.test_name = r.ReadString();
    f.test_panics = r.ReadString();
    const size_t ttn = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    f.test_tags.resize(ttn);
    for (size_t i = 0; i < ttn; ++i) {
      f.test_tags[i] = r.ReadString();
    }
  }

  void ReadField(Field& f) {
    f.name = r.ReadString();
    ReadType(f.type);
    f.span = r.ReadSpan();
    f.public_symbol = r.ReadBool();
    f.package_only = r.ReadBool();
    f.doc = r.ReadSpan();
    ReadBuiltinAnns(f.annotations);
    ReadUserAnns(f.user_annotations);
    f.has_default = r.ReadBool();
  }

  void ReadAssocType(AssociatedType& at) {
    at.name = r.ReadString();
    ReadOptType(at.type);
    at.span = r.ReadSpan();
    ReadOptType(at.resolved);
    at.ref = r.ReadBool();
    at.doc = r.ReadSpan();
    if (r.ReadBool()) {
      const uint64_t h = r.ReadVarUint();
      if (r.failed_ || h > r.source_size_) {
        r.Fail();
        return;
      }
      at.head = static_cast<size_t>(h);
    } else {
      at.head = std::string::npos;
    }
    ReadGenericParams(at.bound);
    at.bound_resolved = r.ReadBool();
  }

  void ReadModule(Module& m) {
    m.name = r.ReadString();
    m.declared_std_root = r.ReadSpan();
    m.doc = r.ReadSpan();
    m.inactive = r.ReadBool();

    const size_t fnn = r.Count(ast_codec_max_vec_items, 16);
    if (r.failed_) {
      return;
    }
    m.functions.resize(fnn);
    for (size_t i = 0; i < fnn; ++i) {
      ReadFunction(m.functions[i]);
      if (r.failed_) {
        return;
      }
    }
    const size_t cn = r.Count(ast_codec_max_vec_items, 8);
    if (r.failed_) {
      return;
    }
    m.constants.resize(cn);
    for (size_t i = 0; i < cn; ++i) {
      auto& c = m.constants[i];
      c.name = r.ReadString();
      c.link_name = r.ReadString();
      ReadType(c.type);
      c.expr = ReadOptExpr();
      c.span = r.ReadSpan();
      c.public_symbol = r.ReadBool();
      c.symbol = static_cast<int>(r.ReadVarInt());
      ReadTargetPreds(c.target_conditions);
      c.poisoned = r.ReadBool();
      c.placeholder = r.ReadBool();
      c.late = r.ReadBool();
      c.doc = r.ReadSpan();
      if (r.failed_) {
        return;
      }
    }
    const size_t an = r.Count(ast_codec_max_vec_items, 8);
    if (r.failed_) {
      return;
    }
    m.aliases.resize(an);
    for (size_t i = 0; i < an; ++i) {
      auto& a = m.aliases[i];
      a.name = r.ReadString();
      ReadType(a.target);
      a.span = r.ReadSpan();
      a.public_symbol = r.ReadBool();
      ReadTargetPreds(a.target_conditions);
      ReadGenericParams(a.generics);
      ReadOptType(a.resolved);
      a.active = r.ReadBool();
      a.level = static_cast<size_t>(r.ReadVarUint());
      a.depth = static_cast<size_t>(r.ReadVarUint());
      a.result_positions = static_cast<size_t>(r.ReadVarUint());
      a.poisoned = r.ReadBool();
      a.placeholder = r.ReadBool();
      a.doc = r.ReadSpan();
      if (r.failed_) {
        return;
      }
    }
    const size_t imn = r.Count(ast_codec_max_vec_items, 6);
    if (r.failed_) {
      return;
    }
    m.imports.resize(imn);
    for (size_t i = 0; i < imn; ++i) {
      auto& im = m.imports[i];
      im.path = r.ReadString();
      im.alias = r.ReadString();
      im.span = r.ReadSpan();
      ReadTargetPreds(im.target_conditions);
      im.public_symbol = r.ReadBool();
      im.c_header = r.ReadString();
      if (r.failed_) {
        return;
      }
    }
    const size_t sn = r.Count(ast_codec_max_vec_items, 16);
    if (r.failed_) {
      return;
    }
    m.structures.resize(sn);
    for (size_t i = 0; i < sn; ++i) {
      auto& st = m.structures[i];
      st.span = r.ReadSpan();
      st.doc = r.ReadSpan();
      const size_t fldn = r.Count(ast_codec_max_vec_items, 8);
      if (r.failed_) {
        return;
      }
      st.fields.resize(fldn);
      for (size_t j = 0; j < fldn; ++j) {
        ReadField(st.fields[j]);
        if (r.failed_) {
          return;
        }
      }
      ReadGenericParams(st.generics);
      const size_t wfn = r.Count(ast_codec_max_vec_items, 3);
      if (r.failed_) {
        return;
      }
      st.written_fields.resize(wfn);
      for (size_t j = 0; j < wfn; ++j) {
        ReadType(st.written_fields[j]);
      }
      const size_t ian = r.Count(ast_codec_max_vec_items, 3);
      if (r.failed_) {
        return;
      }
      st.instance_args.resize(ian);
      for (size_t j = 0; j < ian; ++j) {
        ReadType(st.instance_args[j]);
      }
      ReadTargetPreds(st.target_conditions);
      ReadBuiltinAnns(st.annotations);
      ReadUserAnns(st.user_annotations);
      st.meta_annotation_targets = r.ReadU8();
      const size_t cmn = r.Count(ast_codec_max_vec_items, 4);
      if (r.failed_) {
        return;
      }
      st.c_enum_members.resize(cmn);
      for (size_t j = 0; j < cmn; ++j) {
        st.c_enum_members[j].name = r.ReadString();
        st.c_enum_members[j].value = r.ReadString();
        st.c_enum_members[j].span = r.ReadSpan();
      }
      const size_t lcn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      st.linear_consumers.resize(lcn);
      for (size_t j = 0; j < lcn; ++j) {
        st.linear_consumers[j] = r.ReadString();
      }
      st.name = r.ReadString();
      st.module_name = r.ReadString();
      ReadType(st.type);
      const uint32_t sflags = r.ReadU32();
      auto sbit = [&](unsigned bit) noexcept {
        return (sflags & (uint32_t{1} << bit)) != 0;
      };
      st.public_symbol = sbit(0);
      st.root_made = sbit(1);
      st.non_root_used = sbit(2);
      st.poisoned = sbit(3);
      st.placeholder = sbit(4);
      st.c_layout = sbit(5);
      st.reflect = sbit(6);
      st.c_union = sbit(7);
      st.ref_struct = sbit(8);
      st.tuple = sbit(9);
      st.linear = sbit(10);
      st.closure_mutable = sbit(11);
      st.closure_once = sbit(12);
      st.distinct = sbit(13);
      st.c_enum = sbit(14);
      st.c_opaque = sbit(15);
      st.unsafe_share = sbit(16);
      st.unsafe_transfer = sbit(17);
      st.unsafe_reload_safe = sbit(18);
      const size_t shn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      st.share_needs.resize(shn);
      for (size_t j = 0; j < shn; ++j) {
        st.share_needs[j] = r.ReadU8();
      }
      const size_t trn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      st.transfer_needs.resize(trn);
      for (size_t j = 0; j < trn; ++j) {
        st.transfer_needs[j] = r.ReadU8();
      }
      const size_t rsn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      st.reload_safe_needs.resize(rsn);
      for (size_t j = 0; j < rsn; ++j) {
        st.reload_safe_needs[j] = r.ReadU8();
      }
      if (r.failed_) {
        return;
      }
    }
    const size_t enn = r.Count(ast_codec_max_vec_items, 16);
    if (r.failed_) {
      return;
    }
    m.enumerations.resize(enn);
    for (size_t i = 0; i < enn; ++i) {
      auto& en = m.enumerations[i];
      en.name = r.ReadString();
      en.module_name = r.ReadString();
      ReadType(en.type);
      en.span = r.ReadSpan();
      en.public_symbol = r.ReadBool();
      ReadOptType(en.repr_type);
      en.repr_span = r.ReadSpan();
      const size_t vn = r.Count(ast_codec_max_vec_items, 8);
      if (r.failed_) {
        return;
      }
      en.variants.resize(vn);
      for (size_t j = 0; j < vn; ++j) {
        auto& v = en.variants[j];
        v.name = r.ReadString();
        v.span = r.ReadSpan();
        const size_t fldn = r.Count(ast_codec_max_vec_items, 8);
        if (r.failed_) {
          return;
        }
        v.fields.resize(fldn);
        for (size_t k = 0; k < fldn; ++k) {
          ReadField(v.fields[k]);
          if (r.failed_) {
            return;
          }
        }
        v.doc = r.ReadSpan();
        v.wraps = r.ReadBool();
        ReadTargetPreds(v.target_conditions);
        v.inactive = r.ReadBool();
        ReadUserAnns(v.user_annotations);
        if (r.ReadBool()) {
          v.discriminant = ReadSharedExpr();
        }
        v.has_discriminant = r.ReadBool();
        v.discriminant_value = r.ReadWide();
        if (r.failed_) {
          return;
        }
      }
      ReadBuiltinAnns(en.annotations);
      ReadUserAnns(en.user_annotations);
      ReadGenericParams(en.generics);
      const size_t wfn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      en.written_fields.resize(wfn);
      for (size_t j = 0; j < wfn; ++j) {
        const size_t tn = r.Count(ast_codec_max_vec_items, 3);
        if (r.failed_) {
          return;
        }
        en.written_fields[j].resize(tn);
        for (size_t k = 0; k < tn; ++k) {
          ReadType(en.written_fields[j][k]);
        }
      }
      ReadTargetPreds(en.target_conditions);
      const uint16_t eflags = r.ReadU16();
      en.ref_enum = (eflags & (1u << 0)) != 0;
      en.linear = (eflags & (1u << 1)) != 0;
      en.poisoned = (eflags & (1u << 2)) != 0;
      en.placeholder = (eflags & (1u << 3)) != 0;
      en.unsafe_share = (eflags & (1u << 4)) != 0;
      en.unsafe_transfer = (eflags & (1u << 5)) != 0;
      en.unsafe_reload_safe = (eflags & (1u << 6)) != 0;
      en.doc = r.ReadSpan();
      const size_t shn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      en.share_needs.resize(shn);
      for (size_t j = 0; j < shn; ++j) {
        en.share_needs[j] = r.ReadU8();
      }
      const size_t trn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      en.transfer_needs.resize(trn);
      for (size_t j = 0; j < trn; ++j) {
        en.transfer_needs[j] = r.ReadU8();
      }
      const size_t rsn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      en.reload_safe_needs.resize(rsn);
      for (size_t j = 0; j < rsn; ++j) {
        en.reload_safe_needs[j] = r.ReadU8();
      }
      if (r.failed_) {
        return;
      }
    }
    const size_t gn = r.Count(ast_codec_max_vec_items, 12);
    if (r.failed_) {
      return;
    }
    m.globals.resize(gn);
    for (size_t i = 0; i < gn; ++i) {
      auto& g = m.globals[i];
      g.name = r.ReadString();
      g.span = r.ReadSpan();
      ReadOptType(g.annotation);
      g.initializer = ReadOptExpr();
      ReadType(g.type);
      g.link_name = r.ReadString();
      ReadTargetPreds(g.target_conditions);
      ReadBuiltinAnns(g.annotations);
      ReadUserAnns(g.user_annotations);
      g.meta_annotation_targets = r.ReadU8();
      g.doc = r.ReadSpan();
      const uint8_t gflags = r.ReadU8();
      g.mutable_binding = (gflags & (1u << 0)) != 0;
      g.public_symbol = (gflags & (1u << 1)) != 0;
      g.c_extern = (gflags & (1u << 2)) != 0;
      g.dllimport = (gflags & (1u << 3)) != 0;
      g.poisoned = (gflags & (1u << 4)) != 0;
      g.is_static = (gflags & (1u << 5)) != 0;
      g.writable = (gflags & (1u << 6)) != 0;
      g.per_thread = (gflags & (1u << 7)) != 0;
      if (r.failed_) {
        return;
      }
    }
    const size_t ifn = r.Count(ast_codec_max_vec_items, 12);
    if (r.failed_) {
      return;
    }
    m.interfaces.resize(ifn);
    for (size_t i = 0; i < ifn; ++i) {
      auto& iface = m.interfaces[i];
      iface.name = r.ReadString();
      iface.module_name = r.ReadString();
      iface.span = r.ReadSpan();
      iface.public_symbol = r.ReadBool();
      ReadGenericParams(iface.generics);
      const size_t rqn = r.Count(ast_codec_max_vec_items, 16);
      if (r.failed_) {
        return;
      }
      iface.requirements.resize(rqn);
      for (size_t j = 0; j < rqn; ++j) {
        ReadFunction(iface.requirements[j]);
        if (r.failed_) {
          return;
        }
      }
      const size_t atn = r.Count(ast_codec_max_vec_items, 8);
      if (r.failed_) {
        return;
      }
      iface.types.resize(atn);
      for (size_t j = 0; j < atn; ++j) {
        ReadAssocType(iface.types[j]);
        if (r.failed_) {
          return;
        }
      }
      const size_t acn = r.Count(ast_codec_max_vec_items, 8);
      if (r.failed_) {
        return;
      }
      iface.constants.resize(acn);
      for (size_t j = 0; j < acn; ++j) {
        auto& ac = iface.constants[j];
        ac.name = r.ReadString();
        ReadType(ac.type);
        ac.span = r.ReadSpan();
        ac.doc = r.ReadSpan();
        if (r.ReadBool()) {
          const uint64_t h = r.ReadVarUint();
          if (r.failed_ || h > r.source_size_) {
            r.Fail();
            return;
          }
          ac.head = static_cast<size_t>(h);
        } else {
          ac.head = std::string::npos;
        }
        ReadOptType(ac.resolved);
      }
      ReadTargetPreds(iface.target_conditions);
      iface.poisoned = r.ReadBool();
      iface.placeholder = r.ReadBool();
      iface.unsafe_interface = r.ReadBool();
      iface.doc = r.ReadSpan();
      ReadBuiltinAnns(iface.annotations);
      if (r.failed_) {
        return;
      }
    }
    const size_t son = r.Count(ast_codec_max_vec_items, 3);
    if (r.failed_) {
      return;
    }
    m.std_only.resize(son);
    for (size_t i = 0; i < son; ++i) {
      m.std_only[i].first = r.ReadString();
      m.std_only[i].second = r.ReadSpan();
    }
    const size_t pon = r.Count(ast_codec_max_vec_items, 3);
    if (r.failed_) {
      return;
    }
    m.pkg_only.resize(pon);
    for (size_t i = 0; i < pon; ++i) {
      m.pkg_only[i].first = r.ReadString();
      m.pkg_only[i].second = r.ReadSpan();
    }
    const size_t cdn = r.Count(ast_codec_max_vec_items, 12);
    if (r.failed_) {
      return;
    }
    m.conformances.resize(cdn);
    for (size_t i = 0; i < cdn; ++i) {
      auto& cd = m.conformances[i];
      ReadType(cd.interface_type);
      ReadType(cd.target);
      cd.span = r.ReadSpan();
      cd.interface_span = r.ReadSpan();
      cd.target_span = r.ReadSpan();
      cd.statement_span = r.ReadSpan();
      cd.unsafe_marker = r.ReadBool();
      cd.negated = r.ReadBool();
      cd.statement = r.ReadBool();
      ReadTargetPreds(cd.target_conditions);
      ReadGenericParams(cd.statement_generics);
      cd.doc = r.ReadSpan();
      ReadOptType(cd.resolved_target);
      if (r.ReadBool()) {
        cd.statement_record = static_cast<size_t>(r.ReadVarUint());
      }
      if (r.ReadBool()) {
        cd.owner = static_cast<size_t>(r.ReadVarUint());
      }
      cd.owner_enumeration = r.ReadBool();
      cd.poisoned = r.ReadBool();
      if (r.failed_) {
        return;
      }
    }
    const size_t adn = r.Count(ast_codec_max_vec_items, 10);
    if (r.failed_) {
      return;
    }
    m.associated_definitions.resize(adn);
    for (size_t i = 0; i < adn; ++i) {
      auto& ad = m.associated_definitions[i];
      ReadType(ad.owner);
      ReadOptType(ad.interface);
      ad.name = r.ReadString();
      ReadType(ad.type);
      ad.span = r.ReadSpan();
      ReadTargetPreds(ad.target_conditions);
      ReadOptType(ad.resolved);
      ad.statement = r.ReadBool();
      ad.poisoned = r.ReadBool();
      if (r.failed_) {
        return;
      }
    }
    const size_t eon = r.Count(ast_codec_max_vec_items, 5);
    if (r.failed_) {
      return;
    }
    m.explicit_owner_args.resize(eon);
    for (size_t i = 0; i < eon; ++i) {
      auto& eo = m.explicit_owner_args[i];
      eo.owner = r.ReadString();
      eo.suggestion = r.ReadString();
      eo.span = r.ReadSpan();
      const size_t rpn = r.Count(ast_codec_max_vec_items, 1);
      if (r.failed_) {
        return;
      }
      eo.respell.resize(rpn);
      for (size_t j = 0; j < rpn; ++j) {
        eo.respell[j] = r.ReadString();
      }
    }
    const size_t san = r.Count(ast_codec_max_vec_items, 4);
    if (r.failed_) {
      return;
    }
    m.static_asserts.resize(san);
    for (size_t i = 0; i < san; ++i) {
      m.static_asserts[i].expr = ReadOptExpr();
      m.static_asserts[i].span = r.ReadSpan();
      ReadTargetPreds(m.static_asserts[i].target_conditions);
      if (r.failed_) {
        return;
      }
    }
    const size_t cin = r.Count(ast_codec_max_vec_items, 1);
    if (r.failed_) {
      return;
    }
    m.condition_inputs.resize(cin);
    for (size_t i = 0; i < cin; ++i) {
      m.condition_inputs[i] = r.ReadString();
    }
    ReadTargetPreds(m.target_conditions);

    const size_t emn = r.Count(ast_codec_max_vec_items, 2);
    if (r.failed_) {
      return;
    }
    m.embeds.resize(emn);
    for (size_t i = 0; i < emn; ++i) {
      const uint64_t start = r.ReadVarUint();
      if (r.failed_ || start > r.source_size_) {
        r.Fail();
        return;
      }
      m.embeds[i].start = static_cast<size_t>(start);
      if (r.ReadBool()) {
        const uint64_t id = r.ReadVarUint();
        if (r.failed_ || id >= r.expr_by_id_.size()) {
          r.Fail();
          return;
        }
        m.embeds[i].node = r.expr_by_id_[static_cast<size_t>(id)];
      } else {
        m.embeds[i].node = nullptr;
      }
    }

    const size_t cbn = r.Count(ast_codec_max_vec_items, 5);
    if (r.failed_) {
      return;
    }
    m.condition_blocks.resize(cbn);
    for (size_t i = 0; i < cbn; ++i) {
      auto& cb = m.condition_blocks[i];
      ReadTargetPreds(cb.conditions);
      const uint64_t start = r.ReadVarUint();
      if (r.failed_ || start > r.source_size_) {
        r.Fail();
        return;
      }
      cb.start = static_cast<size_t>(start);
      if (r.ReadBool()) {
        const uint64_t id = r.ReadVarUint();
        if (r.failed_ || id >= r.stmt_by_id_.size()) {
          r.Fail();
          return;
        }
        cb.block = r.stmt_by_id_[static_cast<size_t>(id)];
      }
      if (r.ReadBool()) {
        const uint64_t id = r.ReadVarUint();
        if (r.failed_ || id >= r.expr_by_id_.size()) {
          r.Fail();
          return;
        }
        cb.match = r.expr_by_id_[static_cast<size_t>(id)];
      }
      if (r.ReadBool()) {
        const uint64_t id = r.ReadVarUint();
        if (r.failed_ || id >= r.arm_by_id_.size()) {
          r.Fail();
          return;
        }
        cb.arm = r.arm_by_id_[static_cast<size_t>(id)];
      }
    }
  }
};

}  // namespace

bool decode_module_ast(std::string_view bytes, size_t source_size,
                       Module& out) {
  out = Module{};
  if (bytes.size() < ast_codec_header_bytes) {
    return false;
  }
  if (std::memcmp(bytes.data(), ast_codec_magic, sizeof(ast_codec_magic)) !=
      0) {
    return false;
  }
  const uint32_t version = ReadU32LeRaw(bytes.data() + 8);
  const uint32_t flags = ReadU32LeRaw(bytes.data() + 12);
  const uint32_t payload_bytes = ReadU32LeRaw(bytes.data() + 16);
  if (version != ast_codec_version || flags != 0 ||
      payload_bytes > ast_codec_max_bytes ||
      bytes.size() !=
          ast_codec_header_bytes + static_cast<size_t>(payload_bytes)) {
    return false;
  }

  const std::string_view prefix = bytes.substr(0, ast_codec_prefix_bytes);
  const std::string_view payload(bytes.data() + ast_codec_header_bytes,
                                 payload_bytes);
  const Digest expected = ast_codec_checksum(prefix, payload);
  const auto* actual =
      reinterpret_cast<const uint8_t*>(bytes.data() + ast_codec_prefix_bytes);
  if (!CtDigestEqual(actual, expected)) {
    return false;
  }

  CodecReader reader(payload.data(), payload.size(), source_size);
  if (!reader.ReadStringTable()) {
    return false;
  }

  Module decoded;
  ensure_arena(decoded);
  {
    AstArenaScope scope(decoded.arena.get());
    AstDecoder dec{reader};
    dec.ReadModule(decoded);
  }
  if (reader.failed_ || reader.Remaining() != 0) {
    return false;
  }
  out = std::move(decoded);
  return true;
}

}  // namespace crux
