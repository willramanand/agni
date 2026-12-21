#include "ffi/bind_c/Generator.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ffi/bind_c/ClangFallback.hpp"

namespace Agni::BindC
{

auto EvaluatedLiteral(const LibClang& clang, CXEvalResult result) -> std::string
{
    std::string literal;
    if (!result)
    {
        return literal;
    }
    const int k_Kind = clang.m_ClangEvalResultGetKind(result);
    if (k_Kind == k_CxEvalInt)
    {
        literal = clang.m_ClangEvalResultIsUnsignedInt(result)
                      ? std::to_string(clang.m_ClangEvalResultGetAsUnsigned(result))
                      : std::to_string(clang.m_ClangEvalResultGetAsLongLong(result));
    }
    else if (k_Kind == k_CxEvalFloat)
    {
        const double k_Value = clang.m_ClangEvalResultGetAsDouble(result);
        if (std::isfinite(k_Value))
        {
            literal = FloatLiteral(k_Value);
        }
    }
    clang.m_ClangEvalResultDispose(result);
    return literal;
}

// Pass 1: object-like macros (evaluated later through clang) and the
// expansion sites of VK_DEFINE_NON_DISPATCHABLE_HANDLE (their typedefs bind
// as `distinct`).
void Generator::Preprocessor(CXCursor cursor)
{
    if (cursor.m_Kind == k_CxCursorMacroExpansion)
    {
        const std::string k_Name = Spelling(cursor);
        if (m_Com && SingleOutName(k_Name) && InBoundFile(cursor))
        {
            // Recorded beside (not instead of) the SAL / MIDL tables below: `_Out_`
            // is both.
            const Location k_Where = CursorLocation(cursor);
            m_OutSlot[k_Where.m_File].insert(k_Where.m_Offset);
        }
        if (k_Name == "VK_DEFINE_NON_DISPATCHABLE_HANDLE")
        {
            m_HandleSites.insert(CursorLocation(cursor));
        }
        else if (m_Com && k_Name == "DEFINE_GUID" && InBoundFile(cursor))
        {
            DefineGuid(MacroArgs(cursor, 12));
        }
        else if (SalKind(k_Name) && InBoundFile(cursor))
        {
            const Location k_Where = CursorLocation(cursor);
            m_Sal[k_Where.m_File][k_Where.m_Offset] = {k_Name, MacroArgs(cursor)};
        }
        else if (m_Com && RpcSal(k_Name) && InBoundFile(cursor))
        {
            const Location k_Where = CursorLocation(cursor);
            m_RpcSal[k_Where.m_File][k_Where.m_Offset] = RpcSal(k_Name);
        }
        else if (SalSizedName(k_Name) && InBoundFile(cursor))
        {
            const Location k_Where = CursorLocation(cursor);
            m_SalSized[k_Where.m_File].insert(k_Where.m_Offset);
        }
        return;
    }
    if (cursor.m_Kind != k_CxCursorMacroDefinition || m_Clang.m_ClangCursorIsMacroBuiltin(cursor) ||
        !InBoundFile(cursor))
    {
        return;
    }
    const std::string k_Name = Spelling(cursor);
    if (m_Clang.m_ClangCursorIsMacroFunctionLike(cursor))
    {
        Skip("macro", k_Name, "function-like macros are not bound");
        return;
    }
    if (!AsciiCIdentifier(k_Name))
    {
        Skip("macro", k_Name, "name is not an ASCII C identifier");
        return;
    }
    // An empty body (include guard, feature flag) is not a constant: ignored,
    // not listed.
    CXToken* tokens = nullptr;
    unsigned count = 0;
    m_Clang.m_ClangTokenize(m_Unit, m_Clang.m_ClangGetCursorExtent(cursor), &tokens, &count);
    if (count > 1)
    {
        std::string joined;
        for (unsigned ti = 1; ti < count; ++ti)
        {
            const std::string k_Piece = Text(m_Clang, m_Clang.m_ClangGetTokenSpelling(m_Unit, tokens[ti]));
            if (!joined.empty())
            {
                joined.push_back(' ');
            }
            joined += k_Piece;
        }
        std::string_view bodyView = FallbackDetail::TrimView(joined);
        // Strip matching outer parens once if macro defines `("1.3.1")`.
        if (bodyView.size() >= 2 && bodyView.front() == '(' && bodyView.back() == ')')
        {
            bodyView = FallbackDetail::TrimView(bodyView.substr(1, bodyView.size() - 2));
        }
        if (auto decoded = FallbackDetail::DecodeCStringTokenSequence(bodyView))
        {
            m_StringMacroValues.try_emplace(k_Name, std::move(*decoded));
        }
    }
    m_Clang.m_ClangDisposeTokens(m_Unit, tokens, count);
    if (count > 1 && m_SeenMacros.insert(k_Name).second)
    {
        m_Macros.push_back(k_Name);
    }
}

// H9.3a SAL table (docs/manual/25-native-interop.md#binding-overlays):
// annotation -> contract kind;
// `_Ret_maybenull_` is the one result annotation. Others are not read (never
// guessed).
auto Generator::SalKind(std::string_view name) -> const char*
{
    static const std::map<std::string_view, const char*> k_Table = {
        {"_In_", "nonnull"},
        {"_Out_", "nonnull"},
        {"_Inout_", "nonnull"},
        {"_In_opt_", "optional"},
        {"_Out_opt_", "optional"},
        {"_Inout_opt_", "optional"},
        {"_In_reads_", "reads"},
        {"_In_reads_bytes_", "reads_bytes"},
        {"_Out_writes_", "writes"},
        {"_Out_writes_bytes_", "writes_bytes"},
        {"_Out_writes_to_", "writes"},
        {"_COM_Outptr_", "com_outptr"},
        {"_COM_Outptr_opt_", "com_outptr_opt"},
        {"_Outptr_opt_result_maybenull_", "com_outptr_opt"},
        {"_Ret_maybenull_", "nullable"},
    };
    const auto k_Found = k_Table.find(name);
    return k_Found == k_Table.end() ? nullptr : k_Found->second;
}

// H9.3e (D-C357): the MIDL spellings of the unsized SAL annotations
// (rpcsal.h; wincodec.h, objidlbase.h slots use them) -> the SAL name they
// mean. Read only to prove a COM wrapper parameter (slot_sal), plus the
// `deref_inout` marker (never a proof); sized forms
// (`__RPC__in_ecount_full(n)`) are not listed, so such a parameter stays raw.
auto Generator::RpcSal(std::string_view name) -> const char*
{
    static const std::map<std::string_view, const char*> k_Table = {
        {"__RPC__in", "_In_"},
        {"__RPC__in_opt", "_In_opt_"},
        {"__RPC__out", "_Out_"},
        {"__RPC__inout", "_Inout_"},
        {"__RPC__inout_opt", "_Inout_opt_"},
        // `[in, out] T*` on a `T**` / `BSTR*` slot: a caller string goes in.
        // Its own name, not
        // `_Inout_`, so it keeps the Text guard and never proves a parameter.
        {"__RPC__deref_inout", "deref_inout"},
        {"__RPC__deref_inout_opt", "deref_inout"},
        {"__RPC__deref_inout_string", "deref_inout"},
        {"__RPC__deref_inout_opt_string", "deref_inout"},
    };
    const auto k_Found = k_Table.find(name);
    return k_Found == k_Table.end() ? nullptr : k_Found->second;
}

// A sized buffer annotation the contract table does not read
// (`_Inout_updates_(n)`,
// `_Outptr_result_buffer_(n)`, `_Out_writes_opt_(n)`, ..): it only tells a
// slot's pointer parameter is an array, never a single `Com<Y>` out slot
// (slot_sized), so it carries no contract. H9.3e (D-C358): also the MIDL
// sized forms (`__RPC__in_ecount_full(n)`,
// `__RPC__out_bcount_part(n, m)`, `[size_is]` / `[length_is]` slots) and the
// SAL 1 ones
// (`__in_ecount(n)`, `_Out_cap_(n)`), so no COM wrapper proves a sized
// parameter.
auto Generator::SalSizedName(std::string_view name) -> bool
{
    const auto k_Has = [&](std::string_view part)
    {
        return name.find(part) != name.npos;
    };
    if ((name.starts_with("_In_") || name.starts_with("_Out_") || name.starts_with("_Inout_") ||
         name.starts_with("_Outptr_")) &&
        (k_Has("reads_") || k_Has("writes_") || k_Has("updates_") || k_Has("result_buffer") ||
         k_Has("result_bytebuffer") || k_Has("cap_") || k_Has("count_")))
    {
        return true;
    }
    return name.starts_with("__") &&
           (k_Has("ecount") || k_Has("bcount") || k_Has("_cap") || k_Has("size_is") || k_Has("length_is"));
}

// H9.3e (D-C358): an explicit single-element out-slot annotation on a
// trailing `Y**` / `void**` / `BSTR*` (exact names; sized forms are
// sal_sized_name). Without one the trailing result forms (`Com<Y>`, `Com<U>`,
// `Bstr`) keep the wrapper `unsafe`.
auto Generator::SingleOutName(std::string_view name) -> bool
{
    static const std::set<std::string_view> k_Names = {
        "_Out_",
        "_Out_opt_",
        "_Outptr_",
        "_Outptr_opt_",
        "_Outptr_result_maybenull_",
        "_Outptr_opt_result_maybenull_",
        "_Outptr_result_nullonfailure_",
        "_Outptr_opt_result_nullonfailure_",
        "_COM_Outptr_",
        "_COM_Outptr_opt_",
        "_COM_Outptr_result_maybenull_",
        "_COM_Outptr_opt_result_maybenull_",
        "_Deref_out_",
        "_Deref_out_opt_",
        "__RPC__deref_out",
        "__RPC__deref_out_opt",
    };
    return k_Names.contains(name);
}

// The top-level comma-separated arguments of a function-like macro use, each
// as its tokens' spellings joined without spaces (`_In_reads_(a->n)` ->
// {"a->n"}); at most `most` (one more collected so a caller sees "too many").
auto Generator::MacroArgs(CXCursor cursor, size_t most) const -> std::vector<std::string>
{
    CXToken* tokens = nullptr;
    unsigned count = 0;
    m_Clang.m_ClangTokenize(m_Unit, m_Clang.m_ClangGetCursorExtent(cursor), &tokens, &count);
    std::vector<std::string> args;
    int depth = 0;
    for (unsigned i = 1; i < count && args.size() <= most; ++i)
    {
        const std::string k_Token = Text(m_Clang, m_Clang.m_ClangGetTokenSpelling(m_Unit, tokens[i]));
        if (k_Token == "(" && depth++ == 0)
        {
            args.emplace_back();
            continue;
        }
        if (k_Token == ")" && --depth == 0)
        {
            break;
        }
        if (k_Token == "," && depth == 1)
        {
            args.emplace_back();
            continue;
        }
        if (depth > 0 && !args.empty() && args.back().size() < 256)
        {
            args.back() += k_Token;
        }
    }
    m_Clang.m_ClangDisposeTokens(m_Unit, tokens, count);
    return args;
}

// File offset of a source location (0 when it has no file).
auto Generator::OffsetOf(CXSourceLocation where) const -> unsigned
{
    CXFile file = nullptr;
    unsigned line = 0;
    unsigned column = 0;
    unsigned offset = 0;
    m_Clang.m_ClangGetFileLocation(where, &file, &line, &column, &offset);
    return offset;
}

// A SAL length argument: a sibling parameter, a member path `p->n` from one,
// or a decimal constant; anything else is not resolved (N27: contract
// `unknown`, never guessed).
auto Generator::SalLength(const std::string& arg, const std::set<std::string>& params) -> bool
{
    if (!arg.empty() && std::all_of(arg.begin(), arg.end(),
                                    [](char c)
                                    {
                                        return c >= '0' && c <= '9';
                                    }))
    {
        return arg.size() <= 19;
    }
    const std::string k_Head = arg.substr(0, arg.find("->"));
    if (!params.contains(k_Head))
    {
        return false;
    }
    size_t start = k_Head.size();
    while (start < arg.size())
    {
        const size_t k_Next = arg.find("->", start + 2);
        if (!AsciiCIdentifier(arg.substr(start + 2, k_Next - start - 2)))
        {
            return false;
        }
        start = k_Next == std::string::npos ? arg.size() : k_Next;
    }
    return true;
}

// The source contract of one SAL site; `unknown` (with `why`) for an
// unresolved length.
auto Generator::SalContract(const SalSite& site, const std::set<std::string>& params, std::string& why) const
    -> Contract
{
    Contract contract{SalKind(site.m_Name), ""};
    if (contract.m_Kind.starts_with("reads") || contract.m_Kind.starts_with("writes"))
    {
        if (site.m_Args.empty() || !SalLength(site.m_Args[0], params))
        {
            why = site.m_Name + "(" + (site.m_Args.empty() ? "" : site.m_Args[0]) +
                  "): length names no parameter or constant";
            return {"unknown", ""};
        }
        contract.m_Len = site.m_Args[0];
    }
    return contract;
}

// Merges a source (SAL) and an overlay contract: equal or one-sided -> that
// one; an `unknown` side yields to the other; otherwise E0803 (source vs
// binding configuration).
auto Generator::MergeContract(const std::string& where, const std::optional<Contract>& source,
                              const std::optional<Contract>& stated) -> std::optional<Contract>
{
    if (!source || (stated && source->m_Kind == "unknown"))
    {
        return stated;
    }
    if (!stated || stated->m_Kind == "unknown" || *stated == *source)
    {
        return source;
    }
    m_Conflicts.push_back("error E0803: source vs binding configuration: " + where + ": the header says " +
                          source->m_Kind + (source->m_Len.empty() ? "" : "(" + source->m_Len + ")") +
                          ", the overlay says " + stated->m_Kind +
                          (stated->m_Len.empty() ? "" : "(" + stated->m_Len + ")"));
    return std::nullopt;
}

// Where a declaration was expanded from (a macro use site, else its own
// location).
auto Generator::Expansion(CXCursor cursor) const -> Generator::Location
{
    CXFile file = nullptr;
    unsigned line = 0;
    unsigned column = 0;
    unsigned offset = 0;
    m_Clang.m_ClangGetExpansionLocation(m_Clang.m_ClangGetCursorLocation(cursor), &file, &line, &column, &offset);
    Location result;
    if (file)
    {
        result.m_File = Text(m_Clang, m_Clang.m_ClangGetFileName(file));
    }
    result.m_Offset = offset;
    return result;
}

auto FloatLiteral(double value) -> std::string
{
    char buffer[64];
    const auto [k_End, k_Error] = std::to_chars(buffer, buffer + sizeof buffer, value);
    std::string result(buffer, k_Error == std::errc() ? k_End : buffer);
    // Agni needs a `.` in a float literal: `1e+30` -> `1.0e+30`, `2` -> `2.0`.
    if (result.find('.') == std::string::npos)
    {
        const size_t k_Exponent = result.find('e');
        result.insert(k_Exponent == std::string::npos ? result.size() : k_Exponent, ".0");
    }
    return result;
}

// Numeric object-like macros (R6a.9b): a second parse of a synthetic TU that
// includes the header and declares `static const __typeof__((M))
// agni_bind_c_macro_N = (M);` per macro; clang evaluates each initializer. Not
// an integer / finite floating constant -> listed (E0606).
void EvaluateMacros(const LibClang& clang, CXIndex index, const Fs::path& header,
                    const std::vector<std::string>& arguments, Generator& generator, bool stringMacros)
{
    const std::vector<std::string>& macros = generator.Macros();
    if (macros.empty())
    {
        return;
    }
    std::string source = "#include \"" + header.generic_string() + "\"\n";
    for (size_t i = 0; i < macros.size(); ++i)
    {
        const std::string& m = macros[i];
        source += "static const __typeof__((";
        source += m;
        source += ")) agni_bind_c_macro_";
        source += std::to_string(i);
        source += " = (";
        source += m;
        source += ");\n";
    }
    // Same directory as the header: every opened file stays the header's own set
    // (D985).
    const std::string k_Name = (header.parent_path() / "crux_bind_c_macros.c").string();
    CXUnsavedFile unsaved{k_Name.c_str(), source.c_str(),
                          static_cast<unsigned long>(source.size())}; // NOLINT(google-runtime-int)
    std::vector<const char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const std::string& argument : arguments)
    {
        argv.push_back(argument.c_str());
    }
    argv.push_back("-ferror-limit=0");
    CXTranslationUnit unit = nullptr;
    clang.m_ClangParseTranslationUnit2(index, k_Name.c_str(), argv.data(), static_cast<int>(argv.size()), &unsaved, 1,
                                       k_CxTranslationUnitSkipFunctionBodies, &unit);
    struct State
    {
        const LibClang* m_Clang;
        Fs::path m_Synthetic;
        std::map<size_t, CXCursor> m_Found;
    } state{&clang, Fs::path(k_Name).lexically_normal(), {}};
    if (unit)
    {
        clang.m_ClangVisitChildren(
            clang.m_ClangGetTranslationUnitCursor(unit),
            [](CXCursor cursor, CXCursor, CXClientData data)
            {
                auto& s = *static_cast<State*>(data);
                if (cursor.m_Kind != k_CxCursorVarDecl)
                {
                    return CxChildVisitContinue;
                }
                // Only the synthetic file's own declarations: the untrusted header
                // may declare a `agni_bind_c_macro_*` name too (a non-number must not
                // throw, nor win).
                CXFile file = nullptr;
                unsigned line = 0;
                unsigned column = 0;
                unsigned offset = 0;
                s.m_Clang->m_ClangGetFileLocation(s.m_Clang->m_ClangGetCursorLocation(cursor), &file, &line, &column,
                                                  &offset);
                if (!file ||
                    Fs::path(Text(*s.m_Clang, s.m_Clang->m_ClangGetFileName(file))).lexically_normal() != s.m_Synthetic)
                {
                    return CxChildVisitContinue;
                }
                const std::string k_Var = Text(*s.m_Clang, s.m_Clang->m_ClangGetCursorSpelling(cursor));
                constexpr std::string_view k_Prefix = "agni_bind_c_macro_";
                if (k_Var.starts_with(k_Prefix))
                {
                    const std::string_view k_Digits = std::string_view(k_Var).substr(k_Prefix.size());
                    size_t index = 0;
                    const auto k_Parsed = std::from_chars(k_Digits.data(), k_Digits.data() + k_Digits.size(), index);
                    if (k_Parsed.ec == std::errc() && k_Parsed.ptr == k_Digits.data() + k_Digits.size())
                    {
                        s.m_Found.emplace(index, cursor);
                    }
                }
                return CxChildVisitContinue;
            },
            &state);
    }
    for (size_t i = 0; i < macros.size(); ++i)
    {
        const auto k_It = state.m_Found.find(i);
        const std::string k_Literal =
            EvaluatedLiteral(clang, k_It == state.m_Found.end() ? nullptr : clang.m_ClangCursorEvaluate(k_It->second));
        if (k_Literal.empty())
        {
            if (!stringMacros || !generator.TryStringMacro(macros[i]))
            {
                generator.MacroSkipped(macros[i]);
            }
        }
        else
        {
            generator.Constant(macros[i], clang.m_ClangGetCursorType(k_It->second), k_Literal);
        }
    }
    if (unit)
    {
        clang.m_ClangDisposeTranslationUnit(unit);
    }
}

} // namespace Agni::BindC
