#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ir/data_layout.h"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/WideConstant.hpp"
#include "partition/instantiator.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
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
  copy->kind = pat->kind;
  copy->span = pat->span;
  copy->name = pat->name;
  if (pat->struct_type) {
    copy->struct_type = sub(*pat->struct_type);
  }
  copy->bool_val = pat->bool_val;
  copy->arity = pat->arity;
  copy->rest = pat->rest;
  for (const auto& entry : pat->entries) {
    copy->entries.push_back(
        {entry.key, entry.span, ClonePattern(entry.sub, sub, clone_expr)});
  }
  for (const auto& v : pat->values) {
    copy->values.push_back({v.low ? clone_expr(*v.low) : nullptr,
                            v.high ? clone_expr(*v.high) : nullptr, v.span,
                            v.exclusive});
  }
  return copy;
}

AstPtr<MatchArm> Instantiator::Clone(const MatchArm& arm) {
  auto c = make_match_arm();
  c->span = arm.span;
  c->variant = arm.variant;
  c->fields = arm.fields;
  c->bindings = arm.bindings;
  c->field_indices = arm.field_indices;
  c->field_paths = arm.field_paths;
  for (int sym : arm.symbols) {
    c->symbols.push_back(DeclareRemappedSymbol(sym));
  }
  for (const auto& t : arm.types) {
    c->types.push_back(Substitute(t));
  }
  c->variant_index = arm.variant_index;
  c->or_group = arm.or_group;
  c->target_conditions = arm.target_conditions;
  c->wildcard = arm.wildcard;
  c->terminates = arm.terminates;
  c->positional = arm.positional;
  c->is_struct_pattern = arm.is_struct_pattern;
  const auto sub_fn = [this](const Type& t) { return Substitute(t); };
  const auto clone_fn = [this](const Expr& ex) { return Clone(ex); };
  c->pattern = ClonePattern(arm.pattern, sub_fn, clone_fn);
  for (const auto& pp : arm.payload_patterns) {
    c->payload_patterns.push_back(ClonePattern(pp, sub_fn, clone_fn));
  }
  for (const auto& ft : arm.field_tests) {
    MatchArm::FieldTest copy_ft;
    copy_ft.path = ft.path;
    copy_ft.ranges = ft.ranges;
    copy_ft.type = Substitute(ft.type);
    copy_ft.is_bool = ft.is_bool;
    copy_ft.bool_val = ft.bool_val;
    copy_ft.span = ft.span;
    copy_ft.is_tag = ft.is_tag;
    copy_ft.tag = ft.tag;
    c->field_tests.push_back(std::move(copy_ft));
  }
  for (const auto& dp : arm.drop_paths) {
    c->drop_paths.emplace_back(dp.first, Substitute(dp.second));
  }
  for (const auto& v : arm.values) {
    c->values.push_back({v.low ? Clone(*v.low) : nullptr,
                         v.high ? Clone(*v.high) : nullptr, v.span,
                         v.exclusive});
  }
  if (arm.guard) {
    c->guard = Clone(*arm.guard);
  }
  if (arm.expr) {
    c->expr = Clone(*arm.expr);
  }
  if (arm.body) {
    c->body = Clone(*arm.body);
  }
  return c;
}

}  // namespace Agni
