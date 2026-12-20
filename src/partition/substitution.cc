#include "sema/Substitution.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "associated_projection.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/data_layout.h"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "partition/reachability.h"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

Type Instantiator::Substitute(const Type& t) const {
  return SubstituteIn(t, generic_, arguments_, true);
}

void Instantiator::RememberStorage(const Type& type) const {
  if (!has_generic_frames_) {
    return;
  }
  const auto* child = &type;
  while (child->m_Form == Type::Form::Array || child->m_Form == Type::Form::Optional) {
    child = child->m_Element.get();
  }
  if (child->m_Traits && !child->m_Traits->m_Parametric) {
    structural_storage_.try_emplace(type.m_Name.Str(), type, request_unit_,
                                    request_span_);
  }
}

void Instantiator::CheckStorage(const Type& type, size_t unit,
                                Span span) const {
  if (storage_layout(program_, type).m_Size > k_StorageLimit) {
    Fail(unit, "E0002",
         "implementation limit: a value may occupy at most 1 MiB (" +
             std::to_string(k_StorageLimit) + " bytes)",
         span);
  }
}

Type Instantiator::SubstituteProjection(const GenericParam& owner,
                                        const Type& argument, const Type& t,
                                        const std::string& path) const {
  if (!writable_program_) {
    RequestSerialBail("proj");
    return t;
  }
  const auto step = [&](const GenericParam& bound, const Type& receiver,
                        const std::string& member) {
    if (receiver.m_Form == Type::Form::Parameter) {
      return projection_type(receiver, member, t.BorrowParameter(),
                             t.Copyable());
    }
    Type projected =
        member == path
            ? project_associated(*writable_program_, bound, receiver, t)
            : project_associated(*writable_program_, bound, receiver,
                                 projection_type(owner.m_Type, member));
    // D1014: check template-dependent definitions at each concrete step.
    if (const auto why = associated_bound_miss(*writable_program_, bound,
                                               receiver, member, projected);
        !why.empty()) {
      Fail(request_unit_, "E0414", why, request_span_);
      return projected;
    }
    return projected;
  };
  if (argument.m_Form != Type::Form::Parameter) {
    for (const auto& [_, interface] : owner.m_Interfaces) {
      if (!interface) {
        continue;
      }
      for (const auto& r : interface->m_Requirements) {
        if (!r.m_AsyncFunction) {
          continue;
        }
        const std::string op_member = r.m_Name + ".Op";
        if (path == op_member) {
          return project_associated(*writable_program_, owner, argument, t);
        }
        if (path.starts_with(op_member + ".")) {
          const Type op_type = project_associated(
              *writable_program_, owner, argument,
              projection_type(owner.m_Type, op_member, t.BorrowParameter(),
                              t.Copyable()));
          if (op_type.m_Form == Type::Form::Parameter) {
            return projection_type(op_type, path.substr(op_member.size() + 1),
                                   t.BorrowParameter(), t.Copyable());
          }
          if (const auto* operation =
                  program_.LangInterface(LangItem::Operation)) {
            GenericParam op_bound;
            op_bound.m_Name = "O";
            op_bound.m_Interfaces.push_back({nullptr, operation});
            return project_members(op_bound, op_type,
                                   path.substr(op_member.size() + 1), step)
                .value_or(t);
          }
        }
      }
    }
  }
  return project_members(owner, argument, path, step).value_or(t);
}

