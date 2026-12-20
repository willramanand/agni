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

namespace Agni {

namespace {

bool encode_memo_type_into(const Program& program, const Type& type,
                           std::string& out, size_t depth) {
  if (depth > kSummaryEffectDepthLimit) {
    return false;
  }
  switch (type.form) {
    case Type::Named: {
      if (type.is_tuple_type()) {
        out.push_back('T');
        AppendLengthPrefixed(out, type.name.str());
        AppendLengthPrefixed(out, std::to_string(type.params->size()));
        for (const auto& elem : *type.params) {
          if (!encode_memo_type_into(program, elem, out, depth + 1)) {
            return false;
          }
        }
        return true;
      }
      if (type.simd()) {
        out.push_back('S');
        AppendLengthPrefixed(out, std::to_string(type.length));
        return encode_memo_type_into(program, *type.element, out, depth + 1);
      }
      if (program.structures) {
        if (const auto s = program.structures->find(type.name);
            s != program.structures->end() && s->second->instance_of) {
          out.append("GS");
          AppendLengthPrefixed(out, type.name.str());
          AppendLengthPrefixed(out, s->second->instance_of->type.name.str());
          AppendLengthPrefixed(out,
                               std::to_string(s->second->instance_args.size()));
          for (const auto& arg : s->second->instance_args) {
            if (!encode_memo_type_into(program, arg, out, depth + 1)) {
              return false;
            }
          }
          return true;
        }
      }
      if (program.enumerations) {
        if (const auto e = program.enumerations->find(type.name);
            e != program.enumerations->end() && e->second->instance_of) {
          out.append("GE");
          AppendLengthPrefixed(out, type.name.str());
          AppendLengthPrefixed(out, e->second->instance_of->type.name.str());
          AppendLengthPrefixed(out,
                               std::to_string(e->second->instance_args.size()));
          for (const auto& arg : e->second->instance_args) {
            if (!encode_memo_type_into(program, arg, out, depth + 1)) {
              return false;
            }
          }
          return true;
        }
      }
      out.push_back('N');
      AppendLengthPrefixed(out, type.name.str());
      return true;
    }
    case Type::Tuple:
      if (!type.params) {
        return false;
      }
      out.push_back('u');
      AppendLengthPrefixed(out, std::to_string(type.params->size()));
      for (const auto& elem : *type.params) {
        if (!encode_memo_type_into(program, elem, out, depth + 1)) {
          return false;
        }
      }
      return true;
    case Type::Optional:
    case Type::SharedReference:
    case Type::MutableReference:
    case Type::Owner:
    case Type::Pointer:
    case Type::ConstPointer: {
      if (!type.element) {
        return false;
      }
      const char tag = type.form == Type::Optional           ? '?'
                       : type.form == Type::SharedReference  ? '&'
                       : type.form == Type::MutableReference ? 'M'
                       : type.form == Type::Owner            ? 'O'
                       : type.form == Type::Pointer          ? 'P'
                                                             : 'C';
      out.push_back(tag);
      return encode_memo_type_into(program, *type.element, out, depth + 1);
    }
    case Type::Result:
      if (!type.element || !type.error) {
        return false;
      }
      out.push_back('R');
      return encode_memo_type_into(program, *type.element, out, depth + 1) &&
             encode_memo_type_into(program, *type.error, out, depth + 1);
    case Type::Array:
      if (!type.element || type.length_expr) {
        return false;
      }
      out.push_back('A');
      AppendLengthPrefixed(out, std::to_string(type.length));
      return encode_memo_type_into(program, *type.element, out, depth + 1);
    case Type::FnPointer: {
      if (!type.params || !type.element) {
        return false;
      }
      const char* abi_str = Agni::AbiName(type.fn_abi());
      if (!abi_str) {
        return false;
      }
      out.push_back('F');
      out.push_back(type.c_fn_pointer() ? '1' : '0');
      out.push_back(type.c_variadic() ? '1' : '0');
      AppendLengthPrefixed(out, abi_str);
      AppendLengthPrefixed(out, std::to_string(type.params->size()));
      for (const auto& param : *type.params) {
        if (!encode_memo_type_into(program, param, out, depth + 1)) {
          return false;
        }
      }
      return encode_memo_type_into(program, *type.element, out, depth + 1);
    }
    case Type::Interface: {
      const std::string_view full = type.name.str();
      std::string_view kind;
      if (full.starts_with("Fn(")) {
        kind = "Fn";
      } else if (full.starts_with("FnMut(")) {
        kind = "FnMut";
      } else if (full.starts_with("FnOnce(")) {
        kind = "FnOnce";
      }
      if (!kind.empty() && type.params && type.element) {
        out.push_back('f');
        AppendLengthPrefixed(out, kind);
        AppendLengthPrefixed(out, std::to_string(type.params->size()));
        for (const auto& param : *type.params) {
          if (!encode_memo_type_into(program, param, out, depth + 1)) {
            return false;
          }
        }
        return encode_memo_type_into(program, *type.element, out, depth + 1);
      }
      out.push_back('I');
      AppendLengthPrefixed(out, full);
      return true;
    }
    case Type::Parameter:
      return false;
  }
  return false;
}

}  // namespace

std::string encode_memo_type(const Program& program, const Type& type) {
  std::string out;
  if (!encode_memo_type_into(program, type, out, 0)) {
    return {};
  }
  return out;
}

}  // namespace Agni
