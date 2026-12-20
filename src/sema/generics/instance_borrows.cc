#include "sema/generics/instance_borrows.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni {

namespace {
bool FieldHoldsBorrow(const Field& field) {
  return field.type.contains_borrow() || field.type.contains_ref_struct() ||
         stores_borrow(field.type);
}

}  // namespace

void ComputeInstanceBorrows(Structure& instance) {
  if (instance.ref_struct) {
    return;
  }
  bool borrows = false;
  bool mut_borrows = instance.type.traits->mutable_borrows;
  for (const auto& field : instance.fields) {
    if (FieldHoldsBorrow(field)) {
      borrows = true;
      mut_borrows = mut_borrows || field.type.contains_mutable_borrow();
    }
  }
  if (borrows) {
    instance.ref_struct = true;
    instance.type.traits->borrows = true;
    instance.type.traits->mutable_borrows = mut_borrows;
  }
}

void ComputeInstanceBorrows(Enumeration& instance) {
  if (instance.ref_enum) {
    return;
  }
  bool borrows = false;
  bool mut_borrows = instance.type.traits->mutable_borrows;
  for (const auto& variant : instance.variants) {
    for (const auto& field : variant.fields) {
      if (FieldHoldsBorrow(field)) {
        borrows = true;
        mut_borrows = mut_borrows || field.type.contains_mutable_borrow();
      }
    }
  }
  if (borrows) {
    instance.ref_enum = true;
    instance.type.traits->borrows = true;
    instance.type.traits->mutable_borrows = mut_borrows;
  }
}

namespace {
bool TypeStoresRefParam(const std::vector<GenericParam>& generics,
                        const Type& t) {
  if (t.pointer() || t.fn_pointer()) {
    return false;
  }
  if ((t.form == Type::Parameter || t.form == Type::Named) &&
      std::ranges::any_of(generics, [&](const GenericParam& gp) {
        return gp.ref && gp.name == t.name.str();
      })) {
    return true;
  }
  if (t.element && TypeStoresRefParam(generics, *t.element)) {
    return true;
  }
  if (t.error && TypeStoresRefParam(generics, *t.error)) {
    return true;
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      if (TypeStoresRefParam(generics, p)) {
        return true;
      }
    }
  }
  if (t.args) {
    for (const auto& a : *t.args) {
      if (TypeStoresRefParam(generics, a.type)) {
        return true;
      }
    }
  }
  return false;
}

