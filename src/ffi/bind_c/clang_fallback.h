#ifndef AGNI_SRC_FFI_BIND_C_CLANG_FALLBACK_H_
#define AGNI_SRC_FFI_BIND_C_CLANG_FALLBACK_H_


#include "ffi/c_interop_config.h"
#include "ffi/bind_c/manifest.h"
#include "base/hash.h"
#include "protocol/json.h"
#include "model/type.h"
#include "native_tools.hpp"
#include "platform/files.h"
#include "platform/subprocess.h"
#include "support/tool_name.h"
#include "syntax/identifier.h"
#include "target.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::bind_c {
namespace fallback_detail {
namespace fs = std::filesystem;

struct FallbackOptions {
    fs::path header;
    std::string header_label;
    std::string module;
    std::string target_profile;
    std::vector<fs::path> bound_roots;
    std::vector<fs::path> all_roots;
    std::vector<fs::path> include_dirs;
    std::vector<fs::path> system_includes;
    std::optional<fs::path> sysroot;
    std::vector<std::string> defines;
    std::string strip_prefix;
    std::string dylib_table;
    bool string_macros = false;
    unsigned timeout_seconds = 600;
    std::string explicit_clang_bin;
    std::string request_key_override;
    std::string options_digest;
    bool cache_mode = false;
    bool explicit_confine = false;
    bool use_clang_builtins = false;
};

struct FallbackResult {
    std::string cx_text;
    std::string manifest_text;
    std::vector<ManifestSkip> skips;
};

inline std::string find_clang_executable(std::string_view explicit_bin) {
    return (explicit_bin.empty() ? native_tools::clang()
                                 : native_tools::regular(fs::path(explicit_bin), true))
        .string();
}

inline std::string digest_tool_file(const fs::path& tool) {
    std::ifstream file(tool, std::ios::binary);
    if (!file) {
        return HashHex(tool.generic_string());
    }
    Hasher hasher;
    std::vector<char> chunk(size_t{1} << 20);
    while (file) {
        file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        hasher.Update(chunk.data(), static_cast<size_t>(file.gcount()));
    }
    return file.bad() ? std::string("?") : hasher.GetHexDigest();
}

inline std::string_view trim_view(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

inline std::string trim_copy(std::string_view s) {
    return std::string(trim_view(s));
}

inline bool fb_ascii_c_id(std::string_view name) {
    if (name.empty()) {
        return false;
    }
    for (size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
                        (i > 0 && c >= '0' && c <= '9');
        if (!ok) {
            return false;
        }
    }
    return true;
}

inline std::string fb_crux_name(const std::string& name) {
    const bool reserved_ty = Type{name}.bits() || name == "void" || name == "Result" ||
                             name == "Slice" || name == "SliceMut";
    return (ReservedWord(name) || reserved_ty) ? (name + "_") : name;
}

inline std::optional<std::string> decode_c_string_token_sequence(std::string_view body) {
    size_t i = 0;
    std::string decoded;
    bool saw_literal = false;
    while (i < body.size()) {
        while (i < body.size() && (body[i] == ' ' || body[i] == '\t')) {
            ++i;
        }
        if (i >= body.size()) {
            break;
        }
        if (body[i] != '"') {
            return std::nullopt;
        }
        saw_literal = true;
        ++i;
        while (i < body.size() && body[i] != '"') {
            char ch = body[i++];
            if (ch == '\\') {
                if (i >= body.size()) {
                    return std::nullopt;
                }
                const char esc = body[i++];
                switch (esc) {
                case 'n':
                    decoded.push_back('\n');
                    break;
                case 'r':
                    decoded.push_back('\r');
                    break;
                case 't':
                    decoded.push_back('\t');
                    break;
                case '\\':
                    decoded.push_back('\\');
                    break;
                case '"':
                    decoded.push_back('"');
                    break;
                case '\'':
                    decoded.push_back('\'');
                    break;
                case '?':
                    decoded.push_back('?');
                    break;
                case 'a':
                    decoded.push_back('\a');
                    break;
                case 'b':
                    decoded.push_back('\b');
                    break;
                case 'f':
                    decoded.push_back('\f');
                    break;
                case 'v':
                    decoded.push_back('\v');
                    break;
                case 'x': {
                    unsigned val = 0;
                    size_t digits = 0;
                    while (i < body.size() && std::isxdigit(static_cast<unsigned char>(body[i]))) {
                        const char hd = body[i++];
                        const unsigned nib = static_cast<unsigned>(
                            hd >= '0' && hd <= '9'
                                ? hd - '0'
                                : (std::tolower(static_cast<unsigned char>(hd)) - 'a' + 10));
                        if (val > 0xffU || val * 16U + nib > 0xffU) {
                            return std::nullopt;
                        }
                        val = val * 16U + nib;
                        ++digits;
                    }
                    if (digits == 0 || val == 0) {
                        return std::nullopt;
                    }
                    decoded.push_back(static_cast<char>(val));
                    break;
                }
                case '0':
                case '1':
                case '2':
                case '3':
                case '4':
                case '5':
                case '6':
                case '7': {
                    unsigned val = static_cast<unsigned>(esc - '0');
                    for (int k = 0; k < 2 && i < body.size() && body[i] >= '0' && body[i] <= '7';
                         ++k) {
                        val = val * 8U + static_cast<unsigned>(body[i++] - '0');
                    }
                    if (val == 0 || val > 0xffU) {
                        return std::nullopt;
                    }
                    decoded.push_back(static_cast<char>(val));
                    break;
                }
                default:
                    return std::nullopt;
                }
            } else {
                if (ch == '\0') {
                    return std::nullopt;
                }
                decoded.push_back(ch);
            }
        }
        if (i >= body.size() || body[i] != '"') {
            return std::nullopt;
        }
        ++i;
    }
    return saw_literal ? std::optional<std::string>(std::move(decoded)) : std::nullopt;
}

inline std::optional<std::string> encode_c_literal_body(std::string_view raw) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(raw.size() + 4);
    size_t i = 0;
    while (i < raw.size()) {
        const auto c = static_cast<unsigned char>(raw[i]);
        if (c == '\0') {
            return std::nullopt;
        }
        if (c < 0x80) {
            ++i;
            if (c == '\\') {
                out += "\\\\";
            } else if (c == '"') {
                out += "\\\"";
            } else if (c == '\n') {
                out += "\\n";
            } else if (c == '\r') {
                out += "\\r";
            } else if (c == '\t') {
                out += "\\t";
            } else if (c < 0x20 || c == 0x7f) {
                out += "\\u{";
                out.push_back(hex[c >> 4]);
                out.push_back(hex[c & 0xf]);
                out.push_back('}');
            } else {
                out.push_back(static_cast<char>(c));
            }
            continue;
        }
        // Validate strict UTF-8 multi-byte code point (no invalid/overlong/surrogate sequences).
        size_t need = 0;
        uint32_t cp = 0;
        if ((c & 0xe0U) == 0xc0U) {
            need = 2;
            cp = c & 0x1fU;
            if (cp < 0x02U) {
                return std::nullopt;
            }
        } else if ((c & 0xf0U) == 0xe0U) {
            need = 3;
            cp = c & 0x0fU;
        } else if ((c & 0xf8U) == 0xf0U) {
            need = 4;
            cp = c & 0x07U;
        } else {
            return std::nullopt;
        }
        if (i + need > raw.size()) {
            return std::nullopt;
        }
        for (size_t k = 1; k < need; ++k) {
            const auto b = static_cast<unsigned char>(raw[i + k]);
            if ((b & 0xc0U) != 0x80U) {
                return std::nullopt;
            }
            cp = (cp << 6) | (b & 0x3fU);
        }
        if ((need == 3 && (cp < 0x800U || (cp >= 0xd800U && cp <= 0xdfffU))) ||
            (need == 4 && (cp < 0x10000U || cp > 0x10ffffU))) {
            return std::nullopt;
        }
        out.append(raw.substr(i, need));
        i += need;
    }
    return out;
}

// Lightweight C constant expression evaluator for `-E -dM` fallback numeric `#define`s.
class MacroConstEval {
  public:
    struct Val {
        bool is_float = false;
        bool is_unsigned = false;
        bool is_long = false;
        bool is_longlong = false;
        int64_t s = 0;
        uint64_t u = 0;
        double f = 0.0;
    };

