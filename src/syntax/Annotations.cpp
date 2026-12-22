#include "syntax/Annotations.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "language/LangItems.hpp"

namespace Agni::Annotations
{
namespace
{

constexpr std::array<std::string_view, 8> k_Namespaces = {"target", "build",   "link", "codegen",
                                                          "layout", "runtime", "meta", "test"};
constexpr std::array<std::string_view, 5> k_AnnotationTargets = {"struct", "enum", "field", "variant", "fn"};
constexpr std::array<std::string_view, 1> k_MetaFieldsChoices = {"all"};
constexpr std::array<std::string_view, 4> k_GpuRules = {"std140", "std430", "scalar", "hlsl_cbuffer"};
// Sealed standard library declarations, in registry order.
constexpr auto k_LangItems = []
{
    std::array<std::string_view, k_LangItemSpecs.size() + k_ReflectItems.size() + k_ContractItems.size()> names{};
    for (size_t i = 0; i < k_LangItemSpecs.size(); ++i)
    {
        names[i] = k_LangItemSpecs[i].Name();
    }
    for (size_t i = 0; i < k_ReflectItems.size(); ++i)
    {
        names[k_LangItemSpecs.size() + i] = k_ReflectItems[i].m_Marker;
    }
    for (size_t i = 0; i < k_ContractItems.size(); ++i)
    {
        names[k_LangItemSpecs.size() + k_ReflectItems.size() + i] = k_ContractItems[i].m_Marker;
    }
    return names;
}();
// SA.6 slice 2 (D-C295): `@runtime::print` stream kinds; the index is the
// `Handler.to` argument.
constexpr std::array<std::string_view, 4> k_PrintStreams = {"stdout", "stdout_line", "stderr", "stderr_line"};
// LC7 / L10.10: `@runtime::hook` executable startup hook kinds.
constexpr std::array<std::string_view, 5> k_HookKinds = {"args", "ignore_sigpipe", "main_thread", "executable",
                                                         "async_main"};
// L5.7 / LC5: `@runtime::scope` marks scoped-spawn entry points (`entry`) and
// spawn methods
// (`spawn`) checked under S1-S2 borrow scoping outside `shipped_std`.
constexpr std::array<std::string_view, 2> k_ScopeRoles = {"entry", "spawn"};
constexpr unsigned k_Record = Target::k_Struct | Target::k_CStruct | Target::k_CUnion;
constexpr unsigned k_DeprecatedTargets =
    Target::k_Function | Target::k_CFunction | Target::k_Struct | Target::k_CStruct | Target::k_CUnion |
    Target::k_Distinct | Target::k_Enum | Target::k_Variant | Target::k_Interface | Target::k_TypeAlias |
    Target::k_Constant | Target::k_Static | Target::k_Field | Target::k_GpuField | Target::k_CField;
// Attachment table (history.md#layout-control, D-C52 [L]).
// Layout rows not effective yet (D695) on a target are refused (E0901): align
// is effective on struct since H3.1b, field + c struct since H3.1b2 (c union
// H3.1b3, static H4.3, D696), packed on struct since H3.2a, c struct since
// H3.2b, bits on c struct fields since H3.3a (native + packed H3.3b, checker),
// gpu (std140 / std430 / scalar) + vec H3.4a, hlsl_cbuffer + cb_element H3.4b.
constexpr auto k_Table = std::to_array<Entry>({
    {"task", "local", Target::k_Function, Argument::None, {}, "async fn declarations", Target::k_Function},
    {"task", "no_share", Target::k_Function, Argument::None, {}, "async fn declarations", Target::k_Function},
    {"task",
     "not_across_await",
     Target::k_Struct | Target::k_Enum,
     Argument::None,
     {},
     "struct and enum declarations",
     Target::k_Struct | Target::k_Enum},
    {"task",
     "fixed",
     Target::k_Struct | Target::k_Enum,
     Argument::None,
     {},
     "struct and enum declarations",
     Target::k_Struct | Target::k_Enum},
    {"target",
     "os",
     Target::k_Declaration,
     Argument::TargetValue,
     {},
     "imports and declarations",
     Target::k_Declaration},
    {"target",
     "arch",
     Target::k_Declaration,
     Argument::TargetValue,
     {},
     "imports and declarations",
     Target::k_Declaration},
    {"target",
     "family",
     Target::k_Declaration,
     Argument::TargetValue,
     {},
     "imports and declarations",
     Target::k_Declaration},
    {"layout",
     "align",
     k_Record | Target::k_Field | Target::k_Static,
     Argument::PowerOfTwo,
     {},
     "struct, c struct, c union, their fields, static",
     Target::k_Struct | Target::k_CStruct | Target::k_CUnion | Target::k_Field | Target::k_Static},
    {"layout",
     "packed",
     Target::k_Struct | Target::k_CStruct,
     Argument::OptionalPowerOfTwo,
     {},
     "struct, c struct",
     Target::k_Struct | Target::k_CStruct},
    {"layout", "bits", Target::k_Field, Argument::BitWidth, {}, "fields of struct, c struct", Target::k_Field},
    // H3.4a: std140 / std430 / scalar check (Layout::GpuCheck); `hlsl_cbuffer`
    // lands in H3.4b (Parser::AttachBuiltins refuses it, E0901).
    {"layout", "gpu", Target::k_CStruct, Argument::Choice, k_GpuRules, "c struct", Target::k_CStruct},
    {"layout", "vec", Target::k_GpuField, Argument::None, {}, "fields of a @layout::gpu c struct", Target::k_GpuField},
    // R6a.7 slice 4 (D-C241): an `extern C let / var` defined in a DLL; Windows
    // reads it through the import table (`__imp_name`), other targets ignore
    // it.
    {"link", "dllimport", Target::k_Static, Argument::None, {}, "extern C let / var", Target::k_Static},
    // R6a.8 (spec 15, D-C242): the C symbol of an `extern` / `export C fn` or
    // an `extern C let / var` when it differs from the Agni name; an ASCII C
    // identifier. H9.2b (D-C69): on a `c struct` field, the symbol
    // `Library.load_table` resolves for it.
    {"link",
     "name",
     Target::k_CFunction | Target::k_Static | Target::k_CField,
     Argument::Symbol,
     {},
     "extern / export C fn, extern C let / var, c struct fields",
     Target::k_CFunction | Target::k_Static | Target::k_CField},
    // L5.1b: native library(-ies) needed at link time when a reached `extern C
    // fn` or `extern C let / var` is linked (vendored archive name or OS import
    // library name).
    {"link",
     "library",
     Target::k_CFunction | Target::k_Static,
     Argument::FeatureList,
     {},
     "extern C fn, extern C let / var",
     Target::k_CFunction | Target::k_Static},
    // LC7: marks declared `@link::library(...)` on this extern as vendored C
    // archive(s) so missing vendor `DEPS` errors (E9002) instead of falling
    // back to OS `-l` system links.
    {"link",
     "vendor",
     Target::k_CFunction | Target::k_Static,
     Argument::None,
     {},
     "extern C fn, extern C let / var",
     Target::k_CFunction | Target::k_Static},
    // L4: compile-time file / directory embed (history.md#core-ergonomics
    // section 4); expression position only.
    {"build", "embed", Target::k_Expression, Argument::EmbedPath, {}, "expressions", Target::k_Expression},
    {"build", "embed_text", Target::k_Expression, Argument::EmbedPath, {}, "expressions", Target::k_Expression},
    {"build", "embed_dir", Target::k_Expression, Argument::EmbedPath, {}, "expressions", Target::k_Expression},
    {"runtime", "lang_item",
     Target::k_Struct | Target::k_CStruct | Target::k_Enum | Target::k_Interface | Target::k_Function, Argument::Choice,
     k_LangItems, "struct, c struct, enum, interface and fn declarations in shipped std",
     Target::k_Struct | Target::k_CStruct | Target::k_Enum | Target::k_Interface | Target::k_Function},
    // SA.6 slice 3 (D-C296): a bodiless shipped-std `fn` whose semantics the
    // compiler provides
    // (`std::memory` intrinsics); the checker binds calls by this marker, not
    // by a name list.
    {"runtime",
     "builtin",
     Target::k_Function,
     Argument::None,
     {},
     "fn declarations in shipped std",
     Target::k_Function},
    // SA.6 slice 2 (D-C295): a shipped-std print fn; a statement call
    // `f($"..")` formats into the callee module's `fmt::Handler` type made by
    // `Handler.to(k)`, k = the choice's index.
    {"runtime", "print", Target::k_Function, Argument::Choice, k_PrintStreams, "fn declarations in shipped std",
     Target::k_Function},
    {"runtime", "hook", Target::k_Function, Argument::Choice, k_HookKinds, "fn declarations in shipped std",
     Target::k_Function},
    {"runtime", "scope", Target::k_Function, Argument::Choice, k_ScopeRoles, "fn declarations", Target::k_Function},
    // H7.4 (spec 15 SIMD rule 7, D-H7.8): a fn compiled with these LLVM
    // per-arch features (names checked against the target's feature table,
    // E0802); calls outside a context that enables them need `unsafe` (E0851).
    {"codegen", "target_feature", Target::k_Function, Argument::FeatureList, {}, "fn declarations", Target::k_Function},
    {"codegen",
     "inline",
     Target::k_Function | Target::k_Closure,
     Argument::None,
     {},
     "fn declarations and closures",
     Target::k_Function | Target::k_Closure},
    {"codegen",
     "noinline",
     Target::k_Function | Target::k_Closure,
     Argument::None,
     {},
     "fn declarations and closures",
     Target::k_Function | Target::k_Closure},
    // RO.5 (history.md#vortex-mid-gaps): hosted process-wide panic hook in
    // executable builds.
    {"runtime", "panic", Target::k_Function, Argument::None, {}, "free function", Target::k_Function},
    // UA.1 (history.md#user-annotations, D-GX.79): marks a struct as a user
    // annotation type.
    {"meta", "annotation", Target::k_Struct, Argument::TargetList, k_AnnotationTargets, "struct declarations",
     Target::k_Struct},
    // UA.6 (spec 13, D-GX.85): opts a struct into exposing non-pub fields to
    // external `meta::fields<T>()`.
    {"meta", "fields", Target::k_Struct | Target::k_CStruct, Argument::Choice, k_MetaFieldsChoices,
     "struct and c struct declarations", Target::k_Struct | Target::k_CStruct},
    // Test filtering and concurrency metadata on `test "..."` declarations.
    {"test", "tag", Target::k_Test, Argument::TagList, {}, "test declarations", Target::k_Test},
    {"test", "serial", Target::k_Test, Argument::None, {}, "test declarations", Target::k_Test},
    {"lint",
     "deprecated",
     k_DeprecatedTargets,
     Argument::Deprecated,
     {},
     "fn, method, struct, enum, variant, interface, type alias, const, static, "
     "and field "
     "declarations",
     k_DeprecatedTargets},
});

auto ArgumentName(Argument argument) -> std::string_view
{
    switch (argument)
    {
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

auto ReservedNamespace(std::string_view space) -> bool
{
    for (const auto k_Name : k_Namespaces)
    {
        if (k_Name == space)
        {
            return true;
        }
    }
    return false;
}

auto Find(std::string_view space, std::string_view name) -> const Entry*
{
    for (const auto& entry : k_Table)
    {
        if (entry.m_Space == space && entry.m_Name == name)
        {
            return &entry;
        }
    }
    return nullptr;
}

auto Entries() -> std::span<const Entry>
{
    return k_Table;
}

auto CapabilitiesJson() -> std::string
{
    // Names, argument kinds and choices are fixed identifiers: no JSON escaping
    // needed.
    std::string out = "[";
    for (const auto& entry : k_Table)
    {
        if (out.size() > 1)
        {
            out += ',';
        }
        out += "{\"name\":\"";
        out += entry.m_Space;
        out += "::";
        out += entry.m_Name;
        out += "\",\"argument\":\"";
        out += ArgumentName(entry.m_Argument);
        out += "\",\"attaches\":\"";
        out += entry.m_Attaches;
        out += "\",\"effective\":";
        out += entry.m_Effective != 0 ? "true" : "false";
        if (!entry.m_Choices.empty())
        {
            out += ",\"choices\":[";
            for (size_t i = 0; i < entry.m_Choices.size(); ++i)
            {
                out += i == 0 ? "\"" : ",\"";
                out += entry.m_Choices[i];
                out += '"';
            }
            out += ']';
        }
        out += '}';
    }
    out += ']';
    return out;
}

auto FormatDeprecationMessage(std::string_view itemName, const DeprecationInfo& info) -> std::string
{
    std::string msg = "'";
    msg += itemName;
    msg += "' is deprecated";
    if (!info.m_Since.empty())
    {
        msg += " (since ";
        msg += info.m_Since;
        msg += ')';
    }
    if (!info.m_Note.empty())
    {
        msg += ": ";
        msg += info.m_Note;
    }
    return msg;
}

namespace
{

auto IsIdentStart(char c) -> bool
{
    const auto k_U = static_cast<unsigned char>(c);
    return (k_U >= 'a' && k_U <= 'z') || (k_U >= 'A' && k_U <= 'Z') || k_U == '_';
}

auto IsIdentChar(char c) -> bool
{
    const auto k_U = static_cast<unsigned char>(c);
    return IsIdentStart(c) || (k_U >= '0' && k_U <= '9');
}

void SkipWsComments(std::string_view text, size_t& pos, size_t end)
{
    while (pos < end)
    {
        const char k_C = text[pos];
        if (k_C == ' ' || k_C == '\t' || k_C == '\r' || k_C == '\n')
        {
            ++pos;
            continue;
        }
        if (k_C == '/' && pos + 1 < end && text[pos + 1] == '/')
        {
            pos += 2;
            while (pos < end && text[pos] != '\n')
            {
                ++pos;
            }
            continue;
        }
        if (k_C == '/' && pos + 1 < end && text[pos + 1] == '*')
        {
            pos += 2;
            while (pos + 1 < end && !(text[pos] == '*' && text[pos + 1] == '/'))
            {
                ++pos;
            }
            pos = (pos + 1 < end) ? pos + 2 : end;
            continue;
        }
        break;
    }
}

auto ParseStringLit(std::string_view text, size_t& pos, size_t end, std::string& out) -> bool
{
    if (pos >= end || text[pos] != '"')
    {
        return false;
    }
    ++pos;
    out.clear();
    while (pos < end)
    {
        const char k_C = text[pos++];
        if (k_C == '"')
        {
            return true;
        }
        if (k_C == '\\' && pos < end)
        {
            const char k_Esc = text[pos++];
            switch (k_Esc)
            {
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
                out.push_back(k_Esc);
                break;
            }
            continue;
        }
        out.push_back(k_C);
    }
    return false;
}

void SkipBalanced(std::string_view text, size_t& pos, size_t end, char openCh, char closeCh)
{
    if (pos >= end || text[pos] != openCh)
    {
        return;
    }
    int depth = 0;
    while (pos < end)
    {
        const char k_C = text[pos];
        if (k_C == '"')
        {
            std::string dummy;
            (void)ParseStringLit(text, pos, end, dummy);
            continue;
        }
        if (k_C == '/' && pos + 1 < end && (text[pos + 1] == '/' || text[pos + 1] == '*'))
        {
            SkipWsComments(text, pos, end);
            continue;
        }
        if (k_C == openCh)
        {
            ++depth;
        }
        else if (k_C == closeCh)
        {
            --depth;
            ++pos;
            if (depth <= 0)
            {
                return;
            }
            continue;
        }
        ++pos;
    }
}

} // namespace

auto ParseLeadingDeprecation(std::string_view sourceText, size_t start, size_t end, DeprecationInfo& out) -> bool
{
    end = std::min(end, sourceText.size());
    if (start >= end)
    {
        return false;
    }
    size_t pos = start;
    while (true)
    {
        SkipWsComments(sourceText, pos, end);
        if (pos >= end || sourceText[pos] != '@')
        {
            return false;
        }
        ++pos;
        SkipWsComments(sourceText, pos, end);
        if (pos >= end || !IsIdentStart(sourceText[pos]))
        {
            return false;
        }
        const size_t k_FirstStart = pos;
        while (pos < end && IsIdentChar(sourceText[pos]))
        {
            ++pos;
        }
        const std::string_view k_First = sourceText.substr(k_FirstStart, pos - k_FirstStart);
        SkipWsComments(sourceText, pos, end);

        bool isDep = false;
        if (pos + 1 < end && sourceText[pos] == ':' && sourceText[pos + 1] == ':')
        {
            pos += 2;
            SkipWsComments(sourceText, pos, end);
            const size_t k_SecondStart = pos;
            while (pos < end && IsIdentChar(sourceText[pos]))
            {
                ++pos;
            }
            const std::string_view k_Second = sourceText.substr(k_SecondStart, pos - k_SecondStart);
            SkipWsComments(sourceText, pos, end);
            const bool k_MoreColons = pos + 1 < end && sourceText[pos] == ':' && sourceText[pos + 1] == ':';
            isDep = !k_MoreColons && k_First == "lint" && k_Second == "deprecated";
            while (pos + 1 < end && sourceText[pos] == ':' && sourceText[pos + 1] == ':')
            {
                pos += 2;
                SkipWsComments(sourceText, pos, end);
                while (pos < end && IsIdentChar(sourceText[pos]))
                {
                    ++pos;
                }
                SkipWsComments(sourceText, pos, end);
            }
        }
        else
        {
            isDep = (k_First == "deprecated");
        }

        if (!isDep)
        {
            if (pos < end && sourceText[pos] == '(')
            {
                SkipBalanced(sourceText, pos, end, '(', ')');
                SkipWsComments(sourceText, pos, end);
            }
            if (pos < end && sourceText[pos] == '{')
            {
                SkipBalanced(sourceText, pos, end, '{', '}');
            }
            continue;
        }

        out = {};
        if (pos < end && sourceText[pos] == '(')
        {
            ++pos;
            SkipWsComments(sourceText, pos, end);
            if (pos < end && sourceText[pos] == '"')
            {
                (void)ParseStringLit(sourceText, pos, end, out.m_Note);
            }
            else
            {
                while (pos < end && sourceText[pos] != ')')
                {
                    if (!IsIdentStart(sourceText[pos]))
                    {
                        break;
                    }
                    const size_t k_Kstart = pos;
                    while (pos < end && IsIdentChar(sourceText[pos]))
                    {
                        ++pos;
                    }
                    const std::string_view k_Key = sourceText.substr(k_Kstart, pos - k_Kstart);
                    SkipWsComments(sourceText, pos, end);
                    if (pos >= end || sourceText[pos] != '=')
                    {
                        break;
                    }
                    ++pos;
                    SkipWsComments(sourceText, pos, end);
                    std::string val;
                    if (!ParseStringLit(sourceText, pos, end, val))
                    {
                        break;
                    }
                    if (k_Key == "since")
                    {
                        out.m_Since = std::move(val);
                    }
                    else if (k_Key == "note")
                    {
                        out.m_Note = std::move(val);
                    }
                    SkipWsComments(sourceText, pos, end);
                    if (pos < end && sourceText[pos] == ',')
                    {
                        ++pos;
                        SkipWsComments(sourceText, pos, end);
                    }
                    else
                    {
                        break;
                    }
                }
            }
        }
        return true;
    }
}

} // namespace Agni::Annotations