bool TypeHasRawPointer(const Type& t) {
  if (t.fn_pointer()) {
    return false;
  }
  if (t.pointer()) {
    return true;
  }
  if (t.element && TypeHasRawPointer(*t.element)) {
    return true;
  }
  if (t.error && TypeHasRawPointer(*t.error)) {
    return true;
  }
  if (t.params && std::ranges::any_of(*t.params, TypeHasRawPointer)) {
    return true;
  }
  if (t.args) {
    for (const auto& a : *t.args) {
      if (TypeHasRawPointer(a.type)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool TemplateStoresRefParam(const Structure& s) {
  if (!s.written_fields.empty()) {
    return std::ranges::any_of(s.written_fields,
                               [&](const Type& wt) {
                                 return TypeStoresRefParam(s.generics, wt);
                               }) &&
           !std::ranges::any_of(s.written_fields, TypeHasRawPointer);
  }
  return std::ranges::any_of(s.fields,
                             [&](const Field& f) {
                               return TypeStoresRefParam(s.generics, f.type);
                             }) &&
         !std::ranges::any_of(s.fields, [&](const Field& f) {
           return TypeHasRawPointer(f.type);
         });
}

bool TemplateStoresRefParam(const Enumeration& e) {
  if (!e.written_fields.empty()) {
    const bool has_ref = std::ranges::any_of(
        e.written_fields, [&](const std::vector<Type>& variant) {
          return std::ranges::any_of(variant, [&](const Type& wt) {
            return TypeStoresRefParam(e.generics, wt);
          });
        });
    const bool has_ptr = std::ranges::any_of(
        e.written_fields, [](const std::vector<Type>& variant) {
          return std::ranges::any_of(variant, TypeHasRawPointer);
        });
    return has_ref && !has_ptr;
  }
  const bool has_ref = std::ranges::any_of(e.variants, [&](const Variant& v) {
    return std::ranges::any_of(v.fields, [&](const Field& f) {
      return TypeStoresRefParam(e.generics, f.type);
    });
  });
  const bool has_ptr = std::ranges::any_of(e.variants, [](const Variant& v) {
    return std::ranges::any_of(
        v.fields, [](const Field& f) { return TypeHasRawPointer(f.type); });
  });
  return has_ref && !has_ptr;
}

namespace {
bool FieldLiterallyBorrowsRec(const Program& program, const Type& type,
                              std::unordered_set<std::string_view>& seen) {
  if (type.pointer() || type.fn_pointer() || type.form == Type::Parameter) {
    return false;
  }
  if (type.reference()) {
    return true;
  }
  if (type.element) {
    if (FieldLiterallyBorrowsRec(program, *type.element, seen)) {
      return true;
    }
    return type.error && FieldLiterallyBorrowsRec(program, *type.error, seen);
  }
  if (type.form != Type::Named || !seen.insert(type.name.str()).second) {
    return false;
  }
  if (program.structures) {
    if (const auto s_it = program.structures->find(type.name);
        s_it != program.structures->end()) {
      const Structure* s = s_it->second;
      if (!s->tuple && !s->instance_of) {
        return s->ref_struct;
      }
      if (s->instance_of && s->instance_of->ref_struct &&
          !TemplateStoresRefParam(*s->instance_of)) {
        return true;
      }
      return std::ranges::any_of(s->fields, [&](const Field& f) {
        return FieldLiterallyBorrowsRec(program, f.type, seen);
      });
    }
  }
  if (program.enumerations) {
    if (const auto e_it = program.enumerations->find(type.name);
        e_it != program.enumerations->end()) {
      const Enumeration* e = e_it->second;
      if (!e->instance_of) {
        return e->ref_enum;
      }
      if (e->instance_of->ref_enum &&
          !TemplateStoresRefParam(*e->instance_of)) {
        return true;
      }
      return std::ranges::any_of(e->variants, [&](const Variant& v) {
        return std::ranges::any_of(v.fields, [&](const Field& f) {
          return FieldLiterallyBorrowsRec(program, f.type, seen);
        });
      });
    }
  }
  return false;
}

}  // namespace

bool FieldLiterallyBorrows(const Program& program, const Type& type) {
  std::unordered_set<std::string_view> seen;
  return FieldLiterallyBorrowsRec(program, type, seen);
}

namespace {
const Type* UnwrapBorrowedInstance(const Program& program, const Type& type) {
  const Type* cur = &type;
  while (cur) {
    if (cur->form == Type::Named) {
      if (program.structures) {
        if (const auto it = program.structures->find(cur->name);
            it != program.structures->end()) {
          const Structure* s = it->second;
          if (s->tuple) {
            for (const auto& f : s->fields) {
              if (f.type.contains_ref_struct() || f.type.contains_borrow()) {
                if (const Type* nested =
                        UnwrapBorrowedInstance(program, f.type)) {
                  return nested;
                }
              }
            }
            return nullptr;
          }
          return (s->instance_of && s->ref_struct) ? cur : nullptr;
        }
      }
      if (program.enumerations) {
        if (const auto it = program.enumerations->find(cur->name);
            it != program.enumerations->end()) {
          const Enumeration* e = it->second;
          return (e->instance_of && e->ref_enum) ? cur : nullptr;
        }
      }
      return nullptr;
    }
    if (cur->pointer() || cur->fn_pointer() || !cur->element) {
      return nullptr;
    }
    cur = cur->error && (cur->error->contains_ref_struct() ||
                         cur->error->contains_borrow())
              ? cur->error.get()
              : cur->element.get();
  }
  return nullptr;
}

}  // namespace

std::string BorrowedInstanceNote(const Program& program, const Type& type) {
  const Type* leaf = UnwrapBorrowedInstance(program, type);
  if (!leaf) {
    return {};
  }
  std::string field_name;
  const Type* field_type = nullptr;
  const std::vector<GenericParam>* generics = nullptr;
  const std::vector<Type>* args = nullptr;
  if (program.structures) {
    if (const auto it = program.structures->find(leaf->name);
        it != program.structures->end()) {
      const Structure* s = it->second;
      for (const auto& f : s->fields) {
        if (FieldHoldsBorrow(f)) {
          field_name = f.name;
          field_type = &f.type;
          break;
        }
      }
      generics = &s->instance_of->generics;
      args = &s->instance_args;
    }
  }
  if (!field_type && program.enumerations) {
    if (const auto it = program.enumerations->find(leaf->name);
        it != program.enumerations->end()) {
      const Enumeration* e = it->second;
      for (const auto& v : e->variants) {
        for (const auto& f : v.fields) {
          if (FieldHoldsBorrow(f)) {
            field_name = v.name + "." + f.name;
            field_type = &f.type;
            break;
          }
        }
        if (field_type) {
          break;
        }
      }
      generics = &e->instance_of->generics;
      args = &e->instance_args;
    }
  }
  if (!field_type) {
    return {};
  }
  std::string note = " (" + display_diagnostic_type(program, *leaf) +
                     " borrows via field '" + field_name + "' of type " +
                     display_diagnostic_type(program, *field_type);
  if (generics && args) {
    for (size_t i = 0; i < generics->size() && i < args->size(); ++i) {
      const auto& arg = (*args)[i];
      if (arg.contains_borrow() || arg.contains_ref_struct() ||
          stores_borrow(arg)) {
        note += "; generic type argument '" + (*generics)[i].name + "' is " +
                display_diagnostic_type(program, arg);
        break;
      }
    }
  }
  note += ')';
  return note;
}

}  // namespace Agni
