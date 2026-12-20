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

void append_u32_le(std::string& out, uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFFu));
  out.push_back(static_cast<char>((v >> 8u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 16u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 24u) & 0xFFu));
}

void append_u64_le(std::string& out, uint64_t v) {
  for (unsigned i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((v >> (8u * i)) & 0xFFu));
  }
}

using syntax_codec_internal::pack_traits;

class CodecWriter {
 public:
  std::string buf;
  std::vector<std::string> strings;
  StringUnorderedMap<uint32_t> str_index;
  std::unordered_map<const Expr*, uint32_t> expr_ids;
  std::unordered_map<const Stmt*, uint32_t> stmt_ids;
  std::unordered_map<const MatchArm*, uint32_t> arm_ids;
  uint32_t next_expr_id = 0;
  uint32_t next_stmt_id = 0;
  uint32_t next_arm_id = 0;
  uint64_t node_count = 0;
  size_t depth = 0;
  bool failed = false;

  void fail() noexcept { failed = true; }

  bool count_node() noexcept {
    if (failed || node_count >= ast_codec_max_nodes) {
      failed = true;
      return false;
    }
    ++node_count;
    return true;
  }

  uint32_t register_expr(const Expr* e) {
    const uint32_t id = next_expr_id++;
    expr_ids.emplace(e, id);
    return id;
  }

  uint32_t register_stmt(const Stmt* s) {
    const uint32_t id = next_stmt_id++;
    stmt_ids.emplace(s, id);
    return id;
  }

  uint32_t register_arm(const MatchArm* arm) {
    const uint32_t id = next_arm_id++;
    arm_ids.emplace(arm, id);
    return id;
  }

  uint32_t intern(std::string_view s) {
    if (failed || s.size() > ast_codec_max_string_bytes) {
      failed = true;
      return 0;
    }
    if (const auto it = str_index.find(s); it != str_index.end()) {
      return it->second;
    }
    if (strings.size() >= ast_codec_max_strings) {
      failed = true;
      return 0;
    }
    const auto id = static_cast<uint32_t>(strings.size());
    strings.emplace_back(s);
    str_index.emplace(strings.back(), id);
    return id;
  }

  void check_buf_limit() noexcept {
    if (!failed && buf.size() > ast_codec_max_bytes) {
      failed = true;
    }
  }

  void u8(uint8_t v) {
    if (failed) {
      return;
    }
    buf.push_back(static_cast<char>(v));
    check_buf_limit();
  }

  void b(bool v) { u8(v ? 1u : 0u); }

  void u16(uint16_t v) {
    if (failed) {
      return;
    }
    buf.push_back(static_cast<char>(v & 0xFFu));
    buf.push_back(static_cast<char>((v >> 8u) & 0xFFu));
    check_buf_limit();
  }

  void u32(uint32_t v) {
    if (failed) {
      return;
    }
    append_u32_le(buf, v);
    check_buf_limit();
  }

  void u64(uint64_t v) {
    if (failed) {
      return;
    }
    append_u64_le(buf, v);
    check_buf_limit();
  }

  void varu(uint64_t v) {
    if (failed) {
      return;
    }
    while (v >= 0x80u) {
      buf.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
      v >>= 7u;
    }
    buf.push_back(static_cast<char>(v));
    check_buf_limit();
  }

  void vari(int64_t v) {
    const uint64_t uv = static_cast<uint64_t>(v);
    const uint64_t zz = (uv << 1u) ^ static_cast<uint64_t>(v >> 63);
    varu(zz);
  }

  void f64(double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    u64(bits);
  }

  void str(std::string_view s) { varu(intern(s)); }

  void span(const Span& s) {
    varu(s.start);
    varu(s.end);
  }

  void vec_size(size_t n) {
    if (n > ast_codec_max_vec_items) {
      failed = true;
      return;
    }
    varu(n);
  }

  void wide(const Wide& w) {
    if (w >= static_cast<Wide>(INT64_MIN) &&
        w <= static_cast<Wide>(INT64_MAX)) {
      u8(0);
      vari(static_cast<int64_t>(w));
    } else {
      u8(1);
      using UWide = unsigned _BitInt(256);
      const UWide uw = static_cast<UWide>(w);
      for (unsigned k = 0; k < 4; ++k) {
        u64(static_cast<uint64_t>(uw >> (k * 64u)));
      }
    }
  }

  void wide_const(const WideConstant& c) {
    if (!c) {
      u8(0);
    } else {
      u8(1);
      wide(*c);
    }
  }

