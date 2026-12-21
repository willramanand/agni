#include "ffi/CHeader.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "abi/CallingConvention.hpp"
#include "ir/DataLayout.hpp"
#include "ir/RecordLayout.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Unit.hpp"
#include "source/PackageSpelling.hpp"
#include "support/Fingerprint.hpp"
#include "support/ToolName.hpp"

namespace Agni
{
namespace
{

// Words a C11 or C++17 compiler reserves: an Agni name spelled like one gets a
// trailing `_`.
auto CReserved(std::string_view word) -> bool
{
    static constexpr std::string_view k_Words[] = {"_Alignas",
                                                   "_Alignof",
                                                   "_Atomic",
                                                   "_Bool",
                                                   "_Complex",
                                                   "_Generic",
                                                   "_Imaginary",
                                                   "_Noreturn",
                                                   "_Static_assert",
                                                   "_Thread_local",
                                                   "alignas",
                                                   "alignof",
                                                   "and",
                                                   "asm",
                                                   "auto",
                                                   "bool",
                                                   "break",
                                                   "case",
                                                   "catch",
                                                   "char",
                                                   "class",
                                                   "const",
                                                   "constexpr",
                                                   "continue",
                                                   "decltype",
                                                   "default",
                                                   "delete",
                                                   "do",
                                                   "double",
                                                   "else",
                                                   "enum",
                                                   "explicit",
                                                   "export",
                                                   "extern",
                                                   "false",
                                                   "float",
                                                   "for",
                                                   "friend",
                                                   "goto",
                                                   "if",
                                                   "inline",
                                                   "int",
                                                   "long",
                                                   "mutable",
                                                   "namespace",
                                                   "new",
                                                   "noexcept",
                                                   "not",
                                                   "nullptr",
                                                   "operator",
                                                   "or",
                                                   "private",
                                                   "protected",
                                                   "public",
                                                   "register",
                                                   "restrict",
                                                   "return",
                                                   "short",
                                                   "signed",
                                                   "sizeof",
                                                   "static",
                                                   "static_assert",
                                                   "struct",
                                                   "switch",
                                                   "template",
                                                   "this",
                                                   "throw",
                                                   "true",
                                                   "try",
                                                   "typedef",
                                                   "typeid",
                                                   "typename",
                                                   "union",
                                                   "unsigned",
                                                   "using",
                                                   "virtual",
                                                   "void",
                                                   "volatile",
                                                   "while",
                                                   "xor"};
    return std::find(std::begin(k_Words), std::end(k_Words), word) != std::end(k_Words);
}

auto CWord(const std::string& word) -> std::string
{
    return CReserved(word) ? word + "_" : word;
}

// `Name` of a nominal type's internal `pkg.module.Name<args>`: the last path
// part of the base, then the args with every non-identifier byte as `_`.
auto CTypeName(const std::string& internal) -> std::string
{
    const auto k_Open = internal.find('<');
    const std::string k_Base = internal.substr(0, k_Open);
    const auto k_Dot = k_Base.rfind('.');
    std::string out = k_Dot == std::string::npos ? k_Base : k_Base.substr(k_Dot + 1);
    if (k_Open != std::string::npos)
    {
        for (const char k_C : internal.substr(k_Open))
        {
            const bool k_Ident =
                (k_C >= 'a' && k_C <= 'z') || (k_C >= 'A' && k_C <= 'Z') || (k_C >= '0' && k_C <= '9') || k_C == '_';
            out += k_Ident ? k_C : '_';
        }
        while (out.size() > 1 && out.back() == '_')
        {
            out.pop_back();
        }
    }
    return CWord(out);
}

// The include guard / macro prefix of `cmath.h`: `CMATH`.
auto MacroPrefix(const std::string& fileName) -> std::string
{
    const std::string k_Stem = fileName.substr(0, fileName.rfind('.'));
    std::string out;
    for (const char k_C : k_Stem)
    {
        if (k_C >= 'a' && k_C <= 'z')
        {
            out += static_cast<char>(k_C - 'a' + 'A');
        }
        else if ((k_C >= 'A' && k_C <= 'Z') || (k_C >= '0' && k_C <= '9'))
        {
            out += k_C;
        }
        else
        {
            out += '_';
        }
    }
    if (out.empty() || (out[0] >= '0' && out[0] <= '9'))
    {
        out = "CRUX_" + out;
    }
    return out;
}

// A `c enum` constant as written (`-1`, `0x10`, `1_000`, `7u8`): sign +
// magnitude.
auto EnumValue(const std::string& text) -> std::optional<std::pair<bool, uint64_t>>
{
    std::string_view rest = text;
    const bool k_Negative = rest.starts_with('-');
    if (k_Negative)
    {
        rest.remove_prefix(1);
    }
    unsigned base = 10;
    if (rest.size() > 2 && rest[0] == '0' && (rest[1] == 'x' || rest[1] == 'b' || rest[1] == 'o'))
    {
        base = rest[1] == 'x' ? 16 : rest[1] == 'b' ? 2 : 8;
        rest.remove_prefix(2);
    }
    uint64_t value = 0;
    bool digits = false;
    for (const char k_C : rest)
    {
        if (k_C == '_')
        {
            continue;
        }
        unsigned digit = 0;
        if (k_C >= '0' && k_C <= '9')
        {
            digit = static_cast<unsigned>(k_C - '0');
        }
        else if (base == 16 && k_C >= 'a' && k_C <= 'f')
        {
            digit = static_cast<unsigned>(k_C - 'a' + 10);
        }
        else if (base == 16 && k_C >= 'A' && k_C <= 'F')
        {
            digit = static_cast<unsigned>(k_C - 'A' + 10);
        }
        else
        {
            break; // a type suffix (`u8`, `i32`)
        }
        if (digit >= base || value > (UINT64_MAX - digit) / base)
        {
            return std::nullopt;
        }
        value = value * base + digit;
        digits = true;
    }
    if (!digits)
    {
        return std::nullopt;
    }
    return std::pair{k_Negative, value};
}

class Writer
{
public:
    Writer(const Program& program, const CHeaderOptions& options)
        : m_Program(program), m_Prefix(MacroPrefix(options.m_FileName)), m_Shared(options.m_Shared)
    {
    }