    static std::optional<Val> evaluate(std::string_view expr) {
        MacroConstEval ev(expr);
        auto res = ev.parse_or();
        ev.skip_ws();
        if (!res || ev.pos_ != ev.src_.size()) {
            return std::nullopt;
        }
        return res;
    }

  private:
    explicit MacroConstEval(std::string_view src) : src_(src) {}
    std::string_view src_;
    size_t pos_ = 0;
    unsigned depth_ = 0;
    static constexpr unsigned kMaxDepth = 64;

    void skip_ws() {
        while (pos_ < src_.size() && (src_[pos_] == ' ' || src_[pos_] == '\t' ||
                                      src_[pos_] == '\r' || src_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool consume(char c) {
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool consume2(char a, char b) {
        skip_ws();
        if (pos_ + 1 < src_.size() && src_[pos_] == a && src_[pos_ + 1] == b) {
            pos_ += 2;
            return true;
        }
        return false;
    }

    std::optional<Val> parse_or() {
        auto lhs = parse_xor();
        if (!lhs) {
            return std::nullopt;
        }
        while (true) {
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == '|' &&
                !(pos_ + 1 < src_.size() && src_[pos_ + 1] == '|')) {
                ++pos_;
                auto rhs = parse_xor();
                if (!rhs || lhs->is_float || rhs->is_float) {
                    return std::nullopt;
                }
                lhs->is_unsigned = lhs->is_unsigned || rhs->is_unsigned;
                lhs->is_long = lhs->is_long || rhs->is_long;
                lhs->is_longlong = lhs->is_longlong || rhs->is_longlong;
                lhs->u = (lhs->is_unsigned ? lhs->u : static_cast<uint64_t>(lhs->s)) |
                         (rhs->is_unsigned ? rhs->u : static_cast<uint64_t>(rhs->s));
                lhs->s = static_cast<int64_t>(lhs->u);
            } else {
                break;
            }
        }
        return lhs;
    }

    std::optional<Val> parse_xor() {
        auto lhs = parse_and();
        if (!lhs) {
            return std::nullopt;
        }
        while (consume('^')) {
            auto rhs = parse_and();
            if (!rhs || lhs->is_float || rhs->is_float) {
                return std::nullopt;
            }
            lhs->is_unsigned = lhs->is_unsigned || rhs->is_unsigned;
            lhs->is_long = lhs->is_long || rhs->is_long;
            lhs->is_longlong = lhs->is_longlong || rhs->is_longlong;
            lhs->u = (lhs->is_unsigned ? lhs->u : static_cast<uint64_t>(lhs->s)) ^
                     (rhs->is_unsigned ? rhs->u : static_cast<uint64_t>(rhs->s));
            lhs->s = static_cast<int64_t>(lhs->u);
        }
        return lhs;
    }

    std::optional<Val> parse_and() {
        auto lhs = parse_shift();
        if (!lhs) {
            return std::nullopt;
        }
        while (true) {
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == '&' &&
                !(pos_ + 1 < src_.size() && src_[pos_ + 1] == '&')) {
                ++pos_;
                auto rhs = parse_shift();
                if (!rhs || lhs->is_float || rhs->is_float) {
                    return std::nullopt;
                }
                lhs->is_unsigned = lhs->is_unsigned || rhs->is_unsigned;
                lhs->is_long = lhs->is_long || rhs->is_long;
                lhs->is_longlong = lhs->is_longlong || rhs->is_longlong;
                lhs->u = (lhs->is_unsigned ? lhs->u : static_cast<uint64_t>(lhs->s)) &
                         (rhs->is_unsigned ? rhs->u : static_cast<uint64_t>(rhs->s));
                lhs->s = static_cast<int64_t>(lhs->u);
            } else {
                break;
            }
        }
        return lhs;
    }

    std::optional<Val> parse_shift() {
        auto lhs = parse_add();
        if (!lhs) {
            return std::nullopt;
        }
        while (true) {
            if (consume2('<', '<')) {
                auto rhs = parse_add();
                if (!rhs || lhs->is_float || rhs->is_float) {
                    return std::nullopt;
                }
                const uint64_t sh = rhs->is_unsigned ? rhs->u : static_cast<uint64_t>(rhs->s);
                if (sh >= 64) {
                    return std::nullopt;
                }
                const uint64_t base = lhs->is_unsigned ? lhs->u : static_cast<uint64_t>(lhs->s);
                lhs->u = base << sh;
                lhs->s = static_cast<int64_t>(lhs->u);
            } else if (consume2('>', '>')) {
                auto rhs = parse_add();
                if (!rhs || lhs->is_float || rhs->is_float) {
                    return std::nullopt;
                }
                const uint64_t sh = rhs->is_unsigned ? rhs->u : static_cast<uint64_t>(rhs->s);
                if (sh >= 64) {
                    return std::nullopt;
                }
                if (lhs->is_unsigned) {
                    lhs->u = lhs->u >> sh;
                    lhs->s = static_cast<int64_t>(lhs->u);
                } else {
                    lhs->s = lhs->s >> sh;
                    lhs->u = static_cast<uint64_t>(lhs->s);
                }
            } else {
                break;
            }
        }
        return lhs;
    }

    std::optional<Val> parse_add() {
        auto lhs = parse_mul();
        if (!lhs) {
            return std::nullopt;
        }
        while (true) {
            if (consume('+')) {
                auto rhs = parse_mul();
                if (!rhs) {
                    return std::nullopt;
                }
                if (lhs->is_float || rhs->is_float) {
                    const double lv = lhs->is_float
                                          ? lhs->f
                                          : (lhs->is_unsigned ? static_cast<double>(lhs->u)
                                                              : static_cast<double>(lhs->s));
                    const double rv = rhs->is_float
                                          ? rhs->f
                                          : (rhs->is_unsigned ? static_cast<double>(rhs->u)
                                                              : static_cast<double>(rhs->s));
                    lhs->is_float = true;
                    lhs->f = lv + rv;
                } else {
                    lhs->is_unsigned = lhs->is_unsigned || rhs->is_unsigned;
                    lhs->is_long = lhs->is_long || rhs->is_long;
                    lhs->is_longlong = lhs->is_longlong || rhs->is_longlong;
                    lhs->u = (lhs->is_unsigned ? lhs->u : static_cast<uint64_t>(lhs->s)) +
                             (rhs->is_unsigned ? rhs->u : static_cast<uint64_t>(rhs->s));
                    lhs->s = static_cast<int64_t>(lhs->u);
                }
            } else if (consume('-')) {
                auto rhs = parse_mul();
                if (!rhs) {
                    return std::nullopt;
                }
                if (lhs->is_float || rhs->is_float) {
                    const double lv = lhs->is_float
                                          ? lhs->f
                                          : (lhs->is_unsigned ? static_cast<double>(lhs->u)
                                                              : static_cast<double>(lhs->s));
                    const double rv = rhs->is_float
                                          ? rhs->f
                                          : (rhs->is_unsigned ? static_cast<double>(rhs->u)
                                                              : static_cast<double>(rhs->s));
                    lhs->is_float = true;
                    lhs->f = lv - rv;
                } else {
                    lhs->is_unsigned = lhs->is_unsigned || rhs->is_unsigned;
                    lhs->is_long = lhs->is_long || rhs->is_long;
                    lhs->is_longlong = lhs->is_longlong || rhs->is_longlong;
                    lhs->u = (lhs->is_unsigned ? lhs->u : static_cast<uint64_t>(lhs->s)) -
                             (rhs->is_unsigned ? rhs->u : static_cast<uint64_t>(rhs->s));
                    lhs->s = static_cast<int64_t>(lhs->u);
                }
            } else {
                break;
            }
        }
        return lhs;
    }

    std::optional<Val> parse_mul() {
        auto lhs = parse_unary();
        if (!lhs) {
            return std::nullopt;
        }
        while (consume('*')) {
            auto rhs = parse_unary();
            if (!rhs) {
                return std::nullopt;
            }
            if (lhs->is_float || rhs->is_float) {
                const double lv = lhs->is_float ? lhs->f
                                                : (lhs->is_unsigned ? static_cast<double>(lhs->u)
                                                                    : static_cast<double>(lhs->s));
                const double rv = rhs->is_float ? rhs->f
                                                : (rhs->is_unsigned ? static_cast<double>(rhs->u)
                                                                    : static_cast<double>(rhs->s));
                lhs->is_float = true;
                lhs->f = lv * rv;
            } else {
                lhs->is_unsigned = lhs->is_unsigned || rhs->is_unsigned;
                lhs->is_long = lhs->is_long || rhs->is_long;
                lhs->is_longlong = lhs->is_longlong || rhs->is_longlong;
                lhs->u = (lhs->is_unsigned ? lhs->u : static_cast<uint64_t>(lhs->s)) *
                         (rhs->is_unsigned ? rhs->u : static_cast<uint64_t>(rhs->s));
                lhs->s = static_cast<int64_t>(lhs->u);
            }
        }
        return lhs;
    }

    std::optional<Val> parse_unary() {
        if (depth_ >= kMaxDepth) {
            return std::nullopt;
        }
        ++depth_;
        struct Guard {
            unsigned& d;
            ~Guard() {
                --d;
            }
        } guard{depth_};
        if (consume('+')) {
            return parse_unary();
        }
        if (consume('-')) {
            auto v = parse_unary();
            if (!v) {
                return std::nullopt;
            }
            if (v->is_float) {
                v->f = -v->f;
                if (!std::isfinite(v->f)) {
                    return std::nullopt;
                }
            } else {
                const uint64_t raw = v->is_unsigned ? v->u : static_cast<uint64_t>(v->s);
                v->u = 0ULL - raw;
                v->s = static_cast<int64_t>(v->u);
            }
            return v;
        }
        if (consume('~')) {
            auto v = parse_unary();
            if (!v || v->is_float) {
                return std::nullopt;
            }
            v->u = ~(v->is_unsigned ? v->u : static_cast<uint64_t>(v->s));
            v->s = static_cast<int64_t>(v->u);
            return v;
        }
        return parse_primary();
    }

    std::optional<Val> parse_primary() {
        skip_ws();
        if (consume('(')) {
            if (depth_ >= kMaxDepth) {
                return std::nullopt;
            }
            ++depth_;
            struct Guard {
                unsigned& d;
                ~Guard() {
                    --d;
                }
            } guard{depth_};
            auto inner = parse_or();
            if (!inner || !consume(')')) {
                return std::nullopt;
            }
            return inner;
        }
        if (pos_ >= src_.size()) {
            return std::nullopt;
        }
        const size_t start = pos_;
        if (!std::isdigit(static_cast<unsigned char>(src_[pos_])) && src_[pos_] != '.') {
            return std::nullopt;
        }
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' ||
                ((c == '+' || c == '-') && pos_ > start &&
                 (src_[pos_ - 1] == 'e' || src_[pos_ - 1] == 'E' || src_[pos_ - 1] == 'p' ||
                  src_[pos_ - 1] == 'P'))) {
                ++pos_;
            } else {
                break;
            }
        }
        std::string_view tok = src_.substr(start, pos_ - start);
        bool is_float =
            tok.find('.') != std::string_view::npos ||
            ((tok.find('e') != std::string_view::npos || tok.find('E') != std::string_view::npos) &&
             !tok.starts_with("0x") && !tok.starts_with("0X"));
        if (is_float) {
            if (!tok.empty() && (tok.back() == 'f' || tok.back() == 'F')) {
                tok.remove_suffix(1);
            }
            std::string tmp(tok);
            char* end_ptr = nullptr;
            const double d = std::strtod(tmp.c_str(), &end_ptr);
            if (!end_ptr || *end_ptr != '\0' || !std::isfinite(d)) {
                return std::nullopt;
            }
            Val v;
            v.is_float = true;
            v.f = d;
            return v;
        }

        bool unsig = false;
        bool lng = false;
        bool llng = false;
        while (!tok.empty()) {
            const char back =
                static_cast<char>(std::tolower(static_cast<unsigned char>(tok.back())));
            if (back == 'u' && !unsig) {
                unsig = true;
                tok.remove_suffix(1);
            } else if (back == 'l') {
                if (tok.size() >= 2 &&
                    std::tolower(static_cast<unsigned char>(tok[tok.size() - 2])) == 'l' && !llng &&
                    !lng) {
                    llng = true;
                    tok.remove_suffix(2);
                } else if (!llng && !lng) {
                    lng = true;
                    tok.remove_suffix(1);
                } else {
                    return std::nullopt;
                }
            } else {
                break;
            }
        }
        if (tok.empty()) {
            return std::nullopt;
        }
        int base = 10;
        if (tok.starts_with("0x") || tok.starts_with("0X")) {
            base = 16;
            tok.remove_prefix(2);
        } else if (tok.starts_with("0b") || tok.starts_with("0B")) {
            base = 2;
            tok.remove_prefix(2);
        } else if (tok.size() > 1 && tok[0] == '0') {
            base = 8;
        }
        if (tok.empty()) {
            return std::nullopt;
        }
        uint64_t parsed = 0;
        const auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), parsed, base);
        if (ec != std::errc() || ptr != tok.data() + tok.size()) {
            return std::nullopt;
        }
        Val v;
        v.is_unsigned = unsig;
        v.is_long = lng;
        v.is_longlong = llng;
        v.u = parsed;
        v.s = static_cast<int64_t>(parsed);
        return v;
    }
};

