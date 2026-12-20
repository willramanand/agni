#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "cache/partition_fields.h"
#include "cache/partition_memo.h"
#include "model/body_effects.h"
#include "model/declarations.h"
#include "model/program.h"
#include "model/type.h"
#include "model/type_name.h"
#include "model/wide_constant.h"
#include "sema/substitution.h"
#include "target.hpp"

namespace crux {

using cache_internal::take_len_prefixed_sv;

namespace {

std::optional<uint64_t> take_len_u64_sv(std::string_view& cur) {
  const auto sv = take_len_prefixed_sv(cur, 32);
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

bool valid_canonical_const_arg(std::string_view sv) {
  if (sv.empty()) {
    return false;
  }
  const bool negative = sv.front() == '-';
  const std::string_view digits = negative ? sv.substr(1) : sv;
  if (digits.empty() || (digits.size() > 1 && digits.front() == '0') ||
      (negative && digits == "0")) {
    return false;
  }
  using UnsignedWide = unsigned _BitInt(256);
  constexpr UnsignedWide sign_bit = UnsignedWide{1} << 255;
  const UnsignedWide limit = negative ? sign_bit : (sign_bit - 1);
  UnsignedWide acc = 0;
  for (const char ch : digits) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    const UnsignedWide d = static_cast<UnsignedWide>(ch - '0');
    if (acc > (limit - d) / 10) {
      return false;
    }
    acc = acc * 10 + d;
  }
  return true;
}

std::optional<Type> decode_memo_type_from(const Program& program,
                                          std::string_view& cur, size_t depth) {
  if (depth > kSummaryEffectDepthLimit || cur.empty()) {
    return std::nullopt;
  }
  const char tag = cur.front();
  cur.remove_prefix(1);
  auto decode_list = [&](size_t n) -> std::optional<std::vector<Type>> {
    if (n > kSummaryEffectArgLimit) {
      return std::nullopt;
    }
    std::vector<Type> items;
    items.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      auto item = decode_memo_type_from(program, cur, depth + 1);
      if (!item) {
        return std::nullopt;
      }
      items.push_back(std::move(*item));
    }
    return items;
  };
  switch (tag) {
    case 'N': {
      const auto sv = take_len_prefixed_sv(cur, kSummaryEffectStrLimit);
      if (!sv || sv->empty()) {
        return std::nullopt;
      }
      const TypeName tn{std::string(*sv)};
      if (Type{tn}.bits() > 0 || *sv == "void" || *sv == "never") {
        return canonical_type(tn);
      }
      if (const Type cand{tn}; const_argument(cand)) {
        return valid_canonical_const_arg(*sv) ? std::optional<Type>(cand)
                                              : std::nullopt;
      }
      if (program.structures) {
        if (const auto s = program.structures->find(*sv);
            s != program.structures->end()) {
          if (s->second->poisoned || !s->second->generics.empty()) {
            return std::nullopt;
          }
          return s->second->type;
        }
      }
      if (program.enumerations) {
        if (const auto e = program.enumerations->find(*sv);
            e != program.enumerations->end()) {
          if (e->second->poisoned || !e->second->generics.empty()) {
            return std::nullopt;
          }
          return e->second->type;
        }
      }
      return std::nullopt;
    }
    case 'S': {
      const auto lanes = take_len_u64_sv(cur);
      auto lane = decode_memo_type_from(program, cur, depth + 1);
      if (!lanes || *lanes == 0 || !lane) {
        return std::nullopt;
      }
      return Type::simd_of(*lane, *lanes);
    }
    case 'T': {
      const auto name = take_len_prefixed_sv(cur, kSummaryEffectStrLimit);
      const auto count = take_len_u64_sv(cur);
      if (!name || !count) {
        return std::nullopt;
      }
      auto elems = decode_list(*count);
      if (!elems || !program.structures) {
        return std::nullopt;
      }
      const auto s = program.structures->find(*name);
      if (s == program.structures->end() || s->second->poisoned ||
          !s->second->tuple ||
          s->second->instance_args.size() != elems->size()) {
        return std::nullopt;
      }
      return s->second->type;
    }
    case 'u': {
      const auto count = take_len_u64_sv(cur);
      if (!count) {
        return std::nullopt;
      }
      auto elems = decode_list(*count);
      if (!elems || elems->size() < 2) {
        return std::nullopt;
      }
      return Type::tuple(std::move(*elems));
    }
    case 'G': {
      if (cur.empty()) {
        return std::nullopt;
      }
      const char kind = cur.front();
      cur.remove_prefix(1);
      const auto concrete = take_len_prefixed_sv(cur, kSummaryEffectStrLimit);
      const auto tpl_name = take_len_prefixed_sv(cur, kSummaryEffectStrLimit);
      const auto count = take_len_u64_sv(cur);
      if (!concrete || !tpl_name || !count) {
        return std::nullopt;
      }
      auto args = decode_list(*count);
      if (!args) {
        return std::nullopt;
      }
      if (kind == 'S' && program.structures) {
        const auto s = program.structures->find(*concrete);
        if (s != program.structures->end() && !s->second->poisoned &&
            s->second->instance_of &&
            s->second->instance_of->type.name == *tpl_name &&
            s->second->instance_args.size() == args->size()) {
          return s->second->type;
        }
        return std::nullopt;
      }
      if (kind == 'E' && program.enumerations) {
        const auto e = program.enumerations->find(*concrete);
        if (e != program.enumerations->end() && !e->second->poisoned &&
            e->second->instance_of &&
            e->second->instance_of->type.name == *tpl_name &&
            e->second->instance_args.size() == args->size()) {
          return e->second->type;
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
    case 'C': {
      auto elem = decode_memo_type_from(program, cur, depth + 1);
      if (!elem) {
        return std::nullopt;
      }
      const Type::Form form = tag == '?'   ? Type::Optional
                              : tag == '&' ? Type::SharedReference
                              : tag == 'M' ? Type::MutableReference
                              : tag == 'O' ? Type::Owner
                              : tag == 'P' ? Type::Pointer
                                           : Type::ConstPointer;
      return Type::compose(form, std::move(*elem));
    }
    case 'R': {
      auto ok = decode_memo_type_from(program, cur, depth + 1);
      auto err = decode_memo_type_from(program, cur, depth + 1);
      if (!ok || !err) {
        return std::nullopt;
      }
      return Type::result(std::move(*ok), std::move(*err));
    }
    case 'A': {
      const auto len = take_len_u64_sv(cur);
      auto elem = decode_memo_type_from(program, cur, depth + 1);
      if (!len || !elem) {
        return std::nullopt;
      }
      return Type::array(std::move(*elem), *len);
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
      const auto abi_sv = take_len_prefixed_sv(cur, 64);
      const auto abi = abi_sv ? parse_abi(*abi_sv) : std::nullopt;
      const auto count = take_len_u64_sv(cur);
      if (!abi || !count) {
        return std::nullopt;
      }
      auto params = decode_list(*count);
      auto res = decode_memo_type_from(program, cur, depth + 1);
      if (!params || !res) {
        return std::nullopt;
      }
      return Type::function_pointer(std::move(*params), std::move(*res),
                                    c_abi_ch == '1', var_ch == '1', *abi);
    }
    case 'f': {
      const auto kind_sv = take_len_prefixed_sv(cur, 32);
      const auto count = take_len_u64_sv(cur);
      if (!kind_sv || !count ||
          (*kind_sv != "Fn" && *kind_sv != "FnMut" && *kind_sv != "FnOnce")) {
        return std::nullopt;
      }
      auto params = decode_list(*count);
      auto res = decode_memo_type_from(program, cur, depth + 1);
      if (!params || !res) {
        return std::nullopt;
      }
      return Type::fn_interface_type(std::string(*kind_sv), std::move(*params),
                                     std::move(*res));
    }
    case 'I': {
      const auto iface_name = take_len_prefixed_sv(cur, kSummaryEffectStrLimit);
      if (!iface_name || iface_name->empty()) {
        return std::nullopt;
      }
      bool known = false;
      for (const auto& u : program.units) {
        for (const auto& iface : u->module.interfaces) {
          if (iface.module_name.size() + 1 + iface.name.size() ==
                  iface_name->size() &&
              iface_name->starts_with(iface.module_name) &&
              (*iface_name)[iface.module_name.size()] == '.' &&
              iface_name->ends_with(iface.name)) {
            known = true;
            break;
          }
        }
        if (known) {
          break;
        }
      }
      if (!known) {
        return std::nullopt;
      }
      Type referent{TypeName(std::string(*iface_name))};
      referent.form = Type::Interface;
      return referent;
    }
    default:
      return std::nullopt;
  }
}

}  // namespace

std::optional<Type> decode_memo_type(const Program& program,
                                     std::string_view encoded) {
  if (encoded.empty()) {
    return std::nullopt;
  }
  std::string_view cur = encoded;
  auto t = decode_memo_type_from(program, cur, 0);
  if (!t || !cur.empty()) {
    return std::nullopt;
  }
  return t;
}

}  // namespace crux
