#include "syntax/annotations.h"

#include "language/lang_items.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace crux::annotations {
namespace {

constexpr std::array<std::string_view, 8> namespaces = {"target", "build",   "link", "codegen",
                                                        "layout", "runtime", "meta", "test"};
constexpr std::array<std::string_view, 5> annotation_targets = {"struct", "enum", "field",
                                                                "variant", "fn"};
constexpr std::array<std::string_view, 1> meta_fields_choices = {"all"};
constexpr std::array<std::string_view, 4> gpu_rules = {"std140", "std430", "scalar",
                                                       "hlsl_cbuffer"};
// Sealed standard library declarations, in registry order.
constexpr auto lang_items = [] {
    std::array<std::string_view,
               lang_item_specs.size() + reflect_items.size() + contract_items.size()>
        names{};
    for (size_t i = 0; i < lang_item_specs.size(); ++i) {
        names[i] = lang_item_specs[i].name();
    }
    for (size_t i = 0; i < reflect_items.size(); ++i) {
        names[lang_item_specs.size() + i] = reflect_items[i].marker;
    }
    for (size_t i = 0; i < contract_items.size(); ++i) {
        names[lang_item_specs.size() + reflect_items.size() + i] = contract_items[i].marker;
    }
    return names;
}();
// SA.6 slice 2 (D-C295): `@runtime::print` stream kinds; the index is the `Handler.to` argument.
constexpr std::array<std::string_view, 4> print_streams = {"stdout", "stdout_line", "stderr",
                                                           "stderr_line"};
// LC7 / L10.10: `@runtime::hook` executable startup hook kinds.
constexpr std::array<std::string_view, 5> hook_kinds = {"args", "ignore_sigpipe", "main_thread",
                                                        "executable", "async_main"};
// L5.7 / LC5: `@runtime::scope` marks scoped-spawn entry points (`entry`) and spawn methods
// (`spawn`) checked under S1-S2 borrow scoping outside `shipped_std`.
constexpr std::array<std::string_view, 2> scope_roles = {"entry", "spawn"};
constexpr unsigned record = Struct | CStruct | CUnion;
constexpr unsigned deprecated_targets = Function | CFunction | Struct | CStruct | CUnion |
                                        Distinct | Enum | Variant | Interface | TypeAlias |
                                        Constant | Static | Field | GpuField | CField;
// Attachment table (history.md#layout-control, D-C52 [L]).
// Layout rows not effective yet (D695) on a target are refused (E0901): align is effective on
// struct since H3.1b, field + c struct since H3.1b2 (c union H3.1b3, static H4.3, D696), packed
// on struct since H3.2a, c struct since H3.2b, bits on c struct fields since H3.3a (native +
// packed H3.3b, checker), gpu (std140 / std430 / scalar) + vec H3.4a, hlsl_cbuffer + cb_element
// H3.4b.
constexpr auto table = std::to_array<Entry>({
    {"task", "local", Function, Argument::None, {}, "async fn declarations", Function},
    {"task", "no_share", Function, Argument::None, {}, "async fn declarations", Function},
    {"task",
     "not_across_await",
     Struct | Enum,
     Argument::None,
     {},
     "struct and enum declarations",
     Struct | Enum},
    {"task",
     "fixed",
     Struct | Enum,
     Argument::None,
     {},
     "struct and enum declarations",
     Struct | Enum},
    {"target",
     "os",
     Declaration,
     Argument::TargetValue,
     {},
     "imports and declarations",
     Declaration},
    {"target",
     "arch",
     Declaration,
     Argument::TargetValue,
     {},
     "imports and declarations",
     Declaration},
    {"target",
     "family",
     Declaration,
     Argument::TargetValue,
     {},
     "imports and declarations",
     Declaration},
    {"layout",
     "align",
     record | Field | Static,
     Argument::PowerOfTwo,
     {},
     "struct, c struct, c union, their fields, static",
     Struct | CStruct | CUnion | Field | Static},
    {"layout",
     "packed",
     Struct | CStruct,
     Argument::OptionalPowerOfTwo,
     {},
     "struct, c struct",
     Struct | CStruct},
    {"layout", "bits", Field, Argument::BitWidth, {}, "fields of struct, c struct", Field},
    // H3.4a: std140 / std430 / scalar check (layout::GpuCheck); `hlsl_cbuffer` lands in H3.4b
    // (Parser::attach_builtins refuses it, E0901).
    {"layout", "gpu", CStruct, Argument::Choice, gpu_rules, "c struct", CStruct},
    {"layout", "vec", GpuField, Argument::None, {}, "fields of a @layout::gpu c struct", GpuField},
    // R6a.7 slice 4 (D-C241): an `extern C let / var` defined in a DLL; Windows reads it
    // through the import table (`__imp_name`), other targets ignore it.
    {"link", "dllimport", Static, Argument::None, {}, "extern C let / var", Static},
    // R6a.8 (spec 15, D-C242): the C symbol of an `extern` / `export C fn` or an
    // `extern C let / var` when it differs from the Agni name; an ASCII C identifier. H9.2b
    // (D-C69): on a `c struct` field, the symbol `Library.load_table` resolves for it.
    {"link",
     "name",
     CFunction | Static | CField,
     Argument::Symbol,
     {},
     "extern / export C fn, extern C let / var, c struct fields",
     CFunction | Static | CField},
    // L5.1b: native library(-ies) needed at link time when a reached `extern C fn` or
    // `extern C let / var` is linked (vendored archive name or OS import library name).
    {"link",
     "library",
     CFunction | Static,
     Argument::FeatureList,
     {},
     "extern C fn, extern C let / var",
     CFunction | Static},
    // LC7: marks declared `@link::library(...)` on this extern as vendored C archive(s) so
    // missing vendor `DEPS` errors (E9002) instead of falling back to OS `-l` system links.
    {"link",
     "vendor",
     CFunction | Static,
     Argument::None,
     {},
     "extern C fn, extern C let / var",
     CFunction | Static},
    // L4: compile-time file / directory embed (history.md#core-ergonomics section 4); expression
    // position only.
    {"build", "embed", Expression, Argument::EmbedPath, {}, "expressions", Expression},
    {"build", "embed_text", Expression, Argument::EmbedPath, {}, "expressions", Expression},
    {"build", "embed_dir", Expression, Argument::EmbedPath, {}, "expressions", Expression},
    {"runtime", "lang_item", Struct | CStruct | Enum | Interface | Function, Argument::Choice,
     lang_items, "struct, c struct, enum, interface and fn declarations in shipped std",
     Struct | CStruct | Enum | Interface | Function},
    // SA.6 slice 3 (D-C296): a bodiless shipped-std `fn` whose semantics the compiler provides
    // (`std::memory` intrinsics); the checker binds calls by this marker, not by a name list.
    {"runtime",
     "builtin",
     Function,
     Argument::None,
     {},
     "fn declarations in shipped std",
     Function},
    // SA.6 slice 2 (D-C295): a shipped-std print fn; a statement call `f($"..")` formats into
    // the callee module's `fmt::Handler` type made by `Handler.to(k)`, k = the choice's index.
    {"runtime", "print", Function, Argument::Choice, print_streams,
     "fn declarations in shipped std", Function},
    {"runtime", "hook", Function, Argument::Choice, hook_kinds, "fn declarations in shipped std",
     Function},
    {"runtime", "scope", Function, Argument::Choice, scope_roles, "fn declarations", Function},
    // H7.4 (spec 15 SIMD rule 7, D-H7.8): a fn compiled with these LLVM per-arch features
    // (names checked against the target's feature table, E0802); calls outside a context that
    // enables them need `unsafe` (E0851).
    {"codegen", "target_feature", Function, Argument::FeatureList, {}, "fn declarations", Function},
    {"codegen", "inline", Function, Argument::None, {}, "fn declarations", Function},
    {"codegen", "noinline", Function, Argument::None, {}, "fn declarations", Function},
    // RO.5 (history.md#vortex-mid-gaps): hosted process-wide panic hook in executable builds.
    {"runtime", "panic", Function, Argument::None, {}, "free function", Function},
    // UA.1 (history.md#user-annotations, D-GX.79): marks a struct as a user annotation type.
    {"meta", "annotation", Struct, Argument::TargetList, annotation_targets, "struct declarations",
     Struct},
    // UA.6 (spec 13, D-GX.85): opts a struct into exposing non-pub fields to external
    // `meta::fields<T>()`.
    {"meta", "fields", Struct | CStruct, Argument::Choice, meta_fields_choices,
     "struct and c struct declarations", Struct | CStruct},
    // Test filtering and concurrency metadata on `test "..."` declarations.
    {"test", "tag", Test, Argument::TagList, {}, "test declarations", Test},
    {"test", "serial", Test, Argument::None, {}, "test declarations", Test},
    {"lint",
     "deprecated",
     deprecated_targets,
     Argument::Deprecated,
     {},
     "fn, method, struct, enum, variant, interface, type alias, const, static, and field "
     "declarations",
     deprecated_targets},
});

std::string_view argument_name(Argument argument) {
    switch (argument) {
    case Argument::None:
        return "none";
    case Argument::TargetValue:
        return "target_string";
    case Argument::PowerOfTwo:
        return "const_power_of_two";
    case Argument::OptionalPowerOfTwo:
        return "optional_const_power_of_two";
    case Argument::BitWidth:
        return "const_bit_width";
    case Argument::Choice:
        return "string_choice";
    case Argument::EmbedPath:
        return "embed_path";
    case Argument::Symbol:
        return "symbol_text";
    case Argument::FeatureList:
        return "feature_texts";
    case Argument::TargetList:
        return "target_list";
    case Argument::TagList:
        return "tag_texts";
    case Argument::Deprecated:
        return "deprecated";
    }
    return "none";
}

} // namespace

