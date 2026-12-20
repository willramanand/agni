#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/WideConstant.hpp"
#include "partition/Instantiator.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni {

std::shared_ptr<MatchPattern> Instantiator::ClonePattern(
    const std::shared_ptr<MatchPattern>& pat,
    const std::function<Type(const Type&)>& sub,
    const std::function<E(const Expr&)>& clone_expr) {
  if (!pat) {
    return nullptr;
  }
  auto copy = std::make_shared<MatchPattern>();
  copy->m_Kind = pat->m_Kind;
  copy->m_Span = pat->m_Span;
  copy->m_Name = pat->m_Name;
  if (pat->m_StructType) {
    copy->m_StructType = sub(*pat->m_StructType);
  }
  copy->m_BoolVal = pat->m_BoolVal;
  copy->m_Arity = pat->m_Arity;
  copy->m_Rest = pat->m_Rest;
  for (const auto& entry : pat->m_Entries) {
    copy->m_Entries.push_back(
        {entry.m_Key, entry.m_Span, ClonePattern(entry.m_Sub, sub, clone_expr)});
  }
  for (const auto& v : pat->m_Values) {
    copy->m_Values.push_back({v.m_Low ? clone_expr(*v.m_Low) : nullptr,
                            v.m_High ? clone_expr(*v.m_High) : nullptr, v.m_Span,
                            v.m_Exclusive});
  }
  return copy;
}

AstPtr<MatchArm> Instantiator::Clone(const MatchArm& arm) {
  auto c = MakeMatchArm();
  c->m_Span = arm.m_Span;
  c->m_Variant = arm.m_Variant;
  c->m_Fields = arm.m_Fields;
  c->m_Bindings = arm.m_Bindings;
  c->m_FieldIndices = arm.m_FieldIndices;
  c->m_FieldPaths = arm.m_FieldPaths;
  for (int sym : arm.m_Symbols) {
    c->m_Symbols.push_back(DeclareRemappedSymbol(sym));
  }
  for (const auto& t : arm.m_Types) {
    c->m_Types.push_back(Substitute(t));
  }
  c->m_VariantIndex = arm.m_VariantIndex;
  c->m_OrGroup = arm.m_OrGroup;
  c->m_TargetConditions = arm.m_TargetConditions;
  c->m_Wildcard = arm.m_Wildcard;
  c->m_Terminates = arm.m_Terminates;
  c->m_Positional = arm.m_Positional;
  c->m_IsStructPattern = arm.m_IsStructPattern;
  const auto sub_fn = [this](const Type& t) { return Substitute(t); };
  const auto clone_fn = [this](const Expr& ex) { return Clone(ex); };
  c->m_Pattern = ClonePattern(arm.m_Pattern, sub_fn, clone_fn);
  for (const auto& pp : arm.m_PayloadPatterns) {
    c->m_PayloadPatterns.push_back(ClonePattern(pp, sub_fn, clone_fn));
  }
  for (const auto& ft : arm.m_FieldTests) {
    MatchArm::FieldTest copy_ft;
    copy_ft.m_Path = ft.m_Path;
    copy_ft.m_Ranges = ft.m_Ranges;
    copy_ft.m_Type = Substitute(ft.m_Type);
    copy_ft.m_IsBool = ft.m_IsBool;
    copy_ft.m_BoolVal = ft.m_BoolVal;
    copy_ft.m_Span = ft.m_Span;
    copy_ft.m_IsTag = ft.m_IsTag;
    copy_ft.m_Tag = ft.m_Tag;
    c->m_FieldTests.push_back(std::move(copy_ft));
  }
  for (const auto& dp : arm.m_DropPaths) {
    c->m_DropPaths.emplace_back(dp.first, Substitute(dp.second));
  }
  for (const auto& v : arm.m_Values) {
    c->m_Values.push_back({v.m_Low ? Clone(*v.m_Low) : nullptr,
                         v.m_High ? Clone(*v.m_High) : nullptr, v.m_Span,
                         v.m_Exclusive});
  }
  if (arm.m_Guard) {
    c->m_Guard = Clone(*arm.m_Guard);
  }
  if (arm.m_Expr) {
    c->m_Expr = Clone(*arm.m_Expr);
  }
  if (arm.m_Body) {
    c->m_Body = Clone(*arm.m_Body);
  }
  return c;
}

}  // namespace Agni
