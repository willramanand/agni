#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "model/BodyEffects.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "sema/effects/Replay.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/types/Construction.hpp"
#include "Target.hpp"

namespace Agni
{

auto EffectReplay::TakeLenPrefixed(std::string_view& cur) -> std::optional<std::string_view>
{
    const size_t k_Colon = cur.find(':');
    if (k_Colon == std::string_view::npos || k_Colon == 0)
    {
        return std::nullopt;
    }
    const std::string_view k_LenSv = cur.substr(0, k_Colon);
    size_t len = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(k_LenSv.data(), k_LenSv.data() + k_LenSv.size(), len);
    if (k_Ec != std::errc{} || k_Ptr != k_LenSv.data() + k_LenSv.size())
    {
        return std::nullopt;
    }
    cur.remove_prefix(k_Colon + 1);
    if (len > cur.size())
    {
        return std::nullopt;
    }
    const std::string_view k_Out = cur.substr(0, len);
    cur.remove_prefix(len);
    return k_Out;
}

auto EffectReplay::TakeLenU64(std::string_view& cur) -> std::optional<uint64_t>
{
    const auto k_Sv = TakeLenPrefixed(cur);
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

auto EffectReplay::DecodeType(std::string_view& cur, size_t depth) -> std::optional<Type>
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
            auto item = DecodeType(cur, depth + 1);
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
        const auto k_Sv = TakeLenPrefixed(cur);
        if (!k_Sv || k_Sv->empty())
        {
            return std::nullopt;
        }
        const TypeName k_Tn{std::string(*k_Sv)};
        if (Type{k_Tn}.Bits() > 0 || *k_Sv == "void" || *k_Sv == "never")
        {
            return CanonicalType(k_Tn);
        }
        if (Type cand{k_Tn}; IsConstArgument(cand))
        {
            const bool k_Negative = k_Sv->front() == '-';
            const std::string_view k_Digits = k_Negative ? k_Sv->substr(1) : *k_Sv;
            if (k_Digits.empty() || (k_Digits.size() > 1 && k_Digits.front() == '0') || (k_Negative && k_Digits == "0"))
            {
                return std::nullopt;
            }
            constexpr UnsignedWide k_SignBit = UnsignedWide{1} << 255U;
            const UnsignedWide k_Limit = k_Negative ? k_SignBit : (k_SignBit - 1);
            UnsignedWide acc = 0;
            for (const char k_Ch : k_Digits)
            {
                if (k_Ch < '0' || k_Ch > '9')
                {
                    return std::nullopt;
                }
                const UnsignedWide k_D = static_cast<UnsignedWide>(k_Ch - '0');
                if (acc > (k_Limit - k_D) / 10)
                {
                    return std::nullopt;
                }
                acc = acc * 10 + k_D;
            }
            return cand;
        }
        if (m_Program.m_Structures)
        {
            if (const auto k_S = m_Program.m_Structures->find(*k_Sv); k_S != m_Program.m_Structures->end())
            {
                if (k_S->second->m_Poisoned || !k_S->second->m_Generics.empty())
                {
                    return std::nullopt;
                }
                return k_S->second->m_Type;
            }
        }
        if (m_Program.m_Enumerations)
        {
            if (const auto k_E = m_Program.m_Enumerations->find(*k_Sv); k_E != m_Program.m_Enumerations->end())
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
        const auto k_Lanes = TakeLenU64(cur);
        auto lane = DecodeType(cur, depth + 1);
        if (!k_Lanes || *k_Lanes == 0 || !lane)
        {
            return std::nullopt;
        }
        return Type::SimdOf(*lane, *k_Lanes);
    }
    case 'T':
    {
        const auto k_Count = TakeLenU64(cur);
        if (!k_Count)
        {
            return std::nullopt;
        }
        auto elems = k_DecodeList(*k_Count);
        if (!elems)
        {
            return std::nullopt;
        }
        return MakeTuple(m_Program, nullptr, std::move(*elems), {});
    }
    case 'u':
    {
        const auto k_Count = TakeLenU64(cur);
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
        const auto k_TplName = TakeLenPrefixed(cur);
        const auto k_Count = TakeLenU64(cur);
        if (!k_TplName || !k_Count)
        {
            return std::nullopt;
        }
        auto args = k_DecodeList(*k_Count);
        if (!args)
        {
            return std::nullopt;
        }
        if (k_Kind == 'S' && m_Program.m_Structures)
        {
            const auto k_S = m_Program.m_Structures->find(*k_TplName);
            if (k_S == m_Program.m_Structures->end() || k_S->second->m_Poisoned ||
                k_S->second->m_Generics.size() != args->size())
            {
                return std::nullopt;
            }
            return InstantiateType(m_Program, k_S->second, nullptr, std::move(*args), nullptr, k_S->second->m_Span);
        }
        if (k_Kind == 'E' && m_Program.m_Enumerations)
        {
            const auto k_E = m_Program.m_Enumerations->find(*k_TplName);
            if (k_E == m_Program.m_Enumerations->end() || k_E->second->m_Poisoned ||
                k_E->second->m_Generics.size() != args->size())
            {
                return std::nullopt;
            }
            return InstantiateType(m_Program, nullptr, k_E->second, std::move(*args), nullptr, k_E->second->m_Span);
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
        auto elem = DecodeType(cur, depth + 1);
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
        auto ok = DecodeType(cur, depth + 1);
        auto err = DecodeType(cur, depth + 1);
        if (!ok || !err)
        {
            return std::nullopt;
        }
        return Type::Result(std::move(*ok), std::move(*err));
    }
    case 'A':
    {
        const auto k_Len = TakeLenU64(cur);
        auto elem = DecodeType(cur, depth + 1);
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
        const auto k_AbiSv = TakeLenPrefixed(cur);
        const auto k_Abi = k_AbiSv ? Agni::ParseAbi(*k_AbiSv) : std::nullopt;
        const auto k_Count = TakeLenU64(cur);
        if (!k_Abi || !k_Count)
        {
            return std::nullopt;
        }
        auto params = k_DecodeList(*k_Count);
        auto result = DecodeType(cur, depth + 1);
        if (!params || !result)
        {
            return std::nullopt;
        }
        return Type::FunctionPointer(std::move(*params), std::move(*result), k_CAbiCh == '1', k_VarCh == '1', *k_Abi);
    }
    case 'f':
    {
        if (cur.empty())
        {
            return std::nullopt;
        }
        const char k_TransferCh = cur[0];
        if (k_TransferCh != '0' && k_TransferCh != '1')
        {
            return std::nullopt;
        }
        cur.remove_prefix(1);
        const auto k_KindSv = TakeLenPrefixed(cur);
        const auto k_Count = TakeLenU64(cur);
        if (!k_KindSv || !k_Count || (*k_KindSv != "Fn" && *k_KindSv != "FnMut" && *k_KindSv != "FnOnce"))
        {
            return std::nullopt;
        }
        auto params = k_DecodeList(*k_Count);
        auto result = DecodeType(cur, depth + 1);
        if (!params || !result)
        {
            return std::nullopt;
        }
        return Type::FnInterfaceType(std::string(*k_KindSv), std::move(*params), std::move(*result),
                                     k_TransferCh == '1');
    }
    case 'I':
    case 'J':
    {
        const auto k_IfaceName = TakeLenPrefixed(cur);
        if (!k_IfaceName || !m_Ifaces.contains(std::string(*k_IfaceName)))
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

auto EffectReplay::DecodeAllArgs(const std::vector<std::string>& encoded) -> std::optional<std::vector<Type>>
{
    std::vector<Type> out;
    out.reserve(encoded.size());
    for (const auto& s : encoded)
    {
        std::string_view cur = s;
        auto t = DecodeType(cur, 0);
        if (!t || !cur.empty() || TypeMentionsParameter(*t))
        {
            return std::nullopt;
        }
        out.push_back(std::move(*t));
    }
    return out;
}

} // namespace Agni
