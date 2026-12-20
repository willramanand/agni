#include <exception>
#include <iostream>
#include <memory>
#include <string>

#include "base/StringHash.hpp"
#include "checked_module.h"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "sema/generics/instance_borrows.h"
#include "sema/generics/structural_bounds.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestReads() {
  Type nominal{"test.Value"};
  nominal.traits = std::make_shared<TypeTraits>();
  const auto array = Type::array(nominal, 2);
  const auto result = Type::result(Type{"i32"}, nominal);
  const auto reference = Type::compose(Type::SharedReference, nominal);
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
  declared.name = "T";
  declared.ref = true;
  Require(!SatisfiesOwned(nominal, &declared) &&
              !SatisfiesNoDrop(nominal, &declared),
          "ignored parameter restrictions");
  declared.plain_bound = true;
  Require(
      SatisfiesOwned(nominal, &declared) && SatisfiesNoDrop(nominal, &declared),
      "plain parameter lost implications");
}
void TestDeclaration() {
  Source source;
  GenericParam bound{};
  bound.name = "T";
  Require(
      !TryStructuralBound(source, bound, "Owned", true) && !bound.owned_bound,
      "shadowed lookup changed bound");
  Require(
      TryStructuralBound(source, bound, "NoDrop", false) && bound.no_drop_bound,
      "missing structural bound");
  ClearThreadBail();
  TryStructuralBound(source, bound, "NoDrop", false);
  const bool duplicate = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(duplicate && source.m_Diagnostics.size() == 1 &&
              source.m_Diagnostics.front().m_Code == "E0101",
          "duplicate bound accepted");
  bound.ref = true;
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
  program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
  Structure generic{};
  auto& p = generic.generics.emplace_back();
  p.name = "T";
  p.ref = true;
  generic.written_fields = {Type{"T"}};
  Require(TemplateStoresRefParam(generic), "missed stored reference parameter");
  generic.written_fields.push_back(Type::compose(Type::Pointer, Type{"u8"}));
  Require(!TemplateStoresRefParam(generic),
          "raw pointer did not suppress inference");
  generic.written_fields.pop_back();
  Structure instance{};
  instance.instance_of = &generic;
  instance.type = Type{"test.Wrap<&mut u8>"};
  instance.type.traits = std::make_shared<TypeTraits>();
  auto& field = instance.fields.emplace_back();
  field.name = "value";
  field.type = Type::compose(Type::MutableReference, Type{"u8"});
  instance.instance_args = {field.type};
  program.structures->emplace(instance.type.name, &instance);
  ComputeInstanceBorrows(instance);
  Require(instance.ref_struct && instance.type.traits->borrows &&
              instance.type.traits->mutable_borrows,
          "reference field did not propagate");
  Require(FieldLiterallyBorrows(program, instance.type) &&
              !FieldLiterallyBorrows(
                  program, Type::compose(Type::Pointer, instance.type)),
          "reference walked through raw pointer");
  const auto note = BorrowedInstanceNote(program, instance.type);
  Require(note.find("borrows via field 'value'") != std::string::npos &&
              note.find("generic type argument 'T'") != std::string::npos,
          "missing borrowed instance provenance");
  Enumeration enumeration{};
  enumeration.generics = generic.generics;
  enumeration.written_fields = {{Type{"T"}}};
  Require(TemplateStoresRefParam(enumeration), "missed enum parameter");
  enumeration.type.traits = std::make_shared<TypeTraits>();
  enumeration.variants.emplace_back().fields.push_back(field);
  ComputeInstanceBorrows(enumeration);
  Require(enumeration.ref_enum && enumeration.type.traits->mutable_borrows,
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
