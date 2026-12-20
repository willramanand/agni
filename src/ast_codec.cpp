#include "ast_codec.hpp"
#include "cache/snapshot/syntax_traits.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <utility>


namespace crux {
namespace {

constexpr std::string_view kAstCodecChecksumDomain = "agni-ast-codec-blake3-v1\n";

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

uint32_t read_u32_le_raw(const char* p) noexcept {
    return static_cast<uint32_t>(static_cast<unsigned char>(p[0])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8u) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16u) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24u);
}

bool ct_digest_equal(const uint8_t* a, const Digest& b) noexcept {
    uint8_t diff = 0;
    for (size_t i = 0; i < b.size(); ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

using syntax_codec_internal::pack_traits;
using syntax_codec_internal::unpack_traits;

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

    void fail() noexcept {
        failed = true;
    }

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

    void b(bool v) {
        u8(v ? 1u : 0u);
    }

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

    void str(std::string_view s) {
        varu(intern(s));
    }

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
        if (w >= static_cast<Wide>(INT64_MIN) && w <= static_cast<Wide>(INT64_MAX)) {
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

class CodecReader {
  public:
    const uint8_t* ptr = nullptr;
    const uint8_t* end = nullptr;
    size_t source_size = SIZE_MAX;
    bool failed = false;
    size_t depth = 0;
    uint64_t node_count = 0;
    std::vector<std::string> strings;
    std::vector<std::optional<TypeName>> type_names;
    std::vector<Expr*> expr_by_id;
    std::vector<Stmt*> stmt_by_id;
    std::vector<MatchArm*> arm_by_id;

    CodecReader(const char* data, size_t size, size_t src_size) noexcept
        : ptr(reinterpret_cast<const uint8_t*>(data)),
          end(reinterpret_cast<const uint8_t*>(data) + size), source_size(src_size) {}

    [[nodiscard]] size_t remaining() const noexcept {
        return static_cast<size_t>(end - ptr);
    }

    void fail() noexcept {
        failed = true;
    }

    bool count_node() noexcept {
        if (failed || node_count >= ast_codec_max_nodes) {
            failed = true;
            return false;
        }
        ++node_count;
        return true;
    }

    struct DepthGuard {
        CodecReader& r;
        bool ok = false;
        explicit DepthGuard(CodecReader& reader) noexcept : r(reader) {
            if (!r.failed && r.depth < ast_codec_max_depth) {
                ++r.depth;
                ok = true;
            } else {
                r.failed = true;
            }
        }
        ~DepthGuard() {
            if (ok) {
                --r.depth;
            }
        }
    };

    uint8_t u8() noexcept {
        if (failed || remaining() < 1) {
            failed = true;
            return 0;
        }
        return *ptr++;
    }

    bool b() noexcept {
        const uint8_t v = u8();
        if (v > 1) {
            failed = true;
            return false;
        }
        return v == 1;
    }

    uint16_t u16() noexcept {
        if (failed || remaining() < 2) {
            failed = true;
            return 0;
        }
        const uint16_t v = static_cast<uint16_t>(static_cast<uint32_t>(ptr[0]) |
                                                 (static_cast<uint32_t>(ptr[1]) << 8u));
        ptr += 2;
        return v;
    }

    uint32_t u32() noexcept {
        if (failed || remaining() < 4) {
            failed = true;
            return 0;
        }
        const uint32_t v = static_cast<uint32_t>(ptr[0]) | (static_cast<uint32_t>(ptr[1]) << 8u) |
                           (static_cast<uint32_t>(ptr[2]) << 16u) |
                           (static_cast<uint32_t>(ptr[3]) << 24u);
        ptr += 4;
        return v;
    }

    uint64_t u64() noexcept {
        if (failed || remaining() < 8) {
            failed = true;
            return 0;
        }
        uint64_t v = 0;
        for (unsigned i = 0; i < 8; ++i) {
            v |= static_cast<uint64_t>(ptr[i]) << (8u * i);
        }
        ptr += 8;
        return v;
    }

    uint64_t varu() noexcept {
        uint64_t result = 0;
        unsigned shift = 0;
        while (true) {
            if (failed || remaining() < 1 || shift >= 64) {
                failed = true;
                return 0;
            }
            const uint8_t byte = *ptr++;
            if (shift == 63 && byte > 1) {
                failed = true;
                return 0;
            }
            result |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
            if ((byte & 0x80u) == 0) {
                return result;
            }
            shift += 7;
        }
    }

    int64_t vari() noexcept {
        const uint64_t zz = varu();
        return static_cast<int64_t>((zz >> 1u) ^ (~(zz & 1u) + 1u));
    }

    double f64() noexcept {
        const uint64_t bits = u64();
        double v = 0.0;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    }

    size_t count(size_t max_items, size_t min_bytes_per_item = 1) noexcept {
        const uint64_t n = varu();
        if (failed || n > max_items ||
            (min_bytes_per_item > 0 && n > remaining() / min_bytes_per_item)) {
            failed = true;
            return 0;
        }
        return static_cast<size_t>(n);
    }

    bool read_string_table() {
        const size_t n = count(ast_codec_max_strings, 1);
        if (failed) {
            return false;
        }
        strings.resize(n);
        type_names.resize(n);
        for (size_t i = 0; i < n; ++i) {
            const size_t slen = count(ast_codec_max_string_bytes, 1);
            if (failed) {
                return false;
            }
            strings[i].assign(reinterpret_cast<const char*>(ptr), slen);
            ptr += slen;
        }
        return !failed;
    }

    std::string str() {
        const uint64_t idx = varu();
        if (failed || idx >= strings.size()) {
            failed = true;
            return {};
        }
        return strings[static_cast<size_t>(idx)];
    }

    TypeName type_name() {
        const uint64_t idx = varu();
        if (failed || idx >= strings.size()) {
            failed = true;
            return TypeName::void_name();
        }
        auto& slot = type_names[static_cast<size_t>(idx)];
        if (!slot) {
            slot = TypeName(strings[static_cast<size_t>(idx)]);
        }
        return *slot;
    }

    Span span() noexcept {
        Span s;
        const uint64_t st = varu();
        const uint64_t en = varu();
        if (failed || st > en || en > source_size) {
            failed = true;
            return {};
        }
        s.start = static_cast<size_t>(st);
        s.end = static_cast<size_t>(en);
        return s;
    }

    Wide wide() noexcept {
        const uint8_t tag = u8();
        if (failed) {
            return 0;
        }
        if (tag == 0) {
            return static_cast<Wide>(vari());
        }
        if (tag == 1) {
            using UWide = unsigned _BitInt(256);
            UWide uw = 0;
            for (unsigned k = 0; k < 4; ++k) {
                uw |= static_cast<UWide>(u64()) << (k * 64u);
            }
            return static_cast<Wide>(uw);
        }
        failed = true;
        return 0;
    }

    WideConstant wide_const() {
        const uint8_t present = u8();
        if (failed) {
            return {};
        }
        if (present == 0) {
            return {};
        }
        if (present == 1) {
            return WideConstant(wide());
        }
        failed = true;
        return {};
    }
};

// ============================================================================
// Encoder
// ============================================================================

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

// ============================================================================
// Decoder
// ============================================================================

struct AstDecoder {
    CodecReader& r;

    void read_target_pred(TargetPredicate& p) {
        const CodecReader::DepthGuard dg(r);
        if (!dg.ok || !r.count_node()) {
            return;
        }
        const uint8_t kind_raw = r.u8();
        if (r.failed || kind_raw > static_cast<uint8_t>(TargetPredicate::Not)) {
            r.fail();
            return;
        }
        p.kind = static_cast<TargetPredicate::Kind>(kind_raw);
        p.predicate = r.str();
        p.value = r.str();
        p.span = r.span();
        const size_t n = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        p.children.resize(n);
        for (size_t i = 0; i < n; ++i) {
            read_target_pred(p.children[i]);
            if (r.failed) {
                return;
            }
        }
    }

    void read_target_preds(std::vector<TargetPredicate>& out) {
        const size_t n = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        out.resize(n);
        for (size_t i = 0; i < n; ++i) {
            read_target_pred(out[i]);
            if (r.failed) {
                return;
            }
        }
    }

    void read_builtin_ann(BuiltinAnnotation& a) {
        a.space = r.str();
        a.name = r.str();
        if (r.b()) {
            a.number = r.varu();
        } else {
            a.number.reset();
        }
        if (r.b()) {
            a.text = r.str();
        } else {
            a.text.reset();
        }
        a.span = r.span();
        const size_t mn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        a.more_texts.resize(mn);
        for (size_t i = 0; i < mn; ++i) {
            a.more_texts[i] = r.str();
        }
        if (r.b()) {
            a.constant = r.str();
        } else {
            a.constant.reset();
        }
        a.constant_span = r.span();
    }

    void read_builtin_anns(std::vector<BuiltinAnnotation>& out) {
        const size_t n = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        out.resize(n);
        for (size_t i = 0; i < n; ++i) {
            read_builtin_ann(out[i]);
            if (r.failed) {
                return;
            }
        }
    }

    std::shared_ptr<Expr> read_shared_expr() {
        const AstArenaPauseGuard pause;
        auto e = std::make_shared<Expr>();
        read_expr(*e);
        if (r.failed) {
            return nullptr;
        }
        return e;
    }

    void read_user_ann(UserAnnotation& u) {
        u.path = r.str();
        const size_t sn = r.count(ast_codec_max_vec_items, 2);
        if (r.failed) {
            return;
        }
        u.segment_spans.resize(sn);
        for (size_t i = 0; i < sn; ++i) {
            u.segment_spans[i] = r.span();
        }
        u.path_span = r.span();
        u.span = r.span();
        if (r.b()) {
            u.init = read_shared_expr();
        } else {
            u.init.reset();
        }
        u.resolved_struct = r.str();
        u.canonical_value = r.str();
        u.display_value = r.str();
        if (r.b()) {
            u.evaluated = read_shared_expr();
        } else {
            u.evaluated.reset();
        }
    }

    void read_user_anns(std::vector<UserAnnotation>& out) {
        const size_t n = r.count(ast_codec_max_vec_items, 8);
        if (r.failed) {
            return;
        }
        out.resize(n);
        for (size_t i = 0; i < n; ++i) {
            read_user_ann(out[i]);
            if (r.failed) {
                return;
            }
        }
    }

    std::shared_ptr<const TypeArguments> read_type_args() {
        const size_t n = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return nullptr;
        }
        auto out = std::make_shared<TypeArguments>(n);
        for (size_t i = 0; i < n; ++i) {
            auto& a = (*out)[i];
            read_type(a.type);
            if (r.b()) {
                a.value = read_shared_expr();
            }
            a.span = r.span();
            a.resolved = r.b();
            if (r.failed) {
                return nullptr;
            }
        }
        return out;
    }

    void read_type(Type& t) {
        const CodecReader::DepthGuard dg(r);
        if (!dg.ok || !r.count_node()) {
            return;
        }
        const uint16_t flags = r.u16();
        if (r.failed) {
            return;
        }
        const uint8_t form_raw = static_cast<uint8_t>(flags & 0x0Fu);
        if (form_raw > static_cast<uint8_t>(Type::Tuple)) {
            r.fail();
            return;
        }
        t.form = static_cast<Type::Form>(form_raw);
        t.self_spelled = (flags & (1u << 4)) != 0;
        t.name = r.type_name();
        if (flags & (1u << 14)) {
            t.parameter_scope = r.str();
        }
        t.length = (flags & (1u << 5)) != 0 ? r.varu() : 0;
        if (flags & (1u << 6)) {
            t.length_text = r.str();
        }
        if (flags & (1u << 7)) {
            t.spelling = r.str();
        }
        if (flags & (1u << 8)) {
            t.length_expr = read_shared_expr();
        }
        if (flags & (1u << 9)) {
            auto el = std::make_shared<Type>();
            read_type(*el);
            t.element = std::move(el);
        }
        if (flags & (1u << 10)) {
            auto er = std::make_shared<Type>();
            read_type(*er);
            t.error = std::move(er);
        }
        if (flags & (1u << 11)) {
            const uint64_t packed = r.varu();
            if (r.failed || (packed >> 20u) > static_cast<uint64_t>(LiteralRole::WText)) {
                r.fail();
                return;
            }
            t.traits = std::make_shared<TypeTraits>(unpack_traits(static_cast<uint32_t>(packed)));
        }
        if (flags & (1u << 12)) {
            t.args = read_type_args();
        }
        if (flags & (1u << 13)) {
            const size_t pn = r.count(ast_codec_max_vec_items, 3);
            if (r.failed) {
                return;
            }
            auto ps = std::make_shared<std::vector<Type>>(pn);
            for (size_t i = 0; i < pn; ++i) {
                read_type((*ps)[i]);
                if (r.failed) {
                    return;
                }
            }
            t.params = std::move(ps);
        }
    }

    void read_opt_type(OptionalType& ot) {
        if (r.b()) {
            Type t;
            read_type(t);
            ot = std::move(t);
        } else {
            ot.reset();
        }
    }

    void read_generic_param(GenericParam& g) {
        const CodecReader::DepthGuard dg(r);
        if (!dg.ok || !r.count_node()) {
            return;
        }
        g.name = r.str();
        g.span = r.span();
        const size_t bn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        g.bounds.resize(bn);
        for (size_t i = 0; i < bn; ++i) {
            g.bounds[i] = r.str();
        }
        read_opt_type(g.const_type);
        const uint32_t flags = r.u32();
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
        read_opt_type(g.default_type);
        read_type(g.type);
        const size_t ban = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        g.bound_args.resize(ban);
        for (size_t i = 0; i < ban; ++i) {
            if (r.b()) {
                g.bound_args[i] = read_type_args();
            }
        }
        const size_t ian = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        g.interface_args.resize(ian);
        for (size_t i = 0; i < ian; ++i) {
            const size_t tn = r.count(ast_codec_max_vec_items, 3);
            if (r.failed) {
                return;
            }
            g.interface_args[i].resize(tn);
            for (size_t j = 0; j < tn; ++j) {
                read_type(g.interface_args[i][j]);
            }
        }
        read_opt_type(g.fn_bound);
        read_opt_type(g.fn_signature);
        const size_t pn = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        g.projections.resize(pn);
        for (size_t i = 0; i < pn; ++i) {
            read_generic_param(g.projections[i]);
            if (r.failed) {
                return;
            }
        }
    }

    void read_generic_params(std::vector<GenericParam>& out) {
        const size_t n = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        out.resize(n);
        for (size_t i = 0; i < n; ++i) {
            read_generic_param(out[i]);
            if (r.failed) {
                return;
            }
        }
    }

    AstPtr<Expr> read_opt_expr() {
        if (!r.b() || r.failed) {
            return nullptr;
        }
        auto e = make_expr<Expr>();
        read_expr(*e);
        return e;
    }

    AstPtr<Stmt> read_opt_stmt() {
        if (!r.b() || r.failed) {
            return nullptr;
        }
        auto s = make_stmt<Stmt>();
        read_stmt(*s);
        return s;
    }

    void read_match_pattern(MatchPattern& p) {
        const CodecReader::DepthGuard dg(r);
        if (!dg.ok || !r.count_node()) {
            return;
        }
        const uint8_t kind_raw = r.u8();
        if (r.failed || kind_raw > static_cast<uint8_t>(MatchPattern::Kind::Variant)) {
            r.fail();
            return;
        }
        p.kind = static_cast<MatchPattern::Kind>(kind_raw);
        p.span = r.span();
        p.name = r.str();
        read_opt_type(p.struct_type);
        const size_t en = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        p.entries.resize(en);
        for (size_t i = 0; i < en; ++i) {
            p.entries[i].key = r.str();
            p.entries[i].span = r.span();
            if (r.b()) {
                p.entries[i].sub = std::make_shared<MatchPattern>();
                read_match_pattern(*p.entries[i].sub);
            }
        }
        const size_t vn = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        p.values.resize(vn);
        for (size_t i = 0; i < vn; ++i) {
            p.values[i].low = read_opt_expr();
            p.values[i].high = read_opt_expr();
            p.values[i].span = r.span();
            p.values[i].exclusive = r.b();
        }
        p.bool_val = r.b();
        p.arity = static_cast<size_t>(r.varu());
        p.rest = r.b();
    }

    void read_match_arm(MatchArm& arm) {
        const CodecReader::DepthGuard dg(r);
        if (!dg.ok || !r.count_node()) {
            return;
        }
        r.arm_by_id.push_back(&arm);
        arm.span = r.span();
        arm.variant = r.str();
        const size_t fn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        arm.fields.resize(fn);
        for (size_t i = 0; i < fn; ++i) {
            arm.fields[i] = r.str();
        }
        const size_t bn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        arm.bindings.resize(bn);
        for (size_t i = 0; i < bn; ++i) {
            arm.bindings[i] = r.str();
        }
        const size_t fin = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        arm.field_indices.resize(fin);
        for (size_t i = 0; i < fin; ++i) {
            arm.field_indices[i] = static_cast<size_t>(r.varu());
        }
        const size_t sn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        arm.symbols.resize(sn);
        for (size_t i = 0; i < sn; ++i) {
            arm.symbols[i] = static_cast<int>(r.vari());
        }
        const size_t tn = r.count(ast_codec_max_vec_items, 3);
        if (r.failed) {
            return;
        }
        arm.types.resize(tn);
        for (size_t i = 0; i < tn; ++i) {
            read_type(arm.types[i]);
        }
        arm.variant_index = static_cast<size_t>(r.varu());
        const uint8_t flags = r.u8();
        arm.wildcard = (flags & (1u << 0)) != 0;
        arm.terminates = (flags & (1u << 1)) != 0;
        arm.positional = (flags & (1u << 2)) != 0;
        arm.is_struct_pattern = (flags & (1u << 3)) != 0;
        const size_t vn = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        arm.values.resize(vn);
        for (size_t i = 0; i < vn; ++i) {
            arm.values[i].low = read_opt_expr();
            arm.values[i].high = read_opt_expr();
            arm.values[i].span = r.span();
            arm.values[i].exclusive = r.b();
        }
        if (r.b()) {
            arm.pattern = std::make_shared<MatchPattern>();
            read_match_pattern(*arm.pattern);
        }
        const size_t ppn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        arm.payload_patterns.resize(ppn);
        for (size_t i = 0; i < ppn; ++i) {
            if (r.b()) {
                arm.payload_patterns[i] = std::make_shared<MatchPattern>();
                read_match_pattern(*arm.payload_patterns[i]);
            }
        }
        arm.or_group = static_cast<uint32_t>(r.varu());
        const size_t altn = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        arm.alternatives.resize(altn);
        for (size_t i = 0; i < altn; ++i) {
            auto& alt = arm.alternatives[i];
            alt.span = r.span();
            alt.variant = r.str();
            const size_t afn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            alt.fields.resize(afn);
            for (size_t j = 0; j < afn; ++j) {
                alt.fields[j] = r.str();
            }
            const size_t abn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            alt.bindings.resize(abn);
            for (size_t j = 0; j < abn; ++j) {
                alt.bindings[j] = r.str();
            }
            const size_t apn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            alt.payload_patterns.resize(apn);
            for (size_t j = 0; j < apn; ++j) {
                if (r.b()) {
                    alt.payload_patterns[j] = std::make_shared<MatchPattern>();
                    read_match_pattern(*alt.payload_patterns[j]);
                }
            }
            alt.positional = r.b();
            if (r.failed) {
                return;
            }
        }
        arm.guard = read_opt_expr();
        arm.expr = read_opt_expr();
        arm.body = read_opt_stmt();
        read_target_preds(arm.target_conditions);
    }

    void read_expr(Expr& e) {
        const CodecReader::DepthGuard dg(r);
        if (!dg.ok || !r.count_node()) {
            return;
        }
        r.expr_by_id.push_back(&e);
        const uint8_t kind_raw = r.u8();
        const uint8_t lit_raw = r.u8();
        if (r.failed || kind_raw > static_cast<uint8_t>(Expr::PointerMethod) ||
            lit_raw > static_cast<uint8_t>(Expr::Literal::DirEntries)) {
            r.fail();
            return;
        }
        e.kind = static_cast<Expr::Kind>(kind_raw);
        e.literal = static_cast<Expr::Literal>(lit_raw);
        e.span = r.span();
        e.text = r.str();
        const uint32_t flags = r.u32();
        auto get_bit = [&](unsigned bit) noexcept { return (flags & (uint32_t{1} << bit)) != 0; };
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

        const uint16_t ext = r.u16();
        read_type(e.type);

        if (ext & (1u << 0)) {
            const size_t an = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            e.args.reserve(an);
            for (size_t i = 0; i < an; ++i) {
                e.args.push_back(read_opt_expr());
                if (r.failed) {
                    return;
                }
            }
        }
        if (ext & (1u << 1)) {
            const size_t mn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            e.arms.reserve(mn);
            for (size_t i = 0; i < mn; ++i) {
                if (r.b()) {
                    auto arm = make_match_arm<MatchArm>();
                    read_match_arm(*arm);
                    e.arms.push_back(std::move(arm));
                } else {
                    e.arms.push_back(nullptr);
                }
                if (r.failed) {
                    return;
                }
            }
        }
        if (ext & (1u << 2)) {
            e.count = read_shared_expr();
        }
        if (ext & (1u << 3)) {
            Type ct;
            read_type(ct);
            e.cast_type = std::move(ct);
        }
        if (ext & (1u << 4)) {
            e.constant = r.wide_const();
        }
        if (ext & (1u << 5)) {
            e.floating_constant = r.f64();
        }
        if (ext & (1u << 6)) {
            e.symbol = static_cast<int>(r.vari());
            e.dyn_slot = static_cast<int>(r.vari());
            e.wrap = static_cast<int>(r.vari());
        }
        if (ext & (1u << 7)) {
            e.link_name = r.str();
        }
        if (ext & (1u << 8)) {
            e.type_args = read_type_args();
        }
        if (ext & (1u << 9)) {
            const size_t ban = r.count(ast_codec_max_vec_items, 3);
            if (r.failed) {
                return;
            }
            auto ba = std::make_shared<std::vector<Type>>(ban);
            for (size_t i = 0; i < ban; ++i) {
                read_type((*ba)[i]);
                if (r.failed) {
                    return;
                }
            }
            e.bound_arguments = std::move(ba);
        }
        if (ext & (1u << 10)) {
            if (r.b()) {
                e.borrow_source = static_cast<size_t>(r.varu());
            }
            const size_t bfn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            e.borrow_field.resize(bfn);
            for (size_t i = 0; i < bfn; ++i) {
                e.borrow_field[i] = static_cast<size_t>(r.varu());
            }
            if (r.b()) {
                const size_t bsmn = r.count(ast_codec_max_vec_items, 1);
                if (r.failed) {
                    return;
                }
                auto bsm = std::make_shared<std::vector<size_t>>(bsmn);
                for (size_t i = 0; i < bsmn; ++i) {
                    (*bsm)[i] = static_cast<size_t>(r.varu());
                }
                e.borrow_sources_more = std::move(bsm);
            }
        }
        if (ext & (1u << 11)) {
            e.packed_align = r.varu();
            e.bit_width = r.varu();
            e.tree_depth = static_cast<size_t>(r.varu());
            e.module_segments = static_cast<size_t>(r.varu());
        }
        if (ext & (1u << 12)) {
            const size_t fnn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            e.field_names.resize(fnn);
            for (size_t i = 0; i < fnn; ++i) {
                e.field_names[i] = r.str();
            }
            const size_t fin = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            e.field_indices.resize(fin);
            for (size_t i = 0; i < fin; ++i) {
                e.field_indices[i] = static_cast<size_t>(r.varu());
            }
        }
    }

    void read_stmt(Stmt& s) {
        const CodecReader::DepthGuard dg(r);
        if (!dg.ok || !r.count_node()) {
            return;
        }
        r.stmt_by_id.push_back(&s);
        const uint8_t kind_raw = r.u8();
        if (r.failed || kind_raw > static_cast<uint8_t>(Stmt::ConstFor)) {
            r.fail();
            return;
        }
        s.kind = static_cast<Stmt::Kind>(kind_raw);
        const uint16_t flags = r.u16();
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
        s.span = r.span();
        s.symbol = static_cast<int>(r.vari());
        s.loop_depth = static_cast<int>(r.vari());
        s.name = r.str();
        if (flags & (1u << 13)) {
            s.op = r.str();
            s.label = r.str();
        }
        if (flags & (1u << 10)) {
            auto d = std::make_shared<Stmt::Destructure>();
            read_type(d->type);
            const size_t fn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            d->fields.resize(fn);
            for (size_t i = 0; i < fn; ++i) {
                d->fields[i] = r.str();
            }
            const size_t nn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            d->names.resize(nn);
            for (size_t i = 0; i < nn; ++i) {
                d->names[i] = r.str();
            }
            const size_t sn = r.count(ast_codec_max_vec_items, 2);
            if (r.failed) {
                return;
            }
            d->spans.resize(sn);
            for (size_t i = 0; i < sn; ++i) {
                d->spans[i] = r.span();
            }
            const size_t in = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            d->indices.resize(in);
            for (size_t i = 0; i < in; ++i) {
                d->indices[i] = static_cast<size_t>(r.varu());
            }
            d->arity = static_cast<size_t>(r.varu());
            d->rest = r.b();
            d->tuple = r.b();
            d->allow_ref = r.b();
            s.destructure = std::move(d);
        }
        if (flags & (1u << 11)) {
            auto cf = std::make_shared<Stmt::ConstForInfo>();
            const uint8_t cf_kind = r.u8();
            if (r.failed || cf_kind > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig)) {
                r.fail();
                return;
            }
            cf->kind = static_cast<Stmt::ConstForInfo::Kind>(cf_kind);
            cf->var_name = r.str();
            cf->var_span = r.span();
            cf->param_name = r.str();
            read_generic_params(cf->bounds);
            const size_t ptn = r.count(ast_codec_max_vec_items, 3);
            if (r.failed) {
                return;
            }
            cf->prefix_types.resize(ptn);
            for (size_t i = 0; i < ptn; ++i) {
                read_type(cf->prefix_types[i]);
            }
            read_type(cf->target_type);
            read_type(cf->field_type);
            cf->parent_variant_symbol = static_cast<int>(r.vari());
            s.const_for = std::move(cf);
        }
        if (flags & (1u << 12)) {
            Type ann;
            read_type(ann);
            s.annotation = std::move(ann);
        }
        read_type(s.type);
        s.expr = read_opt_expr();
        s.condition = read_opt_expr();
        s.place = read_opt_expr();
        const size_t stn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        s.statements.reserve(stn);
        for (size_t i = 0; i < stn; ++i) {
            s.statements.push_back(read_opt_stmt());
            if (r.failed) {
                return;
            }
        }
        s.body = read_opt_stmt();
        s.otherwise = read_opt_stmt();
        s.init = read_opt_stmt();
        s.increment = read_opt_stmt();
    }

    void read_receiver_view(ReceiverView& rv) {
        rv.active = r.b();
        const size_t n = r.count(ast_codec_max_vec_items, 3);
        if (r.failed) {
            return;
        }
        rv.entries.resize(n);
        for (size_t i = 0; i < n; ++i) {
            auto& e = rv.entries[i];
            const size_t fnn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            e.field_names.resize(fnn);
            for (size_t j = 0; j < fnn; ++j) {
                e.field_names[j] = r.str();
            }
            const size_t fin = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            e.field_indices.resize(fin);
            for (size_t j = 0; j < fin; ++j) {
                e.field_indices[j] = static_cast<size_t>(r.varu());
            }
            e.exclusive = r.b();
            e.span = r.span();
        }
    }

    void read_function(Function& f) {
        f.name = r.str();
        f.link_name = r.str();
        read_builtin_anns(f.annotations);
        read_user_anns(f.user_annotations);
        f.inline_hint = r.str();
        f.destructor_target = r.str();
        f.borrow_from = r.str();
        const size_t bffn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.borrow_from_fields.resize(bffn);
        for (size_t i = 0; i < bffn; ++i) {
            f.borrow_from_fields[i] = r.str();
        }
        const size_t bfn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.borrow_field.resize(bfn);
        for (size_t i = 0; i < bfn; ++i) {
            f.borrow_field[i] = static_cast<size_t>(r.varu());
        }
        const uint8_t abi_raw = r.u8();
        if (r.failed || abi_raw > static_cast<uint8_t>(Abi::VectorCall)) {
            r.fail();
            return;
        }
        f.abi = static_cast<Abi>(abi_raw);
        f.dyn_slot = static_cast<int>(r.vari());
        if (r.b()) {
            f.borrow_source = static_cast<size_t>(r.varu());
        }
        const size_t bfmn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.borrow_from_more.resize(bfmn);
        for (size_t i = 0; i < bfmn; ++i) {
            f.borrow_from_more[i] = r.str();
        }
        if (r.b()) {
            const size_t bsmn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            auto bsm = std::make_shared<std::vector<size_t>>(bsmn);
            for (size_t i = 0; i < bsmn; ++i) {
                (*bsm)[i] = static_cast<size_t>(r.varu());
            }
            f.borrow_sources_more = std::move(bsm);
        }
        f.receiver_view_span = r.span();
        const size_t rven = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.receiver_view_entries.resize(rven);
        for (size_t i = 0; i < rven; ++i) {
            f.receiver_view_entries[i] = r.str();
        }
        read_receiver_view(f.exported_receiver_view);
        read_receiver_view(f.inferred_receiver_view);
        f.span = r.span();

        const uint64_t flags = r.varu();
        auto get_bit = [&](unsigned bit) noexcept { return (flags & (uint64_t{1} << bit)) != 0; };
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

        const uint8_t cabi_raw = r.u8();
        if (r.failed || cabi_raw > static_cast<uint8_t>(Function::CAbi::Local)) {
            r.fail();
            return;
        }
        f.c_abi = static_cast<Function::CAbi>(cabi_raw);
        f.reflect_slot = r.u8();
        f.builtin_slot = r.u8();
        if (r.failed || f.reflect_slot > reflect_items.size() ||
            f.builtin_slot > builtin_roles.size()) {
            r.fail();
            return;
        }

        const size_t tfn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.target_features.resize(tfn);
        for (size_t i = 0; i < tfn; ++i) {
            f.target_features[i] = r.str();
        }
        const size_t itfn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.inherited_target_features.resize(itfn);
        for (size_t i = 0; i < itfn; ++i) {
            f.inherited_target_features[i] = r.str();
        }
        read_generic_params(f.generics);
        read_generic_params(f.owner_bounds);
        f.owner_bounds_span = r.span();
        f.owner_generics = static_cast<size_t>(r.varu());
        read_opt_type(f.method_type);
        if (r.b()) {
            f.conformance_statement = static_cast<size_t>(r.varu());
        }
        const size_t ain = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.also_implements.resize(ain);
        for (size_t i = 0; i < ain; ++i) {
            f.also_implements[i] = static_cast<size_t>(r.varu());
        }
        read_opt_type(f.receiver_path);
        read_opt_type(f.conformance_qualifier);
        if (r.b()) {
            const size_t ban = r.count(ast_codec_max_vec_items, 3);
            if (r.failed) {
                return;
            }
            auto ba = std::make_shared<std::vector<Type>>(ban);
            for (size_t i = 0; i < ban; ++i) {
                read_type((*ba)[i]);
                if (r.failed) {
                    return;
                }
            }
            f.bound_arguments = std::move(ba);
        }
        read_type(f.result);
        const size_t pn = r.count(ast_codec_max_vec_items, 6);
        if (r.failed) {
            return;
        }
        f.parameters.resize(pn);
        for (size_t i = 0; i < pn; ++i) {
            auto& p = f.parameters[i];
            p.name = r.str();
            read_type(p.type);
            p.span = r.span();
            p.mutable_binding = r.b();
            p.symbol = static_cast<int>(r.vari());
            p.raw_address = r.b();
            p.params = r.b();
            p.pinning = r.b();
            if (r.failed) {
                return;
            }
        }
        const size_t rpn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.replaces_parameters.resize(rpn);
        for (size_t i = 0; i < rpn; ++i) {
            f.replaces_parameters[i] = r.b();
        }
        const size_t rsn = r.count(ast_codec_max_vec_items, 2);
        if (r.failed) {
            return;
        }
        f.replacement_spans.resize(rsn);
        for (size_t i = 0; i < rsn; ++i) {
            f.replacement_spans[i] = r.span();
        }
        const size_t rcn = r.count(ast_codec_max_vec_items, 5);
        if (r.failed) {
            return;
        }
        f.replacement_calls.resize(rcn);
        for (size_t i = 0; i < rcn; ++i) {
            f.replacement_calls[i].callee = r.str();
            f.replacement_calls[i].callee_parameter = static_cast<size_t>(r.varu());
            f.replacement_calls[i].parameter = static_cast<size_t>(r.varu());
            f.replacement_calls[i].span = r.span();
        }
        f.body = read_opt_stmt();
        f.lazy_body = r.span();
        read_target_preds(f.target_conditions);
        const size_t con = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.closure_outer.resize(con);
        for (size_t i = 0; i < con; ++i) {
            f.closure_outer[i] = r.str();
        }
        const size_t cmn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.closure_moves.resize(cmn);
        for (size_t i = 0; i < cmn; ++i) {
            f.closure_moves[i] = r.str();
        }
        const size_t ccn = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        f.closure_captures.resize(ccn);
        for (size_t i = 0; i < ccn; ++i) {
            auto& c = f.closure_captures[i];
            c.name = r.str();
            const uint8_t cbits = r.u8();
            c.assigned = (cbits & (1u << 0)) != 0;
            c.receiver = (cbits & (1u << 1)) != 0;
            c.called = (cbits & (1u << 2)) != 0;
            c.by_copy = (cbits & (1u << 3)) != 0;
            c.written_through = (cbits & (1u << 4)) != 0;
            c.moved = (cbits & (1u << 5)) != 0;
            c.consumed = (cbits & (1u << 6)) != 0;
            c.reborrow = r.u8();
            const size_t mn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            c.methods.resize(mn);
            for (size_t j = 0; j < mn; ++j) {
                c.methods[j] = r.str();
            }
            const size_t psn = r.count(ast_codec_max_vec_items, 2);
            if (r.failed) {
                return;
            }
            c.passed.resize(psn);
            for (size_t j = 0; j < psn; ++j) {
                c.passed[j].first = r.str();
                c.passed[j].second = static_cast<size_t>(r.varu());
            }
        }
        const size_t pmn = r.count(ast_codec_max_vec_items, 2);
        if (r.failed) {
            return;
        }
        f.partial_moves.resize(pmn);
        for (size_t i = 0; i < pmn; ++i) {
            f.partial_moves[i].first = static_cast<int>(r.vari());
            const size_t idxn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            f.partial_moves[i].second.resize(idxn);
            for (size_t j = 0; j < idxn; ++j) {
                f.partial_moves[i].second[j] = static_cast<size_t>(r.varu());
            }
        }
        f.doc = r.span();
        f.test_name = r.str();
        f.test_panics = r.str();
        const size_t ttn = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        f.test_tags.resize(ttn);
        for (size_t i = 0; i < ttn; ++i) {
            f.test_tags[i] = r.str();
        }
    }

    void read_field(Field& f) {
        f.name = r.str();
        read_type(f.type);
        f.span = r.span();
        f.public_symbol = r.b();
        f.package_only = r.b();
        f.doc = r.span();
        read_builtin_anns(f.annotations);
        read_user_anns(f.user_annotations);
        f.has_default = r.b();
    }

    void read_assoc_type(AssociatedType& at) {
        at.name = r.str();
        read_opt_type(at.type);
        at.span = r.span();
        read_opt_type(at.resolved);
        at.ref = r.b();
        at.doc = r.span();
        if (r.b()) {
            const uint64_t h = r.varu();
            if (r.failed || h > r.source_size) {
                r.fail();
                return;
            }
            at.head = static_cast<size_t>(h);
        } else {
            at.head = std::string::npos;
        }
        read_generic_params(at.bound);
        at.bound_resolved = r.b();
    }

    void read_module(Module& m) {
        m.name = r.str();
        m.declared_std_root = r.span();
        m.doc = r.span();
        m.inactive = r.b();

        const size_t fnn = r.count(ast_codec_max_vec_items, 16);
        if (r.failed) {
            return;
        }
        m.functions.resize(fnn);
        for (size_t i = 0; i < fnn; ++i) {
            read_function(m.functions[i]);
            if (r.failed) {
                return;
            }
        }
        const size_t cn = r.count(ast_codec_max_vec_items, 8);
        if (r.failed) {
            return;
        }
        m.constants.resize(cn);
        for (size_t i = 0; i < cn; ++i) {
            auto& c = m.constants[i];
            c.name = r.str();
            c.link_name = r.str();
            read_type(c.type);
            c.expr = read_opt_expr();
            c.span = r.span();
            c.public_symbol = r.b();
            c.symbol = static_cast<int>(r.vari());
            read_target_preds(c.target_conditions);
            c.poisoned = r.b();
            c.placeholder = r.b();
            c.late = r.b();
            c.doc = r.span();
            if (r.failed) {
                return;
            }
        }
        const size_t an = r.count(ast_codec_max_vec_items, 8);
        if (r.failed) {
            return;
        }
        m.aliases.resize(an);
        for (size_t i = 0; i < an; ++i) {
            auto& a = m.aliases[i];
            a.name = r.str();
            read_type(a.target);
            a.span = r.span();
            a.public_symbol = r.b();
            read_target_preds(a.target_conditions);
            read_generic_params(a.generics);
            read_opt_type(a.resolved);
            a.active = r.b();
            a.level = static_cast<size_t>(r.varu());
            a.depth = static_cast<size_t>(r.varu());
            a.result_positions = static_cast<size_t>(r.varu());
            a.poisoned = r.b();
            a.placeholder = r.b();
            a.doc = r.span();
            if (r.failed) {
                return;
            }
        }
        const size_t imn = r.count(ast_codec_max_vec_items, 6);
        if (r.failed) {
            return;
        }
        m.imports.resize(imn);
        for (size_t i = 0; i < imn; ++i) {
            auto& im = m.imports[i];
            im.path = r.str();
            im.alias = r.str();
            im.span = r.span();
            read_target_preds(im.target_conditions);
            im.public_symbol = r.b();
            im.c_header = r.str();
            if (r.failed) {
                return;
            }
        }
        const size_t sn = r.count(ast_codec_max_vec_items, 16);
        if (r.failed) {
            return;
        }
        m.structures.resize(sn);
        for (size_t i = 0; i < sn; ++i) {
            auto& st = m.structures[i];
            st.span = r.span();
            st.doc = r.span();
            const size_t fldn = r.count(ast_codec_max_vec_items, 8);
            if (r.failed) {
                return;
            }
            st.fields.resize(fldn);
            for (size_t j = 0; j < fldn; ++j) {
                read_field(st.fields[j]);
                if (r.failed) {
                    return;
                }
            }
            read_generic_params(st.generics);
            const size_t wfn = r.count(ast_codec_max_vec_items, 3);
            if (r.failed) {
                return;
            }
            st.written_fields.resize(wfn);
            for (size_t j = 0; j < wfn; ++j) {
                read_type(st.written_fields[j]);
            }
            const size_t ian = r.count(ast_codec_max_vec_items, 3);
            if (r.failed) {
                return;
            }
            st.instance_args.resize(ian);
            for (size_t j = 0; j < ian; ++j) {
                read_type(st.instance_args[j]);
            }
            read_target_preds(st.target_conditions);
            read_builtin_anns(st.annotations);
            read_user_anns(st.user_annotations);
            st.meta_annotation_targets = r.u8();
            const size_t cmn = r.count(ast_codec_max_vec_items, 4);
            if (r.failed) {
                return;
            }
            st.c_enum_members.resize(cmn);
            for (size_t j = 0; j < cmn; ++j) {
                st.c_enum_members[j].name = r.str();
                st.c_enum_members[j].value = r.str();
                st.c_enum_members[j].span = r.span();
            }
            const size_t lcn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            st.linear_consumers.resize(lcn);
            for (size_t j = 0; j < lcn; ++j) {
                st.linear_consumers[j] = r.str();
            }
            st.name = r.str();
            st.module_name = r.str();
            read_type(st.type);
            const uint32_t sflags = r.u32();
            auto sbit = [&](unsigned bit) noexcept { return (sflags & (uint32_t{1} << bit)) != 0; };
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
            const size_t shn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            st.share_needs.resize(shn);
            for (size_t j = 0; j < shn; ++j) {
                st.share_needs[j] = r.u8();
            }
            const size_t trn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            st.transfer_needs.resize(trn);
            for (size_t j = 0; j < trn; ++j) {
                st.transfer_needs[j] = r.u8();
            }
            const size_t rsn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            st.reload_safe_needs.resize(rsn);
            for (size_t j = 0; j < rsn; ++j) {
                st.reload_safe_needs[j] = r.u8();
            }
            if (r.failed) {
                return;
            }
        }
        const size_t enn = r.count(ast_codec_max_vec_items, 16);
        if (r.failed) {
            return;
        }
        m.enumerations.resize(enn);
        for (size_t i = 0; i < enn; ++i) {
            auto& en = m.enumerations[i];
            en.name = r.str();
            en.module_name = r.str();
            read_type(en.type);
            en.span = r.span();
            en.public_symbol = r.b();
            read_opt_type(en.repr_type);
            en.repr_span = r.span();
            const size_t vn = r.count(ast_codec_max_vec_items, 8);
            if (r.failed) {
                return;
            }
            en.variants.resize(vn);
            for (size_t j = 0; j < vn; ++j) {
                auto& v = en.variants[j];
                v.name = r.str();
                v.span = r.span();
                const size_t fldn = r.count(ast_codec_max_vec_items, 8);
                if (r.failed) {
                    return;
                }
                v.fields.resize(fldn);
                for (size_t k = 0; k < fldn; ++k) {
                    read_field(v.fields[k]);
                    if (r.failed) {
                        return;
                    }
                }
                v.doc = r.span();
                v.wraps = r.b();
                read_target_preds(v.target_conditions);
                v.inactive = r.b();
                read_user_anns(v.user_annotations);
                if (r.b()) {
                    v.discriminant = read_shared_expr();
                }
                v.has_discriminant = r.b();
                v.discriminant_value = r.wide();
                if (r.failed) {
                    return;
                }
            }
            read_builtin_anns(en.annotations);
            read_user_anns(en.user_annotations);
            read_generic_params(en.generics);
            const size_t wfn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            en.written_fields.resize(wfn);
            for (size_t j = 0; j < wfn; ++j) {
                const size_t tn = r.count(ast_codec_max_vec_items, 3);
                if (r.failed) {
                    return;
                }
                en.written_fields[j].resize(tn);
                for (size_t k = 0; k < tn; ++k) {
                    read_type(en.written_fields[j][k]);
                }
            }
            read_target_preds(en.target_conditions);
            const uint16_t eflags = r.u16();
            en.ref_enum = (eflags & (1u << 0)) != 0;
            en.linear = (eflags & (1u << 1)) != 0;
            en.poisoned = (eflags & (1u << 2)) != 0;
            en.placeholder = (eflags & (1u << 3)) != 0;
            en.unsafe_share = (eflags & (1u << 4)) != 0;
            en.unsafe_transfer = (eflags & (1u << 5)) != 0;
            en.unsafe_reload_safe = (eflags & (1u << 6)) != 0;
            en.doc = r.span();
            const size_t shn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            en.share_needs.resize(shn);
            for (size_t j = 0; j < shn; ++j) {
                en.share_needs[j] = r.u8();
            }
            const size_t trn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            en.transfer_needs.resize(trn);
            for (size_t j = 0; j < trn; ++j) {
                en.transfer_needs[j] = r.u8();
            }
            const size_t rsn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            en.reload_safe_needs.resize(rsn);
            for (size_t j = 0; j < rsn; ++j) {
                en.reload_safe_needs[j] = r.u8();
            }
            if (r.failed) {
                return;
            }
        }
        const size_t gn = r.count(ast_codec_max_vec_items, 12);
        if (r.failed) {
            return;
        }
        m.globals.resize(gn);
        for (size_t i = 0; i < gn; ++i) {
            auto& g = m.globals[i];
            g.name = r.str();
            g.span = r.span();
            read_opt_type(g.annotation);
            g.initializer = read_opt_expr();
            read_type(g.type);
            g.link_name = r.str();
            read_target_preds(g.target_conditions);
            read_builtin_anns(g.annotations);
            read_user_anns(g.user_annotations);
            g.meta_annotation_targets = r.u8();
            g.doc = r.span();
            const uint8_t gflags = r.u8();
            g.mutable_binding = (gflags & (1u << 0)) != 0;
            g.public_symbol = (gflags & (1u << 1)) != 0;
            g.c_extern = (gflags & (1u << 2)) != 0;
            g.dllimport = (gflags & (1u << 3)) != 0;
            g.poisoned = (gflags & (1u << 4)) != 0;
            g.is_static = (gflags & (1u << 5)) != 0;
            g.writable = (gflags & (1u << 6)) != 0;
            g.per_thread = (gflags & (1u << 7)) != 0;
            if (r.failed) {
                return;
            }
        }
        const size_t ifn = r.count(ast_codec_max_vec_items, 12);
        if (r.failed) {
            return;
        }
        m.interfaces.resize(ifn);
        for (size_t i = 0; i < ifn; ++i) {
            auto& iface = m.interfaces[i];
            iface.name = r.str();
            iface.module_name = r.str();
            iface.span = r.span();
            iface.public_symbol = r.b();
            read_generic_params(iface.generics);
            const size_t rqn = r.count(ast_codec_max_vec_items, 16);
            if (r.failed) {
                return;
            }
            iface.requirements.resize(rqn);
            for (size_t j = 0; j < rqn; ++j) {
                read_function(iface.requirements[j]);
                if (r.failed) {
                    return;
                }
            }
            const size_t atn = r.count(ast_codec_max_vec_items, 8);
            if (r.failed) {
                return;
            }
            iface.types.resize(atn);
            for (size_t j = 0; j < atn; ++j) {
                read_assoc_type(iface.types[j]);
                if (r.failed) {
                    return;
                }
            }
            const size_t acn = r.count(ast_codec_max_vec_items, 8);
            if (r.failed) {
                return;
            }
            iface.constants.resize(acn);
            for (size_t j = 0; j < acn; ++j) {
                auto& ac = iface.constants[j];
                ac.name = r.str();
                read_type(ac.type);
                ac.span = r.span();
                ac.doc = r.span();
                if (r.b()) {
                    const uint64_t h = r.varu();
                    if (r.failed || h > r.source_size) {
                        r.fail();
                        return;
                    }
                    ac.head = static_cast<size_t>(h);
                } else {
                    ac.head = std::string::npos;
                }
                read_opt_type(ac.resolved);
            }
            read_target_preds(iface.target_conditions);
            iface.poisoned = r.b();
            iface.placeholder = r.b();
            iface.unsafe_interface = r.b();
            iface.doc = r.span();
            read_builtin_anns(iface.annotations);
            if (r.failed) {
                return;
            }
        }
        const size_t son = r.count(ast_codec_max_vec_items, 3);
        if (r.failed) {
            return;
        }
        m.std_only.resize(son);
        for (size_t i = 0; i < son; ++i) {
            m.std_only[i].first = r.str();
            m.std_only[i].second = r.span();
        }
        const size_t pon = r.count(ast_codec_max_vec_items, 3);
        if (r.failed) {
            return;
        }
        m.pkg_only.resize(pon);
        for (size_t i = 0; i < pon; ++i) {
            m.pkg_only[i].first = r.str();
            m.pkg_only[i].second = r.span();
        }
        const size_t cdn = r.count(ast_codec_max_vec_items, 12);
        if (r.failed) {
            return;
        }
        m.conformances.resize(cdn);
        for (size_t i = 0; i < cdn; ++i) {
            auto& cd = m.conformances[i];
            read_type(cd.interface_type);
            read_type(cd.target);
            cd.span = r.span();
            cd.interface_span = r.span();
            cd.target_span = r.span();
            cd.statement_span = r.span();
            cd.unsafe_marker = r.b();
            cd.negated = r.b();
            cd.statement = r.b();
            read_target_preds(cd.target_conditions);
            read_generic_params(cd.statement_generics);
            cd.doc = r.span();
            read_opt_type(cd.resolved_target);
            if (r.b()) {
                cd.statement_record = static_cast<size_t>(r.varu());
            }
            if (r.b()) {
                cd.owner = static_cast<size_t>(r.varu());
            }
            cd.owner_enumeration = r.b();
            cd.poisoned = r.b();
            if (r.failed) {
                return;
            }
        }
        const size_t adn = r.count(ast_codec_max_vec_items, 10);
        if (r.failed) {
            return;
        }
        m.associated_definitions.resize(adn);
        for (size_t i = 0; i < adn; ++i) {
            auto& ad = m.associated_definitions[i];
            read_type(ad.owner);
            read_opt_type(ad.interface);
            ad.name = r.str();
            read_type(ad.type);
            ad.span = r.span();
            read_target_preds(ad.target_conditions);
            read_opt_type(ad.resolved);
            ad.statement = r.b();
            ad.poisoned = r.b();
            if (r.failed) {
                return;
            }
        }
        const size_t eon = r.count(ast_codec_max_vec_items, 5);
        if (r.failed) {
            return;
        }
        m.explicit_owner_args.resize(eon);
        for (size_t i = 0; i < eon; ++i) {
            auto& eo = m.explicit_owner_args[i];
            eo.owner = r.str();
            eo.suggestion = r.str();
            eo.span = r.span();
            const size_t rpn = r.count(ast_codec_max_vec_items, 1);
            if (r.failed) {
                return;
            }
            eo.respell.resize(rpn);
            for (size_t j = 0; j < rpn; ++j) {
                eo.respell[j] = r.str();
            }
        }
        const size_t san = r.count(ast_codec_max_vec_items, 4);
        if (r.failed) {
            return;
        }
        m.static_asserts.resize(san);
        for (size_t i = 0; i < san; ++i) {
            m.static_asserts[i].expr = read_opt_expr();
            m.static_asserts[i].span = r.span();
            read_target_preds(m.static_asserts[i].target_conditions);
            if (r.failed) {
                return;
            }
        }
        const size_t cin = r.count(ast_codec_max_vec_items, 1);
        if (r.failed) {
            return;
        }
        m.condition_inputs.resize(cin);
        for (size_t i = 0; i < cin; ++i) {
            m.condition_inputs[i] = r.str();
        }
        read_target_preds(m.target_conditions);

        const size_t emn = r.count(ast_codec_max_vec_items, 2);
        if (r.failed) {
            return;
        }
        m.embeds.resize(emn);
        for (size_t i = 0; i < emn; ++i) {
            const uint64_t start = r.varu();
            if (r.failed || start > r.source_size) {
                r.fail();
                return;
            }
            m.embeds[i].start = static_cast<size_t>(start);
            if (r.b()) {
                const uint64_t id = r.varu();
                if (r.failed || id >= r.expr_by_id.size()) {
                    r.fail();
                    return;
                }
                m.embeds[i].node = r.expr_by_id[static_cast<size_t>(id)];
            } else {
                m.embeds[i].node = nullptr;
            }
        }

        const size_t cbn = r.count(ast_codec_max_vec_items, 5);
        if (r.failed) {
            return;
        }
        m.condition_blocks.resize(cbn);
        for (size_t i = 0; i < cbn; ++i) {
            auto& cb = m.condition_blocks[i];
            read_target_preds(cb.conditions);
            const uint64_t start = r.varu();
            if (r.failed || start > r.source_size) {
                r.fail();
                return;
            }
            cb.start = static_cast<size_t>(start);
            if (r.b()) {
                const uint64_t id = r.varu();
                if (r.failed || id >= r.stmt_by_id.size()) {
                    r.fail();
                    return;
                }
                cb.block = r.stmt_by_id[static_cast<size_t>(id)];
            }
            if (r.b()) {
                const uint64_t id = r.varu();
                if (r.failed || id >= r.expr_by_id.size()) {
                    r.fail();
                    return;
                }
                cb.match = r.expr_by_id[static_cast<size_t>(id)];
            }
            if (r.b()) {
                const uint64_t id = r.varu();
                if (r.failed || id >= r.arm_by_id.size()) {
                    r.fail();
                    return;
                }
                cb.arm = r.arm_by_id[static_cast<size_t>(id)];
            }
        }
    }
};

} // namespace

