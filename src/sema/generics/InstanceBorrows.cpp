#include "sema/generics/InstanceBorrows.hpp"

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
  return field.m_Type.ContainsBorrow() || field.m_Type.ContainsRefStruct() ||
         StoresBorrow(field.m_Type);
}

}  // namespace

void ComputeInstanceBorrows(Structure& instance) {
  if (instance.m_RefStruct) {
    return;
  }
  bool borrows = false;
  bool mut_borrows = instance.m_Type.m_Traits->m_MutableBorrows;
  for (const auto& field : instance.m_Fields) {
    if (FieldHoldsBorrow(field)) {
      borrows = true;
      mut_borrows = mut_borrows || field.m_Type.ContainsMutableBorrow();
    }
  }
  if (borrows) {
    instance.m_RefStruct = true;
    instance.m_Type.m_Traits->m_Borrows = true;
    instance.m_Type.m_Traits->m_MutableBorrows = mut_borrows;
  }
}

void ComputeInstanceBorrows(Enumeration& instance) {
  if (instance.m_RefEnum) {
    return;
  }
  bool borrows = false;
  bool mut_borrows = instance.m_Type.m_Traits->m_MutableBorrows;
  for (const auto& variant : instance.m_Variants) {
    for (const auto& field : variant.m_Fields) {
      if (FieldHoldsBorrow(field)) {
        borrows = true;
        mut_borrows = mut_borrows || field.m_Type.ContainsMutableBorrow();
      }
    }
  }
  if (borrows) {
    instance.m_RefEnum = true;
    instance.m_Type.m_Traits->m_Borrows = true;
    instance.m_Type.m_Traits->m_MutableBorrows = mut_borrows;
  }
}

