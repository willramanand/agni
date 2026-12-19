#include "summary.hpp"

#include "base/digest.h"
#include "build_cache.hpp"
#include "codegen/cgu.hpp"
#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/interface.h"
#include "model/program.h"
#include "model/summary_stale.h"
#include "model/surface_hash.h"
#include "model/unit.h"
#include "platform/files.h"
#include "protocol/json_string.h"
#include "source/source_file.h"
#include "source/span.h"
#include "support/parse_count.h"
#include "syntax/parser.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <exception>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crux {
namespace {
constexpr std::string_view summary_header_v3 = "crux-summary-3\n";
constexpr std::string_view summary_mac_domain_v3 = "crux-summary-mac-3\n";
constexpr std::string_view summary_header_v4 = "crux-summary-4\n";
constexpr std::string_view summary_mac_domain_v4 = "crux-summary-mac-4\n";
constexpr std::string_view summary_header_v5 = "crux-summary-5\n";
constexpr std::string_view summary_mac_domain_v5 = "crux-summary-mac-5\n";
constexpr std::string_view size_header = "crux-summary-size-1 ";
constexpr std::string_view size_mac_domain = "crux-summary-size-mac-1\n";
constexpr size_t hex_digits = 2 * hash_size;

constexpr std::array<std::string_view, 13> summary_effect_wire_names{
    "type_instance", "tuple",           "result_shape",     "dynamic_call",   "generic_call",
    "closure",       "async_operation", "async_poll",       "operation_poll", "write_instance",
    "diagnostic",    "registry",        "borrow_diagnostic"};
static_assert(summary_effect_wire_names.size() == static_cast<size_t>(SummaryEffect::Count));

bool replayable_effect_kind(SummaryEffect kind) {
    return static_cast<size_t>(kind) <= static_cast<size_t>(SummaryEffect::WriteInstance);
}

std::optional<SummaryEffect> parse_effect_kind(std::string_view name) {
    for (size_t i = 0; i <= static_cast<size_t>(SummaryEffect::WriteInstance); ++i) {
        if (summary_effect_wire_names[i] == name) {
            return static_cast<SummaryEffect>(i);
        }
    }
    return std::nullopt;
}

bool valid_effect_string(std::string_view value) {
    if (value.size() > summary_effect_str_limit) {
        return false;
    }
    size_t depth = 0;
    for (size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (c == '\0' || c == '\n' || c == '\r') {
            return false;
        }
        if (c == '(' || c == '[' || c == '{' || c == '<') {
            if (++depth > summary_effect_depth_limit) {
                return false;
            }
        } else if (c == ')' || c == ']' || c == '}' ||
                   (c == '>' && (i == 0 || value[i - 1] != '-'))) {
            if (depth == 0) {
                return false;
            }
            --depth;
        }
    }
    return depth == 0;
}

Digest summary_mac(const Digest& secret, std::string_view domain, std::string_view body) {
    Hasher hasher(secret);
    hasher.update(domain).update(body);
    return hasher.digest();
}
std::optional<Digest> parse_digest(std::string_view text) {
    if (text.size() != hex_digits) {
        return std::nullopt;
    }
    Digest digest{};
    for (size_t i = 0; i < hash_size; ++i) {
        unsigned value = 0;
        for (size_t j = 0; j < 2; ++j) {
            const char c = text[2 * i + j];
            unsigned nibble = 0;
            if (c >= '0' && c <= '9') {
                nibble = static_cast<unsigned>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                nibble = static_cast<unsigned>(c - 'a' + 10);
            } else {
                return std::nullopt;
            }
            value = value * 16 + nibble;
        }
        digest[i] = static_cast<unsigned char>(value);
    }
    return digest;
}
// Decimal without sign or leading zeros, at most `limit`.
std::optional<size_t> parse_count(std::string_view text, size_t limit) {
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
        return std::nullopt;
    }
    size_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value > limit) {
        return std::nullopt;
    }
    return value;
}
// The next `\n`-terminated line (without it), or nothing at the end / on a missing newline.
std::optional<std::string_view> next_line(std::string_view& bytes) {
    const auto end = bytes.find('\n');
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto line = bytes.substr(0, end);
    bytes.remove_prefix(end + 1);
    return line;
}
// Splits off the text up to the next space.
std::optional<std::string_view> word(std::string_view& line) {
    const auto end = line.find(' ');
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto token = line.substr(0, end);
    line.remove_prefix(end + 1);
    return token;
}
std::string digest_bytes(const Digest& digest) {
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}
Digest size_mac(const Digest& secret, uint64_t size) {
    Hasher hasher(secret);
    hasher.update(size_mac_domain).update(std::to_string(size));
    return hasher.digest();
}
// "<start>:<end>" with start < end <= summary_offset_limit, or "-".
bool parse_body_span(std::string_view text, SummaryFunction& function) {
    if (text == "-") {
        return true;
    }
    const auto colon = text.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    const auto start = parse_count(text.substr(0, colon), summary_offset_limit);
    const auto end = parse_count(text.substr(colon + 1), summary_offset_limit);
    if (!start || !end || *start >= *end) {
        return false;
    }
    function.body_start = static_cast<uint32_t>(*start);
    function.body_end = static_cast<uint32_t>(*end);
    return true;
}
std::optional<std::string_view> parse_sized_field(std::string_view& line, size_t max_len,
                                                  bool require_trailing_space) {
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    const auto len = parse_count(line.substr(0, colon), max_len);
    if (!len || line.size() - colon - 1 < *len) {
        return std::nullopt;
    }
    const auto value = line.substr(colon + 1, *len);
    line.remove_prefix(colon + 1 + *len);
    if (require_trailing_space) {
        if (line.empty() || line[0] != ' ') {
            return std::nullopt;
        }
        line.remove_prefix(1);
    }
    return value;
}
} // namespace

bool contains_const_for(const Stmt& st) {
    if (st.kind == Stmt::ConstFor) {
        return true;
    }
    for (const auto& s : st.statements) {
        if (s && contains_const_for(*s)) {
            return true;
        }
    }
    for (const Stmt* s : {st.body.get(), st.otherwise.get(), st.init.get(), st.increment.get()}) {
        if (s && contains_const_for(*s)) {
            return true;
        }
    }
    if (st.expr) {
        for (const auto& arm : st.expr->arms) {
            if (arm->body && contains_const_for(*arm->body)) {
                return true;
            }
        }
    }
    return false;
}

namespace {
std::string_view summary_exclusion(const Function& f) {
    if (!f.generics.empty() || f.owner_generics != 0) {
        return "generic";
    }
    if (f.const_fn) {
        return "const";
    }
    if (f.async_function) {
        return "async";
    }
    if (f.closure) {
        return "closure";
    }
    if (f.instance) {
        return "instance";
    }
    if (!f.body) {
        return "no_body";
    }
    if (contains_const_for(*f.body)) {
        return "const_for";
    }
    // inline_projection needs one `return` statement; anything that shape stays checked.
    if (f.body->kind == Stmt::Block && f.body->statements.size() == 1 && f.body->statements[0] &&
        f.body->statements[0]->kind == Stmt::Return) {
        return "single_return";
    }
    return {};
}
} // namespace

bool summary_plain_function(const Function& f) {
    return summary_exclusion(f).empty();
}