    auto Run() -> CHeader
    {
        std::vector<std::pair<const Unit*, const Function*>> exports;
        for (const auto& unit : m_Program.m_Units)
        {
            for (const auto& f : unit->m_Module.m_Functions)
            {
                if (LibraryExport(m_Program, *unit, f))
                {
                    exports.emplace_back(unit.get(), &f);
                }
            }
        }
        std::string prototypes;
        for (const auto& [k_Unit, k_F] : exports)
        {
            m_AtUnit = k_Unit;
            m_AtSpan = k_F->m_Span;
            prototypes += Prototype(*k_Unit, *k_F);
            if (m_Failed)
            {
                return {};
            }
        }
        return Assemble(prototypes);
    }

private:
    const Program& m_Program;
    std::string m_Prefix;
    bool m_Shared;
    const Unit* m_AtUnit = nullptr;
    Span m_AtSpan;
    bool m_Failed = false;
    // C name -> the internal name that owns it (one C name, one type).
    std::map<std::string, std::string> m_Owners;
    std::set<std::string> m_ForwardDone, m_Defined, m_SimdDone;
    std::string m_Forwards, m_Definitions, m_SimdTypes;

    void Refuse(const std::string& why)
    {
        if (m_Failed)
        {
            return;
        }
        m_Failed = true;
        m_AtUnit->m_Source->RecordError("E0614", "the C header cannot spell this export: " + why, m_AtSpan);
    }

    [[nodiscard]]
    auto Nominal(const Type& t) const -> const Structure*
    {
        if (t.m_Form != Type::Form::Named || !m_Program.m_Structures)
        {
            return nullptr;
        }
        const auto k_Found = m_Program.m_Structures->find(t.m_Name.Str());
        return k_Found == m_Program.m_Structures->end() ? nullptr : k_Found->second;
    }

    auto Claim(const std::string& internal) -> std::string
    {
        std::string name = CTypeName(internal);
        const auto [k_It, k_Inserted] = m_Owners.emplace(name, internal);
        if (!k_Inserted && k_It->second != internal)
        {
            Refuse("types `" + DisplayName(k_It->second) + "` and `" + DisplayName(internal) + "` would both be `" +
                   name + "` in C; rename one");
            return {};
        }
        return name;
    }

