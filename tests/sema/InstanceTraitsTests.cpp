#include <exception>
#include <iostream>
#include <memory>
#include <string>

#include "base/StringHash.hpp"
#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "sema/generics/InstanceBorrows.hpp"
#include "sema/generics/StructuralBounds.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestReads()
{
    Type nominal{"test.Value"};
    nominal.m_Traits = std::make_shared<TypeTraits>();
    const auto k_Array = Type::Array(nominal, 2);
    const auto k_Result = Type::Result(Type{"i32"}, nominal);
    const auto k_Reference = Type::Compose(Type::Form::SharedReference, nominal);
    Require(ReadsNominalCopy(k_Array) && ReadsNominalPlain(k_Array) && ReadsNominalMarker(k_Array) &&
                ReadsNominalReloadSafe(k_Array),
            "array missed nominal traits");
    Require(ReadsNominalCopy(k_Result) && !ReadsNominalPlain(k_Result) && ReadsNominalMarker(k_Result) &&
                ReadsNominalReloadSafe(k_Result),
            "result read wrong obligation");
    Require(!ReadsNominalCopy(k_Reference) && !ReadsNominalPlain(k_Reference) && ReadsNominalMarker(k_Reference) &&
                !ReadsNominalReloadSafe(k_Reference),
            "reference read wrong obligation");
    Require(SatisfiesOwned(k_Array, nullptr) && !SatisfiesOwned(k_Reference, nullptr),
            "lost reference ownership boundary");
    GenericParam declared{};
    declared.m_Name = "T";
    declared.m_Ref = true;
    Require(!SatisfiesOwned(nominal, &declared) && !SatisfiesNoDrop(nominal, &declared),
            "ignored parameter restrictions");
    declared.m_PlainBound = true;
    Require(SatisfiesOwned(nominal, &declared) && SatisfiesNoDrop(nominal, &declared),
            "plain parameter lost implications");
}
void TestDeclaration()
{
    Source source;
    GenericParam bound{};
    bound.m_Name = "T";
    Require(!TryStructuralBound(source, bound, "Owned", true) && !bound.m_OwnedBound, "shadowed lookup changed bound");
    Require(TryStructuralBound(source, bound, "NoDrop", false) && bound.m_NoDropBound, "missing structural bound");
    ClearThreadBail();
    TryStructuralBound(source, bound, "NoDrop", false);
    const bool k_Duplicate = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Duplicate && source.m_Diagnostics.size() == 1 && source.m_Diagnostics.front().m_Code == "E0101",
            "duplicate bound accepted");
    bound.m_Ref = true;
    ClearThreadBail();
    TryStructuralBound(source, bound, "Owned", false);
    const bool k_Invalid = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Invalid && source.m_Diagnostics.size() == 2 && source.m_Diagnostics.back().m_Code == "E0102",
            "reference parameter accepted Owned");
}
void TestBorrowedInstance()
{
    Program program;
    program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
    Structure generic{};
    auto& p = generic.m_Generics.emplace_back();
    p.m_Name = "T";
    p.m_Ref = true;
    generic.m_WrittenFields = {Type{"T"}};
    Require(TemplateStoresRefParam(generic), "missed stored reference parameter");
    generic.m_WrittenFields.push_back(Type::Compose(Type::Form::Pointer, Type{"u8"}));
    Require(!TemplateStoresRefParam(generic), "raw pointer did not suppress inference");
    generic.m_WrittenFields.pop_back();
    Structure instance{};
    instance.m_InstanceOf = &generic;
    instance.m_Type = Type{"test.Wrap<&mut u8>"};
    instance.m_Type.m_Traits = std::make_shared<TypeTraits>();
    auto& field = instance.m_Fields.emplace_back();
    field.m_Name = "value";
    field.m_Type = Type::Compose(Type::Form::MutableReference, Type{"u8"});
    instance.m_InstanceArgs = {field.m_Type};
    program.m_Structures->emplace(instance.m_Type.m_Name, &instance);
    ComputeInstanceBorrows(instance);
    Require(instance.m_RefStruct && instance.m_Type.m_Traits->m_Borrows && instance.m_Type.m_Traits->m_MutableBorrows,
            "reference field did not propagate");
    Require(FieldLiterallyBorrows(program, instance.m_Type) &&
                !FieldLiterallyBorrows(program, Type::Compose(Type::Form::Pointer, instance.m_Type)),
            "reference walked through raw pointer");
    const auto k_Note = BorrowedInstanceNote(program, instance.m_Type);
    Require(k_Note.find("borrows via field 'value'") != std::string::npos &&
                k_Note.find("generic type argument 'T'") != std::string::npos,
            "missing borrowed instance provenance");
    Enumeration enumeration{};
    enumeration.m_Generics = generic.m_Generics;
    enumeration.m_WrittenFields = {{Type{"T"}}};
    Require(TemplateStoresRefParam(enumeration), "missed enum parameter");
    enumeration.m_Type.m_Traits = std::make_shared<TypeTraits>();
    enumeration.m_Variants.emplace_back().m_Fields.push_back(field);
    ComputeInstanceBorrows(enumeration);
    Require(enumeration.m_RefEnum && enumeration.m_Type.m_Traits->m_MutableBorrows, "lost enum borrow");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestReads();
        Agni::TestDeclaration();
        Agni::TestBorrowedInstance();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
