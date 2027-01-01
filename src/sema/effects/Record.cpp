#include "sema/effects/Record.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "Target.hpp"

namespace Agni
{

namespace
{
void AppendLenPrefixed(std::string& out, std::string_view text)
{
    out += std::to_string(text.size());
    out.push_back(':');
    out.append(text);
}

auto AppendListSize(std::string& out, size_t count) -> bool
{
    if (count > k_SummaryEffectArgLimit)
    {
        return false;
    }
    AppendLenPrefixed(out, std::to_string(count));
    return true;
}

auto EncodeSummaryTypeInto(const Program& program, const Type& type, std::string& out, size_t depth) -> bool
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
            if (!AppendListSize(out, type.m_Params->size()))
            {
                return false;
            }
            for (const auto& elem : *type.m_Params)
            {
                if (!EncodeSummaryTypeInto(program, elem, out, depth + 1))
                {
                    return false;
                }
            }
            return true;
        }
        if (type.Simd())
        {
            out.push_back('S');
            AppendLenPrefixed(out, std::to_string(type.m_Length));
            return EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
        }
        if (program.m_Structures)
        {
            if (const auto k_S = program.m_Structures->find(type.m_Name);
                k_S != program.m_Structures->end() && k_S->second->m_InstanceOf)
            {
                out.append("GS");
                AppendLenPrefixed(out, k_S->second->m_InstanceOf->m_Type.m_Name.Str());
                if (!AppendListSize(out, k_S->second->m_InstanceArgs.size()))
                {
                    return false;
                }
                for (const auto& arg : k_S->second->m_InstanceArgs)
                {
                    if (!EncodeSummaryTypeInto(program, arg, out, depth + 1))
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
                AppendLenPrefixed(out, k_E->second->m_InstanceOf->m_Type.m_Name.Str());
                if (!AppendListSize(out, k_E->second->m_InstanceArgs.size()))
                {
                    return false;
                }
                for (const auto& arg : k_E->second->m_InstanceArgs)
                {
                    if (!EncodeSummaryTypeInto(program, arg, out, depth + 1))
                    {
                        return false;
                    }
                }
                return true;
            }
        }
        out.push_back('N');
        AppendLenPrefixed(out, type.m_Name.Str());
        return true;
    }
    case Type::Form::Tuple:
        if (!type.m_Params)
        {
            return false;
        }
        out.push_back('u');
        if (!AppendListSize(out, type.m_Params->size()))
        {
            return false;
        }
        for (const auto& elem : *type.m_Params)
        {
            if (!EncodeSummaryTypeInto(program, elem, out, depth + 1))
            {
                return false;
            }
        }
        return true;
    case Type::Form::Optional:
        out.push_back('?');
        return type.m_Element && EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::SharedReference:
        out.push_back('&');
        return type.m_Element && EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::MutableReference:
        out.push_back('M');
        return type.m_Element && EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::Owner:
        out.push_back('O');
        return type.m_Element && EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::Pointer:
        out.push_back('P');
        return type.m_Element && EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::ConstPointer:
        out.push_back('C');
        return type.m_Element && EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::Result:
        out.push_back('R');
        return type.m_Element && type.m_Error && EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1) &&
               EncodeSummaryTypeInto(program, *type.m_Error, out, depth + 1);
    case Type::Form::Array:
        out.push_back('A');
        AppendLenPrefixed(out, std::to_string(type.m_Length));
        return type.m_Element && EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::FnPointer:
    {
        if (!type.m_Params || !type.m_Element)
        {
            return false;
        }
        out.push_back('F');
        out.push_back(type.CFnPointer() ? '1' : '0');
        out.push_back(type.CVariadic() ? '1' : '0');
        AppendLenPrefixed(out, Agni::AbiName(type.FnAbi()));
        if (!AppendListSize(out, type.m_Params->size()))
        {
            return false;
        }
        for (const auto& p : *type.m_Params)
        {
            if (!EncodeSummaryTypeInto(program, p, out, depth + 1))
            {
                return false;
            }
        }
        return EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    }
    case Type::Form::Interface:
    {
        if (type.m_Params && type.m_Element)
        {
            const std::string_view k_Full = type.m_Name.Str();
            const size_t k_Paren = k_Full.find('(');
            if (k_Paren == std::string_view::npos)
            {
                return false;
            }
            out.push_back('f');
            out.push_back(type.FnInterfaceTransfer() ? '1' : '0');
            AppendLenPrefixed(out, k_Full.substr(0, k_Paren));
            if (!AppendListSize(out, type.m_Params->size()))
            {
                return false;
            }
            for (const auto& p : *type.m_Params)
            {
                if (!EncodeSummaryTypeInto(program, p, out, depth + 1))
                {
                    return false;
                }
            }
            return EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
        }
        out.push_back(type.m_ShareQualified ? 'J' : 'I');
        AppendLenPrefixed(out, type.m_Name.Str());
        return true;
    }
    case Type::Form::Parameter:
        return false;
    }
    return false;
}

auto EncodeSummaryType(const Program& program, const Type& type) -> std::optional<std::string>
{
    std::string out;
    if (!EncodeSummaryTypeInto(program, type, out, 0) || out.empty() || out.size() > k_SummaryEffectStrLimit)
    {
        return std::nullopt;
    }
    return out;
}

} // namespace