std::string format_summaries(const Digest& secret, const SummaryFile& file) {
    std::string body;
    bool has_surface_deps = false;
    for (const auto& unit : file.units) {
        if (unit.effects.size() > summary_effect_limit ||
            unit.surface_deps.size() > summary_unit_limit ||
            unit.inferred_views.size() > summary_function_limit ||
            !std::all_of(unit.effects.begin(), unit.effects.end(), validate_recorded_effect)) {
            continue;
        }
        bool sdeps_ok = true;
        std::unordered_set<std::string> seen_sdeps;
        seen_sdeps.reserve(unit.surface_deps.size());
        for (const auto& sd : unit.surface_deps) {
            if (!valid_surface_mask(sd.consumed_mask) || digest_equal(sd.unit_key, unit.predict) ||
                !seen_sdeps.emplace(digest_bytes(sd.unit_key)).second) {
                sdeps_ok = false;
                break;
            }
        }
        if (!sdeps_ok) {
            continue;
        }
        if (!unit.surface_deps.empty() || !unit.inferred_views.empty()) {
            has_surface_deps = true;
        }
        body += "unit " + to_hex(unit.predict) + ' ' + to_hex(unit.input) + ' ' +
                to_hex(unit.source) + ' ' + std::to_string(unit.functions.size()) + '\n';
        for (const auto& f : unit.functions) {
            body += "fn " + std::to_string(f.index) + ' ';
            if (f.replaces.empty()) {
                body += '-';
            }
            for (const bool bit : f.replaces) {
                body += bit ? '1' : '0';
            }
            if (f.body_end != 0) {
                body += ' ' + std::to_string(f.body_start) + ':' + std::to_string(f.body_end);
            } else {
                body += " -";
            }
            body += ' ' + std::to_string(f.name.size()) + ':' + f.name + '\n';
        }
        for (const auto& dep : unit.deps) {
            body += "dep " + to_hex(dep) + '\n';
        }
        for (const auto& fx : unit.effects) {
            const auto kind_name = summary_effect_wire_names[static_cast<size_t>(fx.kind)];
            body += "fx ";
            body.append(kind_name);
            body += ' ' + std::to_string(fx.primary.size()) + ':' + fx.primary + ' ' +
                    std::to_string(fx.member.size()) + ':' + fx.member + ' ' +
                    std::to_string(fx.args.size());
            for (const auto& arg : fx.args) {
                body += ' ' + std::to_string(arg.size()) + ':' + arg;
            }
            body += '\n';
        }
        for (const auto& sd : unit.surface_deps) {
            body += "sdep " + to_hex(sd.unit_key) + ' ' +
                    std::to_string(static_cast<unsigned>(sd.consumed_mask)) + ' ' +
                    (sd.replace_bit ? '1' : '0') + ' ' + to_hex(sd.surface.decl) + ' ' +
                    to_hex(sd.surface.layout) + ' ' + to_hex(sd.surface.borrow_export) + ' ' +
                    to_hex(sd.surface.inline_body) + '\n';
        }
        for (const auto& iv : unit.inferred_views) {
            body += "irv " + std::to_string(iv.fn_index) + ' ' +
                    std::to_string(iv.link_name.size()) + ':' + iv.link_name + ' ' +
                    (iv.is_synthesized ? '1' : '0') + ' ' + (iv.view.active ? '1' : '0') + ' ' +
                    std::to_string(iv.view.entries.size());
            for (const auto& e : iv.view.entries) {
                body += ' ' + std::to_string(e.exclusive ? 1 : 0) + ' ' +
                        std::to_string(e.field_indices.size());
                for (const size_t idx : e.field_indices) {
                    body += ' ' + std::to_string(idx);
                }
            }
            body += '\n';
        }
    }
    const std::string_view hdr = has_surface_deps ? summary_header_v5 : summary_header_v4;
    const std::string_view mac_dom =
        has_surface_deps ? summary_mac_domain_v5 : summary_mac_domain_v4;
    return std::string(hdr) + "mac " + to_hex(summary_mac(secret, mac_dom, body)) + '\n' + body;
}

bool validate_recorded_effect(const RecordedEffect& effect) {
    if (!replayable_effect_kind(effect.kind) || effect.args.size() > summary_effect_arg_limit ||
        !valid_effect_string(effect.primary) || !valid_effect_string(effect.member)) {
        return false;
    }
    return std::all_of(effect.args.begin(), effect.args.end(),
                       [](const std::string& arg) { return valid_effect_string(arg); });
}

