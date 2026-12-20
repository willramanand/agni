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

namespace Agni {

namespace {
// Canonical, length-prefixed spelling of a resolved type for instance mangling
// (D116): form, then the leaf name / array length / children, so distinct types
// never share an encoding.
void AppendCanonicalType(const Type& t, std::string& out) {
  out += std::to_string(static_cast<int>(t.form));
  if (t.form == Type::Tuple || (t.form == Type::Named && t.params)) {
    out += 'T' + std::to_string(t.params ? t.params->size() : 0) + ':';
    if (t.params) {
      for (const auto& elem : *t.params) {
        AppendCanonicalType(elem, out);
        out += ',';
      }
    }
    return;
  }
  if (t.form == Type::Named || t.form == Type::Parameter) {
    out += 'N' + std::to_string(t.name.size()) + ':';
    out.append(t.name);
    return;
  }
  // H9.2: a function pointer's name is its whole signature (ABI, parameters,
  // `...`); its element is only the result, so `fn(): i32` and `fn(i32): i32`
  // would share an instance. RF2.d.1 (F-036): an interface referent's name is
  // the interface (`&Shape` vs `&Draw`), and a `Fn(..)` / `FnMut(..)` /
  // `FnOnce(..)` one spells its signature like a fn pointer; both dropped it,
  // so `ArenaList<&Fn(&mut A)>` and `<&Fn(&mut B)>` shared one instance.
  if (t.form == Type::FnPointer || t.form == Type::Interface) {
    out += (t.form == Type::FnPointer ? 'F' : 'I') +
           std::to_string(t.name.size()) + ':';
    out.append(t.name);
  }
  if (t.params) {  // the parameter types themselves, not only their display
                   // spelling
    out += 'P' + std::to_string(t.params->size()) + ':';
    for (const auto& param : *t.params) {
      AppendCanonicalType(param, out);
      out += ',';
    }
  }
  if (t.form == Type::Array) {
    if (t.length_expr) {
      out += "AE" + std::to_string(t.length_text.Size()) + ':';
      out.append(t.length_text);
    } else {
      out += 'A' + std::to_string(t.length) + ':';
    }
  }
  if (t.element) {
    AppendCanonicalType(*t.element, out);
  }
  if (t.error) {
    AppendCanonicalType(*t.error, out);
  }
}

void AppendStructuralLayout(const Program& program, const Type& t,
                            std::set<std::string>& open, std::string& out) {
  switch (t.form) {
    case Type::Optional:
      out += "?(";
      AppendStructuralLayout(program, *t.element, open, out);
      out += ')';
      return;
    case Type::SharedReference:
      out += "&(";
      AppendStructuralLayout(program, *t.element, open, out);
      out += ')';
      return;
    case Type::MutableReference:
      out += "&mut(";
      AppendStructuralLayout(program, *t.element, open, out);
      out += ')';
      return;
    case Type::Owner:
      out += "own(";
      AppendStructuralLayout(program, *t.element, open, out);
      out += ')';
      return;
    case Type::Pointer:
      out += "ptr(";
      AppendStructuralLayout(program, *t.element, open, out);
      out += ')';
      return;
    case Type::ConstPointer:
      out += "cptr(";
      AppendStructuralLayout(program, *t.element, open, out);
      out += ')';
      return;
    case Type::Result:
      out += "res(";
      AppendStructuralLayout(program, *t.element, open, out);
      out += ',';
      AppendStructuralLayout(program, *t.error, open, out);
      out += ')';
      return;
    case Type::Array:
      out += "arr[";
      out += std::to_string(t.length);
      out += "](";
      AppendStructuralLayout(program, *t.element, open, out);
      out += ')';
      return;
    case Type::Tuple:
      out += "tup(";
      if (t.params) {
        for (size_t i = 0; i < t.params->size(); ++i) {
          if (i) {
            out += ',';
          }
          AppendStructuralLayout(program, (*t.params)[i], open, out);
        }
      }
      out += ')';
      return;
    case Type::FnPointer:
      out += "fn(";
      if (t.params) {
        for (size_t i = 0; i < t.params->size(); ++i) {
          if (i) {
            out += ',';
          }
          AppendStructuralLayout(program, (*t.params)[i], open, out);
        }
      }
      out += "):";
      AppendStructuralLayout(program, *t.element, open, out);
      return;
    case Type::Interface:
      out += "iface:";
      out += t.name.str();
      return;
    case Type::Parameter:
      out += "param:";
      out += t.name.str();
      return;
    case Type::Named:
      break;
  }
  const std::string key = t.name.str();
  if (program.structures) {
    if (auto found = program.structures->find(key);
        found != program.structures->end()) {
      const auto& s = *found->second;
      if (!open.insert(key).second) {
        out += "cycle:" + s.name;
        return;
      }
      out += s.c_union ? "cunion{" : s.c_layout ? "cstruct{" : "struct{";
      out += s.name;
      if (program.nominal_layouts) {
        if (auto laid = program.nominal_layouts->find(key);
            laid != program.nominal_layouts->end()) {
          out += '#';
          out += std::to_string(laid->second.size);
          out += '/';
          out += std::to_string(laid->second.align);
        }
      }
      out += ';';
      for (const auto& f : s.fields) {
        out += f.name;
        out += ':';
        AppendStructuralLayout(program, f.type, open, out);
        out += ';';
      }
      out += '}';
      open.erase(key);
      return;
    }
  }
  if (program.enumerations) {
    if (auto found = program.enumerations->find(key);
        found != program.enumerations->end()) {
      const auto& e = *found->second;
      if (!open.insert(key).second) {
        out += "cycle:" + e.name;
        return;
      }
      out += "enum{";
      out += e.name;
      if (e.repr_type) {
        out += ':';
        out += e.repr_type->name.str();
      }
      out += ';';
      for (const auto& v : e.variants) {
        out += v.name;
        if (v.has_discriminant) {
          out += '=';
          out += WideDecimal(v.discriminant_value);
        }
        out += '(';
        for (size_t i = 0; i < v.fields.size(); ++i) {
          if (i) {
            out += ',';
          }
          out += v.fields[i].name;
          out += ':';
          AppendStructuralLayout(program, v.fields[i].type, open, out);
        }
        out += ");";
      }
      out += '}';
      open.erase(key);
      return;
    }
  }
  out += key;
}

std::pair<uint64_t, uint64_t> IdentityWords(std::string_view key) {
  const Digest digest = HashBytes(key);
  auto read_be64 = [&](size_t at) -> uint64_t {
    uint64_t v = 0;
    for (size_t i = 0; i < 8; ++i) {
      v = (v << 8) | static_cast<uint64_t>(digest[at + i]);
    }
    return v;
  };
  return {read_be64(0), read_be64(8)};
}
}  // namespace
std::string instance_link_name(const std::string& base,
                               const std::vector<Type>& args) {
  std::string text = "crux-instance-1\n" + std::to_string(args.size()) + ';';
  for (const auto& argument : args) {
    AppendCanonicalType(argument, text);
    text += ';';
  }
  return base + "$g" + ToHex(HashBytes(text)).substr(0, 32);
}
std::pair<uint64_t, uint64_t> ReflectTypeId(const Type& t) {
  std::string key = "crux-type-id-1\n";
  AppendCanonicalType(t, key);
  return IdentityWords(key);
}
std::pair<uint64_t, uint64_t> ReflectLayoutId(const Program& program,
                                              const Type& t) {
  std::string key = "crux-layout-id-1\n";
  std::set<std::string> open;
  AppendStructuralLayout(program, t, open, key);
  return IdentityWords(key);
}

}  // namespace Agni