void EffectRecorder::Push(RecordedEffect effect)
{
    if (!m_Pending)
    {
        return;
    }
    if (m_Trace)
    {
        m_Trace->Add(effect.m_Kind);
    }
    if (!ValidateRecordedEffect(effect) || m_Pending->size() >= k_SummaryEffectLimit)
    {
        m_Failed = true;
        return;
    }
    m_Pending->push_back(std::move(effect));
}

void EffectRecorder::TypeInstance(const Structure* structure, const Enumeration* enumeration,
                                  const std::vector<Type>& args)
{
    if ((!structure && !enumeration) || args.size() > k_SummaryEffectArgLimit)
    {
        m_Failed = true;
        return;
    }
    RecordedEffect fx;
    fx.m_Kind = SummaryEffect::TypeInstance;
    fx.m_Primary = structure ? "S" : "E";
    fx.m_Member = (structure ? structure->m_Type.m_Name : enumeration->m_Type.m_Name).Str();
    fx.m_Args.reserve(args.size());
    for (const auto& arg : args)
    {
        auto enc = EncodeSummaryType(m_Program, arg);
        if (!enc)
        {
            m_Failed = true;
            return;
        }
        fx.m_Args.push_back(std::move(*enc));
    }
    Push(std::move(fx));
}

void EffectRecorder::Tuple(const std::vector<Type>& elements)
{
    if (elements.size() > k_SummaryEffectArgLimit)
    {
        m_Failed = true;
        return;
    }
    RecordedEffect fx;
    fx.m_Kind = SummaryEffect::Tuple;
    fx.m_Args.reserve(elements.size());
    for (const auto& elem : elements)
    {
        auto enc = EncodeSummaryType(m_Program, elem);
        if (!enc)
        {
            m_Failed = true;
            return;
        }
        fx.m_Args.push_back(std::move(*enc));
    }
    Push(std::move(fx));
}

void EffectRecorder::ResultShape(const Type& result)
{
    if (!result.m_Element || !result.m_Error)
    {
        m_Failed = true;
        return;
    }
    auto ok = EncodeSummaryType(m_Program, *result.m_Element);
    auto err = EncodeSummaryType(m_Program, *result.m_Error);
    if (!ok || !err)
    {
        m_Failed = true;
        return;
    }
    RecordedEffect fx;
    fx.m_Kind = SummaryEffect::ResultShape;
    fx.m_Args.push_back(std::move(*ok));
    fx.m_Args.push_back(std::move(*err));
    Push(std::move(fx));
}

void EffectRecorder::DynamicCall(const Interface& iface, const Type& concrete,
                                 const std::vector<std::shared_ptr<const InstanceCall>>& slotCalls)
{
    const auto& plainFn = m_Function;
    if (plainFn.empty())
    {
        m_Failed = true;
        return;
    }
    auto enc = EncodeSummaryType(m_Program, concrete);
    if (!enc)
    {
        m_Failed = true;
        return;
    }
    std::string slotsEnc;
    AppendLenPrefixed(slotsEnc, plainFn);
    bool anySlot = false;
    for (const auto& c : slotCalls)
    {
        if (!c || !c->m_Generic || c->m_Generic->m_LinkName.empty())
        {
            continue;
        }
        AppendLenPrefixed(slotsEnc, c->m_Generic->m_LinkName);
        anySlot = true;
    }
    if (!anySlot || slotsEnc.size() > k_SummaryEffectStrLimit)
    {
        m_Failed = true;
        return;
    }
    RecordedEffect fx;
    fx.m_Kind = SummaryEffect::DynamicCall;
    fx.m_Primary = iface.m_ModuleName + '.' + iface.m_Name;
    fx.m_Member = std::move(slotsEnc);
    fx.m_Args.push_back(std::move(*enc));
    Push(std::move(fx));
}

void EffectRecorder::FunctionArgs(SummaryEffect kind, const Function& fn, const std::vector<Type>& args, bool concrete)
{
    if (kind == SummaryEffect::GenericCall && fn.m_Builtin)
    {
        if (m_Trace)
        {
            m_Trace->Add(kind);
        }
        return;
    }
    const auto& plainFn = m_Function;
    if (!concrete || fn.m_LinkName.empty() || plainFn.empty() || args.size() > k_SummaryEffectArgLimit)
    {
        m_Failed = true;
        return;
    }
    RecordedEffect fx;
    fx.m_Kind = kind;
    fx.m_Primary = fn.m_LinkName;
    fx.m_Member = plainFn;
    fx.m_Args.reserve(args.size());
    for (const auto& arg : args)
    {
        auto enc = EncodeSummaryType(m_Program, arg);
        if (!enc)
        {
            m_Failed = true;
            return;
        }
        fx.m_Args.push_back(std::move(*enc));
    }
    Push(std::move(fx));
}

void EffectRecorder::AsyncOperation(const Function& fn)
{
    if (fn.m_LinkName.empty())
    {
        m_Failed = true;
        return;
    }
    RecordedEffect fx;
    fx.m_Kind = SummaryEffect::AsyncOperation;
    fx.m_Primary = fn.m_LinkName;
    Push(std::move(fx));
}

} // namespace Agni