std::optional<SummaryFile> parse_summaries(const Digest& secret, std::string_view bytes,
                                           size_t max_bytes) {
    if (bytes.size() > max_bytes) {
        return std::nullopt;
    }
    bool allow_effects = false;
    bool allow_surface_deps = false;
    std::string_view mac_domain;
    if (bytes.starts_with(summary_header_v5)) {
        bytes.remove_prefix(summary_header_v5.size());
        mac_domain = summary_mac_domain_v5;
        allow_effects = true;
        allow_surface_deps = true;
    } else if (bytes.starts_with(summary_header_v4)) {
        bytes.remove_prefix(summary_header_v4.size());
        mac_domain = summary_mac_domain_v4;
        allow_effects = true;
    } else if (bytes.starts_with(summary_header_v3)) {
        bytes.remove_prefix(summary_header_v3.size());
        mac_domain = summary_mac_domain_v3;
    } else {
        return std::nullopt;
    }
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_digits + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_digits] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_digest(bytes.substr(mac_tag.size(), hex_digits));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_digits + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!digest_equal(*recorded, summary_mac(secret, mac_domain, bytes))) {
        return std::nullopt;
    }
    SummaryFile file;
    std::unordered_map<std::string, bool> seen, seen_source;
    while (!bytes.empty()) {
        auto line = next_line(bytes);
        if (!line || !line->starts_with("unit ") || file.units.size() >= summary_unit_limit) {
            return std::nullopt;
        }
        line->remove_prefix(5);
        const auto predict_text = word(*line);
        const auto input_text = word(*line);
        const auto source_text = word(*line);
        if (!predict_text || !input_text || !source_text) {
            return std::nullopt;
        }
        const auto predict = parse_digest(*predict_text);
        const auto input = parse_digest(*input_text);
        const auto source = parse_digest(*source_text);
        const auto count = parse_count(*line, summary_function_limit);
        if (!predict || !input || !source || !count || *count > bytes.size() / 5 ||
            !seen.emplace(digest_bytes(*predict), true).second ||
            !seen_source.emplace(digest_bytes(*source), true).second) {
            return std::nullopt;
        }
        UnitSummary unit{*predict, *input, *source, {}, {}, {}, {}, {}};
        for (size_t i = 0; i < *count; ++i) {
            auto fn = next_line(bytes);
            if (!fn || !fn->starts_with("fn ")) {
                return std::nullopt;
            }
            fn->remove_prefix(3);
            const auto index_text = word(*fn);
            const auto bits = word(*fn);
            const auto span_text = word(*fn);
            if (!index_text || !bits || !span_text) {
                return std::nullopt;
            }
            const auto index = parse_count(*index_text, summary_function_limit - 1);
            if (!index || (!unit.functions.empty() && *index <= unit.functions.back().index)) {
                return std::nullopt;
            }
            SummaryFunction function;
            function.index = static_cast<uint32_t>(*index);
            if (!parse_body_span(*span_text, function)) {
                return std::nullopt;
            }
            if (*bits != "-") {
                if (bits->empty() || bits->size() > summary_parameter_limit) {
                    return std::nullopt;
                }
                for (const char c : *bits) {
                    if (c != '0' && c != '1') {
                        return std::nullopt;
                    }
                    function.replaces.push_back(c == '1');
                }
            }
            const auto colon = fn->find(':');
            if (colon == std::string_view::npos) {
                return std::nullopt;
            }
            const auto length = parse_count(fn->substr(0, colon), summary_name_limit);
            if (!length || fn->size() - colon - 1 != *length) {
                return std::nullopt;
            }
            function.name = std::string(fn->substr(colon + 1));
            unit.functions.push_back(std::move(function));
        }
        // P2 a4b: the unit's copy deps, strictly ascending (hex order = byte order). a7: never
        // the unit itself (summary_copies skips copies from the own unit), so a self dep is
        // forged or corrupt: the file is refused like any other grammar break.
        constexpr std::string_view dep_tag = "dep ";
        while (bytes.starts_with(dep_tag)) {
            auto dep = next_line(bytes);
            if (!dep || unit.deps.size() >= summary_unit_limit) {
                return std::nullopt;
            }
            dep->remove_prefix(dep_tag.size());
            const auto digest = parse_digest(*dep);
            if (!digest || *digest == unit.predict ||
                (!unit.deps.empty() && !(unit.deps.back() < *digest))) {
                return std::nullopt;
            }
            unit.deps.push_back(*digest);
        }
        // L4.2 (v4 only): bounded "fx <kind> <plen>:<primary> <mlen>:<member> <arg_count>
        // [<alen>:<arg>...]\n".
        constexpr std::string_view fx_tag = "fx ";
        while (bytes.starts_with(fx_tag)) {
            if (!allow_effects) {
                return std::nullopt;
            }
            auto fx = next_line(bytes);
            if (!fx || unit.effects.size() >= summary_effect_limit) {
                return std::nullopt;
            }
            fx->remove_prefix(fx_tag.size());
            const auto kind_text = word(*fx);
            if (!kind_text) {
                return std::nullopt;
            }
            const auto kind = parse_effect_kind(*kind_text);
            if (!kind) {
                return std::nullopt;
            }
            const auto primary = parse_sized_field(*fx, summary_effect_str_limit, true);
            const auto member = parse_sized_field(*fx, summary_effect_str_limit, true);
            if (!primary || !member) {
                return std::nullopt;
            }
            std::optional<size_t> arg_count;
            const auto space = fx->find(' ');
            if (space == std::string_view::npos) {
                arg_count = parse_count(*fx, summary_effect_arg_limit);
                fx->remove_prefix(fx->size());
            } else {
                arg_count = parse_count(fx->substr(0, space), summary_effect_arg_limit);
                if (!arg_count || *arg_count == 0) {
                    return std::nullopt;
                }
                fx->remove_prefix(space + 1);
            }
            if (!arg_count || *arg_count > fx->size() / 2) {
                return std::nullopt;
            }
            if (*arg_count == 0 && !fx->empty()) {
                return std::nullopt;
            }
            RecordedEffect effect;
            effect.kind = *kind;
            effect.primary = std::string(*primary);
            effect.member = std::string(*member);
            effect.args.reserve(*arg_count);
            for (size_t a = 0; a < *arg_count; ++a) {
                const bool need_space = (a + 1 < *arg_count);
                const auto arg = parse_sized_field(*fx, summary_effect_str_limit, need_space);
                if (!arg) {
                    return std::nullopt;
                }
                effect.args.emplace_back(*arg);
            }
            if (!fx->empty() || !validate_recorded_effect(effect)) {
                return std::nullopt;
            }
            unit.effects.push_back(std::move(effect));
        }
        // L4.4 (v5 only): bounded split surface deps for early cutoff.
        constexpr std::string_view sdep_tag = "sdep ";
        std::unordered_set<std::string> seen_sdeps;
        while (bytes.starts_with(sdep_tag)) {
            if (!allow_surface_deps || unit.surface_deps.size() >= summary_unit_limit) {
                return std::nullopt;
            }
            auto sd_line = next_line(bytes);
            if (!sd_line) {
                return std::nullopt;
            }
            sd_line->remove_prefix(sdep_tag.size());
            const auto unit_key_tok = word(*sd_line);
            const auto mask_tok = word(*sd_line);
            const auto rep_tok = word(*sd_line);
            const auto decl_tok = word(*sd_line);
            const auto layout_tok = word(*sd_line);
            const auto borrow_tok = word(*sd_line);
            if (!unit_key_tok || !mask_tok || !rep_tok || !decl_tok || !layout_tok || !borrow_tok ||
                sd_line->empty()) {
                return std::nullopt;
            }
            const auto unit_key = parse_digest(*unit_key_tok);
            const auto mask = parse_count(*mask_tok, surface_facet_mask(SurfaceFacet::All));
            const auto decl = parse_digest(*decl_tok);
            const auto layout = parse_digest(*layout_tok);
            const auto borrow_export = parse_digest(*borrow_tok);
            const auto inline_body = parse_digest(*sd_line);
            if (!unit_key || !mask || !valid_surface_mask(static_cast<uint8_t>(*mask)) ||
                (*rep_tok != "0" && *rep_tok != "1") || !decl || !layout || !borrow_export ||
                !inline_body || digest_equal(*unit_key, unit.predict) ||
                !seen_sdeps.emplace(digest_bytes(*unit_key)).second) {
                return std::nullopt;
            }
            SurfaceDependency sd;
            sd.unit_key = *unit_key;
            sd.consumed_mask = static_cast<uint8_t>(*mask);
            sd.replace_bit = (*rep_tok == "1");
            sd.surface = {*decl, *layout, *borrow_export, *inline_body};
            unit.surface_deps.push_back(sd);
        }
        // L-OWN.8 (v5 only): package-internal inferred receiver views (never hashed externally).
        auto next_tok = [](std::string_view& cur) -> std::optional<std::string_view> {
            while (!cur.empty() && cur.front() == ' ') {
                cur.remove_prefix(1);
            }
            if (cur.empty()) {
                return std::nullopt;
            }
            const auto sp = cur.find(' ');
            const auto tok = sp == std::string_view::npos ? cur : cur.substr(0, sp);
            cur.remove_prefix(sp == std::string_view::npos ? cur.size() : sp + 1);
            return tok;
        };
        constexpr std::string_view irv_tag = "irv ";
        while (bytes.starts_with(irv_tag)) {
            if (!allow_surface_deps || unit.inferred_views.size() >= summary_function_limit) {
                return std::nullopt;
            }
            auto iv_line = next_line(bytes);
            if (!iv_line) {
                return std::nullopt;
            }
            iv_line->remove_prefix(irv_tag.size());
            const auto fn_tok = next_tok(*iv_line);
            const auto name_tok = next_tok(*iv_line);
            const auto synth_tok = next_tok(*iv_line);
            const auto act_tok = next_tok(*iv_line);
            const auto cnt_tok = next_tok(*iv_line);
            if (!fn_tok || !name_tok || !synth_tok || !act_tok || !cnt_tok) {
                return std::nullopt;
            }
            const auto fn_idx = parse_count(*fn_tok, summary_function_limit - 1);
            const auto colon = name_tok->find(':');
            const auto name_len = colon == std::string_view::npos
                                      ? std::nullopt
                                      : parse_count(name_tok->substr(0, colon), summary_name_limit);
            const auto cnt = parse_count(*cnt_tok, summary_parameter_limit);
            if (!fn_idx || !name_len || name_tok->size() != colon + 1 + *name_len ||
                (*synth_tok != "0" && *synth_tok != "1") || (*act_tok != "0" && *act_tok != "1") ||
                !cnt) {
                return std::nullopt;
            }
            SummaryReceiverView iv;
            iv.fn_index = static_cast<uint32_t>(*fn_idx);
            iv.link_name = std::string(name_tok->substr(colon + 1));
            iv.is_synthesized = (*synth_tok == "1");
            iv.view.active = (*act_tok == "1");
            iv.view.entries.reserve(*cnt);
            for (size_t ei = 0; ei < *cnt; ++ei) {
                const auto excl_tok = next_tok(*iv_line);
                const auto plen_tok = next_tok(*iv_line);
                if (!excl_tok || !plen_tok || (*excl_tok != "0" && *excl_tok != "1")) {
                    return std::nullopt;
                }
                const auto plen = parse_count(*plen_tok, summary_parameter_limit);
                if (!plen || *plen == 0) {
                    return std::nullopt;
                }
                ReceiverViewEntry entry;
                entry.exclusive = (*excl_tok == "1");
                entry.field_indices.reserve(*plen);
                for (size_t pi = 0; pi < *plen; ++pi) {
                    const auto idx_tok = next_tok(*iv_line);
                    if (!idx_tok) {
                        return std::nullopt;
                    }
                    const auto fidx = parse_count(*idx_tok, summary_parameter_limit);
                    if (!fidx) {
                        return std::nullopt;
                    }
                    entry.field_indices.push_back(*fidx);
                }
                iv.view.entries.push_back(std::move(entry));
            }
            if (!iv_line->empty()) {
                return std::nullopt;
            }
            unit.inferred_views.push_back(std::move(iv));
        }
        file.units.push_back(std::move(unit));
    }
    return file;
}