    static auto Scalar(const Type& t) -> std::string
    {
        const std::string k_Name = t.m_Name.Str();
        static const std::map<std::string, std::string> k_Table = {{"i8", "int8_t"},
                                                                   {"i16", "int16_t"},
                                                                   {"i32", "int32_t"},
                                                                   {"i64", "int64_t"},
                                                                   {"u8", "uint8_t"},
                                                                   {"u16", "uint16_t"},
                                                                   {"u32", "uint32_t"},
                                                                   {"u64", "uint64_t"},
                                                                   {"usize", "size_t"},
                                                                   {"isize", "ptrdiff_t"},
                                                                   {"f32", "float"},
                                                                   {"f64", "double"},
                                                                   {"f16", "_Float16"},
                                                                   {"bf16", "__bf16"},
                                                                   {"bool", "bool"},
                                                                   {"i128", "__int128"},
                                                                   {"u128", "unsigned __int128"},
                                                                   {"void", "void"}};
        const auto k_Found = k_Table.find(k_Name);
        return k_Found == k_Table.end() ? std::string{} : k_Found->second;
    }

    // `crux_f32x4`: one typedef per Simd shape, guarded so two generated headers
    // can meet.
    auto Simd(const Type& t) -> std::string
    {
        const auto k_Lane = Scalar(*t.m_Element);
        if (k_Lane.empty() || t.m_Element->m_Name == "bool")
        {
            Refuse("`" + DisplayName(t.m_Name.Str()) + "` has no C lane type");
            return {};
        }
        const std::string k_Name = "crux_" + t.m_Element->m_Name.Str() + "x" + std::to_string(t.m_Length);
        if (m_SimdDone.insert(k_Name).second)
        {
            const auto k_Shape = SimdLayout(t);
            const std::string k_Guard = "CRUX_SIMD_" + t.m_Element->m_Name.Str() + "X" + std::to_string(t.m_Length);
            std::string upper;
            for (const char k_C : k_Guard)
            {
                upper += (k_C >= 'a' && k_C <= 'z') ? static_cast<char>(k_C - 'a' + 'A') : k_C;
            }
            m_SimdTypes += "#ifndef " + upper + "\n#define " + upper + "\n#if defined(__clang__)\n" + "typedef " +
                           k_Lane + " " + k_Name + " __attribute__((ext_vector_type(" + std::to_string(t.m_Length) +
                           ")));\n#else\ntypedef struct " + k_Name + " {\n" + "    " + m_Prefix + "_ALIGNAS(" +
                           std::to_string(k_Shape.m_Align) + ") " + k_Lane + " v[" + std::to_string(t.m_Length) +
                           "];\n} " + k_Name + ";\n#endif\n#endif\n" + AssertSize(k_Name, k_Shape) + "\n";
        }
        return k_Name;
    }

    [[nodiscard]]
    auto AssertSize(const std::string& name, struct StorageLayout shape) const -> std::string
    {
        return m_Prefix + "_STATIC_ASSERT(sizeof(" + name + ") == " + std::to_string(shape.m_Size) + ", \"" + name +
               " size\");\n" + m_Prefix + "_STATIC_ASSERT(" + m_Prefix + "_ALIGNOF(" + name +
               ") == " + std::to_string(shape.m_Align) + ", \"" + name + " alignment\");\n";
    }

    void Forward(const std::string& keyword, const std::string& name)
    {
        if (m_ForwardDone.insert(name).second)
        {
            m_Forwards += "typedef " + keyword + " " + name + " " + name + ";\n";
        }
    }

    // The C spelling of `t` as a base type (declarators add `*` / `[N]` /
    // `(..)`), defining what a value of it needs; `pointee`: reached through a
    // pointer, so a native record is a handle.
    auto Base(const Type& t, bool pointee) -> std::string
    {
        if (t.Simd())
        {
            return Simd(t);
        }
        if (const auto k_S = Scalar(t); !k_S.empty())
        {
            return k_S;
        }
        const auto* record = Nominal(t);
        if (!record)
        {
            if (pointee && t.m_Form == Type::Form::Named && m_Program.m_Enumerations &&
                m_Program.m_Enumerations->contains(t.m_Name.Str()))
            {
                const auto k_Name = Claim(t.m_Name.Str());
                Forward("struct", k_Name);
                return k_Name;
            }
            Refuse("type `" + DisplayName(t.m_Name.Str()) + "` has no C spelling");
            return {};
        }
        auto name = Claim(t.m_Name.Str());
        if (m_Failed)
        {
            return {};
        }
        if (record->m_COpaque)
        {
            Forward("struct", name);
            return name;
        }
        if (record->m_Distinct)
        {
            DefineDistinct(*record, name);
            return name;
        }
        if (record->m_CLayout)
        {
            const auto k_Laid = m_Program.m_NominalLayouts->find(t.m_Name.Str());
            if (k_Laid == m_Program.m_NominalLayouts->end() || k_Laid->second.m_Size == 0)
            {
                // C has no empty struct: an empty or unsized record is a handle.
                Forward(record->m_CUnion ? "union" : "struct", name);
                return name;
            }
            Forward(record->m_CUnion ? "union" : "struct", name);
            DefineRecord(*record, name);
            return name;
        }
        if (pointee)
        {
            Forward("struct", name); // a native record: opaque to C
            return name;
        }
        Refuse("native type `" + DisplayName(t.m_Name.Str()) + "` crosses by value");
        return {};
    }

