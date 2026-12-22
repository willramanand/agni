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

namespace Agni
{

namespace
{
auto FieldHoldsBorrow(const Field& field) -> bool
{
    return field.m_Type.ContainsBorrow() || field.m_Type.ContainsRefStruct() || StoresBorrow(field.m_Type);
}

} // namespace

void ComputeInstanceBorrows(Structure& instance)
{
    if (instance.m_RefStruct)
    {
        if (instance.m_Type.m_Traits->m_Parametric)
        {
            return;
        }
        bool mutBorrows = instance.m_Type.m_Traits->m_MutableBorrows;
        for (const auto& field : instance.m_Fields)
        {
            if (FieldHoldsBorrow(field))
            {
                mutBorrows = mutBorrows || field.m_Type.ContainsMutableBorrow();
            }
        }
        instance.m_Type.m_Traits->m_MutableBorrows = mutBorrows;
        return;
    }
    bool borrows = false;
    bool mutBorrows = instance.m_Type.m_Traits->m_MutableBorrows;
    for (const auto& field : instance.m_Fields)
    {
        if (FieldHoldsBorrow(field))
        {
            borrows = true;
            mutBorrows = mutBorrows || field.m_Type.ContainsMutableBorrow();
        }
    }
    if (borrows)
    {
        instance.m_RefStruct = true;
        instance.m_Type.m_Traits->m_Borrows = true;
        instance.m_Type.m_Traits->m_MutableBorrows = mutBorrows;
    }
}

void ComputeInstanceBorrows(Enumeration& instance)
{
    if (instance.m_RefEnum)
    {
        if (instance.m_Type.m_Traits->m_Parametric)
        {
            return;
        }
        bool mutBorrows = instance.m_Type.m_Traits->m_MutableBorrows;
        for (const auto& variant : instance.m_Variants)
        {
            for (const auto& field : variant.m_Fields)
            {
                if (FieldHoldsBorrow(field))
                {
                    mutBorrows = mutBorrows || field.m_Type.ContainsMutableBorrow();
                }
            }
        }
        instance.m_Type.m_Traits->m_MutableBorrows = mutBorrows;
        return;
    }
    bool borrows = false;
    bool mutBorrows = instance.m_Type.m_Traits->m_MutableBorrows;
    for (const auto& variant : instance.m_Variants)
    {
        for (const auto& field : variant.m_Fields)
        {
            if (FieldHoldsBorrow(field))
            {
                borrows = true;
                mutBorrows = mutBorrows || field.m_Type.ContainsMutableBorrow();
            }
        }
    }
    if (borrows)
    {
        instance.m_RefEnum = true;
        instance.m_Type.m_Traits->m_Borrows = true;
        instance.m_Type.m_Traits->m_MutableBorrows = mutBorrows;
    }
}

namespace
{
auto TypeStoresRefParam(const std::vector<GenericParam>& generics, const Type& t) -> bool
{
    if (t.Pointer() || t.FnPointer())
    {
        return false;
    }
    if ((t.m_Form == Type::Form::Parameter || t.m_Form == Type::Form::Named) &&
        std::ranges::any_of(generics,
                            [&](const GenericParam& gp)
                            {
                                return gp.m_Ref && gp.m_Name == t.m_Name.Str();
                            }))
    {
        return true;
    }
    if (t.m_Element && TypeStoresRefParam(generics, *t.m_Element))
    {
        return true;
    }
    if (t.m_Error && TypeStoresRefParam(generics, *t.m_Error))
    {
        return true;
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            if (TypeStoresRefParam(generics, p))
            {
                return true;
            }
        }
    }
    if (t.m_Args)
    {
        for (const auto& a : *t.m_Args)
        {
            if (TypeStoresRefParam(generics, a.m_Type))
            {
                return true;
            }
        }
    }
    return false;
}

auto TypeHasRawPointer(const Type& t) -> bool
{
    if (t.FnPointer())
    {
        return false;
    }
    if (t.Pointer())
    {
        return true;
    }
    if (t.m_Element && TypeHasRawPointer(*t.m_Element))
    {
        return true;
    }
    if (t.m_Error && TypeHasRawPointer(*t.m_Error))
    {
        return true;
    }
    if (t.m_Params && std::ranges::any_of(*t.m_Params, TypeHasRawPointer))
    {
        return true;
    }
    if (t.m_Args)
    {
        for (const auto& a : *t.m_Args)
        {
            if (TypeHasRawPointer(a.m_Type))
            {
                return true;
            }
        }
    }
    return false;
}

} // namespace

