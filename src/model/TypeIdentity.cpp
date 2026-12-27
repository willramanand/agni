#include "model/TypeIdentity.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "model/Declarations.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"

namespace Agni
{

namespace
{
void AppendUnsigned(std::string& out, uint64_t value)
{
    char buffer[24];
    const auto [k_End, k_Ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
    if (k_Ec == std::errc{})
    {
        out.append(buffer, static_cast<size_t>(k_End - buffer));
    }
}

void AppendWideDecimal(std::string& out, Wide value)
{
    if (value == 0)
    {
        out.push_back('0');
        return;
    }
    const bool k_Negative = value < 0;
    std::array<char, 96> buffer{};
    size_t count = 0;
    for (; value != 0 && count < buffer.size(); value /= 10)
    {
        const auto k_Digit = static_cast<int>(value % 10);
        buffer[count++] = static_cast<char>('0' + (k_Digit < 0 ? -k_Digit : k_Digit));
    }
    if (k_Negative && count < buffer.size())
    {
        buffer[count++] = '-';
    }
    for (size_t i = count; i > 0; --i)
    {
        out.push_back(buffer[i - 1]);
    }
}

// Canonical, length-prefixed spelling of a resolved type for instance mangling
// (D116): form, then the leaf name / array length / children, so distinct types
// never share an encoding.
void AppendCanonicalType(const Type& t, std::string& out)
{
    AppendUnsigned(out, static_cast<uint64_t>(t.m_Form));
    if (t.m_Form == Type::Form::Tuple || (t.m_Form == Type::Form::Named && t.m_Params))
    {
        out.push_back('T');
        AppendUnsigned(out, t.m_Params ? t.m_Params->size() : 0);
        out.push_back(':');
        if (t.m_Params)
        {
            for (const auto& elem : *t.m_Params)
            {
                AppendCanonicalType(elem, out);
                out.push_back(',');
            }
        }
        return;
    }
    if (t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter)
    {
        out.push_back('N');
        AppendUnsigned(out, t.m_Name.Size());
        out.push_back(':');
        out.append(t.m_Name.Str());
        return;
    }
    // H9.2: a function pointer's name is its whole signature (ABI, parameters,
    // `...`); its element is only the result, so `fn(): i32` and `fn(i32): i32`
    // would share an instance. RF2.d.1 (F-036): an interface referent's name is
    // the interface (`&Shape` vs `&Draw`), and a `Fn(..)` / `FnMut(..)` /
    // `FnOnce(..)` one spells its signature like a fn pointer; both dropped it,
    // so `ArenaList<&Fn(&mut A)>` and `<&Fn(&mut B)>` shared one instance.
    if (t.m_Form == Type::Form::FnPointer || t.m_Form == Type::Form::Interface)
    {
        out.push_back(t.m_Form == Type::Form::FnPointer ? 'F' : 'I');
        AppendUnsigned(out, t.m_Name.Size());
        out.push_back(':');
        out.append(t.m_Name.Str());
        if (t.m_Form == Type::Form::Interface && t.m_ShareQualified)
        {
            out.append("+S", 2);
        }
    }
    if (t.m_Params)
    { // the parameter types themselves, not only their display
      // spelling
        out.push_back('P');
        AppendUnsigned(out, t.m_Params->size());
        out.push_back(':');
        for (const auto& param : *t.m_Params)
        {
            AppendCanonicalType(param, out);
            out.push_back(',');
        }
    }
    if (t.m_Form == Type::Form::Array)
    {
        if (t.m_LengthExpr)
        {
            out.append("AE", 2);
            AppendUnsigned(out, t.m_LengthText.Size());
            out.push_back(':');
            out.append(t.m_LengthText.Str());
        }
        else
        {
            out.push_back('A');
            AppendUnsigned(out, t.m_Length);
            out.push_back(':');
        }
    }
    if (t.m_Element)
    {
        AppendCanonicalType(*t.m_Element, out);
    }
    if (t.m_Error)
    {
        AppendCanonicalType(*t.m_Error, out);
    }
}

void AppendStructuralLayout(const Program& program, const Type& t, std::vector<std::string_view>& open,
                            std::string& out)
{
    switch (t.m_Form)
    {
    case Type::Form::Optional:
        out.append("?(", 2);
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out.push_back(')');
        return;
    case Type::Form::SharedReference:
        out.append("&(", 2);
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out.push_back(')');
        return;
    case Type::Form::MutableReference:
        out.append("&mut(", 5);
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out.push_back(')');
        return;
    case Type::Form::Owner:
        out.append("own(", 4);
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out.push_back(')');
        return;
    case Type::Form::Pointer:
        out.append("ptr(", 4);
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out.push_back(')');
        return;
    case Type::Form::ConstPointer:
        out.append("cptr(", 5);
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out.push_back(')');
        return;
    case Type::Form::Result:
        out.append("res(", 4);
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out.push_back(',');
        AppendStructuralLayout(program, *t.m_Error, open, out);
        out.push_back(')');
        return;
    case Type::Form::Array:
        out.append("arr[", 4);
        AppendUnsigned(out, t.m_Length);
        out.append("](", 2);
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out.push_back(')');
        return;
    case Type::Form::Tuple:
        out.append("tup(", 4);
        if (t.m_Params)
        {
            for (size_t i = 0; i < t.m_Params->size(); ++i)
            {
                if (i != 0)
                {
                    out.push_back(',');
                }
                AppendStructuralLayout(program, (*t.m_Params)[i], open, out);
            }
        }
        out.push_back(')');
        return;
    case Type::Form::FnPointer:
        out.append("fn(", 3);
        if (t.m_Params)
        {
            for (size_t i = 0; i < t.m_Params->size(); ++i)
            {
                if (i != 0)
                {
                    out.push_back(',');
                }
                AppendStructuralLayout(program, (*t.m_Params)[i], open, out);
            }
        }
        out.append("):", 2);
        AppendStructuralLayout(program, *t.m_Element, open, out);
        return;
    case Type::Form::Interface:
        out.append("iface:", 6);
        out.append(t.m_Name.Str());
        if (t.m_ShareQualified)
        {
            out.append("+Share", 6);
        }
        return;
    case Type::Form::Parameter:
        out.append("param:", 6);
        out.append(t.m_Name.Str());
        return;
    case Type::Form::Named:
        break;
    }
    const std::string_view k_Key = t.m_Name.Str();
    if (program.m_Structures)
    {
        if (const auto k_Found = program.m_Structures->find(k_Key); k_Found != program.m_Structures->end())
        {
            const auto& s = *k_Found->second;
            if (std::ranges::find(open, k_Key) != open.end())
            {
                out.append("cycle:", 6);
                out.append(s.m_Name);
                return;
            }
            if (open.empty())
            {
                open.reserve(16);
            }
            open.push_back(k_Key);
            out.append(s.m_CUnion ? "cunion{" : s.m_CLayout ? "cstruct{" : "struct{");
            out.append(s.m_Name);
            if (program.m_NominalLayouts)
            {
                if (const auto k_Laid = program.m_NominalLayouts->find(k_Key);
                    k_Laid != program.m_NominalLayouts->end())
                {
                    out.push_back('#');
                    AppendUnsigned(out, k_Laid->second.m_Size);
                    out.push_back('/');
                    AppendUnsigned(out, k_Laid->second.m_Align);
                }
            }
            out.push_back(';');
            for (const auto& f : s.m_Fields)
            {
                out.append(f.m_Name);
                out.push_back(':');
                AppendStructuralLayout(program, f.m_Type, open, out);
                out.push_back(';');
            }
            out.push_back('}');
            open.pop_back();
            return;
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto k_Found = program.m_Enumerations->find(k_Key); k_Found != program.m_Enumerations->end())
        {
            const auto& e = *k_Found->second;
            if (std::ranges::find(open, k_Key) != open.end())
            {
                out.append("cycle:", 6);
                out.append(e.m_Name);
                return;
            }
            if (open.empty())
            {
                open.reserve(16);
            }
            open.push_back(k_Key);
            out.append("enum{", 5);
            out.append(e.m_Name);
            if (e.m_ReprType)
            {
                out.push_back(':');
                out.append(e.m_ReprType->m_Name.Str());
            }
            out.push_back(';');
            for (const auto& v : e.m_Variants)
            {
                out.append(v.m_Name);
                if (v.m_HasDiscriminant)
                {
                    out.push_back('=');
                    AppendWideDecimal(out, v.m_DiscriminantValue);
                }
                out.push_back('(');
                for (size_t i = 0; i < v.m_Fields.size(); ++i)
                {
                    if (i != 0)
                    {
                        out.push_back(',');
                    }
                    out.append(v.m_Fields[i].m_Name);
                    out.push_back(':');
                    AppendStructuralLayout(program, v.m_Fields[i].m_Type, open, out);
                }
                out.append(");", 2);
            }
            out.push_back('}');
            open.pop_back();
            return;
        }
    }
    out.append(k_Key);
}

auto IdentityWords(std::string_view key) -> std::pair<uint64_t, uint64_t>
{
    const Digest k_Digest = HashBytes(key);
    const auto k_ReadBe64 = [&](size_t at) -> uint64_t
    {
        uint64_t v = 0;
        for (size_t i = 0; i < 8; ++i)
        {
            v = (v << 8u) | static_cast<uint64_t>(k_Digest[at + i]);
        }
        return v;
    };
    return {k_ReadBe64(0), k_ReadBe64(8)};
}
} // namespace
auto InstanceLinkName(const std::string& base, const std::vector<Type>& args) -> std::string
{
    std::string text;
    text.reserve(64 + args.size() * 16);
    text.append("agni-instance-1\n", 16);
    AppendUnsigned(text, args.size());
    text.push_back(';');
    for (const auto& argument : args)
    {
        AppendCanonicalType(argument, text);
        text.push_back(';');
    }
    const Digest k_Digest = HashBytes(text);
    static constexpr char k_HexDigits[] = "0123456789abcdef";
    std::string result;
    result.reserve(base.size() + 2 + 32);
    result.append(base);
    result.append("$g", 2);
    for (size_t i = 0; i < 16; ++i)
    {
        const unsigned int k_Byte = k_Digest[i];
        result.push_back(k_HexDigits[k_Byte >> 4U]);
        result.push_back(k_HexDigits[k_Byte & 15U]);
    }
    return result;
}
auto ReflectTypeId(const Type& type) -> std::pair<uint64_t, uint64_t>
{
    std::string key;
    key.reserve(64);
    key.append("agni-type-id-1\n", 15);
    AppendCanonicalType(type, key);
    return IdentityWords(key);
}
auto ReflectLayoutId(const Program& program, const Type& type) -> std::pair<uint64_t, uint64_t>
{
    std::string key;
    key.reserve(128);
    key.append("agni-layout-id-1\n", 17);
    std::vector<std::string_view> open;
    AppendStructuralLayout(program, type, open, key);
    return IdentityWords(key);
}

} // namespace Agni
