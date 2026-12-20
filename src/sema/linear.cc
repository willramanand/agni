#include "sema/linear.h"

#include <cstddef>
#include <string>

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni {

namespace {
// DF.4a: the first linear-root struct inside `type` (depth-capped: `own` makes
// types recursive).
const Structure* LinearRootStructure(const Program& program, const Type& type,
                                     int depth) {
  if (depth > 32 || !type.contains_linear()) {
    return nullptr;
  }
  if (type.form == Type::Named) {
    if (auto s = program.structures->find(type.name);
        s != program.structures->end()) {
      if (type.traits->linear_root) {
        return s->second;
      }
      for (const auto& field : s->second->fields) {
        if (const auto* found =
                LinearRootStructure(program, field.type, depth + 1)) {
          return found;
        }
      }
    } else if (auto e = program.enumerations->find(type.name);
               e != program.enumerations->end()) {
      for (const auto& variant : e->second->variants) {
        for (const auto& field : variant.fields) {
          if (const auto* found =
                  LinearRootStructure(program, field.type, depth + 1)) {
            return found;
          }
        }
      }
    }
    return nullptr;
  }
  for (const Type* inner : {type.element.get(), type.error.get()}) {
    if (inner) {
      if (const auto* found = LinearRootStructure(program, *inner, depth + 1)) {
        return found;
      }
    }
  }
  return nullptr;
}
}  // namespace
std::string LinearConsumeHint(const Program& program, const Type& type) {
  std::string hint =
      "; consume it by moving it (a by-value parameter or field, or a return)";
  const Structure* root = LinearRootStructure(program, type, 0);
  if (!root) {
    return hint;
  }
  const Structure* declared = root->instance_of ? root->instance_of : root;
  hint += " or with ";
  if (declared->linear_consumers.empty()) {
    hint += "a by-value `self` method of ";
    hint += declared->name;
    hint += " in its module";
    return hint;
  }
  for (size_t i = 0; i < declared->linear_consumers.size(); ++i) {
    hint += i == 0 ? "" : " / ";
    hint += declared->linear_consumers[i];
  }
  return hint;
}

}  // namespace Agni