Digest ast_codec_checksum(std::string_view prefix20, std::string_view payload) {
    Hasher h;
    h.update(kAstCodecChecksumDomain).update(prefix20).update(payload);
    return h.digest();
}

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
    append_u32_le(prefix, 0); // reserved flags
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

bool decode_module_ast(std::string_view bytes, size_t source_size, Module& out) {
    out = Module{};
    if (bytes.size() < ast_codec_header_bytes) {
        return false;
    }
    if (std::memcmp(bytes.data(), ast_codec_magic, sizeof(ast_codec_magic)) != 0) {
        return false;
    }
    const uint32_t version = read_u32_le_raw(bytes.data() + 8);
    const uint32_t flags = read_u32_le_raw(bytes.data() + 12);
    const uint32_t payload_bytes = read_u32_le_raw(bytes.data() + 16);
    if (version != ast_codec_version || flags != 0 || payload_bytes > ast_codec_max_bytes ||
        bytes.size() != ast_codec_header_bytes + static_cast<size_t>(payload_bytes)) {
        return false;
    }

    const std::string_view prefix = bytes.substr(0, ast_codec_prefix_bytes);
    const std::string_view payload(bytes.data() + ast_codec_header_bytes, payload_bytes);
    const Digest expected = ast_codec_checksum(prefix, payload);
    const auto* actual = reinterpret_cast<const uint8_t*>(bytes.data() + ast_codec_prefix_bytes);
    if (!ct_digest_equal(actual, expected)) {
        return false;
    }

    CodecReader reader(payload.data(), payload.size(), source_size);
    if (!reader.read_string_table()) {
        return false;
    }

    Module decoded;
    ensure_arena(decoded);
    {
        AstArenaScope scope(decoded.arena.get());
        AstDecoder dec{reader};
        dec.read_module(decoded);
    }
    if (reader.failed || reader.remaining() != 0) {
        return false;
    }
    out = std::move(decoded);
    return true;
}

} // namespace crux
