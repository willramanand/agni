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

namespace Agni {
namespace {
using testing::Require;
void TestReads() {
  Type nominal{"test.Value"};
  nominal.m_Traits = std::make_shared<TypeTraits>();
  const auto array = Type::Array(nominal, 2);
  const auto result = Type::Result(Type{"i32"}, nominal);
  const auto reference = Type::Compose(Type::Form::SharedReference, nominal);
  Require(ReadsNominalCopy(array) && ReadsNominalPlain(array) &&
              ReadsNominalMarker(array) && ReadsNominalReloadSafe(array),
          "array missed nominal traits");
  Require(ReadsNominalCopy(result) && !ReadsNominalPlain(result) &&
              ReadsNominalMarker(result) && ReadsNominalReloadSafe(result),
          "result read wrong obligation");
  Require(!ReadsNominalCopy(reference) && !ReadsNominalPlain(reference) &&
              ReadsNominalMarker(reference) &&
              !ReadsNominalReloadSafe(reference),
          "reference read wrong obligation");
  Require(SatisfiesOwned(array, nullptr) && !SatisfiesOwned(reference, nullptr),
          "lost reference ownership boundary");
  GenericParam declared{};
  declared.m_Name = "T";
  declared.m_Ref = true;
  Require(!SatisfiesOwned(nominal, &declared) &&
              !SatisfiesNoDrop(nominal, &declared),
          "ignored parameter restrictions");
  declared.m_PlainBound = true;
  Require(
      SatisfiesOwned(nominal, &declared) && SatisfiesNoDrop(nominal, &declared),
      "plain parameter lost implications");
}
void TestDeclaration() {
  Source source;
  GenericParam bound{};
  bound.m_Name = "T";
  Require(
      !TryStructuralBound(source, bound, "Owned", true) && !bound.m_OwnedBound,
      "shadowed lookup changed bound");
  Require(
      TryStructuralBound(source, bound, "NoDrop", false) && bound.m_NoDropBound,
      "missing structural bound");
  ClearThreadBail();
  TryStructuralBound(source, bound, "NoDrop", false);
  const bool duplicate = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(duplicate && source.m_Diagnostics.size() == 1 &&
              source.m_Diagnostics.front().m_Code == "E0101",
          "duplicate bound accepted");
  bound.m_Ref = true;
  ClearThreadBail();
  TryStructuralBound(source, bound, "Owned", false);
  const bool invalid = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(invalid && source.m_Diagnostics.size() == 2 &&
              source.m_Diagnostics.back().m_Code == "E0102",
          "reference parameter accepted Owned");
}
void TestBorrowedInstance() {
  Program program;
  program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
  Structure generic{};
  auto& p = generic.m_Generics.emplace_back();
  p.m_Name = "T";
  p.m_Ref = true;
  generic.m_WrittenFields = {Type{"T"}};
  Require(TemplateStoresRefParam(generic), "missed stored reference parameter");
  generic.m_WrittenFields.push_back(Type::Compose(Type::Form::Pointer, Type{"u8"}));
  Require(!TemplateStoresRefParam(generic),
          "raw pointer did not suppress inference");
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
  Require(instance.m_RefStruct && instance.m_Type.m_Traits->m_Borrows &&
              instance.m_Type.m_Traits->m_MutableBorrows,
          "reference field did not propagate");
  Require(FieldLiterallyBorrows(program, instance.m_Type) &&
              !FieldLiterallyBorrows(
                  program, Type::Compose(Type::Form::Pointer, instance.m_Type)),
          "reference walked through raw pointer");
  const auto note = BorrowedInstanceNote(program, instance.m_Type);
  Require(note.find("borrows via field 'value'") != std::string::npos &&
              note.find("generic type argument 'T'") != std::string::npos,
          "missing borrowed instance provenance");
  Enumeration enumeration{};
  enumeration.m_Generics = generic.m_Generics;
  enumeration.m_WrittenFields = {{Type{"T"}}};
  Require(TemplateStoresRefParam(enumeration), "missed enum parameter");
  enumeration.m_Type.m_Traits = std::make_shared<TypeTraits>();
  enumeration.m_Variants.emplace_back().m_Fields.push_back(field);
  ComputeInstanceBorrows(enumeration);
  Require(enumeration.m_RefEnum && enumeration.m_Type.m_Traits->m_MutableBorrows,
          "lost enum borrow");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestReads();
    Agni::TestDeclaration();
    Agni::TestBorrowedInstance();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