SummaryFile parse_summaries_checked(const Digest& secret, std::string_view bytes,
                                    size_t max_bytes) {
    auto parsed = parse_summaries(secret, bytes, max_bytes);
    if (!parsed) {
        throw SummaryStale{};
    }
    return *parsed;
}

SummaryFile read_summaries_checked(const Digest& secret, const std::filesystem::path& file,
                                   const std::filesystem::path& size_file) {
    auto read = read_summaries(secret, file, size_file);
    if (!read) {
        throw SummaryStale{};
    }
    return *read;
}

std::string format_summary_size(const Digest& secret, uint64_t size) {
    return std::string(size_header) + std::to_string(size) + ' ' + to_hex(size_mac(secret, size)) +
           '\n';
}

std::optional<uint64_t> parse_summary_size(const Digest& secret, std::string_view bytes) {
    if (bytes.size() > summary_size_file_bound || !bytes.starts_with(size_header) ||
        !bytes.ends_with('\n')) {
        return std::nullopt;
    }
    bytes.remove_prefix(size_header.size());
    bytes.remove_suffix(1);
    const auto size_text = word(bytes);
    if (!size_text) {
        return std::nullopt;
    }
    const auto size = parse_count(*size_text, summary_size_bound(uint64_t{1} << 41));
    const auto recorded = parse_digest(bytes);
    if (!size || !recorded || !digest_equal(*recorded, size_mac(secret, *size))) {
        return std::nullopt;
    }
    return static_cast<uint64_t>(*size);
}