bool reserved_namespace(std::string_view space) {
    for (const auto name : namespaces) {
        if (name == space) {
            return true;
        }
    }
    return false;
}

const Entry* find(std::string_view space, std::string_view name) {
    for (const auto& entry : table) {
        if (entry.space == space && entry.name == name) {
            return &entry;
        }
    }
    return nullptr;
}

std::span<const Entry> entries() {
    return table;
}

std::string capabilities_json() {
    // Names, argument kinds and choices are fixed identifiers: no JSON escaping needed.
    std::string out = "[";
    for (const auto& entry : table) {
        if (out.size() > 1) {
            out += ',';
        }
        out += "{\"name\":\"";
        out += entry.space;
        out += "::";
        out += entry.name;
        out += "\",\"argument\":\"";
        out += argument_name(entry.argument);
        out += "\",\"attaches\":\"";
        out += entry.attaches;
        out += "\",\"effective\":";
        out += entry.effective != 0 ? "true" : "false";
        if (!entry.choices.empty()) {
            out += ",\"choices\":[";
            for (size_t i = 0; i < entry.choices.size(); ++i) {
                out += i == 0 ? "\"" : ",\"";
                out += entry.choices[i];
                out += '"';
            }
            out += ']';
        }
        out += '}';
    }
    out += ']';
    return out;
}