    // `decl(t, "x")` = `int32_t x`, `const float *x`, `int32_t (*x)(int32_t)`,
    // `uint8_t x[4]`.
    auto Declare(const Type& t, const std::string& inner, bool pointee = false, bool constant = false) -> std::string
    {
        if (m_Failed)
        {
            return {};
        }
        const std::string k_Qualifier = constant ? "const " : "";
        switch (t.m_Form)
        {
        case Type::Form::Pointer:
        case Type::Form::ConstPointer:
        {
            std::string next = "*" + (constant ? std::string(" const ") : std::string()) + inner;
            const auto& element = *t.m_Element;
            if (element.m_Form == Type::Form::Array || element.FnPointer())
            {
                next = "(" + next + ")";
            }
            return Declare(element, next, true, t.m_Form == Type::Form::ConstPointer);
        }
        case Type::Form::Optional:
            if (!t.NullNiche())
            {
                Refuse("optional `" + DisplayName(t.m_Name.Str()) + "` has no C form");
                return {};
            }
            return Declare(*t.m_Element, inner, pointee, constant);
        case Type::Form::Array:
            if (t.m_Length == Type::k_Unsized)
            {
                Refuse("an unsized array has no C form");
                return {};
            }
            return Declare(*t.m_Element, inner + "[" + std::to_string(t.m_Length) + "]", false, constant);
        case Type::Form::FnPointer:
        {
            if (!t.CFnPointer() || t.FnAbi() != Agni::Abi::C)
            {
                Refuse("only `extern C fn` pointers cross into C");
                return {};
            }
            std::string params;
            for (const auto& p : *t.m_Params)
            {
                params += (params.empty() ? "" : ", ") + Declare(p, "");
                if (m_Failed)
                {
                    return {};
                }
            }
            if (t.CVariadic())
            {
                params += params.empty() ? "..." : ", ...";
            }
            if (params.empty())
            {
                params = "void";
            }
            return Declare(*t.m_Element, "(*" + (constant ? std::string("const ") : "") + inner + ")(" + params + ")");
        }
        case Type::Form::Named:
        {
            const auto k_B = Base(t, pointee);
            if (m_Failed)
            {
                return {};
            }
            return k_Qualifier + k_B + (inner.empty() ? "" : " " + inner);
        }
        case Type::Form::SharedReference:
        case Type::Form::MutableReference:
        case Type::Form::Owner:
        case Type::Form::Result:
        case Type::Form::Parameter:
        case Type::Form::Interface:
        case Type::Form::Tuple:
            Refuse("type `" + DisplayName(t.m_Name.Str()) + "` has no C form");
            return {};
        }
    }

    void DefineDistinct(const Structure& record, const std::string& name)
    {
        if (!m_Defined.insert(name).second)
        {
            return;
        }
        std::string text = "typedef " + Declare(record.m_Fields[0].m_Type, name) + ";\n";
        if (record.m_CEnum)
        {
            std::string constants;
            std::string defines;
            for (const auto& member : record.m_CEnumMembers)
            {
                const auto k_Value = EnumValue(member.m_Value);
                if (!k_Value)
                {
                    Refuse("c enum constant `" + member.m_Name + "` is not an integer literal");
                    return;
                }
                const auto [k_Negative, k_Magnitude] = *k_Value;
                const std::string k_Constant = name + "_" + member.m_Name;
                if (k_Magnitude <= (k_Negative ? 2147483648ULL : 2147483647ULL))
                {
                    constants +=
                        "    " + k_Constant + " = " + (k_Negative ? "-" : "") + std::to_string(k_Magnitude) + ",\n";
                }
                else
                {
                    defines.append("#define ").append(k_Constant).append(" ((").append(name);
                    defines.append(k_Negative ? ")-" : ")").append(std::to_string(k_Magnitude));
                    defines.append(k_Negative ? "LL)\n" : "ULL)\n");
                }
            }
            if (!constants.empty())
            {
                text += "enum {\n" + constants + "};\n";
            }
            text += defines;
        }
        m_Definitions += text + "\n";
    }

