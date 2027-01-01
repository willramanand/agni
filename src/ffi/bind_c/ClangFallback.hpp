#pragma once

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "ffi/bind_c/Manifest.hpp"
#include "ffi/CInteropConfig.hpp"
#include "model/Type.hpp"
#include "NativeTools.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "support/ToolName.hpp"
#include "syntax/Identifier.hpp"
#include "Target.hpp"

namespace Agni::BindC
{
namespace FallbackDetail
{
namespace Fs = std::filesystem;

struct FallbackOptions
{
    Fs::path m_Header;
    std::string m_HeaderLabel;
    std::string m_Module;
    std::string m_TargetProfile;
    std::vector<Fs::path> m_BoundRoots;
    std::vector<Fs::path> m_AllRoots;
    std::vector<Fs::path> m_IncludeDirs;
    std::vector<Fs::path> m_SystemIncludes;
    std::optional<Fs::path> m_Sysroot;
    std::vector<std::string> m_Defines;
    std::string m_StripPrefix;
    std::string m_DylibTable;
    bool m_StringMacros = false;
    unsigned m_TimeoutSeconds = 600;
    std::string m_ExplicitClangBin;
    std::string m_RequestKeyOverride;
    std::string m_OptionsDigest;
    bool m_CacheMode = false;
    bool m_ExplicitConfine = false;
    bool m_UseClangBuiltins = false;
};

struct FallbackResult
{
    std::string m_CxText;
    std::string m_ManifestText;
    std::vector<ManifestSkip> m_Skips;
};

inline auto FindClangExecutable(std::string_view explicitBin) -> std::string
{
    return (explicitBin.empty() ? NativeTools::Clang() : NativeTools::Regular(Fs::path(explicitBin), true)).string();
}

inline auto DigestToolFile(const Fs::path& tool) -> std::string
{
    std::ifstream file(tool, std::ios::binary);
    if (!file)
    {
        return HashHex(tool.generic_string());
    }
    Hasher hasher;
    std::vector<char> chunk(size_t{1} << 20U);
    while (file)
    {
        file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        hasher.Update(chunk.data(), static_cast<size_t>(file.gcount()));
    }
    return file.bad() ? std::string("?") : hasher.GetHexDigest();
}

inline auto TrimView(std::string_view s) -> std::string_view
{
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
    {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
    {
        --e;
    }
    return s.substr(b, e - b);
}

inline auto TrimCopy(std::string_view s) -> std::string
{
    return std::string(TrimView(s));
}

inline auto FbAsciiCId(std::string_view name) -> bool
{
    if (name.empty())
    {
        return false;
    }
    for (size_t i = 0; i < name.size(); ++i)
    {
        const char k_C = name[i];
        const bool k_Ok = (k_C >= 'a' && k_C <= 'z') || (k_C >= 'A' && k_C <= 'Z') || k_C == '_' ||
                          (i > 0 && k_C >= '0' && k_C <= '9');
        if (!k_Ok)
        {
            return false;
        }
    }
    return true;
}

inline auto FbAgniName(const std::string& name) -> std::string
{
    const bool k_ReservedTy =
        Type{name}.Bits() || name == "void" || name == "Result" || name == "Slice" || name == "SliceMut";
    return (ReservedWord(name) || k_ReservedTy) ? (name + "_") : name;
}

inline auto DecodeCStringTokenSequence(std::string_view body) -> std::optional<std::string>
{
    size_t i = 0;
    std::string decoded;
    bool sawLiteral = false;
    while (i < body.size())
    {
        while (i < body.size() && (body[i] == ' ' || body[i] == '\t'))
        {
            ++i;
        }
        if (i >= body.size())
        {
            break;
        }
        if (body[i] != '"')
        {
            return std::nullopt;
        }
        sawLiteral = true;
        ++i;
        while (i < body.size() && body[i] != '"')
        {
            const char k_Ch = body[i++];
            if (k_Ch == '\\')
            {
                if (i >= body.size())
                {
                    return std::nullopt;
                }
                const char k_Esc = body[i++];
                switch (k_Esc)
                {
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
                case 'x':
                {
                    unsigned val = 0;
                    size_t digits = 0;
                    while (i < body.size() && std::isxdigit(static_cast<unsigned char>(body[i])))
                    {
                        const char k_Hd = body[i++];
                        const unsigned k_Nib = static_cast<unsigned>(
                            k_Hd >= '0' && k_Hd <= '9' ? k_Hd - '0'
                                                       : (std::tolower(static_cast<unsigned char>(k_Hd)) - 'a' + 10));
                        if (val > 0xffU || val * 16U + k_Nib > 0xffU)
                        {
                            return std::nullopt;
                        }
                        val = val * 16U + k_Nib;
                        ++digits;
                    }
                    if (digits == 0 || val == 0)
                    {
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
                case '7':
                {
                    unsigned val = static_cast<unsigned>(k_Esc - '0');
                    for (int k = 0; k < 2 && i < body.size() && body[i] >= '0' && body[i] <= '7'; ++k)
                    {
                        val = val * 8U + static_cast<unsigned>(body[i++] - '0');
                    }
                    if (val == 0 || val > 0xffU)
                    {
                        return std::nullopt;
                    }
                    decoded.push_back(static_cast<char>(val));
                    break;
                }
                default:
                    return std::nullopt;
                }
            }
            else
            {
                if (k_Ch == '\0')
                {
                    return std::nullopt;
                }
                decoded.push_back(k_Ch);
            }
        }
        if (i >= body.size() || body[i] != '"')
        {
            return std::nullopt;
        }
        ++i;
    }
    return sawLiteral ? std::optional<std::string>(std::move(decoded)) : std::nullopt;
}

inline auto EncodeCLiteralBody(std::string_view raw) -> std::optional<std::string>
{
    static constexpr char k_Hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(raw.size() + 4);
    size_t i = 0;
    while (i < raw.size())
    {
        const auto k_C = static_cast<unsigned char>(raw[i]);
        if (k_C == '\0')
        {
            return std::nullopt;
        }
        if (k_C < 0x80)
        {
            ++i;
            if (k_C == '\\')
            {
                out += "\\\\";
            }
            else if (k_C == '"')
            {
                out += "\\\"";
            }
            else if (k_C == '\n')
            {
                out += "\\n";
            }
            else if (k_C == '\r')
            {
                out += "\\r";
            }
            else if (k_C == '\t')
            {
                out += "\\t";
            }
            else if (k_C < 0x20 || k_C == 0x7f)
            {
                out += "\\u{";
                out.push_back(k_Hex[k_C >> 4U]);
                out.push_back(k_Hex[k_C & 0xfU]);
                out.push_back('}');
            }
            else
            {
                out.push_back(static_cast<char>(k_C));
            }
            continue;
        }
        // Validate strict UTF-8 multi-byte code point (no
        // invalid/overlong/surrogate sequences).
        size_t need = 0;
        uint32_t cp = 0;
        if ((k_C & 0xe0U) == 0xc0U)
        {
            need = 2;
            cp = k_C & 0x1fU;
            if (cp < 0x02U)
            {
                return std::nullopt;
            }
        }
        else if ((k_C & 0xf0U) == 0xe0U)
        {
            need = 3;
            cp = k_C & 0x0fU;
        }
        else if ((k_C & 0xf8U) == 0xf0U)
        {
            need = 4;
            cp = k_C & 0x07U;
        }
        else
        {
            return std::nullopt;
        }
        if (i + need > raw.size())
        {
            return std::nullopt;
        }
        for (size_t k = 1; k < need; ++k)
        {
            const auto k_B = static_cast<unsigned char>(raw[i + k]);
            if ((k_B & 0xc0U) != 0x80U)
            {
                return std::nullopt;
            }
            cp = (cp << 6U) | (k_B & 0x3fU);
        }
        if ((need == 3 && (cp < 0x800U || (cp >= 0xd800U && cp <= 0xdfffU))) ||
            (need == 4 && (cp < 0x10000U || cp > 0x10ffffU)))
        {
            return std::nullopt;
        }
        out.append(raw.substr(i, need));
        i += need;
    }
    return out;
}

// Lightweight C constant expression evaluator for `-E -dM` fallback numeric
// `#define`s.
class MacroConstEval
{
public:
    struct Val
    {
        bool m_IsFloat = false;
        bool m_IsUnsigned = false;
        bool m_IsLong = false;
        bool m_IsLonglong = false;
        int64_t m_S = 0;
        uint64_t m_U = 0;
        double m_F = 0.0;
    };

    static auto Evaluate(std::string_view expr) -> std::optional<Val>
    {
        MacroConstEval ev(expr);
        auto res = ev.ParseOr();
        ev.SkipWs();
        if (!res || ev.m_Pos != ev.m_Src.size())
        {
            return std::nullopt;
        }
        return res;
    }

private:
    explicit MacroConstEval(std::string_view src) : m_Src(src)
    {
    }
    std::string_view m_Src;
    size_t m_Pos = 0;
    unsigned m_Depth = 0;
    static constexpr unsigned k_MaxDepth = 64;

    void SkipWs()
    {
        while (m_Pos < m_Src.size() &&
               (m_Src[m_Pos] == ' ' || m_Src[m_Pos] == '\t' || m_Src[m_Pos] == '\r' || m_Src[m_Pos] == '\n'))
        {
            ++m_Pos;
        }
    }

    auto Consume(char c) -> bool
    {
        SkipWs();
        if (m_Pos < m_Src.size() && m_Src[m_Pos] == c)
        {
            ++m_Pos;
            return true;
        }
        return false;
    }

    auto Consume2(char a, char b) -> bool
    {
        SkipWs();
        if (m_Pos + 1 < m_Src.size() && m_Src[m_Pos] == a && m_Src[m_Pos + 1] == b)
        {
            m_Pos += 2;
            return true;
        }
        return false;
    }

    auto ParseOr() -> std::optional<Val>
    {
        auto lhs = ParseXor();
        if (!lhs)
        {
            return std::nullopt;
        }
        while (true)
        {
            SkipWs();
            if (m_Pos < m_Src.size() && m_Src[m_Pos] == '|' && (m_Pos + 1 >= m_Src.size() || m_Src[m_Pos + 1] != '|'))
            {
                ++m_Pos;
                auto rhs = ParseXor();
                if (!rhs || lhs->m_IsFloat || rhs->m_IsFloat)
                {
                    return std::nullopt;
                }
                lhs->m_IsUnsigned = lhs->m_IsUnsigned || rhs->m_IsUnsigned;
                lhs->m_IsLong = lhs->m_IsLong || rhs->m_IsLong;
                lhs->m_IsLonglong = lhs->m_IsLonglong || rhs->m_IsLonglong;
                lhs->m_U = (lhs->m_IsUnsigned ? lhs->m_U : static_cast<uint64_t>(lhs->m_S)) |
                           (rhs->m_IsUnsigned ? rhs->m_U : static_cast<uint64_t>(rhs->m_S));
                lhs->m_S = static_cast<int64_t>(lhs->m_U);
            }
            else
            {
                break;
            }
        }
        return lhs;
    }

    auto ParseXor() -> std::optional<Val>
    {
        auto lhs = ParseAnd();
        if (!lhs)
        {
            return std::nullopt;
        }
        while (Consume('^'))
        {
            auto rhs = ParseAnd();
            if (!rhs || lhs->m_IsFloat || rhs->m_IsFloat)
            {
                return std::nullopt;
            }
            lhs->m_IsUnsigned = lhs->m_IsUnsigned || rhs->m_IsUnsigned;
            lhs->m_IsLong = lhs->m_IsLong || rhs->m_IsLong;
            lhs->m_IsLonglong = lhs->m_IsLonglong || rhs->m_IsLonglong;
            lhs->m_U = (lhs->m_IsUnsigned ? lhs->m_U : static_cast<uint64_t>(lhs->m_S)) ^
                       (rhs->m_IsUnsigned ? rhs->m_U : static_cast<uint64_t>(rhs->m_S));
            lhs->m_S = static_cast<int64_t>(lhs->m_U);
        }
        return lhs;
    }

    auto ParseAnd() -> std::optional<Val>
    {
        auto lhs = ParseShift();
        if (!lhs)
        {
            return std::nullopt;
        }
        while (true)
        {
            SkipWs();
            if (m_Pos < m_Src.size() && m_Src[m_Pos] == '&' && (m_Pos + 1 >= m_Src.size() || m_Src[m_Pos + 1] != '&'))
            {
                ++m_Pos;
                auto rhs = ParseShift();
                if (!rhs || lhs->m_IsFloat || rhs->m_IsFloat)
                {
                    return std::nullopt;
                }
                lhs->m_IsUnsigned = lhs->m_IsUnsigned || rhs->m_IsUnsigned;
                lhs->m_IsLong = lhs->m_IsLong || rhs->m_IsLong;
                lhs->m_IsLonglong = lhs->m_IsLonglong || rhs->m_IsLonglong;
                lhs->m_U = (lhs->m_IsUnsigned ? lhs->m_U : static_cast<uint64_t>(lhs->m_S)) &
                           (rhs->m_IsUnsigned ? rhs->m_U : static_cast<uint64_t>(rhs->m_S));
                lhs->m_S = static_cast<int64_t>(lhs->m_U);
            }
            else
            {
                break;
            }
        }
        return lhs;
    }

    auto ParseShift() -> std::optional<Val>
    {
        auto lhs = ParseAdd();
        if (!lhs)
        {
            return std::nullopt;
        }
        while (true)
        {
            if (Consume2('<', '<'))
            {
                auto rhs = ParseAdd();
                if (!rhs || lhs->m_IsFloat || rhs->m_IsFloat)
                {
                    return std::nullopt;
                }
                const uint64_t k_Sh = rhs->m_IsUnsigned ? rhs->m_U : static_cast<uint64_t>(rhs->m_S);
                if (k_Sh >= 64)
                {
                    return std::nullopt;
                }
                const uint64_t k_Base = lhs->m_IsUnsigned ? lhs->m_U : static_cast<uint64_t>(lhs->m_S);
                lhs->m_U = k_Base << k_Sh;
                lhs->m_S = static_cast<int64_t>(lhs->m_U);
            }
            else if (Consume2('>', '>'))
            {
                auto rhs = ParseAdd();
                if (!rhs || lhs->m_IsFloat || rhs->m_IsFloat)
                {
                    return std::nullopt;
                }
                const uint64_t k_Sh = rhs->m_IsUnsigned ? rhs->m_U : static_cast<uint64_t>(rhs->m_S);
                if (k_Sh >= 64)
                {
                    return std::nullopt;
                }
                if (lhs->m_IsUnsigned)
                {
                    lhs->m_U = lhs->m_U >> k_Sh;
                    lhs->m_S = static_cast<int64_t>(lhs->m_U);
                }
                else
                {
                    const uint64_t k_Raw = static_cast<uint64_t>(lhs->m_S);
                    const uint64_t k_Sign =
                        (k_Raw >> 63U) != 0U && k_Sh > 0U ? (~uint64_t{0} << (64U - k_Sh)) : uint64_t{0};
                    lhs->m_U = (k_Raw >> k_Sh) | k_Sign;
                    lhs->m_S = static_cast<int64_t>(lhs->m_U);
                }
            }
            else
            {
                break;
            }
        }
        return lhs;
    }

    auto ParseAdd() -> std::optional<Val>
    {
        auto lhs = ParseMul();
        if (!lhs)
        {
            return std::nullopt;
        }
        while (true)
        {
            if (Consume('+'))
            {
                auto rhs = ParseMul();
                if (!rhs)
                {
                    return std::nullopt;
                }
                if (lhs->m_IsFloat || rhs->m_IsFloat)
                {
                    const double k_Lv = lhs->m_IsFloat ? lhs->m_F
                                                       : (lhs->m_IsUnsigned ? static_cast<double>(lhs->m_U)
                                                                            : static_cast<double>(lhs->m_S));
                    const double k_Rv = rhs->m_IsFloat ? rhs->m_F
                                                       : (rhs->m_IsUnsigned ? static_cast<double>(rhs->m_U)
                                                                            : static_cast<double>(rhs->m_S));
                    lhs->m_IsFloat = true;
                    lhs->m_F = k_Lv + k_Rv;
                }
                else
                {
                    lhs->m_IsUnsigned = lhs->m_IsUnsigned || rhs->m_IsUnsigned;
                    lhs->m_IsLong = lhs->m_IsLong || rhs->m_IsLong;
                    lhs->m_IsLonglong = lhs->m_IsLonglong || rhs->m_IsLonglong;
                    lhs->m_U = (lhs->m_IsUnsigned ? lhs->m_U : static_cast<uint64_t>(lhs->m_S)) +
                               (rhs->m_IsUnsigned ? rhs->m_U : static_cast<uint64_t>(rhs->m_S));
                    lhs->m_S = static_cast<int64_t>(lhs->m_U);
                }
            }
            else if (Consume('-'))
            {
                auto rhs = ParseMul();
                if (!rhs)
                {
                    return std::nullopt;
                }
                if (lhs->m_IsFloat || rhs->m_IsFloat)
                {
                    const double k_Lv = lhs->m_IsFloat ? lhs->m_F
                                                       : (lhs->m_IsUnsigned ? static_cast<double>(lhs->m_U)
                                                                            : static_cast<double>(lhs->m_S));
                    const double k_Rv = rhs->m_IsFloat ? rhs->m_F
                                                       : (rhs->m_IsUnsigned ? static_cast<double>(rhs->m_U)
                                                                            : static_cast<double>(rhs->m_S));
                    lhs->m_IsFloat = true;
                    lhs->m_F = k_Lv - k_Rv;
                }
                else
                {
                    lhs->m_IsUnsigned = lhs->m_IsUnsigned || rhs->m_IsUnsigned;
                    lhs->m_IsLong = lhs->m_IsLong || rhs->m_IsLong;
                    lhs->m_IsLonglong = lhs->m_IsLonglong || rhs->m_IsLonglong;
                    lhs->m_U = (lhs->m_IsUnsigned ? lhs->m_U : static_cast<uint64_t>(lhs->m_S)) -
                               (rhs->m_IsUnsigned ? rhs->m_U : static_cast<uint64_t>(rhs->m_S));
                    lhs->m_S = static_cast<int64_t>(lhs->m_U);
                }
            }
            else
            {
                break;
            }
        }
        return lhs;
    }

    auto ParseMul() -> std::optional<Val>
    {
        auto lhs = ParseUnary();
        if (!lhs)
        {
            return std::nullopt;
        }
        while (Consume('*'))
        {
            auto rhs = ParseUnary();
            if (!rhs)
            {
                return std::nullopt;
            }
            if (lhs->m_IsFloat || rhs->m_IsFloat)
            {
                const double k_Lv = lhs->m_IsFloat ? lhs->m_F
                                                   : (lhs->m_IsUnsigned ? static_cast<double>(lhs->m_U)
                                                                        : static_cast<double>(lhs->m_S));
                const double k_Rv = rhs->m_IsFloat ? rhs->m_F
                                                   : (rhs->m_IsUnsigned ? static_cast<double>(rhs->m_U)
                                                                        : static_cast<double>(rhs->m_S));
                lhs->m_IsFloat = true;
                lhs->m_F = k_Lv * k_Rv;
            }
            else
            {
                lhs->m_IsUnsigned = lhs->m_IsUnsigned || rhs->m_IsUnsigned;
                lhs->m_IsLong = lhs->m_IsLong || rhs->m_IsLong;
                lhs->m_IsLonglong = lhs->m_IsLonglong || rhs->m_IsLonglong;
                lhs->m_U = (lhs->m_IsUnsigned ? lhs->m_U : static_cast<uint64_t>(lhs->m_S)) *
                           (rhs->m_IsUnsigned ? rhs->m_U : static_cast<uint64_t>(rhs->m_S));
                lhs->m_S = static_cast<int64_t>(lhs->m_U);
            }
        }
        return lhs;
    }

    auto ParseUnary() -> std::optional<Val>
    {
        if (m_Depth >= k_MaxDepth)
        {
            return std::nullopt;
        }
        ++m_Depth;
        struct Guard
        {
            unsigned& m_D;
            ~Guard()
            {
                --m_D;
            }
        };
        const Guard k_Guard{m_Depth};
        if (Consume('+'))
        {
            return ParseUnary();
        }
        if (Consume('-'))
        {
            auto v = ParseUnary();
            if (!v)
            {
                return std::nullopt;
            }
            if (v->m_IsFloat)
            {
                v->m_F = -v->m_F;
                if (!std::isfinite(v->m_F))
                {
                    return std::nullopt;
                }
            }
            else
            {
                const uint64_t k_Raw = v->m_IsUnsigned ? v->m_U : static_cast<uint64_t>(v->m_S);
                v->m_U = 0ULL - k_Raw;
                v->m_S = static_cast<int64_t>(v->m_U);
            }
            return v;
        }
        if (Consume('~'))
        {
            auto v = ParseUnary();
            if (!v || v->m_IsFloat)
            {
                return std::nullopt;
            }
            v->m_U = ~(v->m_IsUnsigned ? v->m_U : static_cast<uint64_t>(v->m_S));
            v->m_S = static_cast<int64_t>(v->m_U);
            return v;
        }
        return ParsePrimary();
    }

    auto ParsePrimary() -> std::optional<Val>
    {
        SkipWs();
        if (Consume('('))
        {
            if (m_Depth >= k_MaxDepth)
            {
                return std::nullopt;
            }
            ++m_Depth;
            struct Guard
            {
                unsigned& m_D;
                ~Guard()
                {
                    --m_D;
                }
            };
            const Guard k_Guard{m_Depth};
            auto inner = ParseOr();
            if (!inner || !Consume(')'))
            {
                return std::nullopt;
            }
            return inner;
        }
        if (m_Pos >= m_Src.size())
        {
            return std::nullopt;
        }
        const size_t k_Start = m_Pos;
        if (!std::isdigit(static_cast<unsigned char>(m_Src[m_Pos])) && m_Src[m_Pos] != '.')
        {
            return std::nullopt;
        }
        while (m_Pos < m_Src.size())
        {
            const char k_C = m_Src[m_Pos];
            if (std::isalnum(static_cast<unsigned char>(k_C)) || k_C == '.' ||
                ((k_C == '+' || k_C == '-') && m_Pos > k_Start &&
                 (m_Src[m_Pos - 1] == 'e' || m_Src[m_Pos - 1] == 'E' || m_Src[m_Pos - 1] == 'p' ||
                  m_Src[m_Pos - 1] == 'P')))
            {
                ++m_Pos;
            }
            else
            {
                break;
            }
        }
        std::string_view tok = m_Src.substr(k_Start, m_Pos - k_Start);
        const bool k_IsFloat = tok.find('.') != std::string_view::npos ||
                               ((tok.find('e') != std::string_view::npos || tok.find('E') != std::string_view::npos) &&
                                !tok.starts_with("0x") && !tok.starts_with("0X"));
        if (k_IsFloat)
        {
            if (!tok.empty() && (tok.back() == 'f' || tok.back() == 'F'))
            {
                tok.remove_suffix(1);
            }
            const std::string k_Tmp(tok);
            char* endPtr = nullptr;
            const double k_D = std::strtod(k_Tmp.c_str(), &endPtr);
            if (!endPtr || *endPtr != '\0' || !std::isfinite(k_D))
            {
                return std::nullopt;
            }
            Val v;
            v.m_IsFloat = true;
            v.m_F = k_D;
            return v;
        }

        bool unsig = false;
        bool lng = false;
        bool llng = false;
        while (!tok.empty())
        {
            const char k_Back = static_cast<char>(std::tolower(static_cast<unsigned char>(tok.back())));
            if (k_Back == 'u' && !unsig)
            {
                unsig = true;
                tok.remove_suffix(1);
            }
            else if (k_Back == 'l')
            {
                if (tok.size() >= 2 && std::tolower(static_cast<unsigned char>(tok[tok.size() - 2])) == 'l' && !llng &&
                    !lng)
                {
                    llng = true;
                    tok.remove_suffix(2);
                }
                else if (!llng && !lng)
                {
                    lng = true;
                    tok.remove_suffix(1);
                }
                else
                {
                    return std::nullopt;
                }
            }
            else
            {
                break;
            }
        }
        if (tok.empty())
        {
            return std::nullopt;
        }
        int base = 10;
        if (tok.starts_with("0x") || tok.starts_with("0X"))
        {
            base = 16;
            tok.remove_prefix(2);
        }
        else if (tok.starts_with("0b") || tok.starts_with("0B"))
        {
            base = 2;
            tok.remove_prefix(2);
        }
        else if (tok.size() > 1 && tok[0] == '0')
        {
            base = 8;
        }
        if (tok.empty())
        {
            return std::nullopt;
        }
        uint64_t parsed = 0;
        const auto [k_Ptr, k_Ec] = std::from_chars(tok.data(), tok.data() + tok.size(), parsed, base);
        if (k_Ec != std::errc() || k_Ptr != tok.data() + tok.size())
        {
            return std::nullopt;
        }
        Val v;
        v.m_IsUnsigned = unsig;
        v.m_IsLong = lng;
        v.m_IsLonglong = llng;
        v.m_U = parsed;
        v.m_S = static_cast<int64_t>(parsed);
        return v;
    }
};

class FallbackTranslator
{
public:
    FallbackTranslator(const FallbackOptions& opts, const TargetDescription& target)
        : m_Opts(opts), m_Windows(std::string_view(target.m_Os) == "windows"),
          m_Long64(!m_Windows && target.m_PointerBits == 64)
    {
    }

    [[nodiscard]]
    auto Run() -> std::expected<FallbackResult, std::string>
    {
        const std::string k_ClangBin = FindClangExecutable(m_Opts.m_ExplicitClangBin);
        if (k_ClangBin.empty())
        {
            return std::unexpected("clang AST fallback needs an absolute Clang 23 path "
                                   "(AGNI_CLANG)");
        }
        const Fs::path k_HeaderCanon = CanonicalConfinedPath(m_Opts.m_Header);

        const bool k_IsCross = std::string_view(m_Opts.m_TargetProfile) != std::string_view(HostTarget().m_Name);
        const bool k_StrictRoots = k_IsCross || !m_Opts.m_SystemIncludes.empty() || m_Opts.m_Sysroot.has_value() ||
                                   m_Opts.m_ExplicitConfine || m_Opts.m_UseClangBuiltins;
        std::vector<Fs::path> trustedSystemRoots = m_Opts.m_AllRoots;
        if (m_Opts.m_Sysroot)
        {
            trustedSystemRoots.push_back(CanonicalConfinedPath(*m_Opts.m_Sysroot));
        }
        if (!k_StrictRoots)
        {
            const std::vector<Fs::path> k_ProbeRoots = ProbeClangSystemRoots(k_ClangBin);
            trustedSystemRoots.insert(trustedSystemRoots.end(), k_ProbeRoots.begin(), k_ProbeRoots.end());
        }

        // 2. AST dump pass (-Xclang -ast-dump=json + -H for header inclusion
        // confinement).
        std::vector<std::string> baseArgs{k_ClangBin, "--no-default-config", "-x", "c", "-std=c11",
                                          "-target",  TargetTriple()};
        if (k_StrictRoots)
        {
            baseArgs.emplace_back("-nostdinc");
        }
        for (const Fs::path& dir : m_Opts.m_IncludeDirs)
        {
            baseArgs.push_back("-I" + dir.string());
        }
        for (const Fs::path& dir : m_Opts.m_SystemIncludes)
        {
            baseArgs.emplace_back("-isystem");
            baseArgs.push_back(dir.string());
        }
        if (m_Opts.m_Sysroot)
        {
            const Fs::path k_SysCanon = CanonicalConfinedPath(*m_Opts.m_Sysroot);
            baseArgs.push_back("--sysroot=" + k_SysCanon.string());
            std::error_code sysEc;
            if (const TargetDescription* td = FindTarget(m_Opts.m_TargetProfile);
                td && std::string_view(td->m_Os) == "linux")
            {
                const std::string_view k_Arch(td->m_Arch ? td->m_Arch : "");
                const std::string_view k_Env(td->m_Environment && *td->m_Environment ? td->m_Environment : "gnu");
                const std::string k_Multi =
                    (k_Arch == "arm64" || k_Arch == "aarch64")
                        ? ("aarch64-linux-" + std::string(k_Env))
                        : ((k_Arch == "x64" || k_Arch == "x86_64") ? ("x86_64-linux-" + std::string(k_Env))
                                                                   : std::string());
                if (!k_Multi.empty())
                {
                    const Fs::path k_MultiInc = k_SysCanon / "usr" / "include" / k_Multi;
                    if (Fs::is_directory(k_MultiInc, sysEc))
                    {
                        baseArgs.emplace_back("-isystem");
                        baseArgs.push_back(CanonicalConfinedPath(k_MultiInc).string());
                    }
                }
            }
            if (Fs::is_directory(k_SysCanon / "usr" / "include", sysEc))
            {
                baseArgs.emplace_back("-isystem");
                baseArgs.push_back(CanonicalConfinedPath(k_SysCanon / "usr" / "include").string());
            }
            else if (Fs::is_directory(k_SysCanon / "include", sysEc))
            {
                baseArgs.emplace_back("-isystem");
                baseArgs.push_back(CanonicalConfinedPath(k_SysCanon / "include").string());
            }
        }
        for (const std::string& def : m_Opts.m_Defines)
        {
            baseArgs.push_back("-D" + def);
        }

        std::vector<std::string> astArgs = baseArgs;
        astArgs.emplace_back("-fsyntax-only");
        astArgs.emplace_back("-Xclang");
        astArgs.emplace_back("-ast-dump=json");
        astArgs.emplace_back("-H");
        astArgs.push_back(k_HeaderCanon.string());

        const unsigned k_TimeoutMs = m_Opts.m_TimeoutSeconds * 1000U;
        auto astProc = TryCaptureProcess(astArgs, size_t{64} * 1024 * 1024, false, k_TimeoutMs);
        if (!astProc)
        {
            return std::unexpected("clang AST fallback failed to launch: " + astProc.error());
        }

        // Security: inspect `-H` header inclusion trace BEFORE checking exit_code /
        // echoing compiler stderr so a rejected external header never leaks
        // diagnostics from outside files.
        std::vector<Fs::path> openedUserFiles{k_HeaderCanon};
        std::set<std::pair<size_t, std::string>> manifestInside;
        RecordManifestInput(k_HeaderCanon, manifestInside);
        {
            std::istringstream errStream(astProc->m_Err);
            std::string line;
            while (std::getline(errStream, line))
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                size_t dots = 0;
                while (dots < line.size() && line[dots] == '.')
                {
                    ++dots;
                }
                if (dots == 0 || dots >= line.size() || line[dots] != ' ')
                {
                    continue;
                }
                const Fs::path k_IncCanon = CanonicalConfinedPath(Fs::path(line.substr(dots + 1)));
                if (k_IncCanon.empty() || !PathWithinAnyRoot(k_IncCanon, trustedSystemRoots))
                {
                    return std::unexpected("header opens a file outside the declared include roots: " +
                                           line.substr(dots + 1));
                }
                if (PathWithinAnyRoot(k_IncCanon, m_Opts.m_BoundRoots))
                {
                    openedUserFiles.push_back(k_IncCanon);
                }
                RecordManifestInput(k_IncCanon, manifestInside);
            }
        }
        if (astProc->m_ExitCode != 0)
        {
            return std::unexpected("clang AST fallback failed parsing header:\n" + astProc->m_Err);
        }

        // 3. Macro pass (-E -dM).
        std::vector<std::string> macroArgs = baseArgs;
        macroArgs.emplace_back("-E");
        macroArgs.emplace_back("-dM");
        macroArgs.push_back(k_HeaderCanon.string());
        auto macroProc = TryCaptureProcess(macroArgs, size_t{16} * 1024 * 1024, false, k_TimeoutMs);
        if (!macroProc)
        {
            return std::unexpected(macroProc.error());
        }
        if (macroProc->m_ExitCode != 0)
        {
            return std::unexpected("clang -E -dM macro pass failed:\n" + macroProc->m_Err);
        }

        // 4. Parse AST JSON.
        Agni::Protocol::JsonLimits jlim;
        jlim.m_MaxDepth = 256;
        jlim.m_MaxString = size_t{32} * 1024 * 1024;
        jlim.m_MaxArray = 500000;
        jlim.m_MaxMembers = 16384;
        jlim.m_MaxNodes = 5000000;
        auto tuOutcome = Agni::Protocol::TryParseJson(astProc->m_Out, jlim);
        if (!tuOutcome.m_Value)
        {
            return std::unexpected(tuOutcome.m_Error);
        }
        const Agni::Protocol::Json& tu = *tuOutcome.m_Value;
        const Agni::Protocol::Json* inner = tu.Get("inner");
        if (!inner || !inner->IsArray())
        {
            return std::unexpected("clang AST JSON missing top-level inner array");
        }

        CollectAst(*inner);
        CollectMacros(macroProc->m_Out, openedUserFiles);

        // Emit incomplete forward structs as opaque only if no complete definition
        // appeared.
        for (const std::string& tag : m_OpaqueOrder)
        {
            if (!m_CompleteRecords.contains(tag))
            {
                const std::string k_Cname = FbAgniName(tag);
                if (Claim(k_Cname, "opaque", tag))
                {
                    m_Items.push_back("pub c opaque " + k_Cname + ";\n");
                }
            }
        }

        if (!m_Collisions.empty())
        {
            return std::unexpected("Agni name collisions in clang fallback:\n" + m_Collisions.front());
        }

        const std::string k_CxOutput = RenderCx();
        std::vector<ManifestInput> inputs;
        std::vector<ManifestLookup> lookups;
        bool lookupsComplete = true;
        bool cacheable = true;
        for (const auto& [k_RootIdx, k_Rel] : manifestInside)
        {
            const BoundedRead k_Br = ReadBounded(m_Opts.m_AllRoots[k_RootIdx] / Fs::path(k_Rel), k_HeaderMaxBytes);
            if (k_Br.m_Status != BoundedRead::Status::Ok || !SafeRelativePath(k_Rel))
            {
                cacheable = false;
                lookupsComplete = false;
                continue;
            }
            if (!CollectHeaderLookups(k_Br.m_Text, k_RootIdx, k_Rel, m_Opts.m_AllRoots, lookups))
            {
                lookupsComplete = false;
            }
            inputs.push_back({k_RootIdx, k_Rel, TextDigest(k_Br.m_Text)});
        }
        if (!lookupsComplete)
        {
            cacheable = false;
        }

        const std::string k_ClangVer = "clang AST fallback";
        std::ostringstream man;
        man << "# Generated by " << k_ToolName << " bind-c. Do not edit.\n"
            << "schema_version = " << k_ManifestSchemaVersion << "\n"
            << "generator = " << k_GeneratorVersion << "\n"
            << "target = " << TomlQuote(m_Opts.m_TargetProfile) << "\n"
            << "triple = " << TomlQuote(TargetTriple()) << "\n"
            << "module = " << TomlQuote(m_Opts.m_Module) << "\n"
            << "clang = " << TomlQuote(k_ClangVer) << "\n"
            << "key = "
            << TomlQuote(!cacheable ? std::string(64, '0')
                                    : (m_Opts.m_RequestKeyOverride.empty() ? ComputeFallbackCacheKey(inputs)
                                                                           : m_Opts.m_RequestKeyOverride))
            << "\n"
            << "options = " << TomlQuote(m_Opts.m_OptionsDigest) << "\n"
            << "output = " << TomlQuote(TextDigest(k_CxOutput)) << "\n";
        const std::string k_LookupsToml = FormatManifestLookups(lookups, lookupsComplete, m_Opts.m_AllRoots.size());
        std::string lookupsHeader;
        std::string lookupsTables;
        if (!k_LookupsToml.empty())
        {
            const size_t k_Nl = k_LookupsToml.find('\n');
            lookupsHeader = k_LookupsToml.substr(0, k_Nl + 1);
            lookupsTables = k_LookupsToml.substr(k_Nl + 1);
        }
        man << lookupsHeader;
        for (const ManifestInput& in : inputs)
        {
            man << "\n[[input]]\nroot = " << in.m_Root << "\npath = " << TomlQuote(in.m_Path)
                << "\ndigest = " << TomlQuote(in.m_Digest) << "\n";
        }
        man << lookupsTables;
        for (const ManifestSkip& sk : m_Skips)
        {
            man << "\n[[skipped]]\nkind = " << TomlQuote(sk.m_Kind) << "\nname = " << TomlQuote(sk.m_Name)
                << "\nreason = " << TomlQuote(sk.m_Reason) << "\n";
        }
        return FallbackResult{k_CxOutput, man.str(), m_Skips};
    }

private:
    const FallbackOptions& m_Opts;
    bool m_Windows;
    bool m_Long64;
    Fs::path m_CurFile;
    std::vector<std::string> m_Items;
    std::vector<std::string> m_Constants;
    std::vector<std::string> m_SkippedLines;
    std::vector<ManifestSkip> m_Skips;
    std::vector<std::string> m_Collisions;
    std::map<std::string, std::string> m_Names;
    std::map<std::string, std::string> m_EnumConstValues;
    std::set<std::string> m_CompleteRecords;
    std::vector<std::string> m_OpaqueOrder;
    std::map<std::string, Agni::Protocol::Json> m_AnonRecords;
    std::map<std::string, std::string> m_Typedefs;
    std::set<std::string> m_SeenFns;
    bool m_UsesCstr = false;

    [[nodiscard]]
    auto TargetTriple() const -> std::string
    {
        const TargetDescription* td = FindTarget(m_Opts.m_TargetProfile);
        return td ? std::string(td->m_LlvmTriple) : std::string("x86_64-unknown-linux-gnu");
    }

    [[nodiscard]]
    auto ProbeClangSystemRoots(const std::string& clangBin) const -> std::vector<Fs::path>
    {
        std::vector<Fs::path> res;
        const std::vector<std::string> k_Args{
            clangBin, "--no-default-config", "-x", "c", "-target", TargetTriple(), "-E", "-Wp,-v", "-"};
        const std::string k_EmptyIn;
        const auto k_Out = TryCaptureProcess(k_Args, size_t{1024} * 1024, false, 15000, &k_EmptyIn);
        if (!k_Out)
        {
            return res;
        }
        std::istringstream iss(k_Out->m_Err);
        std::string line;
        bool inList = false;
        while (std::getline(iss, line))
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (line.find("#include <...> search starts here:") != std::string::npos)
            {
                inList = true;
                continue;
            }
            if (inList)
            {
                if (line.find("End of search list.") != std::string::npos)
                {
                    break;
                }
                const std::string k_Trimmed = TrimCopy(line);
                if (!k_Trimmed.empty())
                {
                    const Fs::path k_P = CanonicalConfinedPath(Fs::path(k_Trimmed));
                    if (!k_P.empty())
                    {
                        res.push_back(k_P);
                    }
                }
            }
        }
        return res;
    }

    void RecordManifestInput(const Fs::path& fileCanon, std::set<std::pair<size_t, std::string>>& out) const
    {
        for (size_t i = 0; i < m_Opts.m_AllRoots.size(); ++i)
        {
            if (PathWithinRoot(fileCanon, m_Opts.m_AllRoots[i]))
            {
                out.emplace(i, fileCanon.lexically_relative(m_Opts.m_AllRoots[i]).generic_string());
                return;
            }
        }
    }

    [[nodiscard]]
    auto ComputeFallbackCacheKey(const std::vector<ManifestInput>& inputs) const -> std::string
    {
        Hasher h;
        const auto k_F = [&](std::string_view v)
        {
            h.Update(std::to_string(v.size()));
            h.Update(":");
            h.Update(v);
        };
        k_F("agni-clang-fb-1");
        k_F(std::to_string(k_GeneratorVersion));
        k_F(m_Opts.m_TargetProfile);
        k_F(m_Opts.m_Module);
        k_F(m_Opts.m_OptionsDigest);
        k_F(std::to_string(inputs.size()));
        for (const ManifestInput& in : inputs)
        {
            k_F(std::to_string(in.m_Root));
            k_F(in.m_Path);
            k_F(in.m_Digest);
        }
        return h.GetHexDigest();
    }

    void AddSkip(std::string_view kind, std::string_view name, std::string_view reason)
    {
        m_Skips.push_back({std::string(kind), std::string(name), std::string(reason)});
        m_SkippedLines.push_back(std::string(kind) + " " + std::string(name) + ": " + std::string(reason));
    }

    auto Claim(const std::string& agniId, std::string_view kind, std::string_view cName) -> bool
    {
        const std::string k_Label = std::string(kind) + " `" + std::string(cName) + "`";
        const auto [k_It, k_Inserted] = m_Names.emplace(agniId, k_Label);
        if (!k_Inserted)
        {
            m_Collisions.push_back("E0611: " + k_Label + " collides with " + k_It->second + " as Agni name `" + agniId +
                                   "`");
            return false;
        }
        return true;
    }

    void UpdateLocFile(const Agni::Protocol::Json& node)
    {
        const Agni::Protocol::Json* loc = node.Get("loc");
        if (!loc || !loc->IsObject())
        {
            return;
        }
        const Agni::Protocol::Json* expansion = loc->Get("expansionLoc");
        const Agni::Protocol::Json* targetLoc = (expansion && expansion->IsObject()) ? expansion : loc;
        if (const std::string* file = targetLoc->StringAt("file"))
        {
            m_CurFile = CanonicalConfinedPath(Fs::path(*file));
        }
    }

    [[nodiscard]]
    auto CurIsBound() const -> bool
    {
        return !m_CurFile.empty() && PathWithinAnyRoot(m_CurFile, m_Opts.m_BoundRoots);
    }

    auto MapQualType(std::string_view rawQt, bool isSig, std::string& reasonOut) const -> std::string
    {
        std::string qt = TrimCopy(rawQt);
        // Strip outer array param decay `[N]` if present cleanly.
        if (qt.find("va_list") != std::string::npos || qt.find("__builtin_va_list") != std::string::npos)
        {
            reasonOut = "va_list parameters are not supported";
            return {};
        }
        if (qt == "long double")
        {
            reasonOut = "C type long double has no Agni binding yet";
            return {};
        }
        if (qt == "void")
        {
            return "void";
        }
        if (qt == "_Bool" || qt == "bool")
        {
            return "c_bool";
        }
        if (qt == "char" || qt == "const char")
        {
            return "c_char";
        }
        if (qt == "signed char" || qt == "const signed char")
        {
            return "c_schar";
        }
        if (qt == "unsigned char" || qt == "const unsigned char")
        {
            return "c_uchar";
        }
        if (qt == "short" || qt == "const short")
        {
            return "c_short";
        }
        if (qt == "unsigned short" || qt == "const unsigned short")
        {
            return "c_ushort";
        }
        if (qt == "int" || qt == "const int")
        {
            return "c_int";
        }
        if (qt == "unsigned int" || qt == "const unsigned int")
        {
            return "c_uint";
        }
        if (qt == "long" || qt == "const long")
        {
            return "c_long";
        }
        if (qt == "unsigned long" || qt == "const unsigned long")
        {
            return "c_ulong";
        }
        if (qt == "long long" || qt == "const long long")
        {
            return "c_longlong";
        }
        if (qt == "unsigned long long" || qt == "const unsigned long long")
        {
            return "c_ulonglong";
        }
        if (qt == "__int128" || qt == "const __int128")
        {
            return "i128";
        }
        if (qt == "unsigned __int128" || qt == "const unsigned __int128")
        {
            return "u128";
        }
        if (qt == "float" || qt == "const float")
        {
            return "f32";
        }
        if (qt == "double" || qt == "const double")
        {
            return "f64";
        }
        if (qt == "size_t" || qt == "const size_t")
        {
            return "c_size";
        }
        if (qt == "ptrdiff_t" || qt == "const ptrdiff_t")
        {
            return "c_ptrdiff";
        }
        if (qt == "intptr_t")
        {
            return "isize";
        }
        if (qt == "uintptr_t")
        {
            return "usize";
        }
        if (qt == "int8_t" || qt == "int16_t" || qt == "int32_t" || qt == "int64_t" || qt == "uint8_t" ||
            qt == "uint16_t" || qt == "uint32_t" || qt == "uint64_t")
        {
            return std::string(qt.front() == 'u' ? "u" : "i") +
                   qt.substr(qt.front() == 'u' ? 4 : 3, qt.size() - (qt.front() == 'u' ? 6 : 5));
        }

        // Pointer type: e.g., "const char *", "struct Foo *", "const int **", "int
        // *const *".
        if (qt.ends_with('*'))
        {
            std::string inner = TrimCopy(std::string_view(qt).substr(0, qt.size() - 1));
            bool isConst = false;
            const bool k_HasInnerPtr = inner.find('*') != std::string::npos;
            if (!k_HasInnerPtr && inner.starts_with("const "))
            {
                isConst = true;
                inner = TrimCopy(std::string_view(inner).substr(6));
            }
            else if (inner.ends_with(" const"))
            {
                isConst = true;
                inner = TrimCopy(std::string_view(inner).substr(0, inner.size() - 6));
            }
            const std::string k_Pointee = MapQualType(inner, false, reasonOut);
            if (k_Pointee.empty())
            {
                return {};
            }
            const std::string k_Wrapped = k_Pointee.starts_with("const ") ? ("(" + k_Pointee + ")") : k_Pointee;
            std::string base = isConst ? ("const " + k_Wrapped + "*") : (k_Wrapped + "*");
            if (isSig)
            {
                return isConst ? ("(" + base + ")?") : (base + "?");
            }
            return base;
        }

        // Array parameter decay "const float[4]" or "int[4]" when in signature:
        if (isSig && qt.ends_with(']'))
        {
            const size_t k_Lb = qt.find('[');
            if (k_Lb != std::string::npos)
            {
                std::string elem = TrimCopy(std::string_view(qt).substr(0, k_Lb));
                bool isConst = false;
                if (elem.find('*') == std::string::npos && elem.starts_with("const "))
                {
                    isConst = true;
                    elem = TrimCopy(std::string_view(elem).substr(6));
                }
                const std::string k_MappedElem = MapQualType(elem, false, reasonOut);
                if (!k_MappedElem.empty())
                {
                    return isConst ? ("(const " + k_MappedElem + "*)?") : (k_MappedElem + "*?");
                }
            }
        }

        // Fixed field array "T[M][N]" -> in Agni `T[N][M]` (outer C dim [M] wraps
        // inner `T[N]`).
        if (!isSig && qt.ends_with(']'))
        {
            const size_t k_Lb = qt.find('[');
            const size_t k_Rb = k_Lb != std::string::npos ? qt.find(']', k_Lb + 1) : std::string::npos;
            if (k_Lb != std::string::npos && k_Rb != std::string::npos)
            {
                const std::string_view k_Dim = TrimView(std::string_view(qt).substr(k_Lb + 1, k_Rb - k_Lb - 1));
                const std::string k_ElemQt = qt.substr(0, k_Lb) + qt.substr(k_Rb + 1);
                const std::string k_MappedElem = MapQualType(k_ElemQt, false, reasonOut);
                if (!k_MappedElem.empty() && !k_Dim.empty())
                {
                    return k_MappedElem.ends_with('?') ? ("(" + k_MappedElem + ")[" + std::string(k_Dim) + "]")
                                                       : (k_MappedElem + "[" + std::string(k_Dim) + "]");
                }
            }
        }

        if (qt.starts_with("const "))
        {
            qt = TrimCopy(std::string_view(qt).substr(6));
        }
        if (qt.starts_with("struct "))
        {
            qt = TrimCopy(std::string_view(qt).substr(7));
        }
        else if (qt.starts_with("union "))
        {
            qt = TrimCopy(std::string_view(qt).substr(6));
        }
        else if (qt.starts_with("enum "))
        {
            qt = TrimCopy(std::string_view(qt).substr(5));
        }
        if (FbAsciiCId(qt))
        {
            std::string cname = FbAgniName(qt);
            if (isSig && m_Typedefs.contains(cname))
            {
                return m_Typedefs.at(cname);
            }
            return cname;
        }
        reasonOut = "unsupported C type spelling `" + std::string(rawQt) + "`";
        return {};
    }

    auto FnProtoFromNode(const Agni::Protocol::Json& proto, std::string& reasonOut) const -> std::string
    {
        const Agni::Protocol::Json* inner = proto.Get("inner");
        if (!inner || !inner->IsArray() || inner->Items().empty())
        {
            reasonOut = "function prototype missing return type";
            return {};
        }
        const Agni::Protocol::Json& retNode = inner->Items()[0];
        const std::string* retQt = nullptr;
        if (const Agni::Protocol::Json* ty = retNode.Get("type"))
        {
            retQt = ty->StringAt("qualType");
        }
        if (!retQt)
        {
            reasonOut = "function prototype missing return qualType";
            return {};
        }
        const std::string k_RetMapped = MapQualType(*retQt, true, reasonOut);
        if (k_RetMapped.empty())
        {
            return {};
        }
        std::string out = "extern C fn(";
        for (size_t i = 1; i < inner->Items().size(); ++i)
        {
            if (i > 1)
            {
                out += ", ";
            }
            const Agni::Protocol::Json* pty = inner->Items()[i].Get("type");
            const std::string* pqt = pty ? pty->StringAt("qualType") : nullptr;
            if (!pqt)
            {
                reasonOut = "function prototype parameter missing type";
                return {};
            }
            const std::string k_Pm = MapQualType(*pqt, true, reasonOut);
            if (k_Pm.empty())
            {
                return {};
            }
            out += k_Pm;
        }
        out += ')';
        if (k_RetMapped != "void")
        {
            out += ": " + k_RetMapped;
        }
        return out;
    }

    void CollectAst(const Agni::Protocol::Json& nodes)
    {
        for (const Agni::Protocol::Json& node : nodes.Items())
        {
            if (!node.IsObject())
            {
                continue;
            }
            UpdateLocFile(node);
            if (node.Get("isImplicit") && node.Get("isImplicit")->AsBoolean())
            {
                continue;
            }
            if (!CurIsBound())
            {
                continue;
            }
            const std::string* kind = node.StringAt("kind");
            if (!kind)
            {
                continue;
            }
            if (*kind == "RecordDecl")
            {
                HandleRecord(node);
            }
            else if (*kind == "EnumDecl")
            {
                HandleEnum(node);
            }
            else if (*kind == "TypedefDecl")
            {
                HandleTypedef(node);
            }
            else if (*kind == "FunctionDecl")
            {
                HandleFunction(node);
            }
        }
    }

    void HandleRecord(const Agni::Protocol::Json& node, std::string_view typedefAlias = {})
    {
        const std::string* namePtr = node.StringAt("name");
        const std::string k_Name =
            (!typedefAlias.empty()) ? std::string(typedefAlias) : (namePtr ? *namePtr : std::string{});
        if (k_Name.empty())
        {
            if (const std::string* idPtr = node.StringAt("id"))
            {
                m_AnonRecords.emplace(*idPtr, node);
            }
            return;
        }
        const std::string* tag = node.StringAt("tagUsed");
        const std::string k_TagKw = (tag && *tag == "union") ? "union" : "struct";
        const bool k_IsDef = node.Get("completeDefinition") && node.Get("completeDefinition")->AsBoolean();
        if (!k_IsDef)
        {
            if (!m_CompleteRecords.contains(k_Name) &&
                std::find(m_OpaqueOrder.begin(), m_OpaqueOrder.end(), k_Name) == m_OpaqueOrder.end())
            {
                m_OpaqueOrder.push_back(k_Name);
            }
            return;
        }
        const std::string k_Cname = FbAgniName(k_Name);
        if (!m_CompleteRecords.insert(k_Name).second)
        {
            return;
        }
        std::ostringstream os;
        os << "pub c " << k_TagKw << " " << k_Cname;
        if (k_TagKw == "struct")
        {
            os << ": Copy";
        }
        os << " {\n";
        if (const Agni::Protocol::Json* inner = node.Get("inner"); inner && inner->IsArray())
        {
            for (const Agni::Protocol::Json& member : inner->Items())
            {
                const std::string* mkind = member.StringAt("kind");
                if (!mkind)
                {
                    continue;
                }
                if (*mkind == "PackedAttr")
                {
                    AddSkip(k_TagKw, k_Name, "packed record unsupported in clang AST fallback");
                    return;
                }
                if (*mkind != "FieldDecl")
                {
                    continue;
                }
                if (member.Get("isBitfield") && member.Get("isBitfield")->AsBoolean())
                {
                    AddSkip(k_TagKw, k_Name, "bit-field records unsupported in clang AST fallback");
                    return;
                }
                const std::string* fname = member.StringAt("name");
                const Agni::Protocol::Json* fty = member.Get("type");
                const std::string* fqt = fty ? fty->StringAt("qualType") : nullptr;
                if (!fname || fname->empty() || !fqt)
                {
                    AddSkip(k_TagKw, k_Name, "anonymous or untyped record member");
                    return;
                }
                std::string reason;
                const std::string k_Mapped = MapQualType(*fqt, false, reason);
                if (k_Mapped.empty())
                {
                    AddSkip(k_TagKw, k_Name, reason);
                    return;
                }
                os << "    pub " << FbAgniName(*fname) << ": " << k_Mapped << ";\n";
            }
        }
        os << "}\n";
        if (Claim(k_Cname, k_TagKw, k_Name))
        {
            m_Items.push_back(os.str());
        }
    }

    void HandleEnum(const Agni::Protocol::Json& node)
    {
        const std::string* namePtr = node.StringAt("name");
        const std::string k_RawName = namePtr ? *namePtr : "";
        std::string underlying = m_Windows ? "c_int" : "c_uint";
        if (const Agni::Protocol::Json* fut = node.Get("fixedUnderlyingType"))
        {
            if (const std::string* fqt = fut->StringAt("qualType"))
            {
                std::string r;
                const std::string k_Mapped = MapQualType(*fqt, false, r);
                if (!k_Mapped.empty())
                {
                    underlying = k_Mapped;
                }
            }
        }
        std::vector<std::pair<std::string, std::string>> entries;
        int64_t nextVal = 0;
        if (const Agni::Protocol::Json* inner = node.Get("inner"); inner && inner->IsArray())
        {
            for (const Agni::Protocol::Json& ec : inner->Items())
            {
                const std::string* ekind = ec.StringAt("kind");
                if (!ekind || *ekind != "EnumConstantDecl")
                {
                    continue;
                }
                const std::string* ename = ec.StringAt("name");
                if (!ename || ename->empty())
                {
                    continue;
                }
                std::string valText = std::to_string(nextVal);
                if (const Agni::Protocol::Json* cInner = ec.Get("inner");
                    cInner && cInner->IsArray() && !cInner->Items().empty())
                {
                    if (const std::string* ev = cInner->Items()[0].StringAt("value"))
                    {
                        valText = *ev;
                        int64_t parsed = 0;
                        const auto [k_P, k_Err] = std::from_chars(ev->data(), ev->data() + ev->size(), parsed);
                        if (k_Err == std::errc() && k_P == ev->data() + ev->size())
                        {
                            nextVal = parsed;
                            if (parsed < 0)
                            {
                                underlying = "c_int";
                            }
                        }
                    }
                }
                ++nextVal;
                entries.emplace_back(*ename, valText);
            }
        }
        if (entries.empty())
        {
            return;
        }
        if (k_RawName.empty())
        {
            for (const auto& [k_Ename, k_Val] : entries)
            {
                const std::string k_Cname = FbAgniName(k_Ename);
                if (Claim(k_Cname, "constant", k_Ename))
                {
                    m_EnumConstValues[k_Cname] = k_Val;
                    std::string decl = "pub const ";
                    decl += k_Cname;
                    decl += ": ";
                    decl += underlying;
                    decl += " = ";
                    decl += k_Val;
                    decl += ";\n";
                    m_Constants.push_back(std::move(decl));
                }
            }
            return;
        }
        const std::string k_Cname = FbAgniName(k_RawName);
        if (!Claim(k_Cname, "enum", k_RawName))
        {
            return;
        }
        std::ostringstream os;
        os << "pub c enum " << k_Cname << ": " << underlying << " {\n";
        for (const auto& [k_Ename, k_Val] : entries)
        {
            os << "    " << FbAgniName(k_Ename) << " = " << k_Val << ",\n";
        }
        os << "}\n";
        m_Items.push_back(os.str());
    }

    void HandleTypedef(const Agni::Protocol::Json& node)
    {
        const std::string* namePtr = node.StringAt("name");
        const Agni::Protocol::Json* ty = node.Get("type");
        const std::string* qt = ty ? ty->StringAt("qualType") : nullptr;
        if (!namePtr || namePtr->empty() || !qt)
        {
            return;
        }
        const std::string k_RawName = *namePtr;
        const std::string k_Cname = FbAgniName(k_RawName);
        // Check PointerType -> ParenType -> FunctionProtoType inside `inner` for fn
        // pointers.
        if (const Agni::Protocol::Json* inner = node.Get("inner"); inner && inner->IsArray() && !inner->Items().empty())
        {
            const Agni::Protocol::Json* cur = &inner->Items()[0];
            if (cur->StringAt("kind") && *cur->StringAt("kind") == "PointerType")
            {
                if (const Agni::Protocol::Json* pi = cur->Get("inner"); pi && pi->IsArray() && !pi->Items().empty())
                {
                    const Agni::Protocol::Json* p0 = &pi->Items()[0];
                    if (p0->StringAt("kind") && *p0->StringAt("kind") == "ParenType")
                    {
                        if (const Agni::Protocol::Json* ppi = p0->Get("inner");
                            ppi && ppi->IsArray() && !ppi->Items().empty() && ppi->Items()[0].StringAt("kind") &&
                            *ppi->Items()[0].StringAt("kind") == "FunctionProtoType")
                        {
                            std::string reason;
                            const std::string k_FnSig = FnProtoFromNode(ppi->Items()[0], reason);
                            if (k_FnSig.empty())
                            {
                                AddSkip("typedef", k_RawName, reason);
                                return;
                            }
                            if (Claim(k_Cname, "typedef", k_RawName))
                            {
                                m_Typedefs[k_Cname] = k_Cname + "?";
                                m_Items.push_back("pub type " + k_Cname + " = " + k_FnSig + ";\n");
                            }
                            return;
                        }
                    }
                }
            }
        }

        // Bind `typedef struct { ... } Name;` anonymous record if inner RecordType
        // refers to one.
        if (const Agni::Protocol::Json* inner = node.Get("inner"); inner && inner->IsArray() && !inner->Items().empty())
        {
            const Agni::Protocol::Json& first = inner->Items()[0];
            if (first.StringAt("kind") && *first.StringAt("kind") == "RecordType")
            {
                if (const Agni::Protocol::Json* decl = first.Get("decl"))
                {
                    if (const std::string* did = decl->StringAt("id"))
                    {
                        if (const auto k_AnonIt = m_AnonRecords.find(*did); k_AnonIt != m_AnonRecords.end())
                        {
                            HandleRecord(k_AnonIt->second, k_RawName);
                            m_AnonRecords.erase(k_AnonIt);
                            return;
                        }
                    }
                }
            }
        }

        // Redundant `typedef struct Foo Foo;` already bound (or skipped RecordDecl
        // -> avoid cyclic `pub type Foo = Foo;`).
        std::string stripped = *qt;
        if (stripped.starts_with("struct "))
        {
            stripped = stripped.substr(7);
        }
        else if (stripped.starts_with("union "))
        {
            stripped = stripped.substr(6);
        }
        else if (stripped.starts_with("enum "))
        {
            stripped = stripped.substr(5);
        }
        if (stripped == k_RawName)
        {
            if (!m_Names.contains(k_Cname))
            {
                AddSkip("typedef", k_RawName, "unbound or anonymous tag typedef");
            }
            return;
        }
        std::string reason;
        const std::string k_Mapped = MapQualType(*qt, false, reason);
        if (k_Mapped.empty())
        {
            AddSkip("typedef", k_RawName, reason);
            return;
        }
        if (Claim(k_Cname, "typedef", k_RawName))
        {
            m_Items.push_back("pub type " + k_Cname + " = " + k_Mapped + ";\n");
        }
    }

    void HandleFunction(const Agni::Protocol::Json& node)
    {
        const std::string* namePtr = node.StringAt("name");
        if (!namePtr || namePtr->empty())
        {
            return;
        }
        const std::string k_RawName = *namePtr;
        if (const std::string* sc = node.StringAt("storageClass"); sc && *sc == "static")
        {
            AddSkip("function", k_RawName, "no external linkage (static / inline)");
            return;
        }
        if (node.Get("inline") && node.Get("inline")->AsBoolean())
        {
            AddSkip("function", k_RawName, "no external linkage (static / inline)");
            return;
        }
        if (node.Get("variadic") && node.Get("variadic")->AsBoolean())
        {
            AddSkip("function", k_RawName, "variadic functions are not supported by bind-c");
            return;
        }
        if (!m_SeenFns.insert(k_RawName).second)
        {
            return;
        }
        const Agni::Protocol::Json* ty = node.Get("type");
        const std::string* qt = ty ? ty->StringAt("qualType") : nullptr;
        if (!qt)
        {
            AddSkip("function", k_RawName, "missing function type spelling");
            return;
        }
        // Extract return type spelling cleanly before top-level argument `(`;
        // reject fn-ptr returns such as `int (*(int))(double)` where `(*` sits at
        // the return position.
        const size_t k_OpenP = qt->find('(');
        if (k_OpenP == std::string::npos)
        {
            AddSkip("function", k_RawName, "malformed function type spelling");
            return;
        }
        if (k_OpenP + 1 < qt->size() && (*qt)[k_OpenP + 1] == '*')
        {
            AddSkip("function", k_RawName, "function-pointer return type unsupported in clang AST fallback");
            return;
        }
        std::string reason;
        const std::string k_RetMapped = MapQualType(std::string_view(*qt).substr(0, k_OpenP), true, reason);
        if (k_RetMapped.empty())
        {
            AddSkip("function", k_RawName, reason);
            return;
        }
        std::vector<std::pair<std::string, std::string>> params;
        if (const Agni::Protocol::Json* inner = node.Get("inner"); inner && inner->IsArray())
        {
            size_t argIdx = 0;
            for (const Agni::Protocol::Json& child : inner->Items())
            {
                if (!child.StringAt("kind") || *child.StringAt("kind") != "ParmVarDecl")
                {
                    continue;
                }
                const std::string* pname = child.StringAt("name");
                const Agni::Protocol::Json* pty = child.Get("type");
                const std::string* pqt = pty ? pty->StringAt("qualType") : nullptr;
                if (!pqt)
                {
                    AddSkip("function", k_RawName, "parameter missing type");
                    return;
                }
                const std::string k_Pm = MapQualType(*pqt, true, reason);
                if (k_Pm.empty())
                {
                    AddSkip("function", k_RawName, reason);
                    return;
                }
                const std::string k_ArgName =
                    (pname && !pname->empty()) ? FbAgniName(*pname) : ("arg" + std::to_string(argIdx));
                params.emplace_back(k_ArgName, k_Pm);
                ++argIdx;
            }
        }
        std::string agniFn = k_RawName;
        if (!m_Opts.m_StripPrefix.empty() && agniFn.starts_with(m_Opts.m_StripPrefix) &&
            agniFn.size() > m_Opts.m_StripPrefix.size())
        {
            agniFn = agniFn.substr(m_Opts.m_StripPrefix.size());
        }
        agniFn = FbAgniName(agniFn);
        if (!Claim(agniFn, "function", k_RawName))
        {
            return;
        }
        std::ostringstream os;
        if (agniFn != k_RawName)
        {
            os << "@link::name(" << TomlQuote(k_RawName) << ")\n";
        }
        os << "pub extern C fn " << agniFn << "(";
        for (size_t i = 0; i < params.size(); ++i)
        {
            if (i > 0)
            {
                os << ", ";
            }
            os << params[i].first << ": " << params[i].second;
        }
        os << ")";
        if (k_RetMapped != "void")
        {
            os << ": " << k_RetMapped;
        }
        os << ";\n";
        m_Items.push_back(os.str());
    }

    void CollectMacros(const std::string& dmOutput, const std::vector<Fs::path>& userHeaders)
    {
        std::set<std::string> userMacroNames;
        std::set<std::string> visited;
        for (const Fs::path& hdr : userHeaders)
        {
            if (!visited.insert(hdr.generic_string()).second)
            {
                continue;
            }
            const BoundedRead k_Br = ReadBounded(hdr, k_HeaderMaxBytes);
            if (k_Br.m_Status != BoundedRead::Status::Ok)
            {
                continue;
            }
            std::istringstream iss(k_Br.m_Text);
            std::string hdrLine;
            while (std::getline(iss, hdrLine))
            {
                const std::string k_Tr = TrimCopy(hdrLine);
                if (!k_Tr.starts_with('#'))
                {
                    continue;
                }
                std::string_view rest = TrimView(std::string_view(k_Tr).substr(1));
                if (!rest.starts_with("define"))
                {
                    continue;
                }
                rest = rest.substr(6);
                if (!rest.empty() && (rest[0] == ' ' || rest[0] == '\t'))
                {
                    rest = TrimView(rest);
                    size_t nend = 0;
                    while (nend < rest.size() &&
                           (std::isalnum(static_cast<unsigned char>(rest[nend])) || rest[nend] == '_'))
                    {
                        ++nend;
                    }
                    if (nend > 0)
                    {
                        userMacroNames.emplace(rest.substr(0, nend));
                    }
                }
            }
        }

        std::istringstream dm(dmOutput);
        std::string line;
        while (std::getline(dm, line))
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (!line.starts_with("#define "))
            {
                continue;
            }
            const std::string_view k_Rest = std::string_view(line).substr(8);
            size_t nend = 0;
            while (nend < k_Rest.size() &&
                   (std::isalnum(static_cast<unsigned char>(k_Rest[nend])) || k_Rest[nend] == '_'))
            {
                ++nend;
            }
            if (nend == 0)
            {
                continue;
            }
            const std::string k_Name(k_Rest.substr(0, nend));
            if (!userMacroNames.contains(k_Name))
            {
                continue;
            }
            if (nend < k_Rest.size() && k_Rest[nend] == '(')
            {
                AddSkip("macro", k_Name, "function-like macros are not bound");
                continue;
            }
            const std::string k_Body = TrimCopy(k_Rest.substr(nend));
            if (k_Body.empty())
            {
                continue; // empty guard macro
            }
            if (!FbAsciiCId(k_Name))
            {
                AddSkip("macro", k_Name, "name is not an ASCII C identifier");
                continue;
            }
            if (m_Opts.m_StringMacros)
            {
                std::string_view strBody = k_Body;
                if (strBody.size() >= 2 && strBody.front() == '(' && strBody.back() == ')')
                {
                    strBody = TrimView(strBody.substr(1, strBody.size() - 2));
                }
                if (const auto k_Decoded = DecodeCStringTokenSequence(strBody))
                {
                    if (const auto k_Encoded = EncodeCLiteralBody(*k_Decoded))
                    {
                        const std::string k_Cname = FbAgniName(k_Name);
                        if (Claim(k_Cname, "macro", k_Name))
                        {
                            m_UsesCstr = true;
                            m_Constants.push_back("pub const " + k_Cname + ": CStr = c\"" + *k_Encoded + "\";\n");
                        }
                        continue;
                    }
                }
            }
            if (const auto k_Val = MacroConstEval::Evaluate(k_Body))
            {
                const std::string k_Cname = FbAgniName(k_Name);
                if (k_Val->m_IsFloat)
                {
                    if (!std::isfinite(k_Val->m_F))
                    {
                        AddSkip("macro", k_Name, "E0606 non-finite floating constant");
                        continue;
                    }
                    char buf[64];
                    const auto [k_End, k_Ec] = std::to_chars(buf, buf + sizeof(buf), k_Val->m_F);
                    std::string fl(buf, k_Ec == std::errc() ? k_End : buf);
                    if (fl.find('.') == std::string::npos)
                    {
                        const size_t k_Exp = fl.find('e');
                        fl.insert(k_Exp == std::string::npos ? fl.size() : k_Exp, ".0");
                    }
                    if (Claim(k_Cname, "macro", k_Name))
                    {
                        std::string decl = "pub const ";
                        decl += k_Cname;
                        decl += ": f64 = ";
                        decl += fl;
                        decl += ";\n";
                        m_Constants.push_back(std::move(decl));
                    }
                }
                else
                {
                    const std::string k_Lit =
                        k_Val->m_IsUnsigned ? std::to_string(k_Val->m_U) : std::to_string(k_Val->m_S);
                    std::string ty = "c_int";
                    if (k_Val->m_IsLonglong || (m_Long64 && k_Val->m_IsLong))
                    {
                        ty = k_Val->m_IsUnsigned ? "u64" : "i64";
                    }
                    else if (k_Val->m_IsLong)
                    {
                        if (k_Val->m_IsUnsigned)
                        {
                            ty = k_Val->m_U > 4294967295ULL ? "u64" : "c_ulong";
                        }
                        else
                        {
                            ty = (k_Val->m_S < -2147483648LL || k_Val->m_S > 2147483647LL) ? "i64" : "c_long";
                        }
                    }
                    else if (k_Val->m_IsUnsigned)
                    {
                        ty = k_Val->m_U > 4294967295ULL ? "u64" : "c_uint";
                    }
                    else if (k_Val->m_S < -2147483648LL || k_Val->m_S > 2147483647LL)
                    {
                        ty = "i64";
                    }
                    if (const auto k_Taken = m_EnumConstValues.find(k_Cname);
                        k_Taken != m_EnumConstValues.end() && k_Taken->second == k_Lit)
                    {
                        continue;
                    }
                    if (Claim(k_Cname, "macro", k_Name))
                    {
                        std::string decl = "pub const ";
                        decl += k_Cname;
                        decl += ": ";
                        decl += ty;
                        decl += " = ";
                        decl += k_Lit;
                        decl += ";\n";
                        m_Constants.push_back(std::move(decl));
                    }
                }
            }
            else
            {
                AddSkip("macro", k_Name, "E0606 not an integer or floating constant");
            }
        }
    }

    [[nodiscard]]
    auto RenderCx() const -> std::string
    {
        std::ostringstream out;
        out << "// Generated by " << k_ToolName << " bind-c";
        out << ". Do not edit.\nmodule " << m_Opts.m_Module << ";\n";
        if (m_UsesCstr)
        {
            out << "\nimport std::ffi::CStr;\n";
        }
        for (const std::string& item : m_Items)
        {
            out << "\n" << item;
        }
        if (!m_Constants.empty())
        {
            out << "\n";
            for (const std::string& c : m_Constants)
            {
                out << c;
            }
        }
        if (!m_SkippedLines.empty())
        {
            out << "\n// Not bound:\n";
            for (const std::string& line : m_SkippedLines)
            {
                out << "// " << line << "\n";
            }
        }
        return out.str();
    }
};

} // namespace FallbackDetail
} // namespace Agni::BindC