std::string format_deprecation_message(std::string_view item_name, const DeprecationInfo& info) {
    std::string msg = "'";
    msg += item_name;
    msg += "' is deprecated";
    if (!info.since.empty()) {
        msg += " (since ";
        msg += info.since;
        msg += ')';
    }
    if (!info.note.empty()) {
        msg += ": ";
        msg += info.note;
    }
    return msg;
}

namespace {

bool is_ident_start(char c) {
    const auto u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_';
}

bool is_ident_char(char c) {
    const auto u = static_cast<unsigned char>(c);
    return is_ident_start(c) || (u >= '0' && u <= '9');
}

void skip_ws_comments(std::string_view text, size_t& pos, size_t end) {
    while (pos < end) {
        const char c = text[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++pos;
            continue;
        }
        if (c == '/' && pos + 1 < end && text[pos + 1] == '/') {
            pos += 2;
            while (pos < end && text[pos] != '\n') {
                ++pos;
            }
            continue;
        }
        if (c == '/' && pos + 1 < end && text[pos + 1] == '*') {
            pos += 2;
            while (pos + 1 < end && !(text[pos] == '*' && text[pos + 1] == '/')) {
                ++pos;
            }
            pos = (pos + 1 < end) ? pos + 2 : end;
            continue;
        }
        break;
    }
}

bool parse_string_lit(std::string_view text, size_t& pos, size_t end, std::string& out) {
    if (pos >= end || text[pos] != '"') {
        return false;
    }
    ++pos;
    out.clear();
    while (pos < end) {
        const char c = text[pos++];
        if (c == '"') {
            return true;
        }
        if (c == '\\' && pos < end) {
            const char esc = text[pos++];
            switch (esc) {
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            case '0':
                out.push_back('\0');
                break;
            case '\\':
                out.push_back('\\');
                break;
            case '"':
                out.push_back('"');
                break;
            default:
                out.push_back(esc);
                break;
            }
            continue;
        }
        out.push_back(c);
    }
    return false;
}

void skip_balanced(std::string_view text, size_t& pos, size_t end, char open_ch, char close_ch) {
    if (pos >= end || text[pos] != open_ch) {
        return;
    }
    int depth = 0;
    while (pos < end) {
        const char c = text[pos];
        if (c == '"') {
            std::string dummy;
            (void)parse_string_lit(text, pos, end, dummy);
            continue;
        }
        if (c == '/' && pos + 1 < end && (text[pos + 1] == '/' || text[pos + 1] == '*')) {
            skip_ws_comments(text, pos, end);
            continue;
        }
        if (c == open_ch) {
            ++depth;
        } else if (c == close_ch) {
            --depth;
            ++pos;
            if (depth <= 0) {
                return;
            }
            continue;
        }
        ++pos;
    }
}

} // namespace