    void DefineRecord(const Structure& record, const std::string& name)
    {
        if (!m_Defined.insert(name).second)
        {
            return;
        }
        if (Layout::HasBitfields(record))
        {
            Refuse("c struct `" + name + "` has bitfields (no portable C spelling yet)");
            return;
        }
        if (Layout::PackedCap(record.m_Annotations) != 0)
        {
            Refuse("c struct `" + name + "` is packed (no portable C spelling yet)");
            return;
        }
        const auto k_Laid = RecordLayout(m_Program, record);
        const auto k_Raise = Layout::RecordAlignment(record.m_Annotations);
        std::string body;
        std::string asserts;
        for (size_t i = 0; i < record.m_Fields.size(); ++i)
        {
            const auto& field = record.m_Fields[i];
            const auto k_Natural = ComputeStorageLayout(m_Program, field.m_Type);
            auto align = k_Laid.m_Fields[i].m_Storage.m_Align;
            if (i == 0 && k_Raise > align)
            {
                align = k_Raise; // the record's raise, spelled on its first member
            }
            const std::string k_Member = CWord(field.m_Name);
            const std::string k_AlignasText =
                align > k_Natural.m_Align ? m_Prefix + "_ALIGNAS(" + std::to_string(align) + ") " : std::string{};
            body += "    " + k_AlignasText + Declare(field.m_Type, k_Member) + ";\n";
            asserts.append(m_Prefix).append("_STATIC_ASSERT(offsetof(").append(name).append(", ");
            asserts.append(k_Member).append(") == ").append(std::to_string(k_Laid.m_Fields[i].m_Offset));
            asserts.append(", \"").append(name).append(".").append(k_Member).append(" offset\");\n");
        }
        m_Definitions += DocLines(UnitOf(record.m_ModuleName), record.m_Span.m_Start) +
                         std::string(record.m_CUnion ? "union " : "struct ") + name + " {\n" + body + "};\n" +
                         AssertSize(name, k_Laid.m_Whole) + asserts + "\n";
    }

    // The `///` lines directly above the declaration starting at byte `start` of
    // `unit`, as `//` lines (the checker does not attach doc comments; only `agni
    // doc` does).
    static auto DocLines(const Unit* unit, size_t start) -> std::string
    {
        if (!unit || start > unit->m_Source->m_Text.size())
        {
            return {};
        }
        const std::string_view k_Text(unit->m_Source->m_Text);
        std::vector<std::string_view> lines;
        size_t lineStart = k_Text.rfind('\n', start == 0 ? 0 : start - 1);
        lineStart = lineStart == std::string_view::npos || start == 0 ? 0 : lineStart + 1;
        while (lineStart > 0)
        {
            const size_t k_End = lineStart - 1; // the '\n' ending the previous line
            const auto k_Before = k_End == 0 ? std::string_view::npos : k_Text.rfind('\n', k_End - 1);
            const size_t k_Begin = k_Before == std::string_view::npos ? 0 : k_Before + 1;
            auto line = k_Text.substr(k_Begin, k_End - k_Begin);
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            {
                line.remove_prefix(1);
            }
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            {
                line.remove_suffix(1);
            }
            if (!line.starts_with("///") || lines.size() >= 64)
            {
                break;
            }
            line.remove_prefix(3);
            lines.push_back(line);
            lineStart = k_Begin;
        }
        std::string out;
        for (auto it = lines.rbegin(); it != lines.rend(); ++it)
        {
            // A trailing backslash (even before spaces) would splice the next line
            // into the comment (C translation phase 2), so end such a line with a
            // harmless dot.
            out += "//" + std::string(*it) + (it->ends_with('\\') ? " .\n" : "\n");
        }
        return out;
    }
    [[nodiscard]]
    auto UnitOf(const std::string& moduleName) const -> const Unit*
    {
        for (const auto& unit : m_Program.m_Units)
        {
            if (unit->m_Module.m_Name == moduleName)
            {
                return unit.get();
            }
        }
        return nullptr;
    }