class FallbackTranslator {
  public:
    FallbackTranslator(const FallbackOptions& opts, const TargetDescription& target)
        : opts_(opts), windows_(std::string_view(target.os) == "windows"),
          long64_(!windows_ && target.pointer_bits == 64) {}

    FallbackResult run() {
        const std::string clang_bin = find_clang_executable(opts_.explicit_clang_bin);
        if (clang_bin.empty()) {
            throw std::runtime_error("clang AST fallback needs an absolute Clang 23 path "
                                     "(AGNI_CLANG)");
        }
        const fs::path header_canon = canonical_confined_path(opts_.header);

        const bool strict_roots = !opts_.system_includes.empty() || opts_.sysroot.has_value() ||
                                  opts_.explicit_confine || opts_.use_clang_builtins;
        std::vector<fs::path> trusted_system_roots = opts_.all_roots;
        if (opts_.sysroot) {
            trusted_system_roots.push_back(canonical_confined_path(*opts_.sysroot));
        }
        if (!strict_roots) {
            const std::vector<fs::path> probe_roots = probe_clang_system_roots(clang_bin);
            trusted_system_roots.insert(trusted_system_roots.end(), probe_roots.begin(),
                                        probe_roots.end());
        }

        // 2. AST dump pass (-Xclang -ast-dump=json + -H for header inclusion confinement).
        std::vector<std::string> base_args{clang_bin, "--no-default-config", "-x", "c", "-std=c11",
                                           "-target", target_triple()};
        if (strict_roots) {
            base_args.push_back("-nostdinc");
        }
        if (opts_.sysroot) {
            base_args.push_back("--sysroot=" + opts_.sysroot->string());
        }
        for (const fs::path& dir : opts_.include_dirs) {
            base_args.push_back("-I" + dir.string());
        }
        for (const fs::path& dir : opts_.system_includes) {
            base_args.push_back("-isystem");
            base_args.push_back(dir.string());
        }
        for (const std::string& def : opts_.defines) {
            base_args.push_back("-D" + def);
        }

        std::vector<std::string> ast_args = base_args;
        ast_args.push_back("-fsyntax-only");
        ast_args.push_back("-Xclang");
        ast_args.push_back("-ast-dump=json");
        ast_args.push_back("-H");
        ast_args.push_back(header_canon.string());

        const unsigned timeout_ms = opts_.timeout_seconds * 1000U;
        ProcessOutput ast_proc;
        try {
            ast_proc = CaptureProcess(ast_args, size_t{64} * 1024 * 1024, false, timeout_ms);
        } catch (const std::exception& ex) {
            throw std::runtime_error(std::string("clang AST fallback failed to launch: ") +
                                     ex.what());
        }

        // Security: inspect `-H` header inclusion trace BEFORE checking exit_code / echoing
        // compiler stderr so a rejected external header never leaks diagnostics from outside files.
        std::vector<fs::path> opened_user_files{header_canon};
        std::set<std::pair<size_t, std::string>> manifest_inside;
        record_manifest_input(header_canon, manifest_inside);
        {
            std::istringstream err_stream(ast_proc.err);
            std::string line;
            while (std::getline(err_stream, line)) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                size_t dots = 0;
                while (dots < line.size() && line[dots] == '.') {
                    ++dots;
                }
                if (dots == 0 || dots >= line.size() || line[dots] != ' ') {
                    continue;
                }
                const fs::path inc_canon = canonical_confined_path(fs::path(line.substr(dots + 1)));
                if (inc_canon.empty() || !path_within_any_root(inc_canon, trusted_system_roots)) {
                    throw std::runtime_error(
                        "header opens a file outside the declared include roots: " +
                        line.substr(dots + 1));
                }
                if (path_within_any_root(inc_canon, opts_.bound_roots)) {
                    opened_user_files.push_back(inc_canon);
                }
                record_manifest_input(inc_canon, manifest_inside);
            }
        }
        if (ast_proc.exit_code != 0) {
            throw std::runtime_error("clang AST fallback failed parsing header:\n" + ast_proc.err);
        }