  struct DepthGuard {
    CodecWriter& w;
    bool ok = false;
    explicit DepthGuard(CodecWriter& writer) noexcept : w(writer) {
      if (!w.failed && w.depth < ast_codec_max_depth) {
        ++w.depth;
        ok = true;
      } else {
        w.failed = true;
      }
    }
    ~DepthGuard() {
      if (ok) {
        --w.depth;
      }
    }
  };

  std::optional<std::string> build_payload() const {
    if (failed || strings.size() > ast_codec_max_strings) {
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
    push_varu(strings.size());
    for (const auto& s : strings) {
      if (s.size() > ast_codec_max_string_bytes) {
        return std::nullopt;
      }
      push_varu(s.size());
      hdr.append(s);
      if (hdr.size() + buf.size() > ast_codec_max_bytes) {
        return std::nullopt;
      }
    }
    std::string payload;
    payload.reserve(hdr.size() + buf.size());
    payload.append(hdr);
    payload.append(buf);
    if (payload.size() > ast_codec_max_bytes) {
      return std::nullopt;
    }
    return payload;
  }
};

struct AstEncoder {
  CodecWriter& w;

  void write_target_pred(const TargetPredicate& p) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.count_node()) {
      return;
    }
    w.u8(static_cast<uint8_t>(p.kind));
    w.str(p.predicate);
    w.str(p.value);
    w.span(p.span);
    w.vec_size(p.children.size());
    for (const auto& c : p.children) {
      write_target_pred(c);
    }
  }

  void write_target_preds(const std::vector<TargetPredicate>& v) {
    w.vec_size(v.size());
    for (const auto& p : v) {
      write_target_pred(p);
    }
  }

  void write_builtin_ann(const BuiltinAnnotation& a) {
    w.str(a.space);
    w.str(a.name);
    w.b(a.number.has_value());
    if (a.number) {
      w.varu(*a.number);
    }
    w.b(a.text.has_value());
    if (a.text) {
      w.str(*a.text);
    }
    w.span(a.span);
    w.vec_size(a.more_texts.size());
    for (const auto& mt : a.more_texts) {
      w.str(mt);
    }
    w.b(a.constant.has_value());
    if (a.constant) {
      w.str(*a.constant);
    }
    w.span(a.constant_span);
  }

  void write_builtin_anns(const std::vector<BuiltinAnnotation>& v) {
    w.vec_size(v.size());
    for (const auto& a : v) {
      write_builtin_ann(a);
    }
  }

  void write_user_ann(const UserAnnotation& u) {
    w.str(u.path);
    w.vec_size(u.segment_spans.size());
    for (const auto& s : u.segment_spans) {
      w.span(s);
    }
    w.span(u.path_span);
    w.span(u.span);
    write_opt_expr(u.init.get());
    w.str(u.resolved_struct);
    w.str(u.canonical_value);
    w.str(u.display_value);
    write_opt_expr(u.evaluated.get());
  }

  void write_user_anns(const std::vector<UserAnnotation>& v) {
    w.vec_size(v.size());
    for (const auto& u : v) {
      write_user_ann(u);
    }
  }

  void write_type_arg(const TypeArgument& a) {
    write_type(a.type);
    write_opt_expr(a.value.get());
    w.span(a.span);
    w.b(a.resolved);
  }

  void write_type_args(const TypeArguments& args) {
    w.vec_size(args.size());
    for (const auto& a : args) {
      write_type_arg(a);
    }
  }

  void write_type(const Type& t) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.count_node()) {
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
    w.u16(flags);
    w.str(t.name.str());
    if (!t.parameter_scope.empty()) {
      w.str(t.parameter_scope);
    }
    if (t.length != 0) {
      w.varu(t.length);
    }
    if (!t.length_text.empty()) {
      w.str(t.length_text);
    }
    if (!t.spelling.empty()) {
      w.str(t.spelling);
    }
    if (t.length_expr) {
      write_expr(*t.length_expr);
    }
    if (t.element) {
      write_type(*t.element);
    }
    if (t.error) {
      write_type(*t.error);
    }
    if (t.traits) {
      w.varu(pack_traits(*t.traits));
    }
    if (t.args) {
      write_type_args(*t.args);
    }
    if (t.params) {
      w.vec_size(t.params->size());
      for (const auto& p : *t.params) {
        write_type(p);
      }
    }
  }

  void write_opt_type(const OptionalType& ot) {
    w.b(ot.has_value());
    if (ot) {
      write_type(*ot);
    }
  }

  void write_generic_param(const GenericParam& g) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.count_node()) {
      return;
    }
    w.str(g.name);
    w.span(g.span);
    w.vec_size(g.bounds.size());
    for (const auto& b : g.bounds) {
      w.str(b);
    }
    write_opt_type(g.const_type);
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
    w.u32(flags);
    write_opt_type(g.default_type);
    write_type(g.type);
    w.vec_size(g.bound_args.size());
    for (const auto& ba : g.bound_args) {
      w.b(ba != nullptr);
      if (ba) {
        write_type_args(*ba);
      }
    }
    w.vec_size(g.interface_args.size());
    for (const auto& ia : g.interface_args) {
      w.vec_size(ia.size());
      for (const auto& t : ia) {
        write_type(t);
      }
    }
    write_opt_type(g.fn_bound);
    write_opt_type(g.fn_signature);
    w.vec_size(g.projections.size());
    for (const auto& proj : g.projections) {
      write_generic_param(proj);
    }
  }

  void write_generic_params(const std::vector<GenericParam>& gs) {
    w.vec_size(gs.size());
    for (const auto& g : gs) {
      write_generic_param(g);
    }
  }

  void write_opt_expr(const Expr* e) {
    w.b(e != nullptr);
    if (e) {
      write_expr(*e);
    }
  }

  void write_opt_stmt(const Stmt* s) {
    w.b(s != nullptr);
    if (s) {
      write_stmt(*s);
    }
  }

  void write_match_pattern(const MatchPattern& p) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.count_node()) {
      return;
    }
    w.u8(static_cast<uint8_t>(p.kind));
    w.span(p.span);
    w.str(p.name);
    write_opt_type(p.struct_type);
    w.vec_size(p.entries.size());
    for (const auto& e : p.entries) {
      w.str(e.key);
      w.span(e.span);
      w.b(e.sub != nullptr);
      if (e.sub) {
        write_match_pattern(*e.sub);
      }
    }
    w.vec_size(p.values.size());
    for (const auto& vp : p.values) {
      write_opt_expr(vp.low.get());
      write_opt_expr(vp.high.get());
      w.span(vp.span);
      w.b(vp.exclusive);
    }
    w.b(p.bool_val);
    w.varu(p.arity);
    w.b(p.rest);
  }

  void write_match_arm(const MatchArm& arm) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.count_node()) {
      return;
    }
    w.register_arm(&arm);
    w.span(arm.span);
    w.str(arm.variant);
    w.vec_size(arm.fields.size());
    for (const auto& s : arm.fields) {
      w.str(s);
    }
    w.vec_size(arm.bindings.size());
    for (const auto& s : arm.bindings) {
      w.str(s);
    }
    w.vec_size(arm.field_indices.size());
    for (const size_t x : arm.field_indices) {
      w.varu(x);
    }
    w.vec_size(arm.symbols.size());
    for (const int x : arm.symbols) {
      w.vari(x);
    }
    w.vec_size(arm.types.size());
    for (const auto& t : arm.types) {
      write_type(t);
    }
    w.varu(arm.variant_index);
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
    w.u8(flags);
    w.vec_size(arm.values.size());
    for (const auto& vp : arm.values) {
      write_opt_expr(vp.low.get());
      write_opt_expr(vp.high.get());
      w.span(vp.span);
      w.b(vp.exclusive);
    }
    w.b(arm.pattern != nullptr);
    if (arm.pattern) {
      write_match_pattern(*arm.pattern);
    }
    w.vec_size(arm.payload_patterns.size());
    for (const auto& pp : arm.payload_patterns) {
      w.b(pp != nullptr);
      if (pp) {
        write_match_pattern(*pp);
      }
    }
    w.varu(arm.or_group);
    w.vec_size(arm.alternatives.size());
    for (const auto& alt : arm.alternatives) {
      w.span(alt.span);
      w.str(alt.variant);
      w.vec_size(alt.fields.size());
      for (const auto& f : alt.fields) {
        w.str(f);
      }
      w.vec_size(alt.bindings.size());
      for (const auto& b : alt.bindings) {
        w.str(b);
      }
      w.vec_size(alt.payload_patterns.size());
      for (const auto& pp : alt.payload_patterns) {
        w.b(pp != nullptr);
        if (pp) {
          write_match_pattern(*pp);
        }
      }
      w.b(alt.positional);
    }
    write_opt_expr(arm.guard.get());
    write_opt_expr(arm.expr.get());
    write_opt_stmt(arm.body.get());
    write_target_preds(arm.target_conditions);
  }

  void write_expr(const Expr& e) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.count_node()) {
      return;
    }
    w.register_expr(&e);
    w.u8(static_cast<uint8_t>(e.kind));
    w.u8(static_cast<uint8_t>(e.literal));
    w.span(e.span);
    w.str(e.text);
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
    w.u32(flags);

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
    w.u16(ext);
    write_type(e.type);

    if (ext & (1u << 0)) {
      w.vec_size(e.args.size());
      for (const auto& a : e.args) {
        write_opt_expr(a.get());
      }
    }
    if (ext & (1u << 1)) {
      w.vec_size(e.arms.size());
      for (const auto& arm : e.arms) {
        w.b(arm != nullptr);
        if (arm) {
          write_match_arm(*arm);
        }
      }
    }
    if (ext & (1u << 2)) {
      write_expr(*e.count);
    }
    if (ext & (1u << 3)) {
      write_type(e.cast_type.get());
    }
    if (ext & (1u << 4)) {
      w.wide_const(e.constant);
    }
    if (ext & (1u << 5)) {
      w.f64(*e.floating_constant);
    }
    if (ext & (1u << 6)) {
      w.vari(e.symbol);
      w.vari(e.dyn_slot);
      w.vari(e.wrap);
    }
    if (ext & (1u << 7)) {
      w.str(e.link_name);
    }
    if (ext & (1u << 8)) {
      write_type_args(*e.type_args);
    }
    if (ext & (1u << 9)) {
      w.vec_size(e.bound_arguments->size());
      for (const auto& t : *e.bound_arguments) {
        write_type(t);
      }
    }
    if (ext & (1u << 10)) {
      w.b(e.borrow_source.has_value());
      if (e.borrow_source) {
        w.varu(*e.borrow_source);
      }
      w.vec_size(e.borrow_field.size());
      for (const size_t idx : e.borrow_field) {
        w.varu(idx);
      }
      w.b(e.borrow_sources_more != nullptr);
      if (e.borrow_sources_more) {
        w.vec_size(e.borrow_sources_more->size());
        for (const size_t idx : *e.borrow_sources_more) {
          w.varu(idx);
        }
      }
    }
    if (ext & (1u << 11)) {
      w.varu(e.packed_align);
      w.varu(e.bit_width);
      w.varu(e.tree_depth);
      w.varu(e.module_segments);
    }
    if (ext & (1u << 12)) {
      w.vec_size(e.field_names.size());
      for (const auto& fn : e.field_names) {
        w.str(fn);
      }
      w.vec_size(e.field_indices.size());
      for (const size_t fi : e.field_indices) {
        w.varu(fi);
      }
    }
  }

  void write_stmt(const Stmt& s) {
    const CodecWriter::DepthGuard dg(w);
    if (!dg.ok || !w.count_node()) {
      return;
    }
    w.register_stmt(&s);
    w.u8(static_cast<uint8_t>(s.kind));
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
    w.u16(flags);
    w.span(s.span);
    w.vari(s.symbol);
    w.vari(s.loop_depth);
    w.str(s.name);
    if (flags & (1u << 13)) {
      w.str(s.op);
      w.str(s.label);
    }
    if (s.destructure) {
      const auto& d = *s.destructure;
      write_type(d.type);
      w.vec_size(d.fields.size());
      for (const auto& x : d.fields) {
        w.str(x);
      }
      w.vec_size(d.names.size());
      for (const auto& x : d.names) {
        w.str(x);
      }
      w.vec_size(d.spans.size());
      for (const auto& x : d.spans) {
        w.span(x);
      }
      w.vec_size(d.indices.size());
      for (const size_t x : d.indices) {
        w.varu(x);
      }
      w.varu(d.arity);
      w.b(d.rest);
      w.b(d.tuple);
      w.b(d.allow_ref);
    }
    if (s.const_for) {
      const auto& cf = *s.const_for;
      w.u8(static_cast<uint8_t>(cf.kind));
      w.str(cf.var_name);
      w.span(cf.var_span);
      w.str(cf.param_name);
      write_generic_params(cf.bounds);
      w.vec_size(cf.prefix_types.size());
      for (const auto& pt : cf.prefix_types) {
        write_type(pt);
      }
      write_type(cf.target_type);
      write_type(cf.field_type);
      w.vari(cf.parent_variant_symbol);
    }
    if (s.annotation) {
      write_type(*s.annotation);
    }
    write_type(s.type);
    write_opt_expr(s.expr.get());
    write_opt_expr(s.condition.get());
    write_opt_expr(s.place.get());
    w.vec_size(s.statements.size());
    for (const auto& st : s.statements) {
      write_opt_stmt(st.get());
    }
    write_opt_stmt(s.body.get());
    write_opt_stmt(s.otherwise.get());
    write_opt_stmt(s.init.get());
    write_opt_stmt(s.increment.get());
  }

  void write_receiver_view(const ReceiverView& rv) {
    w.b(rv.active);
    w.vec_size(rv.entries.size());
    for (const auto& e : rv.entries) {
      w.vec_size(e.field_names.size());
      for (const auto& fn : e.field_names) {
        w.str(fn);
      }
      w.vec_size(e.field_indices.size());
      for (const size_t fi : e.field_indices) {
        w.varu(fi);
      }
      w.b(e.exclusive);
      w.span(e.span);
    }
  }

  void write_function(const Function& f) {
    w.str(f.name);
    w.str(f.link_name);
    write_builtin_anns(f.annotations);
    write_user_anns(f.user_annotations);
    w.str(f.inline_hint);
    w.str(f.destructor_target);
    w.str(f.borrow_from);
    w.vec_size(f.borrow_from_fields.size());
    for (const auto& s : f.borrow_from_fields) {
      w.str(s);
    }
    w.vec_size(f.borrow_field.size());
    for (const size_t x : f.borrow_field) {
      w.varu(x);
    }
    w.u8(static_cast<uint8_t>(f.abi));
    w.vari(f.dyn_slot);
    w.b(f.borrow_source.has_value());
    if (f.borrow_source) {
      w.varu(*f.borrow_source);
    }
    w.vec_size(f.borrow_from_more.size());
    for (const auto& s : f.borrow_from_more) {
      w.str(s);
    }
    w.b(f.borrow_sources_more != nullptr);
    if (f.borrow_sources_more) {
      w.vec_size(f.borrow_sources_more->size());
      for (const size_t x : *f.borrow_sources_more) {
        w.varu(x);
      }
    }
    w.span(f.receiver_view_span);
    w.vec_size(f.receiver_view_entries.size());
    for (const auto& s : f.receiver_view_entries) {
      w.str(s);
    }
    write_receiver_view(f.exported_receiver_view);
    write_receiver_view(f.inferred_receiver_view);
    w.span(f.span);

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
    w.varu(flags);
    w.u8(static_cast<uint8_t>(f.c_abi));
    w.u8(f.reflect_slot);
    w.u8(f.builtin_slot);

    w.vec_size(f.target_features.size());
    for (const auto& s : f.target_features) {
      w.str(s);
    }
    w.vec_size(f.inherited_target_features.size());
    for (const auto& s : f.inherited_target_features) {
      w.str(s);
    }
    write_generic_params(f.generics);
    write_generic_params(f.owner_bounds);
    w.span(f.owner_bounds_span);
    w.varu(f.owner_generics);
    write_opt_type(f.method_type);
    w.b(f.conformance_statement.has_value());
    if (f.conformance_statement) {
      w.varu(*f.conformance_statement);
    }
    w.vec_size(f.also_implements.size());
    for (const size_t x : f.also_implements) {
      w.varu(x);
    }
    write_opt_type(f.receiver_path);
    write_opt_type(f.conformance_qualifier);
    w.b(f.bound_arguments != nullptr);
    if (f.bound_arguments) {
      w.vec_size(f.bound_arguments->size());
      for (const auto& t : *f.bound_arguments) {
        write_type(t);
      }
    }
    write_type(f.result);
    w.vec_size(f.parameters.size());
    for (const auto& p : f.parameters) {
      w.str(p.name);
      write_type(p.type);
      w.span(p.span);
      w.b(p.mutable_binding);
      w.vari(p.symbol);
      w.b(p.raw_address);
      w.b(p.params);
      w.b(p.pinning);
    }
    w.vec_size(f.replaces_parameters.size());
    for (const bool rv : f.replaces_parameters) {
      w.b(rv);
    }
    w.vec_size(f.replacement_spans.size());
    for (const auto& sp : f.replacement_spans) {
      w.span(sp);
    }
    w.vec_size(f.replacement_calls.size());
    for (const auto& rc : f.replacement_calls) {
      w.str(rc.callee);
      w.varu(rc.callee_parameter);
      w.varu(rc.parameter);
      w.span(rc.span);
    }
    write_opt_stmt(f.body.get());
    w.span(f.lazy_body);
    write_target_preds(f.target_conditions);
    w.vec_size(f.closure_outer.size());
    for (const auto& s : f.closure_outer) {
      w.str(s);
    }
    w.vec_size(f.closure_moves.size());
    for (const auto& s : f.closure_moves) {
      w.str(s);
    }
    w.vec_size(f.closure_captures.size());
    for (const auto& c : f.closure_captures) {
      w.str(c.name);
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
      w.u8(cbits);
      w.u8(c.reborrow);
      w.vec_size(c.methods.size());
      for (const auto& m : c.methods) {
        w.str(m);
      }
      w.vec_size(c.passed.size());
      for (const auto& pr : c.passed) {
        w.str(pr.first);
        w.varu(pr.second);
      }
    }
    w.vec_size(f.partial_moves.size());
    for (const auto& pm : f.partial_moves) {
      w.vari(pm.first);
      w.vec_size(pm.second.size());
      for (const size_t x : pm.second) {
        w.varu(x);
      }
    }
    w.span(f.doc);
    w.str(f.test_name);
    w.str(f.test_panics);
    w.vec_size(f.test_tags.size());
    for (const auto& t : f.test_tags) {
      w.str(t);
    }
  }

  void write_field(const Field& f) {
    w.str(f.name);
    write_type(f.type);
    w.span(f.span);
    w.b(f.public_symbol);
    w.b(f.package_only);
    w.span(f.doc);
    write_builtin_anns(f.annotations);
    write_user_anns(f.user_annotations);
    w.b(f.has_default);
  }

  void write_assoc_type(const AssociatedType& at) {
    w.str(at.name);
    write_opt_type(at.type);
    w.span(at.span);
    write_opt_type(at.resolved);
    w.b(at.ref);
    w.span(at.doc);
    w.b(at.head != std::string::npos);
    if (at.head != std::string::npos) {
      w.varu(at.head);
    }
    write_generic_params(at.bound);
    w.b(at.bound_resolved);
  }

  void write_module(const Module& m) {
    w.str(m.name);
    w.span(m.declared_std_root);
    w.span(m.doc);
    w.b(m.inactive);

    w.vec_size(m.functions.size());
    for (const auto& f : m.functions) {
      write_function(f);
    }
    w.vec_size(m.constants.size());
    for (const auto& c : m.constants) {
      w.str(c.name);
      w.str(c.link_name);
      write_type(c.type);
      write_opt_expr(c.expr.get());
      w.span(c.span);
      w.b(c.public_symbol);
      w.vari(c.symbol);
      write_target_preds(c.target_conditions);
      w.b(c.poisoned);
      w.b(c.placeholder);
      w.b(c.late);
      w.span(c.doc);
    }
    w.vec_size(m.aliases.size());
    for (const auto& a : m.aliases) {
      w.str(a.name);
      write_type(a.target);
      w.span(a.span);
      w.b(a.public_symbol);
      write_target_preds(a.target_conditions);
      write_generic_params(a.generics);
      write_opt_type(a.resolved);
      w.b(a.active);
      w.varu(a.level);
      w.varu(a.depth);
      w.varu(a.result_positions);
      w.b(a.poisoned);
      w.b(a.placeholder);
      w.span(a.doc);
    }
    w.vec_size(m.imports.size());
    for (const auto& im : m.imports) {
      w.str(im.path);
      w.str(im.alias);
      w.span(im.span);
      write_target_preds(im.target_conditions);
      w.b(im.public_symbol);
      w.str(im.c_header);
    }
    w.vec_size(m.structures.size());
    for (const auto& st : m.structures) {
      w.span(st.span);
      w.span(st.doc);
      w.vec_size(st.fields.size());
      for (const auto& fld : st.fields) {
        write_field(fld);
      }
      write_generic_params(st.generics);
      w.vec_size(st.written_fields.size());
      for (const auto& wf : st.written_fields) {
        write_type(wf);
      }
      w.vec_size(st.instance_args.size());
      for (const auto& ia : st.instance_args) {
        write_type(ia);
      }
      write_target_preds(st.target_conditions);
      write_builtin_anns(st.annotations);
      write_user_anns(st.user_annotations);
      w.u8(st.meta_annotation_targets);
      w.vec_size(st.c_enum_members.size());
      for (const auto& cm : st.c_enum_members) {
        w.str(cm.name);
        w.str(cm.value);
        w.span(cm.span);
      }
      w.vec_size(st.linear_consumers.size());
      for (const auto& lc : st.linear_consumers) {
        w.str(lc);
      }
      w.str(st.name);
      w.str(st.module_name);
      write_type(st.type);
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
      w.u32(sflags);
      w.vec_size(st.share_needs.size());
      for (const uint8_t x : st.share_needs) {
        w.u8(x);
      }
      w.vec_size(st.transfer_needs.size());
      for (const uint8_t x : st.transfer_needs) {
        w.u8(x);
      }
      w.vec_size(st.reload_safe_needs.size());
      for (const uint8_t x : st.reload_safe_needs) {
        w.u8(x);
      }
    }
    w.vec_size(m.enumerations.size());
    for (const auto& en : m.enumerations) {
      w.str(en.name);
      w.str(en.module_name);
      write_type(en.type);
      w.span(en.span);
      w.b(en.public_symbol);
      write_opt_type(en.repr_type);
      w.span(en.repr_span);
      w.vec_size(en.variants.size());
      for (const auto& v : en.variants) {
        w.str(v.name);
        w.span(v.span);
        w.vec_size(v.fields.size());
        for (const auto& fld : v.fields) {
          write_field(fld);
        }
        w.span(v.doc);
        w.b(v.wraps);
        write_target_preds(v.target_conditions);
        w.b(v.inactive);
        write_user_anns(v.user_annotations);
        write_opt_expr(v.discriminant.get());
        w.b(v.has_discriminant);
        w.wide(v.discriminant_value);
      }
      write_builtin_anns(en.annotations);
      write_user_anns(en.user_annotations);
      write_generic_params(en.generics);
      w.vec_size(en.written_fields.size());
      for (const auto& wf : en.written_fields) {
        w.vec_size(wf.size());
        for (const auto& t : wf) {
          write_type(t);
        }
      }
      write_target_preds(en.target_conditions);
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
      w.u16(eflags);
      w.span(en.doc);
      w.vec_size(en.share_needs.size());
      for (const uint8_t x : en.share_needs) {
        w.u8(x);
      }
      w.vec_size(en.transfer_needs.size());
      for (const uint8_t x : en.transfer_needs) {
        w.u8(x);
      }
      w.vec_size(en.reload_safe_needs.size());
      for (const uint8_t x : en.reload_safe_needs) {
        w.u8(x);
      }
    }
    w.vec_size(m.globals.size());
    for (const auto& g : m.globals) {
      w.str(g.name);
      w.span(g.span);
      write_opt_type(g.annotation);
      write_opt_expr(g.initializer.get());
      write_type(g.type);
      w.str(g.link_name);
      write_target_preds(g.target_conditions);
      write_builtin_anns(g.annotations);
      write_user_anns(g.user_annotations);
      w.u8(g.meta_annotation_targets);
      w.span(g.doc);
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
      w.u8(gflags);
    }
    w.vec_size(m.interfaces.size());
    for (const auto& iface : m.interfaces) {
      w.str(iface.name);
      w.str(iface.module_name);
      w.span(iface.span);
      w.b(iface.public_symbol);
      write_generic_params(iface.generics);
      w.vec_size(iface.requirements.size());
      for (const auto& req : iface.requirements) {
        write_function(req);
      }
      w.vec_size(iface.types.size());
      for (const auto& at : iface.types) {
        write_assoc_type(at);
      }
      w.vec_size(iface.constants.size());
      for (const auto& ac : iface.constants) {
        w.str(ac.name);
        write_type(ac.type);
        w.span(ac.span);
        w.span(ac.doc);
        w.b(ac.head != std::string::npos);
        if (ac.head != std::string::npos) {
          w.varu(ac.head);
        }
        write_opt_type(ac.resolved);
      }
      write_target_preds(iface.target_conditions);
      w.b(iface.poisoned);
      w.b(iface.placeholder);
      w.b(iface.unsafe_interface);
      w.span(iface.doc);
      write_builtin_anns(iface.annotations);
    }
    w.vec_size(m.std_only.size());
    for (const auto& pr : m.std_only) {
      w.str(pr.first);
      w.span(pr.second);
    }
    w.vec_size(m.pkg_only.size());
    for (const auto& pr : m.pkg_only) {
      w.str(pr.first);
      w.span(pr.second);
    }
    w.vec_size(m.conformances.size());
    for (const auto& cd : m.conformances) {
      write_type(cd.interface_type);
      write_type(cd.target);
      w.span(cd.span);
      w.span(cd.interface_span);
      w.span(cd.target_span);
      w.span(cd.statement_span);
      w.b(cd.unsafe_marker);
      w.b(cd.negated);
      w.b(cd.statement);
      write_target_preds(cd.target_conditions);
      write_generic_params(cd.statement_generics);
      w.span(cd.doc);
      write_opt_type(cd.resolved_target);
      w.b(cd.statement_record.has_value());
      if (cd.statement_record) {
        w.varu(*cd.statement_record);
      }
      w.b(cd.owner.has_value());
      if (cd.owner) {
        w.varu(*cd.owner);
      }
      w.b(cd.owner_enumeration);
      w.b(cd.poisoned);
    }
    w.vec_size(m.associated_definitions.size());
    for (const auto& ad : m.associated_definitions) {
      write_type(ad.owner);
      write_opt_type(ad.interface);
      w.str(ad.name);
      write_type(ad.type);
      w.span(ad.span);
      write_target_preds(ad.target_conditions);
      write_opt_type(ad.resolved);
      w.b(ad.statement);
      w.b(ad.poisoned);
    }
    w.vec_size(m.explicit_owner_args.size());
    for (const auto& eo : m.explicit_owner_args) {
      w.str(eo.owner);
      w.str(eo.suggestion);
      w.span(eo.span);
      w.vec_size(eo.respell.size());
      for (const auto& r : eo.respell) {
        w.str(r);
      }
    }
    w.vec_size(m.static_asserts.size());
    for (const auto& sa : m.static_asserts) {
      write_opt_expr(sa.expr.get());
      w.span(sa.span);
      write_target_preds(sa.target_conditions);
    }
    w.vec_size(m.condition_inputs.size());
    for (const auto& ci : m.condition_inputs) {
      w.str(ci);
    }
    write_target_preds(m.target_conditions);

    // Node pointer fixups (`embeds` and `condition_blocks`).
    w.vec_size(m.embeds.size());
    for (const auto& em : m.embeds) {
      w.varu(em.start);
      w.b(em.node != nullptr);
      if (em.node) {
        const auto it = w.expr_ids.find(em.node);
        if (it == w.expr_ids.end()) {
          w.fail();
          return;
        }
        w.varu(it->second);
      }
    }
    w.vec_size(m.condition_blocks.size());
    for (const auto& cb : m.condition_blocks) {
      write_target_preds(cb.conditions);
      w.varu(cb.start);
      w.b(cb.block != nullptr);
      if (cb.block) {
        const auto it = w.stmt_ids.find(cb.block);
        if (it == w.stmt_ids.end()) {
          w.fail();
          return;
        }
        w.varu(it->second);
      }
      w.b(cb.match != nullptr);
      if (cb.match) {
        const auto it = w.expr_ids.find(cb.match);
        if (it == w.expr_ids.end()) {
          w.fail();
          return;
        }
        w.varu(it->second);
      }
      w.b(cb.arm != nullptr);
      if (cb.arm) {
        const auto it = w.arm_ids.find(cb.arm);
        if (it == w.arm_ids.end()) {
          w.fail();
          return;
        }
        w.varu(it->second);
      }
    }
  }
};

}  // namespace

std::optional<EncodedModuleAst> encode_module_ast(const Module& module) {
  CodecWriter writer;
  AstEncoder enc{writer};
  enc.write_module(module);
  auto payload = writer.build_payload();
  if (!payload) {
    return std::nullopt;
  }

  std::string prefix;
  prefix.reserve(ast_codec_prefix_bytes);
  prefix.append(ast_codec_magic, sizeof(ast_codec_magic));
  append_u32_le(prefix, ast_codec_version);
  append_u32_le(prefix, 0);  // reserved flags
  append_u32_le(prefix, static_cast<uint32_t>(payload->size()));

  const Digest csum = ast_codec_checksum(prefix, *payload);

  EncodedModuleAst out;
  out.node_count = writer.node_count;
  out.string_count = writer.strings.size();
  out.bytes.reserve(ast_codec_header_bytes + payload->size());
  out.bytes.append(prefix);
  out.bytes.append(reinterpret_cast<const char*>(csum.data()), csum.size());
  out.bytes.append(*payload);
  return out;
}

}  // namespace crux
