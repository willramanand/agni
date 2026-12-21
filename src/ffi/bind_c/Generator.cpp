#include "ffi/bind_c/Generator.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#include "ffi/bind_c/BindC.hpp"
#include "ffi/bind_c/ClangFallback.hpp"

namespace Agni::BindC
{

auto Text(const LibClang& clang, CXString value) -> std::string
{
    const char* raw = clang.m_ClangGetCString(value);
    std::string result = raw ? raw : "";
    clang.m_ClangDisposeString(value);
    return result;
}

Generator::Generator(const LibClang& clang, const TargetDescription& target, std::vector<Fs::path> bound,
                     const Overlay* overlay, bool com, std::map<std::string, std::vector<std::string>> implement,
                     std::string stripPrefix, std::string dylibTable)
    : m_Clang(clang), m_Windows(std::string_view(target.m_Os) == "windows"),
      m_Long64(!m_Windows && target.m_PointerBits == 64), m_Bound(std::move(bound)), m_Overlay(overlay), m_Com(com),
      m_ComImplement(std::move(implement)), m_StripPrefix(std::move(stripPrefix)), m_DylibTable(std::move(dylibTable))
{
    if (!m_DylibTable.empty())
    {
        // Claimed first: a C declaration with the same Agni name is E0611.
        Claim(m_DylibTable, "dylib table", m_DylibTable);
    }
}

// H9.3b: one bound file's raw text, before collect() (COM mode only).
void Generator::ScanMidlText(std::string_view text)
{
    if (m_Com)
    {
        ScanMidl(text);
    }
}

void Generator::Collect(CXTranslationUnit unit)
{
    m_Unit = unit;
    // Macros first: a handle typedef is recognised by the macro expansion it
    // came from.
    m_Clang.m_ClangVisitChildren(
        m_Clang.m_ClangGetTranslationUnitCursor(unit),
        [](CXCursor cursor, CXCursor, CXClientData data)
        {
            static_cast<Generator*>(data)->Preprocessor(cursor);
            return CxChildVisitContinue;
        },
        this);
    m_Clang.m_ClangVisitChildren(
        m_Clang.m_ClangGetTranslationUnitCursor(unit),
        [](CXCursor cursor, CXCursor, CXClientData data)
        {
            auto* self = static_cast<Generator*>(data);
            self->TopLevel(cursor);
            return self->Error().empty() ? CxChildVisitContinue : CxChildVisitBreak;
        },
        this);
    if (!m_Error.empty())
    {
        return;
    }
    // Anonymous enums no typedef named: their constants become `pub const`.
    for (const auto& [k_Where, k_Cursor] : m_AnonymousEnums)
    {
        if (!m_Enums.contains(k_Where))
        {
            EnumConstants(k_Cursor);
        }
    }
    if (m_Com)
    {
        ComFinish();
    }
    OverlayUnused();
}

// An overlay entry that names nothing bound is a typo or a stale name: its
// contract / grant would otherwise vanish silently, so each is reported (the
// parameter level is checked in function()).
void Generator::OverlayUnused()
{
    if (!m_Overlay)
    {
        return;
    }
    for (const auto& [k_Function, k_Params] : m_Overlay->m_Params)
    {
        if (!m_SeenFunctions.contains(k_Function))
        {
            Skip("overlay", k_Function,
                 "no such function in the bound headers: its parameter "
                 "contracts are not applied");
        }
    }
    for (const auto& [k_Function, k_Kind] : m_Overlay->m_Results)
    {
        if (!m_SeenFunctions.contains(k_Function))
        {
            Skip("overlay", k_Function,
                 "no such function in the bound headers: its result "
                 "contract is not applied");
        }
    }
    const std::set<std::string> k_Bound(m_ComInterfaces.begin(), m_ComInterfaces.end());
    for (const auto& [k_Iface, k_Config] : m_Overlay->m_Interfaces)
    {
        if (!k_Bound.contains(k_Iface))
        {
            Skip("overlay", k_Iface,
                 "no such COM interface bound (--com): its Share / Transfer grants "
                 "are not "
                 "applied");
        }
    }
    const auto k_Report = [&](const std::string& method, const char* config)
    {
        const size_t k_Dot = method.find('.');
        bool found = false;
        if (k_Dot != std::string::npos)
        {
            const auto k_Slots = m_ComVtbls.find(method.substr(0, k_Dot) + "Vtbl");
            if (k_Slots != m_ComVtbls.end() && k_Bound.contains(method.substr(0, k_Dot)))
            {
                for (const ComSlot& slot : k_Slots->second)
                {
                    found = found || slot.m_Name == method.substr(k_Dot + 1);
                }
            }
        }
        if (!found)
        {
            Skip("overlay", method.substr(0, k_Dot),
                 Cat("no such COM method ", method, " bound (--com): its ", config, " config is not applied"));
        }
    };
    for (const std::string& method : m_Overlay->m_Status)
    {
        k_Report(method, "status");
    }
    for (const std::string& method : m_Overlay->m_UnsafeMethods)
    {
        k_Report(method, "unsafe");
    }
    // `[[single]]` "I.M.param": the method's slot must have that parameter.
    for (const std::string& entry : m_Overlay->m_SingleParams)
    {
        const size_t k_Dot = entry.find('.');
        const size_t k_Last = entry.rfind('.');
        bool found = false;
        if (k_Dot != k_Last)
        {
            const auto k_Slots = m_ComVtbls.find(entry.substr(0, k_Dot) + "Vtbl");
            if (k_Slots != m_ComVtbls.end() && k_Bound.contains(entry.substr(0, k_Dot)))
            {
                for (const ComSlot& slot : k_Slots->second)
                {
                    found = found ||
                            (slot.m_Name == entry.substr(k_Dot + 1, k_Last - k_Dot - 1) && slot.m_Params.size() > 1 &&
                             std::find(slot.m_Params.begin() + 1, slot.m_Params.end(), entry.substr(k_Last + 1)) !=
                                 slot.m_Params.end());
                }
            }
        }
        if (!found)
        {
            Skip("overlay", entry.substr(0, k_Dot),
                 Cat("no such COM parameter ", entry, " bound (--com): its single config is not applied"));
        }
    }
    // `[[address]]`: a type no COM wrapper parameter reached (typo, or not used
    // by --com).
    for (const std::string& type : m_Overlay->m_AddressTypes)
    {
        if (!m_AddressSeen.contains(type))
        {
            Skip("overlay", type,
                 "no COM wrapper parameter reaches this [[address]] type (--com): "
                 "check "
                 "the spelling");
        }
    }
    // `[[addref]]`: a typo, an unbound method, or a method with no borrowed
    // interface argument (the entry vouches for nothing).
    for (const auto& [k_Key, k_Reason] : m_Overlay->m_Addref)
    {
        if (!m_AddrefUsed.contains(k_Key))
        {
            Skip("overlay", k_Key.substr(0, k_Key.find('.')),
                 Cat("no borrowed interface argument of ", k_Key, " (--com): its addref entry is not applied"));
        }
    }
}

// A macro clang evaluated to an integer or floating constant of C type
// `type`.
void Generator::Constant(const std::string& name, CXType type, const std::string& literal, std::string_view kind)
{
    const int k_Canonical = m_Clang.m_ClangGetCanonicalType(type).m_Kind;
    const char* mapped = Scalar(k_Canonical);
    if (!mapped || std::string_view(mapped) == "c_bool")
    {
        Skip(kind, name, "E0606 constant of a C type with no Agni constant form");
        return;
    }
    // RF1.m (Rhift F-026, D-C374): a 64-bit integer constant is fixed-width
    // `u64` / `i64`, not `c_ulong` (Linux) vs `c_ulonglong` (Windows) for one
    // `uint64_t` / `0ULL`, so portable code passes `VK_WHOLE_SIZE` to a `u64`
    // field on every target.
    if (k_Canonical == k_CxTypeULongLong || (m_Long64 && k_Canonical == k_CxTypeULong))
    {
        mapped = "u64";
    }
    else if (k_Canonical == k_CxTypeLongLong || (m_Long64 && k_Canonical == k_CxTypeLong))
    {
        mapped = "i64";
    }
    const std::string k_AgniName = AgniName(name);
    // `enum { P_ONE = 1 }; #define P_ONE P_ONE` (glibc idiom): the macro
    // re-states the enum constant already bound, so it is dropped, not an E0611
    // collision. Only the same value: `enum { A = 1 }; #define A 2` stays a
    // collision.
    if (const auto k_Taken = m_EnumConstantValues.find(k_AgniName);
        k_Taken != m_EnumConstantValues.end() && k_Taken->second == literal)
    {
        return;
    }
    if (Claim(k_AgniName, kind, name))
    {
        m_Constants.push_back("pub const " + k_AgniName + ": " + mapped + " = " + literal + ";\n");
        m_ConstantNotes.push_back({k_AgniName, name, mapped});
    }
}

auto Generator::TryStringMacro(const std::string& name) -> bool
{
    const auto k_It = m_StringMacroValues.find(name);
    if (k_It == m_StringMacroValues.end())
    {
        return false;
    }
    const auto k_Encoded = FallbackDetail::EncodeCLiteralBody(k_It->second);
    if (!k_Encoded)
    {
        return false;
    }
    const std::string k_AgniName = AgniName(name);
    if (Claim(k_AgniName, "macro", name))
    {
        m_UsesCstr = true;
        m_Constants.push_back("pub const " + k_AgniName + ": CStr = c\"" + *k_Encoded + "\";\n");
        m_ConstantNotes.push_back({k_AgniName, name, "CStr"});
    }
    return true;
}

void Generator::MacroSkipped(const std::string& name)
{
    Skip("macro", name, "E0606 not an integer or floating constant");
}

auto Generator::Render(const std::string& module, const std::string& headerName) -> std::string
{
    std::ostringstream out;
    // No generator version in the text: a version bump must not churn
    // checked-in output (the 9c manifest carries it).
    out << Banner();
    if (AsciiCIdentifierPath(headerName))
    {
        out << k_BannerFrom << headerName;
    }
    out << k_BannerEnd << "\nmodule " << module << ";\n";
    if (m_UsesCstr)
    {
        out << "\nimport std::ffi::CStr;\n";
    }
    if (!m_ComInterfaces.empty() || m_ComGuid)
    {
        out << (m_ComMemory ? "\nimport std::memory;\n" : "\n") << (m_ComBstr ? "import std::os::windows::bstr;\n" : "")
            << "import std::os::windows::com;\n";
    }
    for (const std::string& item : m_Items)
    {
        out << "\n" << item;
    }
    if (!m_DylibTable.empty())
    {
        out << "\n/// The bound functions as a dynamic-load table: fill it with\n"
            << "/// `(move lib).load_table<" << m_DylibTable << ">()` (std::dylib); a symbol "
            << "the library lacks\n/// is DylibError `missing` naming it.\n"
            << "pub reflect c struct " << m_DylibTable << " {\n";
        for (const std::string& field : m_TableFields)
        {
            out << field;
        }
        out << "}\n";
    }
    if (!m_Constants.empty())
    {
        out << "\n";
        for (const std::string& item : m_Constants)
        {
            out << item;
        }
    }
    if (!m_Skipped.empty())
    {
        out << "\n// Not bound:\n";
        for (const std::string& line : m_Skipped)
        {
            out << "// " << line << "\n";
        }
    }
    return out.str();
}

auto Generator::ManifestItems() const -> std::vector<std::string>
{
    std::vector<std::string> result = m_Manifest;
    for (const ConstantNote& c : m_ConstantNotes)
    {
        result.push_back("\n[[item]]\nkind = \"constant\"\nname = " + TomlQuote(c.m_AgniName) +
                         "\nc_name = " + TomlQuote(c.m_CName) + "\ntype = " + TomlQuote(c.m_Type) + "\n");
    }
    return result;
}

auto Generator::AsciiCIdentifierPath(std::string_view name) -> bool
{
    if (name.empty())
    {
        return false;
    }
    for (const char k_C : name)
    {
        const bool k_Ok = (k_C >= 'a' && k_C <= 'z') || (k_C >= 'A' && k_C <= 'Z') || (k_C >= '0' && k_C <= '9') ||
                          k_C == '_' || k_C == '.' || k_C == '-';
        if (!k_Ok)
        {
            return false;
        }
    }
    return true;
}

auto Generator::CursorLocation(CXCursor cursor) const -> Generator::Location
{
    CXFile file = nullptr;
    unsigned line = 0;
    unsigned column = 0;
    unsigned offset = 0;
    m_Clang.m_ClangGetFileLocation(m_Clang.m_ClangGetCursorLocation(cursor), &file, &line, &column, &offset);
    Location result;
    if (file)
    {
        result.m_File = Text(m_Clang, m_Clang.m_ClangGetFileName(file));
    }
    result.m_Offset = offset;
    return result;
}

auto Generator::InBoundFile(CXCursor cursor) const -> bool
{
    const Location k_Where = CursorLocation(cursor);
    if (k_Where.m_File.empty())
    {
        return false;
    }
    const Fs::path k_Path = CanonicalOrEmpty(k_Where.m_File);
    for (const Fs::path& root : m_Bound)
    {
        if (Under(k_Path, root))
        {
            return true;
        }
    }
    return false;
}

auto Generator::Spelling(CXCursor cursor) const -> std::string
{
    return Text(m_Clang, m_Clang.m_ClangGetCursorSpelling(cursor));
}

void Generator::Skip(std::string_view kind, const std::string& name, std::string_view reason)
{
    std::string line(kind);
    line += ' ';
    line += name.empty() ? std::string("<anonymous>") : AsciiCIdentifier(name) ? name : std::string("<non-ASCII name>");
    line += ": ";
    line += reason;
    m_Skipped.push_back(std::move(line));
    m_Skips.push_back({std::string(kind),
                       name.empty()             ? std::string("<anonymous>")
                       : AsciiCIdentifier(name) ? name
                                                : std::string("<non-ASCII name>"),
                       std::string(reason)});
}

// R6a.9c manifest: the bound file `cursor` comes from, relative to its
// include root.
auto Generator::Origin(CXCursor cursor) const -> std::string
{
    const Fs::path k_Path = CanonicalOrEmpty(CursorLocation(cursor).m_File);
    for (const Fs::path& root : m_Bound)
    {
        if (!k_Path.empty() && Under(k_Path, root))
        {
            const std::string k_Relative = k_Path.lexically_relative(root).generic_string();
            return SafeRelativePath(k_Relative) ? k_Relative : std::string("<non-ASCII path>");
        }
    }
    return "<unknown>";
}

// Strips the sugar a raw `kind` test must not see: an attributed type (`T*
// _Nonnull`, kept by CXTranslationUnit_IncludeAttributedTypes so nullability
// survives) and elaboration.
auto Generator::Unwrap(CXType type) const -> CXType
{
    for (;;)
    {
        if (type.m_Kind == k_CxTypeAttributed)
        {
            type = m_Clang.m_ClangTypeGetModifiedType(type);
        }
        else if (type.m_Kind == k_CxTypeElaborated)
        {
            type = m_Clang.m_ClangTypeGetNamedType(type);
        }
        else
        {
            return type;
        }
    }
}

// Declared nullability of a C pointer type (`_Nonnull` / `_Nullable`), empty
// for a non-pointer. Plain C pointers are "unspecified".
auto Generator::Nullability(CXType type) const -> std::string
{
    if (m_Clang.m_ClangGetCanonicalType(type).m_Kind != k_CxTypePointer)
    {
        return "";
    }
    switch (m_Clang.m_ClangTypeGetNullability(type))
    {
    case 0:
        return "nonnull";
    case 1:
    case 4: // _Nullable_result
        return "nullable";
    default:
        return "unspecified";
    }
}

// `{ name = "n", nullability = "x" }` (nullability only for pointers).
auto Generator::Part(const std::string& name, CXType type, const std::optional<Contract>& contract) const -> std::string
{
    std::string result = "{ name = " + TomlQuote(name);
    if (const std::string k_Null = Nullability(type); !k_Null.empty())
    {
        result += ", nullability = " + TomlQuote(k_Null);
    }
    if (contract)
    {
        result += ", contract = " + TomlQuote(contract->m_Kind);
        if (!contract->m_Len.empty())
        {
            result += ", len = " + TomlQuote(contract->m_Len);
        }
    }
    return result + " }";
}

// One `[[item]]` table per emitted item, in output order.
void Generator::Note(std::string_view kind, const std::string& agniName, const std::string& cName,
                     const std::string& from, const std::string& extra)
{
    std::string entry = "\n[[item]]\nkind = " + TomlQuote(kind);
    entry += "\nname = " + TomlQuote(agniName);
    entry += "\nc_name = " + TomlQuote(cName);
    if (!from.empty())
    {
        entry += "\norigin = " + TomlQuote(from);
    }
    entry += "\n" + extra;
    m_Manifest.push_back(std::move(entry));
}

// D985: one Agni namespace for every emitted item; a second C entity mapping
// to a taken name (C tag vs ordinary name, keyword escape `type` vs `type_`)
// is E0611. CI.3 (D-CI3-1): one `--dylib-table` field, the bound function's
// type as an extern fn pointer; `@link::name` keeps the C symbol when the
// Agni name differs. Bounded: a symbol over dylib_table_max_symbol bytes
// stays out (noted), past dylib_table_max_fields fails.
void Generator::TableField(const std::string& agniName, const std::string& symbol, const char* abi,
                           const std::string& types, const std::string& result)
{
    if (symbol.size() > k_DylibTableMaxSymbol)
    {
        Skip("dylib table", symbol, "symbol name over 1024 bytes (not in the table)");
        return;
    }
    if (m_TableFields.size() >= k_DylibTableMaxFields)
    {
        if (m_Error.empty())
        {
            m_Error = "--dylib-table: the header binds more than 65536 functions";
        }
        return;
    }
    std::string field;
    if (agniName != symbol)
    {
        field = Cat("    @link::name(\"", symbol, "\")\n");
    }
    field += Cat("    pub ", agniName, ": extern ", abi, " fn(", types, ")", result, ";\n");
    m_TableFields.push_back(std::move(field));
}

auto Generator::Claim(const std::string& agniName, std::string_view kind, const std::string& cName) -> bool
{
    auto [it, fresh] = m_Names.emplace(agniName, std::string(kind) + " " + cName);
    if (fresh)
    {
        return true;
    }
    std::string message = "error[E0611]: C ";
    message += kind;
    message += ' ';
    message += cName;
    message += " maps to Agni name ";
    message += agniName;
    message += ", already taken by C ";
    message += it->second;
    m_Collisions.push_back(std::move(message));
    return false;
}

void Generator::TopLevel(CXCursor cursor)
{
    if (!InBoundFile(cursor))
    {
        return;
    }
    const std::string k_Name = Spelling(cursor);
    switch (cursor.m_Kind)
    {
    case k_CxCursorFunctionDecl:
        BindFunction(cursor, k_Name);
        break;
    case k_CxCursorStructDecl:
        if (m_Clang.m_ClangIsCursorDefinition(cursor) && !m_Clang.m_ClangCursorIsAnonymous(cursor))
        {
            Record(cursor, k_Name, k_Name);
        }
        break;
    case k_CxCursorTypedefDecl:
        TypedefDecl(cursor, k_Name);
        break;
    case k_CxCursorUnionDecl:
        if (m_Clang.m_ClangIsCursorDefinition(cursor) && !m_Clang.m_ClangCursorIsAnonymous(cursor))
        {
            Record(cursor, k_Name, k_Name);
        }
        break;
    case k_CxCursorEnumDecl:
        if (!m_Clang.m_ClangIsCursorDefinition(cursor))
        {
            break;
        }
        if (m_Clang.m_ClangCursorIsAnonymous(cursor))
        {
            m_AnonymousEnums.emplace_back(CursorLocation(cursor), cursor);
        }
        else
        {
            EnumDecl(cursor, k_Name);
        }
        break;
    case k_CxCursorVarDecl:
    {
        // R6a.9d: a `const` variable with a constant initializer (Vulkan's
        // 64-bit flag bits, `static const VkAccessFlagBits2 VK_ACCESS_2_.. =
        // 0x..ULL;`) is a constant.
        const CXType k_Type = m_Clang.m_ClangGetCursorType(cursor);
        const std::string k_Literal = m_Clang.m_ClangIsConstQualifiedType(k_Type)
                                          ? EvaluatedLiteral(m_Clang, m_Clang.m_ClangCursorEvaluate(cursor))
                                          : std::string();
        if (k_Name.starts_with("crux_"))
        {
            // The generator's own names (`crux_bind_c_macro_N`) never come from a
            // header.
            Skip("variable", k_Name, "name reserved by the " + std::string(BrandTitle()) + " runtime");
        }
        else if (k_Literal.empty() || !AsciiCIdentifier(k_Name))
        {
            Skip("variable", k_Name, "C globals are not bound yet");
        }
        else
        {
            Constant(k_Name, k_Type, k_Literal, "variable");
        }
        break;
    }
    default:
        break;
    }
}

} // namespace Agni::BindC
