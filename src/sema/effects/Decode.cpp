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
#include "target.hpp"

namespace Agni {

std::optional<std::string_view> EffectReplay::TakeLenPrefixed(
    std::string_view& cur) {
  const size_t colon = cur.find(':');
  if (colon == std::string_view::npos || colon == 0) {
    return std::nullopt;
  }
  const std::string_view len_sv = cur.substr(0, colon);
  size_t len = 0;
  const auto [ptr, ec] =
      std::from_chars(len_sv.data(), len_sv.data() + len_sv.size(), len);
  if (ec != std::errc{} || ptr != len_sv.data() + len_sv.size()) {
    return std::nullopt;
  }
  cur.remove_prefix(colon + 1);
  if (len > cur.size()) {
    return std::nullopt;
  }
  const std::string_view out = cur.substr(0, len);
  cur.remove_prefix(len);
  return out;
}

std::optional<uint64_t> EffectReplay::TakeLenU64(std::string_view& cur) {
  const auto sv = TakeLenPrefixed(cur);
  if (!sv || sv->empty()) {
    return std::nullopt;
  }
  uint64_t val = 0;
  const auto [ptr, ec] =
      std::from_chars(sv->data(), sv->data() + sv->size(), val);
  if (ec != std::errc{} || ptr != sv->data() + sv->size()) {
    return std::nullopt;
  }
  return val;
}

std::optional<Type> EffectReplay::DecodeType(std::string_view& cur,
                                             size_t depth) {
  if (depth > k_SummaryEffectDepthLimit || cur.empty()) {
    return std::nullopt;
  }
  const char tag = cur.front();
  cur.remove_prefix(1);
  auto decode_list = [&](size_t n) -> std::optional<std::vector<Type>> {
    if (n > k_SummaryEffectArgLimit) {
      return std::nullopt;
    }
    std::vector<Type> items;
    items.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      auto item = DecodeType(cur, depth + 1);
      if (!item) {
        return std::nullopt;
      }
      items.push_back(std::move(*item));
    }
    return items;
  };
  switch (tag) {
    case 'N': {
      const auto sv = TakeLenPrefixed(cur);
      if (!sv || sv->empty()) {
        return std::nullopt;
      }
      const TypeName tn{std::string(*sv)};
      if (Type{tn}.Bits() > 0 || *sv == "void" || *sv == "never") {
        return CanonicalType(tn);
      }
      if (Type cand{tn}; IsConstArgument(cand)) {
        const bool negative = sv->front() == '-';
        const std::string_view digits = negative ? sv->substr(1) : *sv;
        if (digits.empty() || (digits.size() > 1 && digits.front() == '0') ||
            (negative && digits == "0")) {
          return std::nullopt;
        }
        using UnsignedWide = unsigned _BitInt(256);
        constexpr UnsignedWide kSignBit = UnsignedWide{1} << 255;
        const UnsignedWide limit = negative ? kSignBit : (kSignBit - 1);
        UnsignedWide acc = 0;
        for (const char ch : digits) {
          if (ch < '0' || ch > '9') {
            return std::nullopt;
          }
          const UnsignedWide d = static_cast<UnsignedWide>(ch - '0');
          if (acc > (limit - d) / 10) {
            return std::nullopt;
          }
          acc = acc * 10 + d;
        }
        return cand;
      }
      if (program_.m_Structures) {
        if (const auto s = program_.m_Structures->find(*sv);
            s != program_.m_Structures->end()) {
          if (s->second->m_Poisoned || !s->second->m_Generics.empty()) {
            return std::nullopt;
          }
          return s->second->m_Type;
        }
      }
      if (program_.m_Enumerations) {
        if (const auto e = program_.m_Enumerations->find(*sv);
            e != program_.m_Enumerations->end()) {
          if (e->second->m_Poisoned || !e->second->m_Generics.empty()) {
            return std::nullopt;
          }
          return e->second->m_Type;
        }
      }
      return std::nullopt;
    }
    case 'S': {
      const auto lanes = TakeLenU64(cur);
      auto lane = DecodeType(cur, depth + 1);
      if (!lanes || *lanes == 0 || !lane) {
        return std::nullopt;
      }
      return Type::SimdOf(*lane, *lanes);
    }
    case 'T': {
      const auto count = TakeLenU64(cur);
      if (!count) {
        return std::nullopt;
      }
      auto elems = decode_list(*count);
      if (!elems) {
        return std::nullopt;
      }
      return MakeTuple(program_, nullptr, std::move(*elems), {});
    }
    case 'u': {
      const auto count = TakeLenU64(cur);
      if (!count) {
        return std::nullopt;
      }
      auto elems = decode_list(*count);
      if (!elems || elems->size() < 2) {
        return std::nullopt;
      }
      return Type::Tuple(std::move(*elems));
    }
    case 'G': {
      if (cur.empty()) {
        return std::nullopt;
      }
      const char kind = cur.front();
      cur.remove_prefix(1);
      const auto tpl_name = TakeLenPrefixed(cur);
      const auto count = TakeLenU64(cur);
      if (!tpl_name || !count) {
        return std::nullopt;
      }
      auto args = decode_list(*count);
      if (!args) {
        return std::nullopt;
      }
      if (kind == 'S' && program_.m_Structures) {
        const auto s = program_.m_Structures->find(*tpl_name);
        if (s == program_.m_Structures->end() || s->second->m_Poisoned ||
            s->second->m_Generics.size() != args->size()) {
          return std::nullopt;
        }
        return InstantiateType(program_, s->second, nullptr, std::move(*args),
                               nullptr, s->second->m_Span);
      }
      if (kind == 'E' && program_.m_Enumerations) {
        const auto e = program_.m_Enumerations->find(*tpl_name);
        if (e == program_.m_Enumerations->end() || e->second->m_Poisoned ||
            e->second->m_Generics.size() != args->size()) {
          return std::nullopt;
        }
        return InstantiateType(program_, nullptr, e->second, std::move(*args),
                               nullptr, e->second->m_Span);
      }
      return std::nullopt;
    }
    case '?':
    case '&':
    case 'M':
    case 'O':
    case 'P':
    case 'C': {
      auto elem = DecodeType(cur, depth + 1);
      if (!elem) {
        return std::nullopt;
      }
      const Type::Form form = tag == '?'   ? Type::Form::Optional
                              : tag == '&' ? Type::Form::SharedReference
                              : tag == 'M' ? Type::Form::MutableReference
                              : tag == 'O' ? Type::Form::Owner
                              : tag == 'P' ? Type::Form::Pointer
                                           : Type::Form::ConstPointer;
      return Type::Compose(form, std::move(*elem));
    }
    case 'R': {
      auto ok = DecodeType(cur, depth + 1);
      auto err = DecodeType(cur, depth + 1);
      if (!ok || !err) {
        return std::nullopt;
      }
      return Type::Result(std::move(*ok), std::move(*err));
    }
    case 'A': {
      const auto len = TakeLenU64(cur);
      auto elem = DecodeType(cur, depth + 1);
      if (!len || !elem) {
        return std::nullopt;
      }
      return Type::Array(std::move(*elem), *len);
    }
    case 'F': {
      if (cur.size() < 2) {
        return std::nullopt;
      }
      const char c_abi_ch = cur[0];
      const char var_ch = cur[1];
      if ((c_abi_ch != '0' && c_abi_ch != '1') ||
          (var_ch != '0' && var_ch != '1')) {
        return std::nullopt;
      }
      cur.remove_prefix(2);
      const auto abi_sv = TakeLenPrefixed(cur);
      const auto abi = abi_sv ? Agni::ParseAbi(*abi_sv) : std::nullopt;
      const auto count = TakeLenU64(cur);
      if (!abi || !count) {
        return std::nullopt;
      }
      auto params = decode_list(*count);
      auto result = DecodeType(cur, depth + 1);
      if (!params || !result) {
        return std::nullopt;
      }
      return Type::FunctionPointer(std::move(*params), std::move(*result),
                                    c_abi_ch == '1', var_ch == '1', *abi);
    }
    case 'f': {
      const auto kind_sv = TakeLenPrefixed(cur);
      const auto count = TakeLenU64(cur);
      if (!kind_sv || !count ||
          (*kind_sv != "Fn" && *kind_sv != "FnMut" && *kind_sv != "FnOnce")) {
        return std::nullopt;
      }
      auto params = decode_list(*count);
      auto result = DecodeType(cur, depth + 1);
      if (!params || !result) {
        return std::nullopt;
      }
      return Type::FnInterfaceType(std::string(*kind_sv), std::move(*params),
                                     std::move(*result));
    }
    case 'I': {
      const auto iface_name = TakeLenPrefixed(cur);
      if (!iface_name || !ifaces_.contains(std::string(*iface_name))) {
        return std::nullopt;
      }
      Type referent{TypeName(std::string(*iface_name))};
      referent.m_Form = Type::Form::Interface;
      return referent;
    }
    default:
      return std::nullopt;
  }
}

std::optional<std::vector<Type>> EffectReplay::DecodeAllArgs(
    const std::vector<std::string>& encoded) {
  std::vector<Type> out;
  out.reserve(encoded.size());
  for (const auto& s : encoded) {
    std::string_view cur = s;
    auto t = DecodeType(cur, 0);
    if (!t || !cur.empty() || TypeMentionsParameter(*t)) {
      return std::nullopt;
    }
    out.push_back(std::move(*t));
  }
  return out;
}

}  // namespace Agni
