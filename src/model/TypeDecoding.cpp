#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/LengthPrefix.hpp"
#include "model/BodyEffects.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
#include "abi/CallingConvention.hpp"

namespace Agni
{

namespace
{

auto TakeLengthPrefixedInteger(std::string_view& cur) -> std::optional<uint64_t>
{
    const auto k_Sv = TakeLengthPrefixed(cur, 32);
    if (!k_Sv || k_Sv->empty())
    {
        return std::nullopt;
    }
    uint64_t val = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(k_Sv->data(), k_Sv->data() + k_Sv->size(), val);
    if (k_Ec != std::errc{} || k_Ptr != k_Sv->data() + k_Sv->size())
    {
        return std::nullopt;
    }
    return val;
}

auto ValidCanonicalConstArg(std::string_view sv) -> bool
{
    if (sv.empty())
    {
        return false;
    }
    const bool k_Negative = sv.front() == '-';
    const std::string_view k_Digits = k_Negative ? sv.substr(1) : sv;
    if (k_Digits.empty() || (k_Digits.size() > 1 && k_Digits.front() == '0') || (k_Negative && k_Digits == "0"))
    {
        return false;
    }
    using UnsignedWide = unsigned _BitInt(256);
    constexpr UnsignedWide k_SignBit = UnsignedWide{1} << 255u;
    const UnsignedWide k_Limit = k_Negative ? k_SignBit : (k_SignBit - 1);
    UnsignedWide acc = 0;
    for (const char k_Ch : k_Digits)
    {
        if (k_Ch < '0' || k_Ch > '9')
        {
            return false;
        }
        const UnsignedWide k_D = static_cast<UnsignedWide>(k_Ch - '0');
        if (acc > (k_Limit - k_D) / 10)
        {
            return false;
        }
        acc = acc * 10 + k_D;
    }
    return true;
}

auto DecodeMemoTypeFrom(const Program& program, std::string_view& cur, size_t depth) -> std::optional<Type>
{
    if (depth > k_SummaryEffectDepthLimit || cur.empty())
    {
        return std::nullopt;
    }
    const char k_Tag = cur.front();
    cur.remove_prefix(1);
    const auto k_DecodeList = [&](size_t n) -> std::optional<std::vector<Type>>
    {
        if (n > k_SummaryEffectArgLimit)
        {
            return std::nullopt;
        }
        std::vector<Type> items;
        items.reserve(n);
        for (size_t i = 0; i < n; ++i)
        {
            auto item = DecodeMemoTypeFrom(program, cur, depth + 1);
            if (!item)
            {
                return std::nullopt;
            }
            items.push_back(std::move(*item));
        }
        return items;
    };
    switch (k_Tag)
    {
    case 'N':
    {
        const auto k_Sv = TakeLengthPrefixed(cur, k_SummaryEffectStrLimit);
        if (!k_Sv || k_Sv->empty())
        {
            return std::nullopt;
        }
        const TypeName k_Tn{std::string(*k_Sv)};
        if (Type{k_Tn}.Bits() > 0 || *k_Sv == "void" || *k_Sv == "never")
        {
            return CanonicalType(k_Tn);
        }
        if (const Type k_Cand{k_Tn}; IsConstArgument(k_Cand))
        {
            return ValidCanonicalConstArg(*k_Sv) ? std::optional<Type>(k_Cand) : std::nullopt;
        }
        if (program.m_Structures)
        {
            if (const auto k_S = program.m_Structures->find(*k_Sv); k_S != program.m_Structures->end())
            {
                if (k_S->second->m_Poisoned || !k_S->second->m_Generics.empty())
                {
                    return std::nullopt;
                }
                return k_S->second->m_Type;
            }
        }
        if (program.m_Enumerations)
        {
            if (const auto k_E = program.m_Enumerations->find(*k_Sv); k_E != program.m_Enumerations->end())
            {
                if (k_E->second->m_Poisoned || !k_E->second->m_Generics.empty())
                {
                    return std::nullopt;
                }
                return k_E->second->m_Type;
            }
        }
        return std::nullopt;
    }
    case 'S':
    {
        const auto k_Lanes = TakeLengthPrefixedInteger(cur);
        auto lane = DecodeMemoTypeFrom(program, cur, depth + 1);
        if (!k_Lanes || *k_Lanes == 0 || !lane)
        {
            return std::nullopt;
        }
        return Type::SimdOf(*lane, *k_Lanes);
    }
    case 'T':
    {
        const auto k_Name = TakeLengthPrefixed(cur, k_SummaryEffectStrLimit);
        const auto k_Count = TakeLengthPrefixedInteger(cur);
        if (!k_Name || !k_Count)
        {
            return std::nullopt;
        }
        auto elems = k_DecodeList(*k_Count);
        if (!elems || !program.m_Structures)
        {
            return std::nullopt;
        }
        const auto k_S = program.m_Structures->find(*k_Name);
        if (k_S == program.m_Structures->end() || k_S->second->m_Poisoned || !k_S->second->m_Tuple ||
            k_S->second->m_InstanceArgs.size() != elems->size())
        {
            return std::nullopt;
        }
        return k_S->second->m_Type;
    }
    case 'u':
    {
        const auto k_Count = TakeLengthPrefixedInteger(cur);
        if (!k_Count)
        {
            return std::nullopt;
        }
        auto elems = k_DecodeList(*k_Count);
        if (!elems || elems->size() < 2)
        {
            return std::nullopt;
        }
        return Type::Tuple(std::move(*elems));
    }
    case 'G':
    {
        if (cur.empty())
        {
            return std::nullopt;
        }
        const char k_Kind = cur.front();
        cur.remove_prefix(1);
        const auto k_Concrete = TakeLengthPrefixed(cur, k_SummaryEffectStrLimit);
        const auto k_TplName = TakeLengthPrefixed(cur, k_SummaryEffectStrLimit);
        const auto k_Count = TakeLengthPrefixedInteger(cur);
        if (!k_Concrete || !k_TplName || !k_Count)
        {
            return std::nullopt;
        }
        auto args = k_DecodeList(*k_Count);
        if (!args)
        {
            return std::nullopt;
        }
        if (k_Kind == 'S' && program.m_Structures)
        {
            const auto k_S = program.m_Structures->find(*k_Concrete);
            if (k_S != program.m_Structures->end() && !k_S->second->m_Poisoned && k_S->second->m_InstanceOf &&
                k_S->second->m_InstanceOf->m_Type.m_Name == *k_TplName &&
                k_S->second->m_InstanceArgs.size() == args->size())
            {
                return k_S->second->m_Type;
            }
            return std::nullopt;
        }
        if (k_Kind == 'E' && program.m_Enumerations)
        {
            const auto k_E = program.m_Enumerations->find(*k_Concrete);
            if (k_E != program.m_Enumerations->end() && !k_E->second->m_Poisoned && k_E->second->m_InstanceOf &&
                k_E->second->m_InstanceOf->m_Type.m_Name == *k_TplName &&
                k_E->second->m_InstanceArgs.size() == args->size())
            {
                return k_E->second->m_Type;
            }
            return std::nullopt;
        }
        return std::nullopt;
    }
    case '?':
    case '&':
    case 'M':
    case 'O':
    case 'P':
    case 'C':
    {
        auto elem = DecodeMemoTypeFrom(program, cur, depth + 1);
        if (!elem)
        {
            return std::nullopt;
        }
        const Type::Form k_Form = k_Tag == '?'   ? Type::Form::Optional
                                  : k_Tag == '&' ? Type::Form::SharedReference
                                  : k_Tag == 'M' ? Type::Form::MutableReference
                                  : k_Tag == 'O' ? Type::Form::Owner
                                  : k_Tag == 'P' ? Type::Form::Pointer
                                                 : Type::Form::ConstPointer;
        return Type::Compose(k_Form, std::move(*elem));
    }
    case 'R':
    {
        auto ok = DecodeMemoTypeFrom(program, cur, depth + 1);
        auto err = DecodeMemoTypeFrom(program, cur, depth + 1);
        if (!ok || !err)
        {
            return std::nullopt;
        }
        return Type::Result(std::move(*ok), std::move(*err));
    }
    case 'A':
    {
        const auto k_Len = TakeLengthPrefixedInteger(cur);
        auto elem = DecodeMemoTypeFrom(program, cur, depth + 1);
        if (!k_Len || !elem)
        {
            return std::nullopt;
        }
        return Type::Array(std::move(*elem), *k_Len);
    }
    case 'F':
    {
        if (cur.size() < 2)
        {
            return std::nullopt;
        }
        const char k_CAbiCh = cur[0];
        const char k_VarCh = cur[1];
        if ((k_CAbiCh != '0' && k_CAbiCh != '1') || (k_VarCh != '0' && k_VarCh != '1'))
        {
            return std::nullopt;
        }
        cur.remove_prefix(2);
        const auto k_AbiSv = TakeLengthPrefixed(cur, 64);
        const auto k_Abi = k_AbiSv ? Agni::ParseAbi(*k_AbiSv) : std::nullopt;
        const auto k_Count = TakeLengthPrefixedInteger(cur);
        if (!k_Abi || !k_Count)
        {
            return std::nullopt;
        }
        auto params = k_DecodeList(*k_Count);
        auto res = DecodeMemoTypeFrom(program, cur, depth + 1);
        if (!params || !res)
        {
            return std::nullopt;
        }
        return Type::FunctionPointer(std::move(*params), std::move(*res), k_CAbiCh == '1', k_VarCh == '1', *k_Abi);
    }
    case 'f':
    {
        const auto k_KindSv = TakeLengthPrefixed(cur, 32);
        const auto k_Count = TakeLengthPrefixedInteger(cur);
        if (!k_KindSv || !k_Count || (*k_KindSv != "Fn" && *k_KindSv != "FnMut" && *k_KindSv != "FnOnce"))
        {
            return std::nullopt;
        }
        auto params = k_DecodeList(*k_Count);
        auto res = DecodeMemoTypeFrom(program, cur, depth + 1);
        if (!params || !res)
        {
            return std::nullopt;
        }
        return Type::FnInterfaceType(std::string(*k_KindSv), std::move(*params), std::move(*res));
    }
    case 'I':
    case 'J':
    {
        const auto k_IfaceName = TakeLengthPrefixed(cur, k_SummaryEffectStrLimit);
        if (!k_IfaceName || k_IfaceName->empty())
        {
            return std::nullopt;
        }
        bool known = false;
        for (const auto& u : program.m_Units)
        {
            for (const auto& iface : u->m_Module.m_Interfaces)
            {
                if (iface.m_ModuleName.size() + 1 + iface.m_Name.size() == k_IfaceName->size() &&
                    k_IfaceName->starts_with(iface.m_ModuleName) && (*k_IfaceName)[iface.m_ModuleName.size()] == '.' &&
                    k_IfaceName->ends_with(iface.m_Name))
                {
                    known = true;
                    break;
                }
            }
            if (known)
            {
                break;
            }
        }
        if (!known)
        {
            return std::nullopt;
        }
        Type referent{TypeName(std::string(*k_IfaceName))};
        referent.m_Form = Type::Form::Interface;
        referent.m_ShareQualified = (k_Tag == 'J');
        return referent;
    }
    default:
        return std::nullopt;
    }
}

} // namespace

auto DecodeMemoType(const Program& program, std::string_view encoded) -> std::optional<Type>
{
    if (encoded.empty())
    {
        return std::nullopt;
    }
    std::string_view cur = encoded;
    auto t = DecodeMemoTypeFrom(program, cur, 0);
    if (!t || !cur.empty())
    {
        return std::nullopt;
    }
    return t;
}

} // namespace Agni