        // 3. Macro pass (-E -dM).
        std::vector<std::string> macro_args = base_args;
        macro_args.push_back("-E");
        macro_args.push_back("-dM");
        macro_args.push_back(header_canon.string());
        ProcessOutput macro_proc =
            CaptureProcess(macro_args, size_t{16} * 1024 * 1024, false, timeout_ms);
        if (macro_proc.exit_code != 0) {
            throw std::runtime_error("clang -E -dM macro pass failed:\n" + macro_proc.err);
        }

        // 4. Parse AST JSON.
        crux::lsp::JsonLimits jlim;
        jlim.max_depth = 256;
        jlim.max_string = size_t{32} * 1024 * 1024;
        jlim.max_array = 500000;
        jlim.max_members = 16384;
        jlim.max_nodes = 5000000;
        const crux::lsp::Json tu = crux::lsp::ParseJson(ast_proc.out, jlim);
        const crux::lsp::Json* inner = tu.Get("inner");
        if (!inner || !inner->IsArray()) {
            throw std::runtime_error("clang AST JSON missing top-level inner array");
        }

        collect_ast(*inner);
        collect_macros(macro_proc.out, opened_user_files);

        // Emit incomplete forward structs as opaque only if no complete definition appeared.
        for (const std::string& tag : opaque_order_) {
            if (!complete_records_.contains(tag)) {
                const std::string cname = fb_crux_name(tag);
                if (claim(cname, "opaque", tag)) {
                    items_.push_back("pub c opaque " + cname + ";\n");
                }
            }
        }

        if (!collisions_.empty()) {
            throw std::runtime_error("Agni name collisions in clang fallback:\n" +
                                     collisions_.front());
        }

        const std::string cx_output = render_cx();
        std::vector<ManifestInput> inputs;
        bool cacheable = true;
        for (const auto& [root_idx, rel] : manifest_inside) {
            const BoundedRead br =
                ReadBounded(opts_.all_roots[root_idx] / fs::path(rel), header_max_bytes);
            if (br.status != BoundedRead::kOk || !safe_relative_path(rel)) {
                cacheable = false;
                continue;
            }
            inputs.push_back({root_idx, rel, text_digest(br.text)});
        }