namespace {
bool TypeStoresRefParam(const std::vector<GenericParam>& generics,
                        const Type& t) {
  if (t.Pointer() || t.FnPointer()) {
    return false;
  }
  if ((t.m_Form == Type::Form::Parameter || t.m_Form == Type::Form::Named) &&
      std::ranges::any_of(generics, [&](const GenericParam& gp) {
        return gp.m_Ref && gp.m_Name == t.m_Name.Str();
      })) {
    return true;
  }
  if (t.m_Element && TypeStoresRefParam(generics, *t.m_Element)) {
    return true;
  }
  if (t.m_Error && TypeStoresRefParam(generics, *t.m_Error)) {
    return true;
  }
  if (t.m_Params) {
    for (const auto& p : *t.m_Params) {
      if (TypeStoresRefParam(generics, p)) {
        return true;
      }
    }
  }
  if (t.m_Args) {
    for (const auto& a : *t.m_Args) {
      if (TypeStoresRefParam(generics, a.m_Type)) {
        return true;
      }
    }
  }
  return false;
}

bool TypeHasRawPointer(const Type& t) {
  if (t.FnPointer()) {
    return false;
  }
  if (t.Pointer()) {
    return true;
  }
  if (t.m_Element && TypeHasRawPointer(*t.m_Element)) {
    return true;
  }
  if (t.m_Error && TypeHasRawPointer(*t.m_Error)) {
    return true;
  }
  if (t.m_Params && std::ranges::any_of(*t.m_Params, TypeHasRawPointer)) {
    return true;
  }
  if (t.m_Args) {
    for (const auto& a : *t.m_Args) {
      if (TypeHasRawPointer(a.m_Type)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool TemplateStoresRefParam(const Structure& s) {
  if (!s.m_WrittenFields.empty()) {
    return std::ranges::any_of(s.m_WrittenFields,
                               [&](const Type& wt) {
                                 return TypeStoresRefParam(s.m_Generics, wt);
                               }) &&
           !std::ranges::any_of(s.m_WrittenFields, TypeHasRawPointer);
  }
  return std::ranges::any_of(s.m_Fields,
                             [&](const Field& f) {
                               return TypeStoresRefParam(s.m_Generics, f.m_Type);
                             }) &&
         !std::ranges::any_of(s.m_Fields, [&](const Field& f) {
           return TypeHasRawPointer(f.m_Type);
         });
}

bool TemplateStoresRefParam(const Enumeration& e) {
  if (!e.m_WrittenFields.empty()) {
    const bool has_ref = std::ranges::any_of(
        e.m_WrittenFields, [&](const std::vector<Type>& variant) {
          return std::ranges::any_of(variant, [&](const Type& wt) {
            return TypeStoresRefParam(e.m_Generics, wt);
          });
        });
    const bool has_ptr = std::ranges::any_of(
        e.m_WrittenFields, [](const std::vector<Type>& variant) {
          return std::ranges::any_of(variant, TypeHasRawPointer);
        });
    return has_ref && !has_ptr;
  }
  const bool has_ref = std::ranges::any_of(e.m_Variants, [&](const Variant& v) {
    return std::ranges::any_of(v.m_Fields, [&](const Field& f) {
      return TypeStoresRefParam(e.m_Generics, f.m_Type);
    });
  });
  const bool has_ptr = std::ranges::any_of(e.m_Variants, [](const Variant& v) {
    return std::ranges::any_of(
        v.m_Fields, [](const Field& f) { return TypeHasRawPointer(f.m_Type); });
  });
  return has_ref && !has_ptr;
}

namespace {
bool FieldLiterallyBorrowsRec(const Program& program, const Type& type,
                              std::unordered_set<std::string_view>& seen) {
  if (type.Pointer() || type.FnPointer() || type.m_Form == Type::Form::Parameter) {
    return false;
  }
  if (type.Reference()) {
    return true;
  }
  if (type.m_Element) {
    if (FieldLiterallyBorrowsRec(program, *type.m_Element, seen)) {
      return true;
    }
    return type.m_Error && FieldLiterallyBorrowsRec(program, *type.m_Error, seen);
  }
  if (type.m_Form != Type::Form::Named || !seen.insert(type.m_Name.Str()).second) {
    return false;
  }
  if (program.m_Structures) {
    if (const auto s_it = program.m_Structures->find(type.m_Name);
        s_it != program.m_Structures->end()) {
      const Structure* s = s_it->second;
      if (!s->m_Tuple && !s->m_InstanceOf) {
        return s->m_RefStruct;
      }
      if (s->m_InstanceOf && s->m_InstanceOf->m_RefStruct &&
          !TemplateStoresRefParam(*s->m_InstanceOf)) {
        return true;
      }
      return std::ranges::any_of(s->m_Fields, [&](const Field& f) {
        return FieldLiterallyBorrowsRec(program, f.m_Type, seen);
      });
    }
  }
  if (program.m_Enumerations) {
    if (const auto e_it = program.m_Enumerations->find(type.m_Name);
        e_it != program.m_Enumerations->end()) {
      const Enumeration* e = e_it->second;
      if (!e->m_InstanceOf) {
        return e->m_RefEnum;
      }
      if (e->m_InstanceOf->m_RefEnum &&
          !TemplateStoresRefParam(*e->m_InstanceOf)) {
        return true;
      }
      return std::ranges::any_of(e->m_Variants, [&](const Variant& v) {
        return std::ranges::any_of(v.m_Fields, [&](const Field& f) {
          return FieldLiterallyBorrowsRec(program, f.m_Type, seen);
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
    if (cur->m_Form == Type::Form::Named) {
      if (program.m_Structures) {
        if (const auto it = program.m_Structures->find(cur->m_Name);
            it != program.m_Structures->end()) {
          const Structure* s = it->second;
          if (s->m_Tuple) {
            for (const auto& f : s->m_Fields) {
              if (f.m_Type.ContainsRefStruct() || f.m_Type.ContainsBorrow()) {
                if (const Type* nested =
                        UnwrapBorrowedInstance(program, f.m_Type)) {
                  return nested;
                }
              }
            }
            return nullptr;
          }
          return (s->m_InstanceOf && s->m_RefStruct) ? cur : nullptr;
        }
      }
      if (program.m_Enumerations) {
        if (const auto it = program.m_Enumerations->find(cur->m_Name);
            it != program.m_Enumerations->end()) {
          const Enumeration* e = it->second;
          return (e->m_InstanceOf && e->m_RefEnum) ? cur : nullptr;
        }
      }
      return nullptr;
    }
    if (cur->Pointer() || cur->FnPointer() || !cur->m_Element) {
      return nullptr;
    }
    cur = cur->m_Error && (cur->m_Error->ContainsRefStruct() ||
                         cur->m_Error->ContainsBorrow())
              ? cur->m_Error.get()
              : cur->m_Element.get();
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
  if (program.m_Structures) {
    if (const auto it = program.m_Structures->find(leaf->m_Name);
        it != program.m_Structures->end()) {
      const Structure* s = it->second;
      for (const auto& f : s->m_Fields) {
        if (FieldHoldsBorrow(f)) {
          field_name = f.m_Name;
          field_type = &f.m_Type;
          break;
        }
      }
      generics = &s->m_InstanceOf->m_Generics;
      args = &s->m_InstanceArgs;
    }
  }
  if (!field_type && program.m_Enumerations) {
    if (const auto it = program.m_Enumerations->find(leaf->m_Name);
        it != program.m_Enumerations->end()) {
      const Enumeration* e = it->second;
      for (const auto& v : e->m_Variants) {
        for (const auto& f : v.m_Fields) {
          if (FieldHoldsBorrow(f)) {
            field_name = v.m_Name + "." + f.m_Name;
            field_type = &f.m_Type;
            break;
          }
        }
        if (field_type) {
          break;
        }
      }
      generics = &e->m_InstanceOf->m_Generics;
      args = &e->m_InstanceArgs;
    }
  }
  if (!field_type) {
    return {};
  }
  std::string note = " (" + DisplayDiagnosticType(program, *leaf) +
                     " borrows via field '" + field_name + "' of type " +
                     DisplayDiagnosticType(program, *field_type);
  if (generics && args) {
    for (size_t i = 0; i < generics->size() && i < args->size(); ++i) {
      const auto& arg = (*args)[i];
      if (arg.ContainsBorrow() || arg.ContainsRefStruct() ||
          StoresBorrow(arg)) {
        note += "; generic type argument '" + (*generics)[i].m_Name + "' is " +
                DisplayDiagnosticType(program, arg);
        break;
      }
    }
  }
  note += ')';
  return note;
}

}  // namespace Agni