bool parse_leading_deprecation(std::string_view source_text, size_t start, size_t end,
                               DeprecationInfo& out) {
    end = std::min(end, source_text.size());
    if (start >= end) {
        return false;
    }
    size_t pos = start;
    while (true) {
        skip_ws_comments(source_text, pos, end);
        if (pos >= end || source_text[pos] != '@') {
            return false;
        }
        ++pos;
        skip_ws_comments(source_text, pos, end);
        if (pos >= end || !is_ident_start(source_text[pos])) {
            return false;
        }
        const size_t first_start = pos;
        while (pos < end && is_ident_char(source_text[pos])) {
            ++pos;
        }
        const std::string_view first = source_text.substr(first_start, pos - first_start);
        skip_ws_comments(source_text, pos, end);

        bool is_dep = false;
        if (pos + 1 < end && source_text[pos] == ':' && source_text[pos + 1] == ':') {
            pos += 2;
            skip_ws_comments(source_text, pos, end);
            const size_t second_start = pos;
            while (pos < end && is_ident_char(source_text[pos])) {
                ++pos;
            }
            const std::string_view second = source_text.substr(second_start, pos - second_start);
            skip_ws_comments(source_text, pos, end);
            const bool more_colons =
                pos + 1 < end && source_text[pos] == ':' && source_text[pos + 1] == ':';
            is_dep = !more_colons && first == "lint" && second == "deprecated";
            while (pos + 1 < end && source_text[pos] == ':' && source_text[pos + 1] == ':') {
                pos += 2;
                skip_ws_comments(source_text, pos, end);
                while (pos < end && is_ident_char(source_text[pos])) {
                    ++pos;
                }
                skip_ws_comments(source_text, pos, end);
            }
        } else {
            is_dep = (first == "deprecated");
        }

        if (!is_dep) {
            if (pos < end && source_text[pos] == '(') {
                skip_balanced(source_text, pos, end, '(', ')');
                skip_ws_comments(source_text, pos, end);
            }
            if (pos < end && source_text[pos] == '{') {
                skip_balanced(source_text, pos, end, '{', '}');
            }
            continue;
        }

        out = {};
        if (pos < end && source_text[pos] == '(') {
            ++pos;
            skip_ws_comments(source_text, pos, end);
            if (pos < end && source_text[pos] == '"') {
                (void)parse_string_lit(source_text, pos, end, out.note);
            } else {
                while (pos < end && source_text[pos] != ')') {
                    if (!is_ident_start(source_text[pos])) {
                        break;
                    }
                    const size_t kstart = pos;
                    while (pos < end && is_ident_char(source_text[pos])) {
                        ++pos;
                    }
                    const std::string_view key = source_text.substr(kstart, pos - kstart);
                    skip_ws_comments(source_text, pos, end);
                    if (pos >= end || source_text[pos] != '=') {
                        break;
                    }
                    ++pos;
                    skip_ws_comments(source_text, pos, end);
                    std::string val;
                    if (!parse_string_lit(source_text, pos, end, val)) {
                        break;
                    }
                    if (key == "since") {
                        out.since = std::move(val);
                    } else if (key == "note") {
                        out.note = std::move(val);
                    }
                    skip_ws_comments(source_text, pos, end);
                    if (pos < end && source_text[pos] == ',') {
                        ++pos;
                        skip_ws_comments(source_text, pos, end);
                    } else {
                        break;
                    }
                }
            }
        }
        return true;
    }
}

} // namespace crux::annotations