auto TemplateStoresRefParam(const Structure& s) -> bool
{
    if (!s.m_WrittenFields.empty())
    {
        return std::ranges::any_of(s.m_WrittenFields,
                                   [&](const Type& wt)
                                   {
                                       return TypeStoresRefParam(s.m_Generics, wt);
                                   }) &&
               !std::ranges::any_of(s.m_WrittenFields, TypeHasRawPointer);
    }
    return std::ranges::any_of(s.m_Fields,
                               [&](const Field& f)
                               {
                                   return TypeStoresRefParam(s.m_Generics, f.m_Type);
                               }) &&
           !std::ranges::any_of(s.m_Fields,
                                [&](const Field& f)
                                {
                                    return TypeHasRawPointer(f.m_Type);
                                });
}

auto TemplateStoresRefParam(const Enumeration& e) -> bool
{
    if (!e.m_WrittenFields.empty())
    {
        const bool k_HasRef =
            std::ranges::any_of(e.m_WrittenFields,
                                [&](const std::vector<Type>& variant)
                                {
                                    return std::ranges::any_of(variant,
                                                               [&](const Type& wt)
                                                               {
                                                                   return TypeStoresRefParam(e.m_Generics, wt);
                                                               });
                                });
        const bool k_HasPtr = std::ranges::any_of(e.m_WrittenFields,
                                                  [](const std::vector<Type>& variant)
                                                  {
                                                      return std::ranges::any_of(variant, TypeHasRawPointer);
                                                  });
        return k_HasRef && !k_HasPtr;
    }
    const bool k_HasRef =
        std::ranges::any_of(e.m_Variants,
                            [&](const Variant& v)
                            {
                                return std::ranges::any_of(v.m_Fields,
                                                           [&](const Field& f)
                                                           {
                                                               return TypeStoresRefParam(e.m_Generics, f.m_Type);
                                                           });
                            });
    const bool k_HasPtr = std::ranges::any_of(e.m_Variants,
                                              [](const Variant& v)
                                              {
                                                  return std::ranges::any_of(v.m_Fields,
                                                                             [](const Field& f)
                                                                             {
                                                                                 return TypeHasRawPointer(f.m_Type);
                                                                             });
                                              });
    return k_HasRef && !k_HasPtr;
}

namespace
{
auto FieldLiterallyBorrowsRec(const Program& program, const Type& type, std::unordered_set<std::string_view>& seen)
    -> bool
{
    if (type.Pointer() || type.FnPointer() || type.m_Form == Type::Form::Parameter)
    {
        return false;
    }
    if (type.Reference())
    {
        return true;
    }
    if (type.m_Element)
    {
        if (FieldLiterallyBorrowsRec(program, *type.m_Element, seen))
        {
            return true;
        }
        return type.m_Error && FieldLiterallyBorrowsRec(program, *type.m_Error, seen);
    }
    if (type.m_Form != Type::Form::Named || !seen.insert(type.m_Name.Str()).second)
    {
        return false;
    }
    if (program.m_Structures)
    {
        if (const auto k_SIt = program.m_Structures->find(type.m_Name); k_SIt != program.m_Structures->end())
        {
            const Structure* s = k_SIt->second;
            if (!s->m_Tuple && !s->m_InstanceOf)
            {
                return s->m_RefStruct;
            }
            if (s->m_InstanceOf && s->m_InstanceOf->m_RefStruct && !TemplateStoresRefParam(*s->m_InstanceOf))
            {
                return true;
            }
            return std::ranges::any_of(s->m_Fields,
                                       [&](const Field& f)
                                       {
                                           return FieldLiterallyBorrowsRec(program, f.m_Type, seen);
                                       });
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto k_EIt = program.m_Enumerations->find(type.m_Name); k_EIt != program.m_Enumerations->end())
        {
            const Enumeration* e = k_EIt->second;
            if (!e->m_InstanceOf)
            {
                return e->m_RefEnum;
            }
            if (e->m_InstanceOf->m_RefEnum && !TemplateStoresRefParam(*e->m_InstanceOf))
            {
                return true;
            }
            return std::ranges::any_of(e->m_Variants,
                                       [&](const Variant& v)
                                       {
                                           return std::ranges::any_of(v.m_Fields,
                                                                      [&](const Field& f)
                                                                      {
                                                                          return FieldLiterallyBorrowsRec(
                                                                              program, f.m_Type, seen);
                                                                      });
                                       });
        }
    }
    return false;
}

} // namespace