std::optional<SummaryFile> read_summaries(const Digest& secret, const std::filesystem::path& file,
                                          const std::filesystem::path& size_file) {
    try {
        const auto sized = ReadBounded(size_file, summary_size_file_bound);
        if (sized.status != BoundedRead::kOk) {
            return std::nullopt;
        }
        const auto size = parse_summary_size(secret, sized.text);
        if (!size || *size > std::numeric_limits<size_t>::max()) {
            return std::nullopt;
        }
        const auto bound = static_cast<size_t>(*size);
        const auto read = ReadBounded(file, bound);
        if (read.status != BoundedRead::kOk || read.text.size() != bound) {
            return std::nullopt;
        }
        return parse_summaries(secret, read.text, bound);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool surface_deps_satisfied(
    const UnitSummary& importer,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states) {
    for (const auto& dep : importer.surface_deps) {
        const auto it = upstream_states.find(digest_bytes(dep.unit_key));
        if (it == upstream_states.end()) {
            return false;
        }
        if (!surface_dependency_matches(dep, it->second.first, it->second.second)) {
            return false;
        }
    }
    return true;
}

Digest compute_importer_summary_key(const Digest& secret, std::string_view context,
                                    const Source& importer_source,
                                    const std::vector<SurfaceDependency>& deps) {
    Hasher hasher(secret);
    hasher.update("crux-summary-importer-key-1\n");
    hasher.update(std::to_string(context.size()) + '\n').update(context);
    const Digest src_key = summary_source_key(secret, context, importer_source);
    hasher.update(src_key.data(), src_key.size());
    const Digest dep_key = combine_consumed_surface_key(secret, deps);
    hasher.update(dep_key.data(), dep_key.size());
    return hasher.digest();
}

Digest summary_source_key(const Digest& secret, std::string_view context, const Source& source) {
    Hasher hasher(secret);
    hasher.update("crux-summary-source-1\n");
    hasher.update(std::to_string(context.size()) + "\n").update(context);
    hasher.update(std::to_string(source.path.size()) + "\n").update(source.path);
    hasher.update(std::to_string(source.text.size()) + "\n").update(source.text);
    return hasher.digest();
}

void SummaryObservation::record(const Function& function, BodyEffects effects) {
    if (first == SummaryEffect::Count) {
        first = effects.first;
        first_function = function.name;
    }
    auto& stored = functions[function.link_name];
    if (stored.kinds.none()) {
        stored.first = effects.first;
    }
    stored.kinds |= effects.kinds;
}

namespace {
constexpr std::array effect_names{
    "type_instance", "tuple",           "result_shape",     "dynamic_call",   "generic_call",
    "closure",       "async_operation", "async_poll",       "operation_poll", "write_instance",
    "diagnostic",    "registry",        "borrow_diagnostic"};
static_assert(effect_names.size() == static_cast<size_t>(SummaryEffect::Count));

using Histogram = std::map<std::string_view, uint64_t>;
void count_effects(Histogram& counts, const BodyEffects& effects) {
    for (size_t i = 0; i < effect_names.size(); ++i) {
        if (effects.kinds.test(i)) {
            ++counts[effect_names[i]];
        }
    }
}
std::string histogram_json(const Histogram& counts) {
    std::string out = "{";
    for (const auto& [name, count] : counts) {
        if (out.size() > 1) {
            out += ',';
        }
        out += json_string(std::string(name)) + ":" + std::to_string(count);
    }
    return out + "}";
}
struct SummaryCounts {
    uint64_t units = 0;
    uint64_t functions = 0;
    Histogram lookup, collection, excluded, units_by_effect, fns_by_effect;

    void count(const SummaryObservation& observed) {
        ++lookup[observed.lookup];
        ++collection[observed.collection];
        for (const auto& [reason, n] : observed.excluded) {
            excluded[reason] += n;
        }
        if (!observed.functions.empty()) {
            ++units;
            functions += observed.functions.size();
            BodyEffects combined;
            for (const auto& entry : observed.functions) {
                count_effects(fns_by_effect, entry.second);
                combined.kinds |= entry.second.kinds;
            }
            count_effects(units_by_effect, combined);
        }
    }
    std::string json() const {
        return "{\"lookup\":" + histogram_json(lookup) +
               ",\"collection\":" + histogram_json(collection) +
               ",\"excluded_fns\":" + histogram_json(excluded) +
               ",\"units_tainted\":" + std::to_string(units) +
               ",\"fns_tainted\":" + std::to_string(functions) +
               ",\"units_by_effect\":" + histogram_json(units_by_effect) +
               ",\"fns_by_effect\":" + histogram_json(fns_by_effect) + "}";
    }
};
} // namespace

SummaryReport BodySummaries::report(const Program& program, bool explain) const {
    SummaryCounts user, standard;
    SummaryReport result;
    for (size_t i = 0; i < observations.size(); ++i) {
        const auto& observed = observations[i];
        const auto& unit = *program.units[i];
        (unit.shipped_std ? standard : user).count(observed);
        if (explain) {
            auto& line = result.explanation;
            line += "[cache] summary " + unit.module.name + " lookup=";
            line += observed.lookup;
            line += " collection=";
            line += observed.collection;
            if (observed.first != SummaryEffect::Count) {
                line += " first_effect=";
                line += effect_names[static_cast<size_t>(observed.first)];
                line += " function=" + observed.first_function;
            }
            line += '\n';
        }
    }
    result.units_tainted = user.units + standard.units;
    result.fns_tainted = user.functions + standard.functions;
    result.json = "{\"user\":" + user.json() + ",\"std\":" + standard.json() + "}";
    return result;
}

void BodySummaries::index() {
    by_predict.clear();
    by_source.clear();
    std_by_predict.clear();
    std_by_source.clear();
    if (!read) {
        return;
    }
    for (const auto& unit : loaded.units) {
        by_predict.emplace(digest_bytes(unit.predict), &unit);
        by_source.emplace(digest_bytes(unit.source), &unit);
    }
    for (const auto& unit : std_loaded.units) {
        std_by_predict.emplace(digest_bytes(unit.predict), &unit);
        std_by_source.emplace(digest_bytes(unit.source), &unit);
    }
}

namespace {
Digest unit_self_ctx_key(const Digest& secret, const Unit& unit) {
    Hasher hasher(secret);
    hasher.update("crux-sdep-self-key-1\n");
    const std::string& p = unit.source ? unit.source->path : std::string{};
    hasher.update(std::to_string(p.size()) + '\n').update(p);
    return hasher.digest();
}

Digest unit_self_inputs_val(const Program& program, size_t index) {
    const auto& unit = *program.units[index];
    Hasher hasher;
    hasher.update("crux-sdep-self-val-1\n");
    auto put = [&](std::string_view sv) {
        hasher.update(std::to_string(sv.size()) + '\n').update(sv);
    };
    put(unit.source ? unit.source->path : std::string_view{});
    put(unit.package_id);
    put(unit.runtime_path);
    put(unit.module.name);
    hasher.update(std::to_string(unit.embedded.size()) + '\n');
    for (const auto& f : unit.embedded) {
        put(f.path);
        const Digest d = hash_bytes(f.bytes);
        hasher.update(d.data(), d.size());
    }
    hasher.update(std::to_string(unit.module.condition_inputs.size()) + '\n');
    for (const auto& cond : unit.module.condition_inputs) {
        put(cond);
    }
    put(imported_symbol_identities(program, index, false));
    return hasher.digest();
}

bool receiver_views_equal_entries(const ReceiverView& a, const ReceiverView& b) {
    if (a.active != b.active || a.entries.size() != b.entries.size()) {
        return false;
    }
    for (size_t i = 0; i < a.entries.size(); ++i) {
        if (a.entries[i].exclusive != b.entries[i].exclusive ||
            a.entries[i].field_indices != b.entries[i].field_indices) {
            return false;
        }
    }
    return true;
}

std::vector<SummaryReceiverView> collect_unit_inferred_views(const Unit& unit) {
    std::vector<SummaryReceiverView> out;
    for (size_t i = 0; i < unit.module.functions.size(); ++i) {
        const auto& f = unit.module.functions[i];
        if (f.inferred_receiver_view.active && !f.link_name.empty()) {
            out.push_back({static_cast<uint32_t>(i), false, f.link_name, f.inferred_receiver_view});
        }
    }
    for (size_t i = 0; i < unit.module.synthesized_methods.size(); ++i) {
        const auto& fp = unit.module.synthesized_methods[i];
        if (fp && fp->inferred_receiver_view.active && !fp->link_name.empty()) {
            out.push_back(
                {static_cast<uint32_t>(i), true, fp->link_name, fp->inferred_receiver_view});
        }
    }
    return out;
}

void refresh_unit_surface_state(BodySummaries& summaries, const Program& program, size_t u) {
    if (u >= program.units.size() || !program.units[u]) {
        return;
    }
    const Digest skey = unit_surface_key(program, u);
    const std::string raw_skey = digest_bytes(skey);
    summaries.unit_by_skey[raw_skey] = u;
    summaries.current_surface_states[raw_skey] = {unit_split_surface_hash(program, u),
                                                  unit_has_replace_bit(program, u)};
    const Digest self_key = unit_self_ctx_key(summaries.secret, *program.units[u]);
    const Digest self_val = unit_self_inputs_val(program, u);
    summaries.current_surface_states[digest_bytes(self_key)] = {
        SplitSurfaceHash{self_val, {}, {}, {}}, false};
}
} // namespace

void BodySummaries::begin(const Program& program) {
    observations.clear();
    if (trace) {
        observations.resize(program.units.size());
    }
    used.assign(program.units.size(), nullptr);
    predict.assign(program.units.size(), Digest{});
    std_predict.assign(program.units.size(), Digest{});
    used_std.assign(program.units.size(), 0);
    tainted.assign(program.units.size(), 0);
    recorded.assign(program.units.size(), {});
    recorded_keys.assign(program.units.size(), {});
    recorded_surface_deps.assign(program.units.size(), {});
    replayed_instance_calls.assign(program.units.size(), {});
    replayed_fn_instance_calls.clear();
    pending_effects.clear();
    current_plain_fn.clear();
    recording_plain = false;
    replaying_effects = false;
    capture_failed = false;
    effect_scope_depth = 0;
    scope_entry_reg = 0;
    scope_reg_delta = 0;
    skipped_units = 0;
    std_skipped_units = 0;
    split_surface_cutoffs = 0;
    split_surface_invalidations = 0;
    lazy_parsed = 0;
    taken.clear();
    std_taken.clear();
    unit_by_skey.clear();
    current_surface_states.clear();
}

const Digest& BodySummaries::source_key(const Source& source) const {
    {
        const std::lock_guard guard(source_keys_lock);
        const auto found = source_keys.find(&source);
        if (found != source_keys.end()) {
            return found->second;
        }
    }
    // Hashed outside the lock (the whole text): prefetch workers hash their files in parallel.
    // Node-based map: the returned reference survives later inserts.
    const Digest key = summary_source_key(secret, context, source);
    const std::lock_guard guard(source_keys_lock);
    return source_keys.emplace(&source, key).first->second;
}

const Digest& BodySummaries::std_source_key(const Source& source) const {
    {
        const std::lock_guard guard(source_keys_lock);
        const auto found = std_source_keys.find(&source);
        if (found != std_source_keys.end()) {
            return found->second;
        }
    }
    const Digest key = summary_source_key(secret, std_context, source);
    const std::lock_guard guard(source_keys_lock);
    return std_source_keys.emplace(&source, key).first->second;
}

void BodySummaries::forget(const Source& source) const {
    const std::lock_guard guard(source_keys_lock);
    source_keys.erase(&source);
    std_source_keys.erase(&source);
}

void BodySummaries::clear_source_keys() const {
    const std::lock_guard guard(source_keys_lock);
    source_keys.clear();
    std_source_keys.clear();
}

std::vector<Span> BodySummaries::skips(const Source& source) const {
    std::vector<Span> spans;
    if (!read || (by_source.empty() && std_by_source.empty())) {
        return spans;
    }
    const UnitSummary* matched = nullptr;
    if (!by_source.empty()) {
        const auto found = by_source.find(digest_bytes(source_key(source)));
        if (found != by_source.end()) {
            matched = found->second;
        }
    }
    if (!matched && !std_by_source.empty() && !std_context.empty()) {
        const auto found = std_by_source.find(digest_bytes(std_source_key(source)));
        if (found != std_by_source.end()) {
            matched = found->second;
        }
    }
    if (!matched) {
        return spans;
    }
    for (const auto& f : matched->functions) {
        if (f.body_end != 0) {
            spans.push_back({f.body_start, f.body_end});
        }
    }
    // Function order need not be source order; overlapping or out-of-file spans make the
    // loader's lex_skipping refuse them (a full parse follows).
    std::sort(spans.begin(), spans.end(),
              [](const Span& a, const Span& b) { return a.start < b.start; });
    return spans;
}

bool BodySummaries::commit_pending_effects(std::size_t index) {
    if (index >= recorded.size() || index >= recorded_keys.size()) {
        pending_effects.clear();
        return false;
    }
    auto& out = recorded[index];
    auto& keys = recorded_keys[index];
    for (auto& fx : pending_effects) {
        if (!validate_recorded_effect(fx)) {
            pending_effects.clear();
            return false;
        }
        std::string key;
        key.reserve(fx.primary.size() + fx.member.size() + 32);
        key.push_back(static_cast<char>(fx.kind));
        key += ':';
        key += std::to_string(fx.primary.size()) + ':' + fx.primary;
        key += std::to_string(fx.member.size()) + ':' + fx.member;
        key += std::to_string(fx.args.size()) + ':';
        for (const auto& arg : fx.args) {
            key += std::to_string(arg.size()) + ':' + arg;
        }
        if (!keys.insert(std::move(key)).second) {
            continue;
        }
        if (out.size() >= summary_effect_limit) {
            pending_effects.clear();
            return false;
        }
        out.push_back(std::move(fx));
    }
    pending_effects.clear();
    return true;
}

void BodySummaries::enter_unit(Program& program, std::size_t index) {
    current = index;
    if (index < used.size()) {
        take_summary(program, index);
    }
    if (index >= program.units.size()) {
        return;
    }
    // Every lazy body the taken summary (if any) does not skip runs after all (a4b: a skipped
    // unit's copied functions too). They parsed alone when recorded, from the same bytes; a
    // refusal now means the summary lied (or the parser changed under one compiler identity):
    // rerun with summaries off.
    auto& unit = *program.units[index];
    AstArenaScope arena_scope(ensure_arena(unit.module).get());
    for (auto& f : unit.module.functions) {
        if (f.lazy_body.end == 0 || f.summary_skipped) {
            continue;
        }
        if (!parse_lazy_body(*unit.source, f)) {
            throw SummaryStale();
        }
        ++lazy_parsed;
    }
}

void BodySummaries::take_summary(Program& program, std::size_t index) {
    auto* observed = trace ? &observations[index] : nullptr;
    if (observed) {
        observed->lookup = miss;
    }
    const std::string unit_digest = unit_input_digest(program, index);
    {
        Hasher hasher(secret);
        hasher.update("crux-summary-predict-1\n");
        hasher.update(std::to_string(context.size()) + "\n").update(context);
        hasher.update(unit_digest);
        predict[index] = hasher.digest();
    }
    const bool is_std = index < program.units.size() && program.units[index]->shipped_std;
    if (is_std && !std_context.empty()) {
        Hasher hasher(secret);
        hasher.update("crux-summary-predict-1\n");
        hasher.update(std::to_string(std_context.size()) + "\n").update(std_context);
        hasher.update(unit_digest);
        std_predict[index] = hasher.digest();
    }
    if (!read) {
        return;
    }
    bool last_surface_miss = false;
    auto try_apply = [&](const UnitSummary* candidate,
                         const std::unordered_set<std::string>& taken_set, bool from_std) -> bool {
        last_surface_miss = false;
        if (!candidate) {
            return false;
        }
        auto& functions = program.units[index]->module.functions;
        const auto& candidate_fns = candidate->functions;
        for (const auto& r : candidate_fns) {
            if (r.index >= functions.size()) {
                if (observed) {
                    observed->lookup = "function_mismatch";
                }
                return false;
            }
            const auto& f = functions[r.index];
            if (!summary_plain_function(f) || r.name != f.link_name ||
                (!r.replaces.empty() && r.replaces.size() != f.parameters.size())) {
                if (observed) {
                    observed->lookup = "function_mismatch";
                }
                return false;
            }
        }
        for (const auto& dep : candidate->deps) {
            if (!taken_set.contains(digest_bytes(dep))) {
                if (observed) {
                    observed->lookup = "dependency_miss";
                }
                return false;
            }
        }
        if (!candidate->surface_deps.empty() &&
            !surface_deps_satisfied(*candidate, current_surface_states)) {
            last_surface_miss = true;
            if (observed) {
                observed->lookup = "surface_miss";
            }
            return false;
        }
        if (candidate->effects.size() > summary_effect_limit ||
            (!candidate->effects.empty() && !replay_effect)) {
            throw SummaryStale{};
        }
        replaying_effects = true;
        try {
            for (const auto& fx : candidate->effects) {
                if (!validate_recorded_effect(fx) || !replay_effect(fx)) {
                    throw SummaryStale{};
                }
            }
        } catch (...) {
            replaying_effects = false;
            throw;
        }
        replaying_effects = false;
        if (index < recorded.size()) {
            recorded[index] = candidate->effects;
        }
        if (index < recorded_surface_deps.size()) {
            recorded_surface_deps[index] = candidate->surface_deps;
        }
        for (const auto& sd : candidate->surface_deps) {
            if (const auto sit = unit_by_skey.find(digest_bytes(sd.unit_key));
                sit != unit_by_skey.end()) {
                record_consumed_surface(program, index, sit->second, sd.consumed_mask);
            }
        }
        used[index] = candidate;
        if (observed) {
            observed->lookup = from_std ? "std_hit" : "local_hit";
        }
        ++skipped_units;
        if (from_std) {
            used_std[index] = 1;
            ++std_skipped_units;
        }
        taken.insert(digest_bytes(predict[index]));
        if (is_std && !std_context.empty()) {
            std_taken.insert(digest_bytes(std_predict[index]));
        }
        for (const auto& r : candidate_fns) {
            functions[r.index].summary_skipped = true;
        }
        return true;
    };
    auto refresh_surface_states = [&](const UnitSummary& candidate) {
        // Unit identities are stable during the body pass. Surface values can still
        // change, so reread each candidate's dependencies before testing its masks.
        if (unit_by_skey.empty()) {
            unit_by_skey.reserve(program.units.size());
            for (size_t u = 0; u < program.units.size(); ++u) {
                unit_by_skey[digest_bytes(unit_surface_key(program, u))] = u;
            }
        }
        const Digest self_key = unit_self_ctx_key(secret, *program.units[index]);
        const Digest self_val = unit_self_inputs_val(program, index);
        current_surface_states[digest_bytes(self_key)] = {SplitSurfaceHash{self_val, {}, {}, {}},
                                                          false};
        for (const auto& sd : candidate.surface_deps) {
            const auto it = unit_by_skey.find(digest_bytes(sd.unit_key));
            if (it != unit_by_skey.end() && it->second != index) {
                refresh_unit_surface_state(*this, program, it->second);
            }
        }
    };
    auto any_upstream_facet_changed = [&](const UnitSummary& s) -> bool {
        for (const auto& sd : s.surface_deps) {
            const std::string key = digest_bytes(sd.unit_key);
            if (!unit_by_skey.contains(key)) {
                continue;
            }
            const auto it = current_surface_states.find(key);
            if (it != current_surface_states.end() &&
                (sd.replace_bit != it->second.second ||
                 split_surface_changed_mask(sd.surface, it->second.first) != 0)) {
                return true;
            }
        }
        return false;
    };
    if (const auto found = by_predict.find(digest_bytes(predict[index]));
        found != by_predict.end()) {
        if (found->second && !found->second->surface_deps.empty()) {
            refresh_surface_states(*found->second);
        }
        if (try_apply(found->second, taken, false)) {
            if (found->second && any_upstream_facet_changed(*found->second)) {
                ++split_surface_cutoffs;
            }
            return;
        }
    }
    if (!by_source.empty() && index < program.units.size() && program.units[index]->source) {
        if (const auto found =
                by_source.find(digest_bytes(source_key(*program.units[index]->source)));
            found != by_source.end() && found->second && !found->second->surface_deps.empty()) {
            refresh_surface_states(*found->second);
            if (try_apply(found->second, taken, false)) {
                ++split_surface_cutoffs;
                return;
            }
            if (last_surface_miss) {
                ++split_surface_invalidations;
            }
        }
    }
    if (is_std && !std_context.empty() && !std_by_predict.empty()) {
        if (const auto found = std_by_predict.find(digest_bytes(std_predict[index]));
            found != std_by_predict.end()) {
            if (found->second && !found->second->surface_deps.empty()) {
                refresh_surface_states(*found->second);
            }
            (void)try_apply(found->second, std_taken, true);
        }
    }
}

void apply_summary_bits(Program& program) {
    auto* summaries = program.body_summaries;
    if (!summaries) {
        return;
    }
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (!summaries->skips(index)) {
            continue;
        }
        auto& functions = program.units[index]->module.functions;
        for (const auto& recorded : summaries->used[index]->functions) {
            auto& f = functions[recorded.index];
            f.replaces_parameters = recorded.replaces;
            if (f.replaces_parameters.empty()) {
                f.replaces_parameters.assign(f.parameters.size(), false);
            }
            f.replacement_spans.assign(f.parameters.size(), Span{});
            f.replacement_calls.clear();
        }
        auto& synth = program.units[index]->module.synthesized_methods;
        for (const auto& iv : summaries->used[index]->inferred_views) {
            if (!iv.is_synthesized && iv.fn_index < functions.size() &&
                (iv.link_name.empty() || functions[iv.fn_index].link_name == iv.link_name)) {
                functions[iv.fn_index].inferred_receiver_view = iv.view;
            } else if (iv.is_synthesized && iv.fn_index < synth.size() && synth[iv.fn_index] &&
                       (iv.link_name.empty() || synth[iv.fn_index]->link_name == iv.link_name)) {
                synth[iv.fn_index]->inferred_receiver_view = iv.view;
            }
        }
    }
}

void verify_post_borrow_surfaces(const Program& program) {
    auto* summaries = program.body_summaries;
    if (!summaries || summaries->skipped_units == 0) {
        return;
    }
    for (size_t u = 0; u < program.units.size(); ++u) {
        refresh_unit_surface_state(*summaries, program, u);
    }
    std::vector<const Unit*> skipped_units;
    for (size_t u = 0; u < program.units.size(); ++u) {
        if (!summaries->skips(u)) {
            continue;
        }
        skipped_units.push_back(program.units[u].get());
        const auto* used = summaries->used[u];
        if (used && !used->surface_deps.empty() &&
            !surface_deps_satisfied(*used, summaries->current_surface_states)) {
            throw SummaryStale{};
        }
    }
    auto has_skipped_peer = [&](const Unit& unit) {
        return std::ranges::any_of(skipped_units, [&](const Unit* skipped) {
            return skipped && same_package(*skipped, unit);
        });
    };
    // Index loaded summaries by their path-stable `unit_self_ctx_key` stored in `surface_deps`
    // so adding, deleting, or reordering functions never hides an inferred view change.
    std::unordered_map<std::string, const UnitSummary*> loaded_by_self_key;
    for (const auto& prev_u : summaries->loaded.units) {
        for (const auto& sd : prev_u.surface_deps) {
            loaded_by_self_key.try_emplace(digest_bytes(sd.unit_key), &prev_u);
        }
    }
    for (size_t u = 0; u < program.units.size(); ++u) {
        if (summaries->skips(u) || !program.units[u] || program.units[u]->shipped_std ||
            program.units[u]->snapshot_hydrated || !program.units[u]->source ||
            !has_skipped_peer(*program.units[u])) {
            continue;
        }
        const auto& unit = *program.units[u];
        const Digest self_key = unit_self_ctx_key(summaries->secret, unit);
        const auto prev_it = loaded_by_self_key.find(digest_bytes(self_key));
        if (prev_it == loaded_by_self_key.end() || !prev_it->second) {
            auto has_receiver_method = [](const Function& f) {
                return f.receiver || f.inferred_receiver_view.active ||
                       (!f.parameters.empty() && f.parameters[0].name == "self");
            };
            for (const auto& f : unit.module.functions) {
                if (has_receiver_method(f)) {
                    throw SummaryStale{};
                }
            }
            for (const auto& fp : unit.module.synthesized_methods) {
                if (fp && has_receiver_method(*fp)) {
                    throw SummaryStale{};
                }
            }
            continue;
        }
        const auto& prev_u = *prev_it->second;
        auto make_key = [](bool synth, std::string_view link_name) {
            std::string k;
            k.reserve(link_name.size() + 2);
            k.push_back(synth ? '1' : '0');
            k.push_back(':');
            k.append(link_name);
            return k;
        };
        std::unordered_map<std::string, ReceiverView> prev_map;
        for (const auto& iv : prev_u.inferred_views) {
            if (!iv.link_name.empty()) {
                prev_map.emplace(make_key(iv.is_synthesized, iv.link_name), iv.view);
            }
        }
        std::unordered_set<std::string> matched_prev;
        const ReceiverView empty_rv{};
        for (const auto& f : unit.module.functions) {
            const std::string k = make_key(false, f.link_name);
            const auto it = prev_map.find(k);
            if (it != prev_map.end()) {
                matched_prev.insert(k);
            }
            const ReceiverView& old_rv = (it != prev_map.end()) ? it->second : empty_rv;
            if (!receiver_views_equal_entries(f.inferred_receiver_view, old_rv)) {
                throw SummaryStale{};
            }
        }
        for (const auto& fp : unit.module.synthesized_methods) {
            if (!fp) {
                continue;
            }
            const std::string k = make_key(true, fp->link_name);
            const auto it = prev_map.find(k);
            if (it != prev_map.end()) {
                matched_prev.insert(k);
            }
            const ReceiverView& old_rv = (it != prev_map.end()) ? it->second : empty_rv;
            if (!receiver_views_equal_entries(fp->inferred_receiver_view, old_rv)) {
                throw SummaryStale{};
            }
        }
        if (matched_prev.size() != prev_map.size()) {
            throw SummaryStale{};
        }
    }
}

SummaryCopies summary_copies(const Program& program, const Partition& cgus,
                             const std::vector<std::optional<std::vector<std::string>>>& callees) {
    SummaryCopies copies;
    copies.deps.resize(program.units.size());
    if (!cgus.cross_unit_inline) {
        return copies;
    }
    for (size_t i = 0; i < callees.size() && i < cgus.cgus.size(); ++i) {
        if (!callees[i]) {
            continue;
        }
        const size_t unit = cgus.cgus[i].unit;
        for (const auto& entry : *callees[i]) {
            const auto [name, loop_hot] = decode_cross_unit_callee(entry);
            const auto found = cgus.functions.find(name);
            if (found == cgus.functions.end()) {
                continue;
            }
            const auto from = copied_from(cgus, *found->second, loop_hot, 0);
            if (!from || *from == unit || *from >= copies.deps.size()) {
                continue;
            }
            copies.copied.push_back(found->second);
            if (unit < copies.deps.size()) {
                copies.deps[unit].push_back(*from);
            }
        }
    }
    for (auto& deps : copies.deps) {
        std::sort(deps.begin(), deps.end());
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    }
    std::sort(copies.copied.begin(), copies.copied.end(), std::less<>{});
    copies.copied.erase(std::unique(copies.copied.begin(), copies.copied.end()),
                        copies.copied.end());
    return copies;
}

bool SummaryCopies::has(const Function* f) const {
    return std::binary_search(copied.begin(), copied.end(), f, std::less<>{});
}

SummaryFile collect_summaries(const Program& program, const std::vector<std::string>& inputs,
                              const SummaryCopies* copies) {
    SummaryFile file;
    auto* summaries = program.body_summaries;
    if (!summaries || inputs.size() != program.units.size()) {
        return file;
    }
    std::unordered_map<std::string, size_t> s_to_idx;
    std::unordered_map<std::string, bool> seen, seen_source;
    for (size_t index = 0; index < program.units.size(); ++index) {
        auto* observed = summaries->trace ? &summaries->observations[index] : nullptr;
        const auto reject = [&](std::string_view reason) {
            if (observed) {
                observed->collection = reason;
            }
        };
        if (program.units[index]->snapshot_hydrated) {
            reject("snapshot");
            continue;
        }
        if (summaries->tainted[index]) {
            reject("tainted");
            continue;
        }
        if (inputs[index].size() != hash_size) {
            reject("invalid_input");
            continue;
        }
        if (!seen.emplace(digest_bytes(summaries->predict[index]), true).second) {
            reject("duplicate_prediction");
            continue;
        }
        UnitSummary unit;
        unit.predict = summaries->predict[index];
        std::copy(inputs[index].begin(), inputs[index].end(), unit.input.begin());
        unit.source = summaries->source_key(*program.units[index]->source);
        if (!seen_source.emplace(digest_bytes(unit.source), true).second) {
            reject("duplicate_source");
            continue;
        }
        const auto& functions = program.units[index]->module.functions;
        if (functions.size() > summary_function_limit || file.units.size() >= summary_unit_limit) {
            reject("limit");
            continue;
        }
        bool fits = true;
        for (size_t i = 0; i < functions.size(); ++i) {
            const auto& f = functions[i];
            if (const auto reason = summary_exclusion(f); !reason.empty()) {
                if (observed) {
                    ++observed->excluded[reason];
                }
                continue;
            }
            // a4b: another CGU lowered a copy of this body; the next build checks it again.
            if (copies && copies->has(&f)) {
                if (observed) {
                    ++observed->excluded["copied"];
                }
                continue;
            }
            // A record the parser would refuse would refuse the whole file: leave the unit out.
            if (f.parameters.size() > summary_parameter_limit ||
                f.link_name.size() > summary_name_limit ||
                f.link_name.find('\n') != std::string::npos) {
                fits = false;
                reject("limit");
                break;
            }
            SummaryFunction function;
            function.index = static_cast<uint32_t>(i);
            function.name = f.link_name;
            if (std::find(f.replaces_parameters.begin(), f.replaces_parameters.end(), true) !=
                f.replaces_parameters.end()) {
                function.replaces = f.replaces_parameters;
            }
            // Slice 2: a body still lazy keeps its span; a parsed one records its span when it
            // parses alone exactly as in the file (Function::body_portable).
            Span body{};
            if (f.lazy_body.end != 0) {
                body = f.lazy_body;
            } else if (f.body_portable && f.body) {
                body = f.body->span;
            }
            if (body.start < body.end && body.end <= summary_offset_limit) {
                function.body_start = static_cast<uint32_t>(body.start);
                function.body_end = static_cast<uint32_t>(body.end);
            }
            unit.functions.push_back(std::move(function));
        }
        if (copies && index < copies->deps.size()) {
            for (const size_t dep : copies->deps[index]) {
                if (dep < summaries->predict.size()) {
                    unit.deps.push_back(summaries->predict[dep]);
                }
            }
            std::sort(unit.deps.begin(), unit.deps.end());
            unit.deps.erase(std::unique(unit.deps.begin(), unit.deps.end()), unit.deps.end());
        }
        if (index < summaries->recorded.size()) {
            const auto& fx = summaries->recorded[index];
            if (fx.size() > summary_effect_limit ||
                !std::all_of(fx.begin(), fx.end(), validate_recorded_effect)) {
                fits = false;
                reject("limit");
            } else {
                unit.effects = fx;
            }
        }
        if (fits) {
            if (summaries->skips(index) && index < summaries->recorded_surface_deps.size() &&
                !summaries->recorded_surface_deps[index].empty()) {
                unit.surface_deps = summaries->recorded_surface_deps[index];
                // Refresh upstream split surfaces/replace_bits in case non-skipped upstream had
                // non-invalidating edits (e.g. non-inline fn body edit).
                if (s_to_idx.empty()) {
                    s_to_idx.reserve(program.units.size());
                    for (size_t u = 0; u < program.units.size(); ++u) {
                        s_to_idx.emplace(digest_bytes(unit_surface_key(program, u)), u);
                    }
                }
                const Digest self_key = unit_self_ctx_key(summaries->secret, *program.units[index]);
                for (auto& sd : unit.surface_deps) {
                    if (digest_equal(sd.unit_key, self_key)) {
                        sd.surface = {unit_self_inputs_val(program, index), {}, {}, {}};
                    } else if (const auto it = s_to_idx.find(digest_bytes(sd.unit_key));
                               it != s_to_idx.end()) {
                        sd.surface = unit_split_surface_hash(program, it->second);
                        sd.replace_bit = unit_has_replace_bit(program, it->second);
                    }
                }
            } else if (!program.units[index]->shipped_std) {
                if (index < program.consumed_surfaces.size()) {
                    unit.surface_deps.reserve(program.consumed_surfaces[index].size() + 1);
                    for (const auto& [imp, mask] : program.consumed_surfaces[index]) {
                        if (imp == index || imp >= program.units.size() ||
                            !valid_surface_mask(mask)) {
                            continue;
                        }
                        SurfaceDependency sd;
                        sd.unit_key = unit_surface_key(program, imp);
                        sd.consumed_mask = mask;
                        sd.replace_bit = unit_has_replace_bit(program, imp);
                        sd.surface = unit_split_surface_hash(program, imp);
                        if (!digest_equal(sd.unit_key, unit.predict)) {
                            unit.surface_deps.push_back(sd);
                        }
                    }
                }
                SurfaceDependency self_sd;
                self_sd.unit_key = unit_self_ctx_key(summaries->secret, *program.units[index]);
                self_sd.consumed_mask = surface_facet_mask(SurfaceFacet::Decl);
                self_sd.replace_bit = false;
                self_sd.surface = {unit_self_inputs_val(program, index), {}, {}, {}};
                if (!digest_equal(self_sd.unit_key, unit.predict)) {
                    unit.surface_deps.push_back(self_sd);
                }
                std::sort(unit.surface_deps.begin(), unit.surface_deps.end(),
                          [](const SurfaceDependency& a, const SurfaceDependency& b) {
                              return a.unit_key < b.unit_key;
                          });
            }
            if (unit.surface_deps.size() > summary_unit_limit) {
                fits = false;
                reject("limit");
            }
        }
        if (fits) {
            unit.inferred_views = collect_unit_inferred_views(*program.units[index]);
            file.units.push_back(std::move(unit));
        }
    }
    return file;
}
} // namespace crux