        std::string clang_ver = "clang AST fallback";
        std::ostringstream man;
        man << "# Generated by " << tool_name << " bind-c. Do not edit.\n"
            << "schema_version = " << manifest_schema_version << "\n"
            << "generator = " << generator_version << "\n"
            << "target = " << toml_quote(opts_.target_profile) << "\n"
            << "triple = " << toml_quote(target_triple()) << "\n"
            << "module = " << toml_quote(opts_.module) << "\n"
            << "clang = " << toml_quote(clang_ver) << "\n"
            << "key = "
            << toml_quote(!cacheable ? std::string(64, '0')
                                     : (opts_.request_key_override.empty()
                                            ? compute_fallback_cache_key(inputs)
                                            : opts_.request_key_override))
            << "\n"
            << "options = " << toml_quote(opts_.options_digest) << "\n"
            << "output = " << toml_quote(text_digest(cx_output)) << "\n";
        for (const ManifestInput& in : inputs) {
            man << "\n[[input]]\nroot = " << in.root << "\npath = " << toml_quote(in.path)
                << "\ndigest = " << toml_quote(in.digest) << "\n";
        }
        for (const ManifestSkip& sk : skips_) {
            man << "\n[[skipped]]\nkind = " << toml_quote(sk.kind)
                << "\nname = " << toml_quote(sk.name) << "\nreason = " << toml_quote(sk.reason)
                << "\n";
        }
        return {cx_output, man.str(), skips_};
    }

  private:
    const FallbackOptions& opts_;
    bool windows_;
    bool long64_;
    fs::path cur_file_;
    std::vector<std::string> items_;
    std::vector<std::string> constants_;
    std::vector<std::string> skipped_lines_;
    std::vector<ManifestSkip> skips_;
    std::vector<std::string> collisions_;
    std::map<std::string, std::string> names_;
    std::map<std::string, std::string> enum_const_values_;
    std::set<std::string> complete_records_;
    std::vector<std::string> opaque_order_;
    std::map<std::string, crux::lsp::Json> anon_records_;
    std::map<std::string, std::string> typedefs_;
    std::set<std::string> seen_fns_;
    bool uses_cstr_ = false;

    std::string target_triple() const {
        const TargetDescription* td = find_target(opts_.target_profile);
        return td ? std::string(td->llvm_triple) : std::string("x86_64-unknown-linux-gnu");
    }

    std::vector<fs::path> probe_clang_system_roots(const std::string& clang_bin) const {
        std::vector<fs::path> res;
        std::vector<std::string> args{clang_bin, "--no-default-config", "-x", "c",
                                      "-target", target_triple(),       "-E", "-Wp,-v",
                                      "-"};
        std::string empty_in;
        try {
            const ProcessOutput out =
                CaptureProcess(args, size_t{1024} * 1024, false, 15000, &empty_in);
            std::istringstream iss(out.err);
            std::string line;
            bool in_list = false;
            while (std::getline(iss, line)) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.find("#include <...> search starts here:") != std::string::npos) {
                    in_list = true;
                    continue;
                }
                if (in_list) {
                    if (line.find("End of search list.") != std::string::npos) {
                        break;
                    }
                    const std::string trimmed = trim_copy(line);
                    if (!trimmed.empty()) {
                        const fs::path p = canonical_confined_path(fs::path(trimmed));
                        if (!p.empty()) {
                            res.push_back(p);
                        }
                    }
                }
            }
        } catch (...) {
            res.clear();
        }
        return res;
    }

    void record_manifest_input(const fs::path& file_canon,
                               std::set<std::pair<size_t, std::string>>& out) const {
        for (size_t i = 0; i < opts_.all_roots.size(); ++i) {
            if (path_within_root(file_canon, opts_.all_roots[i])) {
                out.emplace(i, file_canon.lexically_relative(opts_.all_roots[i]).generic_string());
                return;
            }
        }
    }

    std::string compute_fallback_cache_key(const std::vector<ManifestInput>& inputs) const {
        Hasher h;
        const auto f = [&](std::string_view v) {
            h.Update(std::to_string(v.size()));
            h.Update(":");
            h.Update(v);
        };
        f("agni-clang-fb-1");
        f(std::to_string(generator_version));
        f(opts_.target_profile);
        f(opts_.module);
        f(opts_.options_digest);
        f(std::to_string(inputs.size()));
        for (const ManifestInput& in : inputs) {
            f(std::to_string(in.root));
            f(in.path);
            f(in.digest);
        }
        return h.GetHexDigest();
    }

    void add_skip(std::string_view kind, std::string_view name, std::string_view reason) {
        skips_.push_back({std::string(kind), std::string(name), std::string(reason)});
        skipped_lines_.push_back(std::string(kind) + " " + std::string(name) + ": " +
                                 std::string(reason));
    }

    bool claim(const std::string& crux_id, std::string_view kind, std::string_view c_name) {
        const std::string label = std::string(kind) + " `" + std::string(c_name) + "`";
        const auto [it, inserted] = names_.emplace(crux_id, label);
        if (!inserted) {
            collisions_.push_back("E0611: " + label + " collides with " + it->second +
                                  " as Agni name `" + crux_id + "`");
            return false;
        }
        return true;
    }

    void update_loc_file(const crux::lsp::Json& node) {
        const crux::lsp::Json* loc = node.Get("loc");
        if (!loc || !loc->IsObject()) {
            return;
        }
        const crux::lsp::Json* expansion = loc->Get("expansionLoc");
        const crux::lsp::Json* target_loc = (expansion && expansion->IsObject()) ? expansion : loc;
        if (const std::string* file = target_loc->StringAt("file")) {
            cur_file_ = canonical_confined_path(fs::path(*file));
        }
    }

    bool cur_is_bound() const {
        return !cur_file_.empty() && path_within_any_root(cur_file_, opts_.bound_roots);
    }

    std::string map_qual_type(std::string_view raw_qt, bool is_sig, std::string& reason_out) const {
        std::string qt = trim_copy(raw_qt);
        // Strip outer array param decay `[N]` if present cleanly.
        if (qt.find("va_list") != std::string::npos ||
            qt.find("__builtin_va_list") != std::string::npos) {
            reason_out = "va_list parameters are not supported";
            return {};
        }
        if (qt == "long double") {
            reason_out = "C type long double has no Agni binding yet";
            return {};
        }
        if (qt == "void") {
            return "void";
        }
        if (qt == "_Bool" || qt == "bool") {
            return "c_bool";
        }
        if (qt == "char" || qt == "const char") {
            return "c_char";
        }
        if (qt == "signed char" || qt == "const signed char") {
            return "c_schar";
        }
        if (qt == "unsigned char" || qt == "const unsigned char") {
            return "c_uchar";
        }
        if (qt == "short" || qt == "const short") {
            return "c_short";
        }
        if (qt == "unsigned short" || qt == "const unsigned short") {
            return "c_ushort";
        }
        if (qt == "int" || qt == "const int") {
            return "c_int";
        }
        if (qt == "unsigned int" || qt == "const unsigned int") {
            return "c_uint";
        }
        if (qt == "long" || qt == "const long") {
            return "c_long";
        }
        if (qt == "unsigned long" || qt == "const unsigned long") {
            return "c_ulong";
        }
        if (qt == "long long" || qt == "const long long") {
            return "c_longlong";
        }
        if (qt == "unsigned long long" || qt == "const unsigned long long") {
            return "c_ulonglong";
        }
        if (qt == "__int128" || qt == "const __int128") {
            return "i128";
        }
        if (qt == "unsigned __int128" || qt == "const unsigned __int128") {
            return "u128";
        }
        if (qt == "float" || qt == "const float") {
            return "f32";
        }
        if (qt == "double" || qt == "const double") {
            return "f64";
        }
        if (qt == "size_t" || qt == "const size_t") {
            return "c_size";
        }
        if (qt == "ptrdiff_t" || qt == "const ptrdiff_t") {
            return "c_ptrdiff";
        }
        if (qt == "intptr_t") {
            return "isize";
        }
        if (qt == "uintptr_t") {
            return "usize";
        }
        if (qt == "int8_t" || qt == "int16_t" || qt == "int32_t" || qt == "int64_t" ||
            qt == "uint8_t" || qt == "uint16_t" || qt == "uint32_t" || qt == "uint64_t") {
            return std::string(qt.front() == 'u' ? "u" : "i") +
                   qt.substr(qt.front() == 'u' ? 4 : 3, qt.size() - (qt.front() == 'u' ? 6 : 5));
        }

        // Pointer type: e.g., "const char *", "struct Foo *", "const int **", "int *const *".
        if (qt.ends_with('*')) {
            std::string inner = trim_copy(std::string_view(qt).substr(0, qt.size() - 1));
            bool is_const = false;
            const bool has_inner_ptr = inner.find('*') != std::string::npos;
            if (!has_inner_ptr && inner.starts_with("const ")) {
                is_const = true;
                inner = trim_copy(std::string_view(inner).substr(6));
            } else if (inner.ends_with(" const")) {
                is_const = true;
                inner = trim_copy(std::string_view(inner).substr(0, inner.size() - 6));
            }
            const std::string pointee = map_qual_type(inner, false, reason_out);
            if (pointee.empty()) {
                return {};
            }
            const std::string wrapped =
                pointee.starts_with("const ") ? ("(" + pointee + ")") : pointee;
            std::string base = is_const ? ("const " + wrapped + "*") : (wrapped + "*");
            if (is_sig) {
                return is_const ? ("(" + base + ")?") : (base + "?");
            }
            return base;
        }

        // Array parameter decay "const float[4]" or "int[4]" when in signature:
        if (is_sig && qt.ends_with(']')) {
            const size_t lb = qt.find('[');
            if (lb != std::string::npos) {
                std::string elem = trim_copy(std::string_view(qt).substr(0, lb));
                bool is_const = false;
                if (elem.find('*') == std::string::npos && elem.starts_with("const ")) {
                    is_const = true;
                    elem = trim_copy(std::string_view(elem).substr(6));
                }
                const std::string mapped_elem = map_qual_type(elem, false, reason_out);
                if (!mapped_elem.empty()) {
                    return is_const ? ("(const " + mapped_elem + "*)?") : (mapped_elem + "*?");
                }
            }
        }

        // Fixed field array "T[M][N]" -> in Agni `T[N][M]` (outer C dim [M] wraps inner `T[N]`).
        if (!is_sig && qt.ends_with(']')) {
            const size_t lb = qt.find('[');
            const size_t rb = lb != std::string::npos ? qt.find(']', lb + 1) : std::string::npos;
            if (lb != std::string::npos && rb != std::string::npos) {
                const std::string_view dim =
                    trim_view(std::string_view(qt).substr(lb + 1, rb - lb - 1));
                const std::string elem_qt = qt.substr(0, lb) + qt.substr(rb + 1);
                const std::string mapped_elem = map_qual_type(elem_qt, false, reason_out);
                if (!mapped_elem.empty() && !dim.empty()) {
                    return mapped_elem.ends_with('?')
                               ? ("(" + mapped_elem + ")[" + std::string(dim) + "]")
                               : (mapped_elem + "[" + std::string(dim) + "]");
                }
            }
        }

        if (qt.starts_with("const ")) {
            qt = trim_copy(std::string_view(qt).substr(6));
        }
        if (qt.starts_with("struct ")) {
            qt = trim_copy(std::string_view(qt).substr(7));
        } else if (qt.starts_with("union ")) {
            qt = trim_copy(std::string_view(qt).substr(6));
        } else if (qt.starts_with("enum ")) {
            qt = trim_copy(std::string_view(qt).substr(5));
        }
        if (fb_ascii_c_id(qt)) {
            std::string cname = fb_crux_name(qt);
            if (is_sig && typedefs_.contains(cname)) {
                return typedefs_.at(cname);
            }
            return cname;
        }
        reason_out = "unsupported C type spelling `" + std::string(raw_qt) + "`";
        return {};
    }

    std::string fn_proto_from_node(const crux::lsp::Json& proto, std::string& reason_out) const {
        const crux::lsp::Json* inner = proto.Get("inner");
        if (!inner || !inner->IsArray() || inner->Items().empty()) {
            reason_out = "function prototype missing return type";
            return {};
        }
        const crux::lsp::Json& ret_node = inner->Items()[0];
        const std::string* ret_qt = nullptr;
        if (const crux::lsp::Json* ty = ret_node.Get("type")) {
            ret_qt = ty->StringAt("qualType");
        }
        if (!ret_qt) {
            reason_out = "function prototype missing return qualType";
            return {};
        }
        const std::string ret_mapped = map_qual_type(*ret_qt, true, reason_out);
        if (ret_mapped.empty()) {
            return {};
        }
        std::string out = "extern C fn(";
        for (size_t i = 1; i < inner->Items().size(); ++i) {
            if (i > 1) {
                out += ", ";
            }
            const crux::lsp::Json* pty = inner->Items()[i].Get("type");
            const std::string* pqt = pty ? pty->StringAt("qualType") : nullptr;
            if (!pqt) {
                reason_out = "function prototype parameter missing type";
                return {};
            }
            const std::string pm = map_qual_type(*pqt, true, reason_out);
            if (pm.empty()) {
                return {};
            }
            out += pm;
        }
        out += ')';
        if (ret_mapped != "void") {
            out += ": " + ret_mapped;
        }
        return out;
    }

    void collect_ast(const crux::lsp::Json& nodes) {
        for (const crux::lsp::Json& node : nodes.Items()) {
            if (!node.IsObject()) {
                continue;
            }
            update_loc_file(node);
            if (node.Get("isImplicit") && node.Get("isImplicit")->AsBoolean()) {
                continue;
            }
            if (!cur_is_bound()) {
                continue;
            }
            const std::string* kind = node.StringAt("kind");
            if (!kind) {
                continue;
            }
            if (*kind == "RecordDecl") {
                handle_record(node);
            } else if (*kind == "EnumDecl") {
                handle_enum(node);
            } else if (*kind == "TypedefDecl") {
                handle_typedef(node);
            } else if (*kind == "FunctionDecl") {
                handle_function(node);
            }
        }
    }

    void handle_record(const crux::lsp::Json& node, std::string_view typedef_alias = {}) {
        const std::string* name_ptr = node.StringAt("name");
        const std::string name = (!typedef_alias.empty()) ? std::string(typedef_alias)
                                                          : (name_ptr ? *name_ptr : std::string{});
        if (name.empty()) {
            if (const std::string* id_ptr = node.StringAt("id")) {
                anon_records_.emplace(*id_ptr, node);
            }
            return;
        }
        const std::string* tag = node.StringAt("tagUsed");
        const std::string tag_kw = (tag && *tag == "union") ? "union" : "struct";
        const bool is_def =
            node.Get("completeDefinition") && node.Get("completeDefinition")->AsBoolean();
        if (!is_def) {
            if (!complete_records_.contains(name) &&
                std::find(opaque_order_.begin(), opaque_order_.end(), name) ==
                    opaque_order_.end()) {
                opaque_order_.push_back(name);
            }
            return;
        }
        const std::string cname = fb_crux_name(name);
        if (!complete_records_.insert(name).second) {
            return;
        }
        std::ostringstream os;
        os << "pub c " << tag_kw << " " << cname;
        if (tag_kw == "struct") {
            os << " impl Copy";
        }
        os << " {\n";
        if (const crux::lsp::Json* inner = node.Get("inner"); inner && inner->IsArray()) {
            for (const crux::lsp::Json& member : inner->Items()) {
                const std::string* mkind = member.StringAt("kind");
                if (!mkind) {
                    continue;
                }
                if (*mkind == "PackedAttr") {
                    add_skip(tag_kw, name, "packed record unsupported in clang AST fallback");
                    return;
                }
                if (*mkind != "FieldDecl") {
                    continue;
                }
                if (member.Get("isBitfield") && member.Get("isBitfield")->AsBoolean()) {
                    add_skip(tag_kw, name, "bit-field records unsupported in clang AST fallback");
                    return;
                }
                const std::string* fname = member.StringAt("name");
                const crux::lsp::Json* fty = member.Get("type");
                const std::string* fqt = fty ? fty->StringAt("qualType") : nullptr;
                if (!fname || fname->empty() || !fqt) {
                    add_skip(tag_kw, name, "anonymous or untyped record member");
                    return;
                }
                std::string reason;
                const std::string mapped = map_qual_type(*fqt, false, reason);
                if (mapped.empty()) {
                    add_skip(tag_kw, name, reason);
                    return;
                }
                os << "    pub " << fb_crux_name(*fname) << ": " << mapped << ";\n";
            }
        }
        os << "}\n";
        if (claim(cname, tag_kw, name)) {
            items_.push_back(os.str());
        }
    }

    void handle_enum(const crux::lsp::Json& node) {
        const std::string* name_ptr = node.StringAt("name");
        const std::string raw_name = name_ptr ? *name_ptr : "";
        std::string underlying = windows_ ? "c_int" : "c_uint";
        if (const crux::lsp::Json* fut = node.Get("fixedUnderlyingType")) {
            if (const std::string* fqt = fut->StringAt("qualType")) {
                std::string r;
                const std::string mapped = map_qual_type(*fqt, false, r);
                if (!mapped.empty()) {
                    underlying = mapped;
                }
            }
        }
        std::vector<std::pair<std::string, std::string>> entries;
        int64_t next_val = 0;
        if (const crux::lsp::Json* inner = node.Get("inner"); inner && inner->IsArray()) {
            for (const crux::lsp::Json& ec : inner->Items()) {
                const std::string* ekind = ec.StringAt("kind");
                if (!ekind || *ekind != "EnumConstantDecl") {
                    continue;
                }
                const std::string* ename = ec.StringAt("name");
                if (!ename || ename->empty()) {
                    continue;
                }
                std::string val_text = std::to_string(next_val);
                if (const crux::lsp::Json* c_inner = ec.Get("inner");
                    c_inner && c_inner->IsArray() && !c_inner->Items().empty()) {
                    if (const std::string* ev = c_inner->Items()[0].StringAt("value")) {
                        val_text = *ev;
                        int64_t parsed = 0;
                        const auto [p, err] =
                            std::from_chars(ev->data(), ev->data() + ev->size(), parsed);
                        if (err == std::errc() && p == ev->data() + ev->size()) {
                            next_val = parsed;
                            if (parsed < 0) {
                                underlying = "c_int";
                            }
                        }
                    }
                }
                ++next_val;
                entries.emplace_back(*ename, val_text);
            }
        }
        if (entries.empty()) {
            return;
        }
        if (raw_name.empty()) {
            for (const auto& [ename, val] : entries) {
                const std::string cname = fb_crux_name(ename);
                if (claim(cname, "constant", ename)) {
                    enum_const_values_[cname] = val;
                    std::string decl = "pub const ";
                    decl += cname;
                    decl += ": ";
                    decl += underlying;
                    decl += " = ";
                    decl += val;
                    decl += ";\n";
                    constants_.push_back(std::move(decl));
                }
            }
            return;
        }
        const std::string cname = fb_crux_name(raw_name);
        if (!claim(cname, "enum", raw_name)) {
            return;
        }
        std::ostringstream os;
        os << "pub c enum " << cname << ": " << underlying << " {\n";
        for (const auto& [ename, val] : entries) {
            os << "    " << fb_crux_name(ename) << " = " << val << ",\n";
        }
        os << "}\n";
        items_.push_back(os.str());
    }

    void handle_typedef(const crux::lsp::Json& node) {
        const std::string* name_ptr = node.StringAt("name");
        const crux::lsp::Json* ty = node.Get("type");
        const std::string* qt = ty ? ty->StringAt("qualType") : nullptr;
        if (!name_ptr || name_ptr->empty() || !qt) {
            return;
        }
        const std::string raw_name = *name_ptr;
        const std::string cname = fb_crux_name(raw_name);
        // Check PointerType -> ParenType -> FunctionProtoType inside `inner` for fn pointers.
        if (const crux::lsp::Json* inner = node.Get("inner");
            inner && inner->IsArray() && !inner->Items().empty()) {
            const crux::lsp::Json* cur = &inner->Items()[0];
            if (cur->StringAt("kind") && *cur->StringAt("kind") == "PointerType") {
                if (const crux::lsp::Json* pi = cur->Get("inner");
                    pi && pi->IsArray() && !pi->Items().empty()) {
                    const crux::lsp::Json* p0 = &pi->Items()[0];
                    if (p0->StringAt("kind") && *p0->StringAt("kind") == "ParenType") {
                        if (const crux::lsp::Json* ppi = p0->Get("inner");
                            ppi && ppi->IsArray() && !ppi->Items().empty() &&
                            ppi->Items()[0].StringAt("kind") &&
                            *ppi->Items()[0].StringAt("kind") == "FunctionProtoType") {
                            std::string reason;
                            const std::string fn_sig = fn_proto_from_node(ppi->Items()[0], reason);
                            if (fn_sig.empty()) {
                                add_skip("typedef", raw_name, reason);
                                return;
                            }
                            if (claim(cname, "typedef", raw_name)) {
                                typedefs_[cname] = cname + "?";
                                items_.push_back("pub type " + cname + " = " + fn_sig + ";\n");
                            }
                            return;
                        }
                    }
                }
            }
        }

        // Bind `typedef struct { ... } Name;` anonymous record if inner RecordType refers to one.
        if (const crux::lsp::Json* inner = node.Get("inner");
            inner && inner->IsArray() && !inner->Items().empty()) {
            const crux::lsp::Json& first = inner->Items()[0];
            if (first.StringAt("kind") && *first.StringAt("kind") == "RecordType") {
                if (const crux::lsp::Json* decl = first.Get("decl")) {
                    if (const std::string* did = decl->StringAt("id")) {
                        if (const auto anon_it = anon_records_.find(*did);
                            anon_it != anon_records_.end()) {
                            handle_record(anon_it->second, raw_name);
                            anon_records_.erase(anon_it);
                            return;
                        }
                    }
                }
            }
        }

        // Redundant `typedef struct Foo Foo;` already bound (or skipped RecordDecl -> avoid cyclic
        // `pub type Foo = Foo;`).
        std::string stripped = *qt;
        if (stripped.starts_with("struct ")) {
            stripped = stripped.substr(7);
        } else if (stripped.starts_with("union ")) {
            stripped = stripped.substr(6);
        } else if (stripped.starts_with("enum ")) {
            stripped = stripped.substr(5);
        }
        if (stripped == raw_name) {
            if (!names_.contains(cname)) {
                add_skip("typedef", raw_name, "unbound or anonymous tag typedef");
            }
            return;
        }
        std::string reason;
        const std::string mapped = map_qual_type(*qt, false, reason);
        if (mapped.empty()) {
            add_skip("typedef", raw_name, reason);
            return;
        }
        if (claim(cname, "typedef", raw_name)) {
            items_.push_back("pub type " + cname + " = " + mapped + ";\n");
        }
    }

    void handle_function(const crux::lsp::Json& node) {
        const std::string* name_ptr = node.StringAt("name");
        if (!name_ptr || name_ptr->empty()) {
            return;
        }
        const std::string raw_name = *name_ptr;
        if (const std::string* sc = node.StringAt("storageClass"); sc && *sc == "static") {
            add_skip("function", raw_name, "no external linkage (static / inline)");
            return;
        }
        if (node.Get("inline") && node.Get("inline")->AsBoolean()) {
            add_skip("function", raw_name, "no external linkage (static / inline)");
            return;
        }
        if (node.Get("variadic") && node.Get("variadic")->AsBoolean()) {
            add_skip("function", raw_name, "variadic functions are not supported by bind-c");
            return;
        }
        if (!seen_fns_.insert(raw_name).second) {
            return;
        }
        const crux::lsp::Json* ty = node.Get("type");
        const std::string* qt = ty ? ty->StringAt("qualType") : nullptr;
        if (!qt) {
            add_skip("function", raw_name, "missing function type spelling");
            return;
        }
        // Extract return type spelling cleanly before top-level argument `(`; reject fn-ptr returns
        // such as `int (*(int))(double)` where `(*` sits at the return position.
        const size_t open_p = qt->find('(');
        if (open_p == std::string::npos) {
            add_skip("function", raw_name, "malformed function type spelling");
            return;
        }
        if (open_p + 1 < qt->size() && (*qt)[open_p + 1] == '*') {
            add_skip("function", raw_name,
                     "function-pointer return type unsupported in clang AST fallback");
            return;
        }
        std::string reason;
        const std::string ret_mapped =
            map_qual_type(std::string_view(*qt).substr(0, open_p), true, reason);
        if (ret_mapped.empty()) {
            add_skip("function", raw_name, reason);
            return;
        }
        std::vector<std::pair<std::string, std::string>> params;
        if (const crux::lsp::Json* inner = node.Get("inner"); inner && inner->IsArray()) {
            size_t arg_idx = 0;
            for (const crux::lsp::Json& child : inner->Items()) {
                if (!child.StringAt("kind") || *child.StringAt("kind") != "ParmVarDecl") {
                    continue;
                }
                const std::string* pname = child.StringAt("name");
                const crux::lsp::Json* pty = child.Get("type");
                const std::string* pqt = pty ? pty->StringAt("qualType") : nullptr;
                if (!pqt) {
                    add_skip("function", raw_name, "parameter missing type");
                    return;
                }
                const std::string pm = map_qual_type(*pqt, true, reason);
                if (pm.empty()) {
                    add_skip("function", raw_name, reason);
                    return;
                }
                const std::string arg_name = (pname && !pname->empty())
                                                 ? fb_crux_name(*pname)
                                                 : ("arg" + std::to_string(arg_idx));
                params.emplace_back(arg_name, pm);
                ++arg_idx;
            }
        }
        std::string crux_fn = raw_name;
        if (!opts_.strip_prefix.empty() && crux_fn.starts_with(opts_.strip_prefix) &&
            crux_fn.size() > opts_.strip_prefix.size()) {
            crux_fn = crux_fn.substr(opts_.strip_prefix.size());
        }
        crux_fn = fb_crux_name(crux_fn);
        if (!claim(crux_fn, "function", raw_name)) {
            return;
        }
        std::ostringstream os;
        if (crux_fn != raw_name) {
            os << "@link::name(" << toml_quote(raw_name) << ")\n";
        }
        os << "pub extern C fn " << crux_fn << "(";
        for (size_t i = 0; i < params.size(); ++i) {
            if (i > 0) {
                os << ", ";
            }
            os << params[i].first << ": " << params[i].second;
        }
        os << ")";
        if (ret_mapped != "void") {
            os << ": " << ret_mapped;
        }
        os << ";\n";
        items_.push_back(os.str());
    }

    void collect_macros(const std::string& dm_output, const std::vector<fs::path>& user_headers) {
        std::set<std::string> user_macro_names;
        std::set<std::string> visited;
        for (const fs::path& hdr : user_headers) {
            if (!visited.insert(hdr.generic_string()).second) {
                continue;
            }
            const BoundedRead br = ReadBounded(hdr, header_max_bytes);
            if (br.status != BoundedRead::kOk) {
                continue;
            }
            std::istringstream iss(br.text);
            std::string hdr_line;
            while (std::getline(iss, hdr_line)) {
                const std::string tr = trim_copy(hdr_line);
                if (!tr.starts_with('#')) {
                    continue;
                }
                std::string_view rest = trim_view(std::string_view(tr).substr(1));
                if (!rest.starts_with("define")) {
                    continue;
                }
                rest = rest.substr(6);
                if (!rest.empty() && (rest[0] == ' ' || rest[0] == '\t')) {
                    rest = trim_view(rest);
                    size_t nend = 0;
                    while (nend < rest.size() &&
                           (std::isalnum(static_cast<unsigned char>(rest[nend])) ||
                            rest[nend] == '_')) {
                        ++nend;
                    }
                    if (nend > 0) {
                        user_macro_names.emplace(rest.substr(0, nend));
                    }
                }
            }
        }

        std::istringstream dm(dm_output);
        std::string line;
        while (std::getline(dm, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (!line.starts_with("#define ")) {
                continue;
            }
            std::string_view rest = std::string_view(line).substr(8);
            size_t nend = 0;
            while (nend < rest.size() &&
                   (std::isalnum(static_cast<unsigned char>(rest[nend])) || rest[nend] == '_')) {
                ++nend;
            }
            if (nend == 0) {
                continue;
            }
            const std::string name(rest.substr(0, nend));
            if (!user_macro_names.contains(name)) {
                continue;
            }
            if (nend < rest.size() && rest[nend] == '(') {
                add_skip("macro", name, "function-like macros are not bound");
                continue;
            }
            const std::string body = trim_copy(rest.substr(nend));
            if (body.empty()) {
                continue; // empty guard macro
            }
            if (!fb_ascii_c_id(name)) {
                add_skip("macro", name, "name is not an ASCII C identifier");
                continue;
            }
            if (opts_.string_macros) {
                std::string_view str_body = body;
                if (str_body.size() >= 2 && str_body.front() == '(' && str_body.back() == ')') {
                    str_body = trim_view(str_body.substr(1, str_body.size() - 2));
                }
                if (const auto decoded = decode_c_string_token_sequence(str_body)) {
                    if (const auto encoded = encode_c_literal_body(*decoded)) {
                        const std::string cname = fb_crux_name(name);
                        if (claim(cname, "macro", name)) {
                            uses_cstr_ = true;
                            constants_.push_back("pub const " + cname + ": CStr = c\"" + *encoded +
                                                 "\";\n");
                        }
                        continue;
                    }
                }
            }
            if (const auto val = MacroConstEval::evaluate(body)) {
                const std::string cname = fb_crux_name(name);
                if (val->is_float) {
                    if (!std::isfinite(val->f)) {
                        add_skip("macro", name, "E0606 non-finite floating constant");
                        continue;
                    }
                    char buf[64];
                    const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), val->f);
                    std::string fl(buf, ec == std::errc() ? end : buf);
                    if (fl.find('.') == std::string::npos) {
                        const size_t exp = fl.find('e');
                        fl.insert(exp == std::string::npos ? fl.size() : exp, ".0");
                    }
                    if (claim(cname, "macro", name)) {
                        std::string decl = "pub const ";
                        decl += cname;
                        decl += ": f64 = ";
                        decl += fl;
                        decl += ";\n";
                        constants_.push_back(std::move(decl));
                    }
                } else {
                    std::string lit =
                        val->is_unsigned ? std::to_string(val->u) : std::to_string(val->s);
                    std::string ty = "c_int";
                    if (val->is_longlong || (long64_ && val->is_long)) {
                        ty = val->is_unsigned ? "u64" : "i64";
                    } else if (val->is_long) {
                        if (val->is_unsigned) {
                            ty = val->u > 4294967295ULL ? "u64" : "c_ulong";
                        } else {
                            ty = (val->s < -2147483648LL || val->s > 2147483647LL) ? "i64"
                                                                                   : "c_long";
                        }
                    } else if (val->is_unsigned) {
                        ty = val->u > 4294967295ULL ? "u64" : "c_uint";
                    } else if (val->s < -2147483648LL || val->s > 2147483647LL) {
                        ty = "i64";
                    }
                    if (const auto taken = enum_const_values_.find(cname);
                        taken != enum_const_values_.end() && taken->second == lit) {
                        continue;
                    }
                    if (claim(cname, "macro", name)) {
                        std::string decl = "pub const ";
                        decl += cname;
                        decl += ": ";
                        decl += ty;
                        decl += " = ";
                        decl += lit;
                        decl += ";\n";
                        constants_.push_back(std::move(decl));
                    }
                }
            } else {
                add_skip("macro", name, "E0606 not an integer or floating constant");
            }
        }
    }

    std::string render_cx() const {
        std::ostringstream out;
        out << "// Generated by " << tool_name << " bind-c";
        out << ". Do not edit.\nmodule " << opts_.module << ";\n";
        if (uses_cstr_) {
            out << "\nimport std::ffi::CStr;\n";
        }
        for (const std::string& item : items_) {
            out << "\n" << item;
        }
        if (!constants_.empty()) {
            out << "\n";
            for (const std::string& c : constants_) {
                out << c;
            }
        }
        if (!skipped_lines_.empty()) {
            out << "\n// Not bound:\n";
            for (const std::string& line : skipped_lines_) {
                out << "// " << line << "\n";
            }
        }
        return out.str();
    }
};

} // namespace fallback_detail
} // namespace crux::bind_c

#endif  // AGNI_SRC_FFI_BIND_C_CLANG_FALLBACK_H_
