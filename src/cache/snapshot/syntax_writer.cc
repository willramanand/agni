#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/digest.h"
#include "base/string_hash.h"
#include "cache/snapshot/syntax_codec.h"
#include "cache/snapshot/syntax_traits.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/type.h"
#include "model/wide_constant.h"
#include "source/span.h"

namespace crux {

namespace {

void AppendU32Le(std::string& out, uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFFu));
  out.push_back(static_cast<char>((v >> 8u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 16u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 24u) & 0xFFu));
}

void AppendU64Le(std::string& out, uint64_t v) {
  for (unsigned i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((v >> (8u * i)) & 0xFFu));
  }
}

using syntax_codec_internal::PackTraits;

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
    if (failed_ || node_count_ >= ast_codec_max_nodes) {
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
    if (failed_ || s.size() > ast_codec_max_string_bytes) {
      failed_ = true;
      return 0;
    }
    if (const auto it = str_index_.find(s); it != str_index_.end()) {
      return it->second;
    }
    if (strings_.size() >= ast_codec_max_strings) {
      failed_ = true;
      return 0;
    }
    const auto id = static_cast<uint32_t>(strings_.size());
    strings_.emplace_back(s);
    str_index_.emplace(strings_.back(), id);
    return id;
  }

  void CheckBufLimit() noexcept {
    if (!failed_ && buf_.size() > ast_codec_max_bytes) {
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
    WriteVarUint(s.start);
    WriteVarUint(s.end);
  }

  void VecSize(size_t n) {
    if (n > ast_codec_max_vec_items) {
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
      if (!w.failed_ && w.depth_ < ast_codec_max_depth) {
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
    if (failed_ || strings_.size() > ast_codec_max_strings) {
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
      if (s.size() > ast_codec_max_string_bytes) {
        return std::nullopt;
      }
      push_varu(s.size());
      hdr.append(s);
      if (hdr.size() + buf_.size() > ast_codec_max_bytes) {
        return std::nullopt;
      }
    }
    std::string payload;
    payload.reserve(hdr.size() + buf_.size());
    payload.append(hdr);
    payload.append(buf_);
    if (payload.size() > ast_codec_max_bytes) {
      return std::nullopt;
    }
    return payload;
  }
};

struct AstEncoder {
  CodecWriter& w;

  void WriteTargetPred(const TargetPredicate& p) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.CountNode()) {
      return;
    }
    w.WriteU8(static_cast<uint8_t>(p.kind));
    w.WriteString(p.predicate);
    w.WriteString(p.value);
    w.WriteSpan(p.span);
    w.VecSize(p.children.size());
    for (const auto& c : p.children) {
      WriteTargetPred(c);
    }
  }

  void WriteTargetPreds(const std::vector<TargetPredicate>& v) {
    w.VecSize(v.size());
    for (const auto& p : v) {
      WriteTargetPred(p);
    }
  }

  void WriteBuiltinAnn(const BuiltinAnnotation& a) {
    w.WriteString(a.space);
    w.WriteString(a.name);
    w.WriteBool(a.number.has_value());
    if (a.number) {
      w.WriteVarUint(*a.number);
    }
    w.WriteBool(a.text.has_value());
    if (a.text) {
      w.WriteString(*a.text);
    }
    w.WriteSpan(a.span);
    w.VecSize(a.more_texts.size());
    for (const auto& mt : a.more_texts) {
      w.WriteString(mt);
    }
    w.WriteBool(a.constant.has_value());
    if (a.constant) {
      w.WriteString(*a.constant);
    }
    w.WriteSpan(a.constant_span);
  }

  void WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v) {
    w.VecSize(v.size());
    for (const auto& a : v) {
      WriteBuiltinAnn(a);
    }
  }

  void WriteUserAnn(const UserAnnotation& u) {
    w.WriteString(u.path);
    w.VecSize(u.segment_spans.size());
    for (const auto& s : u.segment_spans) {
      w.WriteSpan(s);
    }
    w.WriteSpan(u.path_span);
    w.WriteSpan(u.span);
    WriteOptExpr(u.init.get());
    w.WriteString(u.resolved_struct);
    w.WriteString(u.canonical_value);
    w.WriteString(u.display_value);
    WriteOptExpr(u.evaluated.get());
  }

  void WriteUserAnns(const std::vector<UserAnnotation>& v) {
    w.VecSize(v.size());
    for (const auto& u : v) {
      WriteUserAnn(u);
    }
  }

  void WriteTypeArg(const TypeArgument& a) {
    WriteType(a.type);
    WriteOptExpr(a.value.get());
    w.WriteSpan(a.span);
    w.WriteBool(a.resolved);
  }

  void WriteTypeArgs(const TypeArguments& args) {
    w.VecSize(args.size());
    for (const auto& a : args) {
      WriteTypeArg(a);
    }
  }

  void WriteType(const Type& t) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.CountNode()) {
      return;
    }
    uint16_t flags = static_cast<uint16_t>(t.form) & 0x0Fu;
    if (t.self_spelled) {
      flags |= (1u << 4);
    }
    if (t.length != 0) {
      flags |= (1u << 5);
    }
    if (!t.length_text.empty()) {
      flags |= (1u << 6);
    }
    if (!t.spelling.empty()) {
      flags |= (1u << 7);
    }
    if (t.length_expr) {
      flags |= (1u << 8);
    }
    if (t.element) {
      flags |= (1u << 9);
    }
    if (t.error) {
      flags |= (1u << 10);
    }
    if (t.traits) {
      flags |= (1u << 11);
    }
    if (t.args) {
      flags |= (1u << 12);
    }
    if (t.params) {
      flags |= (1u << 13);
    }
    if (!t.parameter_scope.empty()) {
      flags |= (1u << 14);
    }
    w.WriteU16(flags);
    w.WriteString(t.name.str());
    if (!t.parameter_scope.empty()) {
      w.WriteString(t.parameter_scope);
    }
    if (t.length != 0) {
      w.WriteVarUint(t.length);
    }
    if (!t.length_text.empty()) {
      w.WriteString(t.length_text);
    }
    if (!t.spelling.empty()) {
      w.WriteString(t.spelling);
    }
    if (t.length_expr) {
      WriteExpr(*t.length_expr);
    }
    if (t.element) {
      WriteType(*t.element);
    }
    if (t.error) {
      WriteType(*t.error);
    }
    if (t.traits) {
      w.WriteVarUint(PackTraits(*t.traits));
    }
    if (t.args) {
      WriteTypeArgs(*t.args);
    }
    if (t.params) {
      w.VecSize(t.params->size());
      for (const auto& p : *t.params) {
        WriteType(p);
      }
    }
  }

  void WriteOptType(const OptionalType& ot) {
    w.WriteBool(ot.has_value());
    if (ot) {
      WriteType(*ot);
    }
  }

  void WriteGenericParam(const GenericParam& g) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.CountNode()) {
      return;
    }
    w.WriteString(g.name);
    w.WriteSpan(g.span);
    w.VecSize(g.bounds.size());
    for (const auto& b : g.bounds) {
      w.WriteString(b);
    }
    WriteOptType(g.const_type);
    uint32_t flags = 0;
    if (g.linear) {
      flags |= (1u << 0);
    }
    if (g.ref) {
      flags |= (1u << 1);
    }
    if (g.copy_bound) {
      flags |= (1u << 2);
    }
    if (g.linear_bound) {
      flags |= (1u << 3);
    }
    if (g.plain_bound) {
      flags |= (1u << 4);
    }
    if (g.share_bound) {
      flags |= (1u << 5);
    }
    if (g.transfer_bound) {
      flags |= (1u << 6);
    }
    if (g.reload_safe_bound) {
      flags |= (1u << 7);
    }
    if (g.record_bound) {
      flags |= (1u << 8);
    }
    if (g.enum_bound) {
      flags |= (1u << 9);
    }
    if (g.fn_bound_mutable) {
      flags |= (1u << 10);
    }
    if (g.fn_bound_once) {
      flags |= (1u << 11);
    }
    if (g.requires_result_free) {
      flags |= (1u << 12);
    }
    if (g.requires_shared_borrows) {
      flags |= (1u << 13);
    }
    if (g.no_drop_bound) {
      flags |= (1u << 14);
    }
    if (g.owned_bound) {
      flags |= (1u << 15);
    }
    if (g.fn_bound_lending) {
      flags |= (1u << 16);
    }
    w.WriteU32(flags);
    WriteOptType(g.default_type);
    WriteType(g.type);
    w.VecSize(g.bound_args.size());
    for (const auto& ba : g.bound_args) {
      w.WriteBool(ba != nullptr);
      if (ba) {
        WriteTypeArgs(*ba);
      }
    }
    w.VecSize(g.interface_args.size());
    for (const auto& ia : g.interface_args) {
      w.VecSize(ia.size());
      for (const auto& t : ia) {
        WriteType(t);
      }
    }
    WriteOptType(g.fn_bound);
    WriteOptType(g.fn_signature);
    w.VecSize(g.projections.size());
    for (const auto& proj : g.projections) {
      WriteGenericParam(proj);
    }
  }

  void WriteGenericParams(const std::vector<GenericParam>& gs) {
    w.VecSize(gs.size());
    for (const auto& g : gs) {
      WriteGenericParam(g);
    }
  }

  void WriteOptExpr(const Expr* e) {
    w.WriteBool(e != nullptr);
    if (e) {
      WriteExpr(*e);
    }
  }

  void WriteOptStmt(const Stmt* s) {
    w.WriteBool(s != nullptr);
    if (s) {
      WriteStmt(*s);
    }
  }

  void WriteMatchPattern(const MatchPattern& p) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.CountNode()) {
      return;
    }
    w.WriteU8(static_cast<uint8_t>(p.kind));
    w.WriteSpan(p.span);
    w.WriteString(p.name);
    WriteOptType(p.struct_type);
    w.VecSize(p.entries.size());
    for (const auto& e : p.entries) {
      w.WriteString(e.key);
      w.WriteSpan(e.span);
      w.WriteBool(e.sub != nullptr);
      if (e.sub) {
        WriteMatchPattern(*e.sub);
      }
    }
    w.VecSize(p.values.size());
    for (const auto& vp : p.values) {
      WriteOptExpr(vp.low.get());
      WriteOptExpr(vp.high.get());
      w.WriteSpan(vp.span);
      w.WriteBool(vp.exclusive);
    }
    w.WriteBool(p.bool_val);
    w.WriteVarUint(p.arity);
    w.WriteBool(p.rest);
  }

  void WriteMatchArm(const MatchArm& arm) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.CountNode()) {
      return;
    }
    w.RegisterArm(&arm);
    w.WriteSpan(arm.span);
    w.WriteString(arm.variant);
    w.VecSize(arm.fields.size());
    for (const auto& s : arm.fields) {
      w.WriteString(s);
    }
    w.VecSize(arm.bindings.size());
    for (const auto& s : arm.bindings) {
      w.WriteString(s);
    }
    w.VecSize(arm.field_indices.size());
    for (const size_t x : arm.field_indices) {
      w.WriteVarUint(x);
    }
    w.VecSize(arm.symbols.size());
    for (const int x : arm.symbols) {
      w.WriteVarInt(x);
    }
    w.VecSize(arm.types.size());
    for (const auto& t : arm.types) {
      WriteType(t);
    }
    w.WriteVarUint(arm.variant_index);
    uint8_t flags = 0;
    if (arm.wildcard) {
      flags |= (1u << 0);
    }
    if (arm.terminates) {
      flags |= (1u << 1);
    }
    if (arm.positional) {
      flags |= (1u << 2);
    }
    if (arm.is_struct_pattern) {
      flags |= (1u << 3);
    }
    w.WriteU8(flags);
    w.VecSize(arm.values.size());
    for (const auto& vp : arm.values) {
      WriteOptExpr(vp.low.get());
      WriteOptExpr(vp.high.get());
      w.WriteSpan(vp.span);
      w.WriteBool(vp.exclusive);
    }
    w.WriteBool(arm.pattern != nullptr);
    if (arm.pattern) {
      WriteMatchPattern(*arm.pattern);
    }
    w.VecSize(arm.payload_patterns.size());
    for (const auto& pp : arm.payload_patterns) {
      w.WriteBool(pp != nullptr);
      if (pp) {
        WriteMatchPattern(*pp);
      }
    }
    w.WriteVarUint(arm.or_group);
    w.VecSize(arm.alternatives.size());
    for (const auto& alt : arm.alternatives) {
      w.WriteSpan(alt.span);
      w.WriteString(alt.variant);
      w.VecSize(alt.fields.size());
      for (const auto& f : alt.fields) {
        w.WriteString(f);
      }
      w.VecSize(alt.bindings.size());
      for (const auto& b : alt.bindings) {
        w.WriteString(b);
      }
      w.VecSize(alt.payload_patterns.size());
      for (const auto& pp : alt.payload_patterns) {
        w.WriteBool(pp != nullptr);
        if (pp) {
          WriteMatchPattern(*pp);
        }
      }
      w.WriteBool(alt.positional);
    }
    WriteOptExpr(arm.guard.get());
    WriteOptExpr(arm.expr.get());
    WriteOptStmt(arm.body.get());
    WriteTargetPreds(arm.target_conditions);
  }

  void WriteExpr(const Expr& e) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.CountNode()) {
      return;
    }
    w.RegisterExpr(&e);
    w.WriteU8(static_cast<uint8_t>(e.kind));
    w.WriteU8(static_cast<uint8_t>(e.literal));
    w.WriteSpan(e.span);
    w.WriteString(e.text);
    uint32_t flags = 0;
    auto set_bit = [&](unsigned bit, bool v) {
      if (v) {
        flags |= (uint32_t{1} << bit);
      }
    };
    set_bit(0, e.parenthesized);
    set_bit(1, e.raw_value_read);
    set_bit(2, e.range_index);
    set_bit(3, e.rest_defaults);
    set_bit(4, e.type_args_on_type);
    set_bit(5, e.self_spelled);
    set_bit(6, e.params_pack);
    set_bit(7, e.borrow_carried);
    set_bit(8, e.is_place);
    set_bit(9, e.mutable_place);
    set_bit(11, e.redundant_cast);
    set_bit(12, e.union_member);
    set_bit(13, e.terminates);
    set_bit(14, e.statement_match);
    set_bit(15, e.operands_first);
    set_bit(16, e.fresh_loan);
    set_bit(17, e.carried_view);
    set_bit(18, e.store_result);
    set_bit(19, e.moves_opaque_inputs);
    set_bit(20, e.scoped_spawn);
    set_bit(21, e.interpolation);
    set_bit(22, e.prechecked);
    set_bit(23, e.result_constructor);
    set_bit(24, e.layout_query);
    set_bit(25, e.embed_pending);
    set_bit(26, e.autoref);
    w.WriteU32(flags);

    uint16_t ext = 0;
    if (!e.args.empty()) {
      ext |= (1u << 0);
    }
    if (!e.arms.empty()) {
      ext |= (1u << 1);
    }
    if (e.count) {
      ext |= (1u << 2);
    }
    if (e.cast_type.present()) {
      ext |= (1u << 3);
    }
    if (e.constant) {
      ext |= (1u << 4);
    }
    if (e.floating_constant) {
      ext |= (1u << 5);
    }
    if (e.symbol != -1 || e.dyn_slot != -1 || e.wrap != -1) {
      ext |= (1u << 6);
    }
    if (!e.link_name.empty()) {
      ext |= (1u << 7);
    }
    if (e.type_args) {
      ext |= (1u << 8);
    }
    if (e.bound_arguments) {
      ext |= (1u << 9);
    }
    if (e.borrow_source || !e.borrow_field.empty() || e.borrow_sources_more) {
      ext |= (1u << 10);
    }
    if (e.packed_align != 0 || e.bit_width != 0 || e.tree_depth != 1 ||
        e.module_segments != 0) {
      ext |= (1u << 11);
    }
    if (!e.field_names.empty() || !e.field_indices.empty()) {
      ext |= (1u << 12);
    }
    w.WriteU16(ext);
    WriteType(e.type);

    if (ext & (1u << 0)) {
      w.VecSize(e.args.size());
      for (const auto& a : e.args) {
        WriteOptExpr(a.get());
      }
    }
    if (ext & (1u << 1)) {
      w.VecSize(e.arms.size());
      for (const auto& arm : e.arms) {
        w.WriteBool(arm != nullptr);
        if (arm) {
          WriteMatchArm(*arm);
        }
      }
    }
    if (ext & (1u << 2)) {
      WriteExpr(*e.count);
    }
    if (ext & (1u << 3)) {
      WriteType(e.cast_type.get());
    }
    if (ext & (1u << 4)) {
      w.WriteWideConst(e.constant);
    }
    if (ext & (1u << 5)) {
      w.WriteF64(*e.floating_constant);
    }
    if (ext & (1u << 6)) {
      w.WriteVarInt(e.symbol);
      w.WriteVarInt(e.dyn_slot);
      w.WriteVarInt(e.wrap);
    }
    if (ext & (1u << 7)) {
      w.WriteString(e.link_name);
    }
    if (ext & (1u << 8)) {
      WriteTypeArgs(*e.type_args);
    }
    if (ext & (1u << 9)) {
      w.VecSize(e.bound_arguments->size());
      for (const auto& t : *e.bound_arguments) {
        WriteType(t);
      }
    }
    if (ext & (1u << 10)) {
      w.WriteBool(e.borrow_source.has_value());
      if (e.borrow_source) {
        w.WriteVarUint(*e.borrow_source);
      }
      w.VecSize(e.borrow_field.size());
      for (const size_t idx : e.borrow_field) {
        w.WriteVarUint(idx);
      }
      w.WriteBool(e.borrow_sources_more != nullptr);
      if (e.borrow_sources_more) {
        w.VecSize(e.borrow_sources_more->size());
        for (const size_t idx : *e.borrow_sources_more) {
          w.WriteVarUint(idx);
        }
      }
    }
    if (ext & (1u << 11)) {
      w.WriteVarUint(e.packed_align);
      w.WriteVarUint(e.bit_width);
      w.WriteVarUint(e.tree_depth);
      w.WriteVarUint(e.module_segments);
    }
    if (ext & (1u << 12)) {
      w.VecSize(e.field_names.size());
      for (const auto& fn : e.field_names) {
        w.WriteString(fn);
      }
      w.VecSize(e.field_indices.size());
      for (const size_t fi : e.field_indices) {
        w.WriteVarUint(fi);
      }
    }
  }

  void WriteStmt(const Stmt& s) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.CountNode()) {
      return;
    }
    w.RegisterStmt(&s);
    w.WriteU8(static_cast<uint8_t>(s.kind));
    uint16_t flags = 0;
    if (s.mutable_binding) {
      flags |= (1u << 0);
    }
    if (s.value_first) {
      flags |= (1u << 1);
    }
    if (s.unsafe_block) {
      flags |= (1u << 2);
    }
    if (s.if_let_pattern) {
      flags |= (1u << 3);
    }
    if (s.range_for) {
      flags |= (1u << 4);
    }
    if (s.for_in) {
      flags |= (1u << 5);
    }
    if (s.for_exclusive) {
      flags |= (1u << 6);
    }
    if (s.for_enumerate) {
      flags |= (1u << 7);
    }
    if (s.destructure_part) {
      flags |= (1u << 8);
    }
    if (s.destructure_end) {
      flags |= (1u << 9);
    }
    if (s.destructure) {
      flags |= (1u << 10);
    }
    if (s.const_for) {
      flags |= (1u << 11);
    }
    if (s.annotation) {
      flags |= (1u << 12);
    }
    if (!s.op.empty() || !s.label.empty()) {
      flags |= (1u << 13);
    }
    if (s.async_let) {
      flags |= (1u << 14);
    }
    if (s.consume_self) {
      flags |= (1u << 15);
    }
    w.WriteU16(flags);
    w.WriteSpan(s.span);
    w.WriteVarInt(s.symbol);
    w.WriteVarInt(s.loop_depth);
    w.WriteString(s.name);
    if (flags & (1u << 13)) {
      w.WriteString(s.op);
      w.WriteString(s.label);
    }
    if (s.destructure) {
      const auto& d = *s.destructure;
      WriteType(d.type);
      w.VecSize(d.fields.size());
      for (const auto& x : d.fields) {
        w.WriteString(x);
      }
      w.VecSize(d.names.size());
      for (const auto& x : d.names) {
        w.WriteString(x);
      }
      w.VecSize(d.spans.size());
      for (const auto& x : d.spans) {
        w.WriteSpan(x);
      }
      w.VecSize(d.indices.size());
      for (const size_t x : d.indices) {
        w.WriteVarUint(x);
      }
      w.WriteVarUint(d.arity);
      w.WriteBool(d.rest);
      w.WriteBool(d.tuple);
      w.WriteBool(d.allow_ref);
    }
    if (s.const_for) {
      const auto& cf = *s.const_for;
      w.WriteU8(static_cast<uint8_t>(cf.kind));
      w.WriteString(cf.var_name);
      w.WriteSpan(cf.var_span);
      w.WriteString(cf.param_name);
      WriteGenericParams(cf.bounds);
      w.VecSize(cf.prefix_types.size());
      for (const auto& pt : cf.prefix_types) {
        WriteType(pt);
      }
      WriteType(cf.target_type);
      WriteType(cf.field_type);
      w.WriteVarInt(cf.parent_variant_symbol);
    }
    if (s.annotation) {
      WriteType(*s.annotation);
    }
    WriteType(s.type);
    WriteOptExpr(s.expr.get());
    WriteOptExpr(s.condition.get());
    WriteOptExpr(s.place.get());
    w.VecSize(s.statements.size());
    for (const auto& st : s.statements) {
      WriteOptStmt(st.get());
    }
    WriteOptStmt(s.body.get());
    WriteOptStmt(s.otherwise.get());
    WriteOptStmt(s.init.get());
    WriteOptStmt(s.increment.get());
  }

  void WriteReceiverView(const ReceiverView& rv) {
    w.WriteBool(rv.active);
    w.VecSize(rv.entries.size());
    for (const auto& e : rv.entries) {
      w.VecSize(e.field_names.size());
      for (const auto& fn : e.field_names) {
        w.WriteString(fn);
      }
      w.VecSize(e.field_indices.size());
      for (const size_t fi : e.field_indices) {
        w.WriteVarUint(fi);
      }
      w.WriteBool(e.exclusive);
      w.WriteSpan(e.span);
    }
  }

  void WriteFunction(const Function& f) {
    w.WriteString(f.name);
    w.WriteString(f.link_name);
    WriteBuiltinAnns(f.annotations);
    WriteUserAnns(f.user_annotations);
    w.WriteString(f.inline_hint);
    w.WriteString(f.destructor_target);
    w.WriteString(f.borrow_from);
    w.VecSize(f.borrow_from_fields.size());
    for (const auto& s : f.borrow_from_fields) {
      w.WriteString(s);
    }
    w.VecSize(f.borrow_field.size());
    for (const size_t x : f.borrow_field) {
      w.WriteVarUint(x);
    }
    w.WriteU8(static_cast<uint8_t>(f.abi));
    w.WriteVarInt(f.dyn_slot);
    w.WriteBool(f.borrow_source.has_value());
    if (f.borrow_source) {
      w.WriteVarUint(*f.borrow_source);
    }
    w.VecSize(f.borrow_from_more.size());
    for (const auto& s : f.borrow_from_more) {
      w.WriteString(s);
    }
    w.WriteBool(f.borrow_sources_more != nullptr);
    if (f.borrow_sources_more) {
      w.VecSize(f.borrow_sources_more->size());
      for (const size_t x : *f.borrow_sources_more) {
        w.WriteVarUint(x);
      }
    }
    w.WriteSpan(f.receiver_view_span);
    w.VecSize(f.receiver_view_entries.size());
    for (const auto& s : f.receiver_view_entries) {
      w.WriteString(s);
    }
    WriteReceiverView(f.exported_receiver_view);
    WriteReceiverView(f.inferred_receiver_view);
    w.WriteSpan(f.span);

    uint64_t flags = 0;
    auto set_bit = [&](unsigned bit, bool v) {
      if (v) {
        flags |= (uint64_t{1} << bit);
      }
    };
    set_bit(0, f.borrow_carried);
    set_bit(1, f.c_variadic);
    set_bit(2, f.public_symbol);
    set_bit(3, f.receiver);
    set_bit(4, f.linear_consumer);
    set_bit(5, f.fresh_loan);
    set_bit(6, f.carried_view);
    set_bit(7, f.foreign_symbol);
    set_bit(8, f.foreign_table);
    set_bit(10, f.store_result);
    set_bit(11, f.scoped_spawn);
    set_bit(12, f.scope_entry);
    set_bit(13, f.scope_body);
    set_bit(14, f.unsafe_function);
    set_bit(15, f.const_fn);
    set_bit(16, f.const_ready);
    set_bit(17, f.package_only);
    set_bit(18, f.never_result);
    set_bit(19, f.instance);
    set_bit(20, f.body_portable);
    set_bit(21, f.summary_skipped);
    set_bit(22, f.poisoned);
    set_bit(23, f.sealed_builtin);
    set_bit(24, f.builtin);
    set_bit(25, f.default_body_template);
    set_bit(26, f.default_needs_record);
    set_bit(27, f.default_needs_enum);
    set_bit(28, f.has_default_body);
    set_bit(29, f.placeholder);
    set_bit(30, f.partial_body);
    set_bit(31, f.expression_body);
    set_bit(32, f.closure);
    set_bit(33, f.closure_scanned);
    set_bit(34, f.closure_rewritten);
    set_bit(35, f.receiver_view_written);
    set_bit(36, f.test);
    set_bit(37, f.test_serial);
    set_bit(38, f.bench);
    set_bit(39, f.panic_hook);
    set_bit(40, f.async_function);
    set_bit(42, f.infer_closure_result);
    w.WriteVarUint(flags);
    w.WriteU8(static_cast<uint8_t>(f.c_abi));
    w.WriteU8(f.reflect_slot);
    w.WriteU8(f.builtin_slot);

    w.VecSize(f.target_features.size());
    for (const auto& s : f.target_features) {
      w.WriteString(s);
    }
    w.VecSize(f.inherited_target_features.size());
    for (const auto& s : f.inherited_target_features) {
      w.WriteString(s);
    }
    WriteGenericParams(f.generics);
    WriteGenericParams(f.owner_bounds);
    w.WriteSpan(f.owner_bounds_span);
    w.WriteVarUint(f.owner_generics);
    WriteOptType(f.method_type);
    w.WriteBool(f.conformance_statement.has_value());
    if (f.conformance_statement) {
      w.WriteVarUint(*f.conformance_statement);
    }
    w.VecSize(f.also_implements.size());
    for (const size_t x : f.also_implements) {
      w.WriteVarUint(x);
    }
    WriteOptType(f.receiver_path);
    WriteOptType(f.conformance_qualifier);
    w.WriteBool(f.bound_arguments != nullptr);
    if (f.bound_arguments) {
      w.VecSize(f.bound_arguments->size());
      for (const auto& t : *f.bound_arguments) {
        WriteType(t);
      }
    }
    WriteType(f.result);
    w.VecSize(f.parameters.size());
    for (const auto& p : f.parameters) {
      w.WriteString(p.name);
      WriteType(p.type);
      w.WriteSpan(p.span);
      w.WriteBool(p.mutable_binding);
      w.WriteVarInt(p.symbol);
      w.WriteBool(p.raw_address);
      w.WriteBool(p.params);
      w.WriteBool(p.pinning);
    }
    w.VecSize(f.replaces_parameters.size());
    for (const bool rv : f.replaces_parameters) {
      w.WriteBool(rv);
    }
    w.VecSize(f.replacement_spans.size());
    for (const auto& sp : f.replacement_spans) {
      w.WriteSpan(sp);
    }
    w.VecSize(f.replacement_calls.size());
    for (const auto& rc : f.replacement_calls) {
      w.WriteString(rc.callee);
      w.WriteVarUint(rc.callee_parameter);
      w.WriteVarUint(rc.parameter);
      w.WriteSpan(rc.span);
    }
    WriteOptStmt(f.body.get());
    w.WriteSpan(f.lazy_body);
    WriteTargetPreds(f.target_conditions);
    w.VecSize(f.closure_outer.size());
    for (const auto& s : f.closure_outer) {
      w.WriteString(s);
    }
    w.VecSize(f.closure_moves.size());
    for (const auto& s : f.closure_moves) {
      w.WriteString(s);
    }
    w.VecSize(f.closure_captures.size());
    for (const auto& c : f.closure_captures) {
      w.WriteString(c.name);
      uint8_t cbits = 0;
      if (c.assigned) {
        cbits |= (1u << 0);
      }
      if (c.receiver) {
        cbits |= (1u << 1);
      }
      if (c.called) {
        cbits |= (1u << 2);
      }
      if (c.by_copy) {
        cbits |= (1u << 3);
      }
      if (c.written_through) {
        cbits |= (1u << 4);
      }
      if (c.moved) {
        cbits |= (1u << 5);
      }
      if (c.consumed) {
        cbits |= (1u << 6);
      }
      w.WriteU8(cbits);
      w.WriteU8(c.reborrow);
      w.VecSize(c.methods.size());
      for (const auto& m : c.methods) {
        w.WriteString(m);
      }
      w.VecSize(c.passed.size());
      for (const auto& pr : c.passed) {
        w.WriteString(pr.first);
        w.WriteVarUint(pr.second);
      }
    }
    w.VecSize(f.partial_moves.size());
    for (const auto& pm : f.partial_moves) {
      w.WriteVarInt(pm.first);
      w.VecSize(pm.second.size());
      for (const size_t x : pm.second) {
        w.WriteVarUint(x);
      }
    }
    w.WriteSpan(f.doc);
    w.WriteString(f.test_name);
    w.WriteString(f.test_panics);
    w.VecSize(f.test_tags.size());
    for (const auto& t : f.test_tags) {
      w.WriteString(t);
    }
  }

  void WriteField(const Field& f) {
    w.WriteString(f.name);
    WriteType(f.type);
    w.WriteSpan(f.span);
    w.WriteBool(f.public_symbol);
    w.WriteBool(f.package_only);
    w.WriteSpan(f.doc);
    WriteBuiltinAnns(f.annotations);
    WriteUserAnns(f.user_annotations);
    w.WriteBool(f.has_default);
  }

  void WriteAssocType(const AssociatedType& at) {
    w.WriteString(at.name);
    WriteOptType(at.type);
    w.WriteSpan(at.span);
    WriteOptType(at.resolved);
    w.WriteBool(at.ref);
    w.WriteSpan(at.doc);
    w.WriteBool(at.head != std::string::npos);
    if (at.head != std::string::npos) {
      w.WriteVarUint(at.head);
    }
    WriteGenericParams(at.bound);
    w.WriteBool(at.bound_resolved);
  }

  void WriteModule(const Module& m) {
    w.WriteString(m.name);
    w.WriteSpan(m.declared_std_root);
    w.WriteSpan(m.doc);
    w.WriteBool(m.inactive);

    w.VecSize(m.functions.size());
    for (const auto& f : m.functions) {
      WriteFunction(f);
    }
    w.VecSize(m.constants.size());
    for (const auto& c : m.constants) {
      w.WriteString(c.name);
      w.WriteString(c.link_name);
      WriteType(c.type);
      WriteOptExpr(c.expr.get());
      w.WriteSpan(c.span);
      w.WriteBool(c.public_symbol);
      w.WriteVarInt(c.symbol);
      WriteTargetPreds(c.target_conditions);
      w.WriteBool(c.poisoned);
      w.WriteBool(c.placeholder);
      w.WriteBool(c.late);
      w.WriteSpan(c.doc);
    }
    w.VecSize(m.aliases.size());
    for (const auto& a : m.aliases) {
      w.WriteString(a.name);
      WriteType(a.target);
      w.WriteSpan(a.span);
      w.WriteBool(a.public_symbol);
      WriteTargetPreds(a.target_conditions);
      WriteGenericParams(a.generics);
      WriteOptType(a.resolved);
      w.WriteBool(a.active);
      w.WriteVarUint(a.level);
      w.WriteVarUint(a.depth);
      w.WriteVarUint(a.result_positions);
      w.WriteBool(a.poisoned);
      w.WriteBool(a.placeholder);
      w.WriteSpan(a.doc);
    }
    w.VecSize(m.imports.size());
    for (const auto& im : m.imports) {
      w.WriteString(im.path);
      w.WriteString(im.alias);
      w.WriteSpan(im.span);
      WriteTargetPreds(im.target_conditions);
      w.WriteBool(im.public_symbol);
      w.WriteString(im.c_header);
    }
    w.VecSize(m.structures.size());
    for (const auto& st : m.structures) {
      w.WriteSpan(st.span);
      w.WriteSpan(st.doc);
      w.VecSize(st.fields.size());
      for (const auto& fld : st.fields) {
        WriteField(fld);
      }
      WriteGenericParams(st.generics);
      w.VecSize(st.written_fields.size());
      for (const auto& wf : st.written_fields) {
        WriteType(wf);
      }
      w.VecSize(st.instance_args.size());
      for (const auto& ia : st.instance_args) {
        WriteType(ia);
      }
      WriteTargetPreds(st.target_conditions);
      WriteBuiltinAnns(st.annotations);
      WriteUserAnns(st.user_annotations);
      w.WriteU8(st.meta_annotation_targets);
      w.VecSize(st.c_enum_members.size());
      for (const auto& cm : st.c_enum_members) {
        w.WriteString(cm.name);
        w.WriteString(cm.value);
        w.WriteSpan(cm.span);
      }
      w.VecSize(st.linear_consumers.size());
      for (const auto& lc : st.linear_consumers) {
        w.WriteString(lc);
      }
      w.WriteString(st.name);
      w.WriteString(st.module_name);
      WriteType(st.type);
      uint32_t sflags = 0;
      auto sbit = [&](unsigned bit, bool v) {
        if (v) {
          sflags |= (uint32_t{1} << bit);
        }
      };
      sbit(0, st.public_symbol);
      sbit(1, st.root_made);
      sbit(2, st.non_root_used);
      sbit(3, st.poisoned);
      sbit(4, st.placeholder);
      sbit(5, st.c_layout);
      sbit(6, st.reflect);
      sbit(7, st.c_union);
      sbit(8, st.ref_struct);
      sbit(9, st.tuple);
      sbit(10, st.linear);
      sbit(11, st.closure_mutable);
      sbit(12, st.closure_once);
      sbit(13, st.distinct);
      sbit(14, st.c_enum);
      sbit(15, st.c_opaque);
      sbit(16, st.unsafe_share);
      sbit(17, st.unsafe_transfer);
      sbit(18, st.unsafe_reload_safe);
      w.WriteU32(sflags);
      w.VecSize(st.share_needs.size());
      for (const uint8_t x : st.share_needs) {
        w.WriteU8(x);
      }
      w.VecSize(st.transfer_needs.size());
      for (const uint8_t x : st.transfer_needs) {
        w.WriteU8(x);
      }
      w.VecSize(st.reload_safe_needs.size());
      for (const uint8_t x : st.reload_safe_needs) {
        w.WriteU8(x);
      }
    }
    w.VecSize(m.enumerations.size());
    for (const auto& en : m.enumerations) {
      w.WriteString(en.name);
      w.WriteString(en.module_name);
      WriteType(en.type);
      w.WriteSpan(en.span);
      w.WriteBool(en.public_symbol);
      WriteOptType(en.repr_type);
      w.WriteSpan(en.repr_span);
      w.VecSize(en.variants.size());
      for (const auto& v : en.variants) {
        w.WriteString(v.name);
        w.WriteSpan(v.span);
        w.VecSize(v.fields.size());
        for (const auto& fld : v.fields) {
          WriteField(fld);
        }
        w.WriteSpan(v.doc);
        w.WriteBool(v.wraps);
        WriteTargetPreds(v.target_conditions);
        w.WriteBool(v.inactive);
        WriteUserAnns(v.user_annotations);
        WriteOptExpr(v.discriminant.get());
        w.WriteBool(v.has_discriminant);
        w.WriteWide(v.discriminant_value);
      }
      WriteBuiltinAnns(en.annotations);
      WriteUserAnns(en.user_annotations);
      WriteGenericParams(en.generics);
      w.VecSize(en.written_fields.size());
      for (const auto& wf : en.written_fields) {
        w.VecSize(wf.size());
        for (const auto& t : wf) {
          WriteType(t);
        }
      }
      WriteTargetPreds(en.target_conditions);
      uint16_t eflags = 0;
      if (en.ref_enum) {
        eflags |= (1u << 0);
      }
      if (en.linear) {
        eflags |= (1u << 1);
      }
      if (en.poisoned) {
        eflags |= (1u << 2);
      }
      if (en.placeholder) {
        eflags |= (1u << 3);
      }
      if (en.unsafe_share) {
        eflags |= (1u << 4);
      }
      if (en.unsafe_transfer) {
        eflags |= (1u << 5);
      }
      if (en.unsafe_reload_safe) {
        eflags |= (1u << 6);
      }
      w.WriteU16(eflags);
      w.WriteSpan(en.doc);
      w.VecSize(en.share_needs.size());
      for (const uint8_t x : en.share_needs) {
        w.WriteU8(x);
      }
      w.VecSize(en.transfer_needs.size());
      for (const uint8_t x : en.transfer_needs) {
        w.WriteU8(x);
      }
      w.VecSize(en.reload_safe_needs.size());
      for (const uint8_t x : en.reload_safe_needs) {
        w.WriteU8(x);
      }
    }
    w.VecSize(m.globals.size());
    for (const auto& g : m.globals) {
      w.WriteString(g.name);
      w.WriteSpan(g.span);
      WriteOptType(g.annotation);
      WriteOptExpr(g.initializer.get());
      WriteType(g.type);
      w.WriteString(g.link_name);
      WriteTargetPreds(g.target_conditions);
      WriteBuiltinAnns(g.annotations);
      WriteUserAnns(g.user_annotations);
      w.WriteU8(g.meta_annotation_targets);
      w.WriteSpan(g.doc);
      uint8_t gflags = 0;
      if (g.mutable_binding) {
        gflags |= (1u << 0);
      }
      if (g.public_symbol) {
        gflags |= (1u << 1);
      }
      if (g.c_extern) {
        gflags |= (1u << 2);
      }
      if (g.dllimport) {
        gflags |= (1u << 3);
      }
      if (g.poisoned) {
        gflags |= (1u << 4);
      }
      if (g.is_static) {
        gflags |= (1u << 5);
      }
      if (g.writable) {
        gflags |= (1u << 6);
      }
      if (g.per_thread) {
        gflags |= (1u << 7);
      }
      w.WriteU8(gflags);
    }
    w.VecSize(m.interfaces.size());
    for (const auto& iface : m.interfaces) {
      w.WriteString(iface.name);
      w.WriteString(iface.module_name);
      w.WriteSpan(iface.span);
      w.WriteBool(iface.public_symbol);
      WriteGenericParams(iface.generics);
      w.VecSize(iface.requirements.size());
      for (const auto& req : iface.requirements) {
        WriteFunction(req);
      }
      w.VecSize(iface.types.size());
      for (const auto& at : iface.types) {
        WriteAssocType(at);
      }
      w.VecSize(iface.constants.size());
      for (const auto& ac : iface.constants) {
        w.WriteString(ac.name);
        WriteType(ac.type);
        w.WriteSpan(ac.span);
        w.WriteSpan(ac.doc);
        w.WriteBool(ac.head != std::string::npos);
        if (ac.head != std::string::npos) {
          w.WriteVarUint(ac.head);
        }
        WriteOptType(ac.resolved);
      }
      WriteTargetPreds(iface.target_conditions);
      w.WriteBool(iface.poisoned);
      w.WriteBool(iface.placeholder);
      w.WriteBool(iface.unsafe_interface);
      w.WriteSpan(iface.doc);
      WriteBuiltinAnns(iface.annotations);
    }
    w.VecSize(m.std_only.size());
    for (const auto& pr : m.std_only) {
      w.WriteString(pr.first);
      w.WriteSpan(pr.second);
    }
    w.VecSize(m.pkg_only.size());
    for (const auto& pr : m.pkg_only) {
      w.WriteString(pr.first);
      w.WriteSpan(pr.second);
    }
    w.VecSize(m.conformances.size());
    for (const auto& cd : m.conformances) {
      WriteType(cd.interface_type);
      WriteType(cd.target);
      w.WriteSpan(cd.span);
      w.WriteSpan(cd.interface_span);
      w.WriteSpan(cd.target_span);
      w.WriteSpan(cd.statement_span);
      w.WriteBool(cd.unsafe_marker);
      w.WriteBool(cd.negated);
      w.WriteBool(cd.statement);
      WriteTargetPreds(cd.target_conditions);
      WriteGenericParams(cd.statement_generics);
      w.WriteSpan(cd.doc);
      WriteOptType(cd.resolved_target);
      w.WriteBool(cd.statement_record.has_value());
      if (cd.statement_record) {
        w.WriteVarUint(*cd.statement_record);
      }
      w.WriteBool(cd.owner.has_value());
      if (cd.owner) {
        w.WriteVarUint(*cd.owner);
      }
      w.WriteBool(cd.owner_enumeration);
      w.WriteBool(cd.poisoned);
    }
    w.VecSize(m.associated_definitions.size());
    for (const auto& ad : m.associated_definitions) {
      WriteType(ad.owner);
      WriteOptType(ad.interface);
      w.WriteString(ad.name);
      WriteType(ad.type);
      w.WriteSpan(ad.span);
      WriteTargetPreds(ad.target_conditions);
      WriteOptType(ad.resolved);
      w.WriteBool(ad.statement);
      w.WriteBool(ad.poisoned);
    }
    w.VecSize(m.explicit_owner_args.size());
    for (const auto& eo : m.explicit_owner_args) {
      w.WriteString(eo.owner);
      w.WriteString(eo.suggestion);
      w.WriteSpan(eo.span);
      w.VecSize(eo.respell.size());
      for (const auto& r : eo.respell) {
        w.WriteString(r);
      }
    }
    w.VecSize(m.static_asserts.size());
    for (const auto& sa : m.static_asserts) {
      WriteOptExpr(sa.expr.get());
      w.WriteSpan(sa.span);
      WriteTargetPreds(sa.target_conditions);
    }
    w.VecSize(m.condition_inputs.size());
    for (const auto& ci : m.condition_inputs) {
      w.WriteString(ci);
    }
    WriteTargetPreds(m.target_conditions);

    // Node pointer fixups (`embeds` and `condition_blocks`).
    w.VecSize(m.embeds.size());
    for (const auto& em : m.embeds) {
      w.WriteVarUint(em.start);
      w.WriteBool(em.node != nullptr);
      if (em.node) {
        const auto it = w.expr_ids_.find(em.node);
        if (it == w.expr_ids_.end()) {
          w.Fail();
          return;
        }
        w.WriteVarUint(it->second);
      }
    }
    w.VecSize(m.condition_blocks.size());
    for (const auto& cb : m.condition_blocks) {
      WriteTargetPreds(cb.conditions);
      w.WriteVarUint(cb.start);
      w.WriteBool(cb.block != nullptr);
      if (cb.block) {
        const auto it = w.stmt_ids_.find(cb.block);
        if (it == w.stmt_ids_.end()) {
          w.Fail();
          return;
        }
        w.WriteVarUint(it->second);
      }
      w.WriteBool(cb.match != nullptr);
      if (cb.match) {
        const auto it = w.expr_ids_.find(cb.match);
        if (it == w.expr_ids_.end()) {
          w.Fail();
          return;
        }
        w.WriteVarUint(it->second);
      }
      w.WriteBool(cb.arm != nullptr);
      if (cb.arm) {
        const auto it = w.arm_ids_.find(cb.arm);
        if (it == w.arm_ids_.end()) {
          w.Fail();
          return;
        }
        w.WriteVarUint(it->second);
      }
    }
  }
};

}  // namespace

std::optional<EncodedModuleAst> encode_module_ast(const Module& module) {
  CodecWriter writer;
  AstEncoder enc{writer};
  enc.WriteModule(module);
  auto payload = writer.BuildPayload();
  if (!payload) {
    return std::nullopt;
  }

  std::string prefix;
  prefix.reserve(ast_codec_prefix_bytes);
  prefix.append(ast_codec_magic, sizeof(ast_codec_magic));
  AppendU32Le(prefix, ast_codec_version);
  AppendU32Le(prefix, 0);  // reserved flags
  AppendU32Le(prefix, static_cast<uint32_t>(payload->size()));

  const Digest csum = ast_codec_checksum(prefix, *payload);

  EncodedModuleAst out;
  out.node_count = writer.node_count_;
  out.string_count = writer.strings_.size();
  out.bytes.reserve(ast_codec_header_bytes + payload->size());
  out.bytes.append(prefix);
  out.bytes.append(reinterpret_cast<const char*>(csum.data()), csum.size());
  out.bytes.append(*payload);
  return out;
}

}  // namespace crux