    auto Prototype(const Unit& unit, const Function& f) -> std::string
    {
        if (f.m_Abi != Agni::Abi::C)
        {
            Refuse("only the C calling convention is spelled");
            return {};
        }
        std::string params;
        for (const auto& p : f.m_Parameters)
        {
            params += (params.empty() ? "" : ", ") + Declare(p.m_Type, CWord(p.m_Name));
            if (m_Failed)
            {
                return {};
            }
        }
        if (params.empty())
        {
            params = "void";
        }
        return DocLines(&unit, f.m_Span.m_Start) + m_Prefix + "_API " +
               Declare(f.m_Result, f.m_LinkName + "(" + params + ")") + ";\n";
    }

    [[nodiscard]]
    auto Assemble(const std::string& prototypes) const -> CHeader
    {
        const std::string k_Guard = m_Prefix + "_H";
        std::string out = "// Generated by " + std::string(k_ToolName) + " --emit-header; do not edit.\n#ifndef " +
                          k_Guard + "\n#define " + k_Guard +
                          "\n\n#include <stdbool.h>\n#include "
                          "<stddef.h>\n#include <stdint.h>\n\n";
        out += "#if defined(__cplusplus)\n#define " + m_Prefix + "_STATIC_ASSERT static_assert\n" + "#define " +
               m_Prefix + "_ALIGNOF(T) alignof(T)\n#define " + m_Prefix + "_ALIGNAS(N) alignas(N)\n#else\n#define " +
               m_Prefix + "_STATIC_ASSERT _Static_assert\n#define " + m_Prefix + "_ALIGNOF(T) _Alignof(T)\n" +
               "#define " + m_Prefix + "_ALIGNAS(N) _Alignas(N)\n#endif\n";
        // F-039: one header for every target of a shared library (a repo shared by
        // a Windows and a Linux build gets the same bytes), so the import spelling
        // is chosen by the C compiler, not by the build that wrote the header.
        if (m_Shared)
        {
            out += "#if defined(_WIN32)\n#define " + m_Prefix +
                   "_API __declspec(dllimport)\n#elif defined(__GNUC__)\n#define " + m_Prefix +
                   "_API __attribute__((visibility(\"default\")))\n#else\n#define " + m_Prefix + "_API\n#endif\n";
        }
        else
        {
            out += "#define " + m_Prefix + "_API\n";
        }
        out += "\n#if defined(__cplusplus)\nextern \"C\" {\n#endif\n\n";
        if (!m_SimdTypes.empty())
        {
            out += m_SimdTypes;
        }
        if (!m_Forwards.empty())
        {
            out += m_Forwards + "\n";
        }
        out += m_Definitions + prototypes;
        // The ABI tie: the symbol names a hash of everything above, the library
        // defines it (LoweringOptions::abi_symbol) and the header references it
        // from every translation unit, so a host built with a stale header fails to
        // link with the symbol named.
        // `/include:` on MSVC-style links (a DLL's data is reached through
        // `__imp_`).
        const std::string k_Symbol = m_Prefix + "_CRUX_ABI_" + Fingerprint(out).substr(0, 16);
        out += "\n// ABI check: the library generated with this header defines " + k_Symbol +
               ".\n// \"undefined symbol " + k_Symbol +
               "\" = this header and the library come from different builds;\n// "
               "regenerate "
               "the header with the library (" +
               std::string(k_ToolName) + " --emit-header).\n" + m_Prefix + "_API extern const unsigned char " +
               k_Symbol + ";\n#if defined(_MSC_VER)\n#pragma comment(linker, \"/include:" + (m_Shared ? "__imp_" : "") +
               k_Symbol + "\")\n#else\nstatic const unsigned char* const " + m_Prefix +
               "_crux_abi_ref __attribute__((used)) = &" + k_Symbol + ";\n#endif\n";
        out += "\n#if defined(__cplusplus)\n}\n#endif\n\n#endif // " + k_Guard + "\n";
        return {out, k_Symbol};
    }
};

} // namespace

auto GenerateCHeader(const Program& program, const CHeaderOptions& options) -> CHeader
{
    return Writer(program, options).Run();
}

} // namespace Agni