auto FieldLiterallyBorrows(const Program& program, const Type& type) -> bool
{
    std::unordered_set<std::string_view> seen;
    return FieldLiterallyBorrowsRec(program, type, seen);
}

namespace
{
auto UnwrapBorrowedInstance(const Program& program, const Type& type) -> const Type*
{
    const Type* cur = &type;
    while (cur)
    {
        if (cur->m_Form == Type::Form::Named)
        {
            if (program.m_Structures)
            {
                if (const auto k_It = program.m_Structures->find(cur->m_Name); k_It != program.m_Structures->end())
                {
                    const Structure* s = k_It->second;
                    if (s->m_Tuple)
                    {
                        for (const auto& f : s->m_Fields)
                        {
                            if (f.m_Type.ContainsRefStruct() || f.m_Type.ContainsBorrow())
                            {
                                if (const Type* nested = UnwrapBorrowedInstance(program, f.m_Type))
                                {
                                    return nested;
                                }
                            }
                        }
                        return nullptr;
                    }
                    return (s->m_InstanceOf && s->m_RefStruct) ? cur : nullptr;
                }
            }
            if (program.m_Enumerations)
            {
                if (const auto k_It = program.m_Enumerations->find(cur->m_Name); k_It != program.m_Enumerations->end())
                {
                    const Enumeration* e = k_It->second;
                    return (e->m_InstanceOf && e->m_RefEnum) ? cur : nullptr;
                }
            }
            return nullptr;
        }
        if (cur->Pointer() || cur->FnPointer() || !cur->m_Element)
        {
            return nullptr;
        }
        cur = cur->m_Error && (cur->m_Error->ContainsRefStruct() || cur->m_Error->ContainsBorrow())
                  ? cur->m_Error.get()
                  : cur->m_Element.get();
    }
    return nullptr;
}

} // namespace

auto BorrowedInstanceNote(const Program& program, const Type& type) -> std::string
{
    const Type* leaf = UnwrapBorrowedInstance(program, type);
    if (!leaf)
    {
        return {};
    }
    std::string fieldName;
    const Type* fieldType = nullptr;
    const std::vector<GenericParam>* generics = nullptr;
    const std::vector<Type>* args = nullptr;
    if (program.m_Structures)
    {
        if (const auto k_It = program.m_Structures->find(leaf->m_Name); k_It != program.m_Structures->end())
        {
            const Structure* s = k_It->second;
            for (const auto& f : s->m_Fields)
            {
                if (FieldHoldsBorrow(f))
                {
                    fieldName = f.m_Name;
                    fieldType = &f.m_Type;
                    break;
                }
            }
            generics = &s->m_InstanceOf->m_Generics;
            args = &s->m_InstanceArgs;
        }
    }
    if (!fieldType && program.m_Enumerations)
    {
        if (const auto k_It = program.m_Enumerations->find(leaf->m_Name); k_It != program.m_Enumerations->end())
        {
            const Enumeration* e = k_It->second;
            for (const auto& v : e->m_Variants)
            {
                for (const auto& f : v.m_Fields)
                {
                    if (FieldHoldsBorrow(f))
                    {
                        fieldName = v.m_Name + "." + f.m_Name;
                        fieldType = &f.m_Type;
                        break;
                    }
                }
                if (fieldType)
                {
                    break;
                }
            }
            generics = &e->m_InstanceOf->m_Generics;
            args = &e->m_InstanceArgs;
        }
    }
    if (!fieldType)
    {
        return {};
    }
    std::string note = " (" + DisplayDiagnosticType(program, *leaf) + " borrows via field '" + fieldName +
                       "' of type " + DisplayDiagnosticType(program, *fieldType);
    if (generics && args)
    {
        for (size_t i = 0; i < generics->size() && i < args->size(); ++i)
        {
            const auto& arg = (*args)[i];
            if (arg.ContainsBorrow() || arg.ContainsRefStruct() || StoresBorrow(arg))
            {
                note +=
                    "; generic type argument '" + (*generics)[i].m_Name + "' is " + DisplayDiagnosticType(program, arg);
                break;
            }
        }
    }
    note += ')';
    return note;
}

} // namespace Agni
