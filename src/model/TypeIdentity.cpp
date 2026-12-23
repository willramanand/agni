#include "model/TypeIdentity.hpp"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "model/Declarations.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/WideDecimal.hpp"

namespace Agni
{

namespace
{
// Canonical, length-prefixed spelling of a resolved type for instance mangling
// (D116): form, then the leaf name / array length / children, so distinct types
// never share an encoding.
void AppendCanonicalType(const Type& t, std::string& out)
{
    out += std::to_string(static_cast<int>(t.m_Form));
    if (t.m_Form == Type::Form::Tuple || (t.m_Form == Type::Form::Named && t.m_Params))
    {
        out += 'T' + std::to_string(t.m_Params ? t.m_Params->size() : 0) + ':';
        if (t.m_Params)
        {
            for (const auto& elem : *t.m_Params)
            {
                AppendCanonicalType(elem, out);
                out += ',';
            }
        }
        return;
    }
    if (t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter)
    {
        out += 'N' + std::to_string(t.m_Name.Size()) + ':';
        out.append(t.m_Name);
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
        out += (t.m_Form == Type::Form::FnPointer ? 'F' : 'I') + std::to_string(t.m_Name.Size()) + ':';
        out.append(t.m_Name);
        if (t.m_Form == Type::Form::Interface && t.m_ShareQualified)
        {
            out += "+S";
        }
    }
    if (t.m_Params)
    { // the parameter types themselves, not only their display
      // spelling
        out += 'P' + std::to_string(t.m_Params->size()) + ':';
        for (const auto& param : *t.m_Params)
        {
            AppendCanonicalType(param, out);
            out += ',';
        }
    }
    if (t.m_Form == Type::Form::Array)
    {
        if (t.m_LengthExpr)
        {
            out += "AE" + std::to_string(t.m_LengthText.Size()) + ':';
            out.append(t.m_LengthText);
        }
        else
        {
            out += 'A' + std::to_string(t.m_Length) + ':';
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

void AppendStructuralLayout(const Program& program, const Type& t, std::set<std::string>& open, std::string& out)
{
    switch (t.m_Form)
    {
    case Type::Form::Optional:
        out += "?(";
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out += ')';
        return;
    case Type::Form::SharedReference:
        out += "&(";
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out += ')';
        return;
    case Type::Form::MutableReference:
        out += "&mut(";
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out += ')';
        return;
    case Type::Form::Owner:
        out += "own(";
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out += ')';
        return;
    case Type::Form::Pointer:
        out += "ptr(";
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out += ')';
        return;
    case Type::Form::ConstPointer:
        out += "cptr(";
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out += ')';
        return;
    case Type::Form::Result:
        out += "res(";
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out += ',';
        AppendStructuralLayout(program, *t.m_Error, open, out);
        out += ')';
        return;
    case Type::Form::Array:
        out += "arr[";
        out += std::to_string(t.m_Length);
        out += "](";
        AppendStructuralLayout(program, *t.m_Element, open, out);
        out += ')';
        return;
    case Type::Form::Tuple:
        out += "tup(";
        if (t.m_Params)
        {
            for (size_t i = 0; i < t.m_Params->size(); ++i)
            {
                if (i)
                {
                    out += ',';
                }
                AppendStructuralLayout(program, (*t.m_Params)[i], open, out);
            }
        }
        out += ')';
        return;
    case Type::Form::FnPointer:
        out += "fn(";
        if (t.m_Params)
        {
            for (size_t i = 0; i < t.m_Params->size(); ++i)
            {
                if (i)
                {
                    out += ',';
                }
                AppendStructuralLayout(program, (*t.m_Params)[i], open, out);
            }
        }
        out += "):";
        AppendStructuralLayout(program, *t.m_Element, open, out);
        return;
    case Type::Form::Interface:
        out += "iface:";
        out += t.m_Name.Str();
        if (t.m_ShareQualified)
        {
            out += "+Share";
        }
        return;
    case Type::Form::Parameter:
        out += "param:";
        out += t.m_Name.Str();
        return;
    case Type::Form::Named:
        break;
    }
    const std::string k_Key = t.m_Name.Str();
    if (program.m_Structures)
    {
        if (const auto k_Found = program.m_Structures->find(k_Key); k_Found != program.m_Structures->end())
        {
            const auto& s = *k_Found->second;
            if (!open.insert(k_Key).second)
            {
                out += "cycle:" + s.m_Name;
                return;
            }
            out += s.m_CUnion ? "cunion{" : s.m_CLayout ? "cstruct{" : "struct{";
            out += s.m_Name;
            if (program.m_NominalLayouts)
            {
                if (const auto k_Laid = program.m_NominalLayouts->find(k_Key);
                    k_Laid != program.m_NominalLayouts->end())
                {
                    out += '#';
                    out += std::to_string(k_Laid->second.m_Size);
                    out += '/';
                    out += std::to_string(k_Laid->second.m_Align);
                }
            }
            out += ';';
            for (const auto& f : s.m_Fields)
            {
                out += f.m_Name;
                out += ':';
                AppendStructuralLayout(program, f.m_Type, open, out);
                out += ';';
            }
            out += '}';
            open.erase(k_Key);
            return;
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto k_Found = program.m_Enumerations->find(k_Key); k_Found != program.m_Enumerations->end())
        {
            const auto& e = *k_Found->second;
            if (!open.insert(k_Key).second)
            {
                out += "cycle:" + e.m_Name;
                return;
            }
            out += "enum{";
            out += e.m_Name;
            if (e.m_ReprType)
            {
                out += ':';
                out += e.m_ReprType->m_Name.Str();
            }
            out += ';';
            for (const auto& v : e.m_Variants)
            {
                out += v.m_Name;
                if (v.m_HasDiscriminant)
                {
                    out += '=';
                    out += WideDecimal(v.m_DiscriminantValue);
                }
                out += '(';
                for (size_t i = 0; i < v.m_Fields.size(); ++i)
                {
                    if (i)
                    {
                        out += ',';
                    }
                    out += v.m_Fields[i].m_Name;
                    out += ':';
                    AppendStructuralLayout(program, v.m_Fields[i].m_Type, open, out);
                }
                out += ");";
            }
            out += '}';
            open.erase(k_Key);
            return;
        }
    }
    out += k_Key;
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
    std::string text = "agni-instance-1\n" + std::to_string(args.size()) + ';';
    for (const auto& argument : args)
    {
        AppendCanonicalType(argument, text);
        text += ';';
    }
    return base + "$g" + ToHex(HashBytes(text)).substr(0, 32);
}
auto ReflectTypeId(const Type& type) -> std::pair<uint64_t, uint64_t>
{
    std::string key = "agni-type-id-1\n";
    AppendCanonicalType(type, key);
    return IdentityWords(key);
}
auto ReflectLayoutId(const Program& program, const Type& type) -> std::pair<uint64_t, uint64_t>
{
    std::string key = "agni-layout-id-1\n";
    std::set<std::string> open;
    AppendStructuralLayout(program, type, open, key);
    return IdentityWords(key);
}

} // namespace Agni
