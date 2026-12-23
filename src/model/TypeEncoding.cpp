#include "model/TypeEncoding.hpp"

#include <cstddef>
#include <string>
#include <string_view>

#include "base/LengthPrefix.hpp"
#include "model/BodyEffects.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "abi/CallingConvention.hpp"

namespace Agni
{

namespace
{

auto EncodeMemoTypeInto(const Program& program, const Type& type, std::string& out, size_t depth) -> bool
{
    if (depth > k_SummaryEffectDepthLimit)
    {
        return false;
    }
    switch (type.m_Form)
    {
    case Type::Form::Named:
    {
        if (type.IsTupleType())
        {
            out.push_back('T');
            AppendLengthPrefixed(out, type.m_Name.Str());
            AppendLengthPrefixed(out, std::to_string(type.m_Params->size()));
            for (const auto& elem : *type.m_Params)
            {
                if (!EncodeMemoTypeInto(program, elem, out, depth + 1))
                {
                    return false;
                }
            }
            return true;
        }
        if (type.Simd())
        {
            out.push_back('S');
            AppendLengthPrefixed(out, std::to_string(type.m_Length));
            return EncodeMemoTypeInto(program, *type.m_Element, out, depth + 1);
        }
        if (program.m_Structures)
        {
            if (const auto k_S = program.m_Structures->find(type.m_Name);
                k_S != program.m_Structures->end() && k_S->second->m_InstanceOf)
            {
                out.append("GS");
                AppendLengthPrefixed(out, type.m_Name.Str());
                AppendLengthPrefixed(out, k_S->second->m_InstanceOf->m_Type.m_Name.Str());
                AppendLengthPrefixed(out, std::to_string(k_S->second->m_InstanceArgs.size()));
                for (const auto& arg : k_S->second->m_InstanceArgs)
                {
                    if (!EncodeMemoTypeInto(program, arg, out, depth + 1))
                    {
                        return false;
                    }
                }
                return true;
            }
        }
        if (program.m_Enumerations)
        {
            if (const auto k_E = program.m_Enumerations->find(type.m_Name);
                k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
            {
                out.append("GE");
                AppendLengthPrefixed(out, type.m_Name.Str());
                AppendLengthPrefixed(out, k_E->second->m_InstanceOf->m_Type.m_Name.Str());
                AppendLengthPrefixed(out, std::to_string(k_E->second->m_InstanceArgs.size()));
                for (const auto& arg : k_E->second->m_InstanceArgs)
                {
                    if (!EncodeMemoTypeInto(program, arg, out, depth + 1))
                    {
                        return false;
                    }
                }
                return true;
            }
        }
        out.push_back('N');
        AppendLengthPrefixed(out, type.m_Name.Str());
        return true;
    }
    case Type::Form::Tuple:
        if (!type.m_Params)
        {
            return false;
        }
        out.push_back('u');
        AppendLengthPrefixed(out, std::to_string(type.m_Params->size()));
        for (const auto& elem : *type.m_Params)
        {
            if (!EncodeMemoTypeInto(program, elem, out, depth + 1))
            {
                return false;
            }
        }
        return true;
    case Type::Form::Optional:
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    case Type::Form::Owner:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    {
        if (!type.m_Element)
        {
            return false;
        }
        const char k_Tag = type.m_Form == Type::Form::Optional           ? '?'
                           : type.m_Form == Type::Form::SharedReference  ? '&'
                           : type.m_Form == Type::Form::MutableReference ? 'M'
                           : type.m_Form == Type::Form::Owner            ? 'O'
                           : type.m_Form == Type::Form::Pointer          ? 'P'
                                                                         : 'C';
        out.push_back(k_Tag);
        return EncodeMemoTypeInto(program, *type.m_Element, out, depth + 1);
    }
    case Type::Form::Result:
        if (!type.m_Element || !type.m_Error)
        {
            return false;
        }
        out.push_back('R');
        return EncodeMemoTypeInto(program, *type.m_Element, out, depth + 1) &&
               EncodeMemoTypeInto(program, *type.m_Error, out, depth + 1);
    case Type::Form::Array:
        if (!type.m_Element || type.m_LengthExpr)
        {
            return false;
        }
        out.push_back('A');
        AppendLengthPrefixed(out, std::to_string(type.m_Length));
        return EncodeMemoTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::FnPointer:
    {
        if (!type.m_Params || !type.m_Element)
        {
            return false;
        }
        const char* abiStr = Agni::AbiName(type.FnAbi());
        if (!abiStr)
        {
            return false;
        }
        out.push_back('F');
        out.push_back(type.CFnPointer() ? '1' : '0');
        out.push_back(type.CVariadic() ? '1' : '0');
        AppendLengthPrefixed(out, abiStr);
        AppendLengthPrefixed(out, std::to_string(type.m_Params->size()));
        for (const auto& param : *type.m_Params)
        {
            if (!EncodeMemoTypeInto(program, param, out, depth + 1))
            {
                return false;
            }
        }
        return EncodeMemoTypeInto(program, *type.m_Element, out, depth + 1);
    }
    case Type::Form::Interface:
    {
        const std::string_view k_Full = type.m_Name.Str();
        std::string_view kind;
        if (k_Full.starts_with("Fn("))
        {
            kind = "Fn";
        }
        else if (k_Full.starts_with("FnMut("))
        {
            kind = "FnMut";
        }
        else if (k_Full.starts_with("FnOnce("))
        {
            kind = "FnOnce";
        }
        if (!kind.empty() && type.m_Params && type.m_Element)
        {
            out.push_back('f');
            AppendLengthPrefixed(out, kind);
            AppendLengthPrefixed(out, std::to_string(type.m_Params->size()));
            for (const auto& param : *type.m_Params)
            {
                if (!EncodeMemoTypeInto(program, param, out, depth + 1))
                {
                    return false;
                }
            }
            return EncodeMemoTypeInto(program, *type.m_Element, out, depth + 1);
        }
        out.push_back(type.m_ShareQualified ? 'J' : 'I');
        AppendLengthPrefixed(out, k_Full);
        return true;
    }
    case Type::Form::Parameter:
        return false;
    }
    return false;
}

} // namespace

auto EncodeMemoType(const Program& program, const Type& type) -> std::string
{
    std::string out;
    if (!EncodeMemoTypeInto(program, type, out, 0))
    {
        return {};
    }
    return out;
}

} // namespace Agni