Type Instantiator::SubstituteIn(const Type& t, const Function* g,
                                const std::vector<Type>* args,
                                bool use_meta_scopes) const {
  if (t.m_Form == Type::Form::Parameter) {
    // D475: a projection `T.Name` maps through T's argument's impl.
    const auto parts = projection_parts(t);
    if (use_meta_scopes) {
      for (auto it = meta_scopes_.rbegin(); it != meta_scopes_.rend(); ++it) {
        if (it->kind == MetaScope::Kind::kVariant ||
            it->kind == MetaScope::Kind::kMethod) {
          continue;
        }
        if (it->kind == MetaScope::Kind::kMethodSig) {
          for (size_t k = 0; k < it->type_bindings.size(); ++k) {
            if (parts && it->type_bindings[k].first == parts->first) {
              return SubstituteProjection(it->bound_params[k],
                                          it->type_bindings[k].second, t,
                                          parts->second);
            }
            if (it->type_bindings[k].first == t.m_Name) {
              return it->type_bindings[k].second;
            }
          }
          continue;
        }
        if (parts && it->param_name == parts->first) {
          return SubstituteProjection(it->bound_param, it->field_type, t,
                                      parts->second);
        }
        if (it->param_name == t.m_Name) {
          return it->field_type;
        }
      }
    }
    if (g && args) {
      for (size_t i = 0; i < g->m_Generics.size() && i < args->size(); ++i) {
        if (parts && g->m_Generics[i].m_Name == parts->first) {
          return SubstituteProjection(g->m_Generics[i], (*args)[i], t,
                                      parts->second);
        }
        if (g->m_Generics[i].m_Name == t.m_Name) {
          return (*args)[i];
        }
      }
    }
    return t;
  }
  if (!TypeMentionsAnyParameter(t)) {
    return t;
  }
  if (t.m_Traits && t.m_Traits->m_Parametric) {
    if (!writable_program_) {
      auto try_read_only = [&]() -> std::optional<Type> {
        const auto try_existing_args = [&](const std::vector<Type>& inst_args,
                                           std::string_view base,
                                           bool tuple) -> std::optional<Type> {
          if (tuple && inst_args.size() < 2) {
            return std::nullopt;
          }
          std::string name;
          if (tuple) {
            name = "(";
          } else {
            name = std::string(base) + "<";
          }
          for (size_t i = 0; i < inst_args.size(); ++i) {
            const Type c = SubstituteIn(inst_args[i], g, args, use_meta_scopes);
            if (TypeMentionsAnyParameter(c)) {
              return std::nullopt;
            }
            if (i > 0) {
              name += ", ";
            }
            name += c.m_Name.Str();
          }
          name += tuple ? ")" : ">";
          if (tuple) {
            if (const Structure* found = FindStructureSv(name);
                found && found->m_Tuple) {
              return found->m_Type;
            }
            return std::nullopt;
          }
          return Type{name};
        };
        if (const Structure* st = FindStructure(t.m_Name);
            st && (st->m_Tuple || st->m_InstanceOf)) {
          const std::string_view base =
              st->m_InstanceOf
                  ? std::string_view(st->m_InstanceOf->m_Type.m_Name.Str())
                  : std::string_view{};
          if (const auto probe =
                  try_existing_args(st->m_InstanceArgs, base, st->m_Tuple)) {
            if (st->m_Tuple) {
              return *probe;
            }
            if (const Structure* found = FindStructure(probe->m_Name);
                found &&
                atomic_instance_lock_free(program_, found->m_Type).empty()) {
              return found->m_Type;
            }
          }
        } else if (const Enumeration* en = FindEnumeration(t.m_Name);
                   en && en->m_InstanceOf) {
          if (const auto probe = try_existing_args(
                  en->m_InstanceArgs, en->m_InstanceOf->m_Type.m_Name.Str(), false)) {
            if (const Enumeration* found = FindEnumeration(probe->m_Name)) {
              return found->m_Type;
            }
          }
        }
        return std::nullopt;
      };
      if (const auto fast = try_read_only()) {
        return *fast;
      }
      RequestSerialBail("param_miss");
      return t;
    }
    // R4c c5 (D473): `Pair<T, u8>` -> the concrete instance (the checker makes
    // it once; partition runs on one thread before lowering reads the type
    // maps).
    Type made =
        substitute_instance_type(MutableProgram(), t, [&](const Type& arg) {
          return SubstituteIn(arg, g, args, use_meta_scopes);
        });
    // H4.2: `Atomic<T>` formed in a generic body, T bound to a non-lock-free
    // type.
    if (const auto why = atomic_instance_lock_free(program_, made);
        !why.empty()) {
      Fail(request_unit_, "E0860", why, request_span_);
      return made;
    }
    return made;
  }
  if (t.SignatureLeaf()) {  // RF2.d.2 (F-035): `fn(&mut Boxed<T>)` / `Fn(T):
                             // R`
    return t.MapSignature([&](const Type& p) {
      return SubstituteIn(p, g, args, use_meta_scopes);
    });
  }
  auto element = SubstituteIn(*t.m_Element, g, args, use_meta_scopes);
  if (t.m_Form == Type::Form::Result) {
    Type made = Type::Result(std::move(element),
                             SubstituteIn(*t.m_Error, g, args, use_meta_scopes));
    if (!writable_program_) {
      if (!TypeMentionsAnyParameter(made)) {
        if (const Enumeration* found = FindEnumeration(made.m_Name)) {
          return found->m_Type;
        }
        RequestSerialBail("res_miss");
        return made;
      }
      return made;
    }
    if (!TypeMentionsAnyParameter(made)) {
      made = instance_result_shape(MutableProgram(), request_unit_, made);
    }
    return made;
  }
  if (t.m_Form == Type::Form::Array) {
    Type made =
        !t.m_LengthExpr
            ? Type::Array(std::move(element), t.m_Length, t.m_LengthText)
            : [&] {
                if (!writable_program_) {
                  RequestSerialBail("arr");
                  return Type::Array(std::move(element), t.m_Length,
                                     t.m_LengthText);
                }
                return substitute_array_length(
                    program_, std::move(element), t,
                    [&](std::string_view param_name) -> const Type* {
                      if (g && args) {
                        for (size_t i = 0;
                             i < g->m_Generics.size() && i < args->size(); ++i) {
                          if (g->m_Generics[i].m_Name == param_name) {
                            return &(*args)[i];
                          }
                        }
                      }
                      return nullptr;
                    },
                    program_.m_Units[request_unit_]->m_Source, request_span_);
              }();
    if (!made.m_LengthExpr && made.m_Length != Type::k_Unsized) {
      CheckStorage(made, request_unit_, request_span_);
      RememberStorage(made);
    }
    return made;
  }
  auto made = Type::Compose(t.m_Form, std::move(element));
  if (made.m_Form == Type::Form::Optional) {
    CheckStorage(made, request_unit_, request_span_);
    RememberStorage(made);
  }
  return made;
}

void Instantiator::Fail(size_t unit, const std::string& code,
                        const std::string& message, Span span) const {
  if (!writable_program_) {
    RequestSerialBail();
    return;
  }
  Source& source = *program_.m_Units[unit]->m_Source;
  RecordFailure(source, Diagnostic{code, message, span, source.Locate(span)});
  RequestSerialBail("fail");
}

}  // namespace Agni
