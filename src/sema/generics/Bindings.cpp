#include "sema/generics/Bindings.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
std::optional<size_t> ParameterPosition(
    const std::vector<GenericParam>& generics, const Type& t) {
  // A projection `T.Name` belongs to T (bound once T is; never bound by
  // itself).
  const auto parts = projection_parts(t);
  const std::string name = parts ? parts->first : t.m_Name.Str();
  for (size_t i = 0; i < generics.size(); ++i) {
    if (generics[i].m_Name == name) {
      return i;
    }
  }
  return std::nullopt;
}
Type SubstituteGenericParams(Program& program,
                             const std::vector<GenericParam>& generics,
                             const Type& t, const Bindings& bound) {
  if (HasThreadBail()) {
    return t;
  }
  if (t.m_Form == Type::Form::Parameter) {
    auto index = ParameterPosition(generics, t);
    if (!index || *index >= bound.size() || !bound[*index]) {
      return t;
    }
    if (!projection_parts(t)) {
      return *bound[*index];
    }
    auto projected =
        project_associated(program, generics[*index], *bound[*index], t);
    if (HasThreadBail()) {
      return t;
    }
    return projected;
  }
  if (!NeedsSubstitution(t)) {
    return t;
  }
  if (t.m_Form == Type::Form::Named) {
    auto substituted = substitute_instance_type(program, t, [&](const Type& arg) {
      return SubstituteGenericParams(program, generics, arg, bound);
    });
    if (HasThreadBail()) {
      return t;
    }
    return substituted;
  }
  if (t.SignatureLeaf()) {  // RF2.d.2 (F-035): `fn(&mut Boxed<T>)` / `Fn(T):
                             // R`
    auto mapped = t.MapSignature([&](const Type& p) {
      return SubstituteGenericParams(program, generics, p, bound);
    });
    if (HasThreadBail()) {
      return t;
    }
    return mapped;
  }
  auto element = SubstituteGenericParams(program, generics, *t.m_Element, bound);
  if (HasThreadBail()) {
    return t;
  }
  if (t.m_Form == Type::Form::Result) {
    auto err = SubstituteGenericParams(program, generics, *t.m_Error, bound);
    if (HasThreadBail()) {
      return t;
    }
    return Type::Result(std::move(element), std::move(err));
  }
  if (t.m_Form == Type::Form::Array) {
    auto arr = substitute_array_length(
        program, std::move(element), t,
        [&](std::string_view param_name) -> const Type* {
          for (size_t i = 0; i < generics.size() && i < bound.size(); ++i) {
            if (generics[i].m_Name == param_name && bound[i]) {
              return &*bound[i];
            }
          }
          return nullptr;
        },
        nullptr, t.m_LengthExpr ? t.m_LengthExpr->m_Span : Span{});
    if (HasThreadBail()) {
      return t;
    }
    return arr;
  }
  return Type::Compose(t.m_Form, std::move(element));
}

}  // namespace
std::optional<size_t> GenericParameterIndex(const Function& f, const Type& t) {
  return ParameterPosition(f.m_Generics, t);
}
Type SubstituteGeneric(Program& program, const Function& f, const Type& t,
                       const Bindings& bound) {
  return SubstituteGenericParams(program, f.m_Generics, t, bound);
}
Type substitute_type_params(Program& program,
                            const std::vector<GenericParam>& generics,
                            const std::vector<Type>& args, const Type& t) {
  Bindings bound(generics.size());
  for (size_t i = 0; i < bound.size() && i < args.size(); ++i) {
    bound[i] = args[i];
  }
  return SubstituteGenericParams(program, generics, t, bound);
}

}  // namespace Agni
