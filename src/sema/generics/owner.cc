#include "sema/generics/owner.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/parameters.h"
#include "sema/imported_symbols.h"
#include "source/SourceFile.hpp"

namespace Agni {

// R5c.1 (D-R5c.10): the built-in owners of sealed std methods. `View` owners
// (`Slice`, `SliceMut`) take one element param `T`; scalar owners (ints,
// floats, `StringView`) none. RF1.l (F-022): `Optional` owner `Option` = `T?`
// (`fn Option.ok_or`), element param `T` too. L7.5 (D4.4): `Result` owner
// `Result` = `T fails E` (`fn Result.map_err`, ...), params `T, E`.
SealedOwner ClassifySealedOwner(const Program& program, const Unit& unit,
                                const std::string& owner) {
  if (owner == "Slice" || owner == "SliceMut") {
    return SealedOwner::kView;
  }
  if (owner == "Option") {
    return SealedOwner::kOptional;
  }
  if (owner == "Result") {
    return SealedOwner::kResult;
  }
  const auto builtin = unit.builtin_types.find(owner);
  if (builtin != unit.builtin_types.end() &&
      builtin->second == LangItem::StringView &&
      program.lang_struct(builtin->second)) {
    return SealedOwner::kScalar;
  }
  const Type named{owner};
  return named.numeric() || named.name == "bool" || named.character()
             ? SealedOwner::kScalar
             : SealedOwner::kNone;
}

namespace {
const std::vector<GenericParam>& SealedViewParams() {
  static const std::vector<GenericParam> kParams = [] {
    GenericParam t;
    t.name = "T";
    return std::vector<GenericParam>{t};
  }();
  return kParams;
}
const std::vector<GenericParam>& SealedResultParams() {
  static const std::vector<GenericParam> kParams = [] {
    GenericParam t;
    t.name = "T";
    GenericParam e;
    e.name = "E";
    return std::vector<GenericParam>{t, e};
  }();
  return kParams;
}
bool MentionsSelf(const Type& t, const std::string& name) {
  if (t.form == Type::Named && !t.args && t.name.str() == "Self." + name) {
    return true;
  }
  if ((t.element && MentionsSelf(*t.element, name)) ||
      (t.error && MentionsSelf(*t.error, name))) {
    return true;
  }
  return t.args && std::ranges::any_of(*t.args, [&](const auto& a) {
           return MentionsSelf(a.type, name);
         });
}

// Each rewrite is local to a single declaration. Associated types borrow
// their method's resolved definitions only for this traversal.
class SelfRewriter {
 public:
  SelfRewriter(const std::string& owner, const Type& with,
               const std::map<std::string, Type>& associated)
      : owner_(owner), with_(with), associated_(associated) {}

  void Rewrite(Function& function) const {
    for (auto& parameter : function.parameters) {
      Rewrite(parameter.type);
    }
    Rewrite(function.result);
    if (function.body) {
      Rewrite(*function.body);
    }
  }

 private:
  const std::string& owner_;
  const Type& with_;
  const std::map<std::string, Type>& associated_;
  void Rewrite(Type& t) const {
    if (t.form == Type::Named && t.name.starts_with("Self.") && !t.args) {
      if (auto found = associated_.find(t.name.str().substr(5));
          found != associated_.end()) {
        t = found->second;
        return;
      }
    }
    if (t.form == Type::Named && (t.name == "Self" || t.self_spelled) &&
        !t.args) {
      t = with_;
      return;
    }
    if (t.element) {
      Type element = *t.element;
      Rewrite(element);
      t.element = std::make_shared<const Type>(std::move(element));
    }
    if (t.error) {
      Type error = *t.error;
      Rewrite(error);
      t.error = std::make_shared<const Type>(std::move(error));
    }
    if (t.args) {
      auto args = *t.args;
      for (auto& a : args) {
        Rewrite(a.type);
      }
      t.args =
          std::make_shared<const std::vector<TypeArgument>>(std::move(args));
    }
  }

  // c5 slice 6 (D482): `Self` in a generic-struct / enum method's body is the
  // parametric instance `Pair<A, B>`: written types, literals (`Self { .. }`),
  // static calls and variant paths (`Self.make(..)`, `Self.some { .. }`) are
  // rewritten to the owner with its params.
  void Rewrite(Stmt& s) const {
    Rewrite(s.type);
    if (s.annotation) {
      Rewrite(*s.annotation);
    }
    for (E* e : {&s.expr, &s.condition, &s.place}) {
      if (*e) {
        Rewrite(**e);
      }
    }
    for (auto& child : s.statements) {
      Rewrite(*child);
    }
    for (S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
      if (*child) {
        Rewrite(**child);
      }
    }
  }
  void Rewrite(Expr& e) const {
    if (e.cast_type.present()) {
      Type ct = e.cast_type.get();
      Rewrite(ct);
      e.cast_type = std::move(ct);
    }
    if (e.type_args) {
      auto args = *e.type_args;
      for (auto& a : args) {
        Rewrite(a.type);
      }
      e.type_args = std::make_shared<const TypeArguments>(std::move(args));
    }
    // c5 slice 7: in an impl method the parser already wrote the target for
    // `Self`
    // (`self_spelled`), so `Holder { .. }` / `Holder.make()` there means the
    // instance too.
    const std::string_view head =
        e.self_spelled ? std::string_view(owner_) : "Self";
    const bool bare = e.text == head && e.kind == Expr::Initializer;
    const bool path = e.text.size() > head.size() && e.text.starts_with(head) &&
                      e.text[head.size()] == '.' &&
                      (e.kind == Expr::Call || e.kind == Expr::Name ||
                       e.kind == Expr::Initializer || e.kind == Expr::Variant);
    // A non-generic owner (`fn Sq.m`, IS1 A2) rewrites with no args; only a
    // composed stand-in (`T?` for Option, `&T[]` for a view) keeps the written
    // `Self`.
    if ((bare || path) && !e.type_args &&
        (with_.args || with_.form == Type::Named)) {
      e.text = owner_ + e.text.substr(head.size());
      e.type_args = with_.args;
      e.type_args_on_type = path;
    }
    if (e.count) {
      // Declare time: the parser's tree is not shared yet (instance clones come
      // later).
      Rewrite(const_cast<Expr&>(*e.count));
    }
    for (auto& a : e.args) {
      Rewrite(*a);
    }
    for (auto& arm : e.arms) {
      for (auto& t : arm->types) {
        Rewrite(t);
      }
      for (auto& v : arm->values) {
        if (v.low) {
          Rewrite(*v.low);
        }
        if (v.high) {
          Rewrite(*v.high);
        }
      }
      if (arm->guard) {
        Rewrite(*arm->guard);
      }
      if (arm->expr) {
        Rewrite(*arm->expr);
      }
      if (arm->body) {
        Rewrite(*arm->body);
      }
    }
  }
};
}  // namespace

// R4c c5 slice 3 (D476): `fn Pair.m(..)` on a generic struct takes the
// template's params (bounds included) as its leading generics; `Self` in its
// signature is `Pair<A, B>`. An impl method's `Self` reaches here as the
// parser's substitution (the written target, D479, marked `self_spelled`); a
// bare written `Holder` stays bare (E0102 needs type args).
void AdoptOwnerGenerics(const Program& program, Unit& unit, Function& f,
                        Source* source) {
  Module& module = unit.module;
  const auto dot =
      f.conformance_statement ? f.name.rfind('.') : f.name.find('.');
  // c5 slice 5: `drop fn Holder(self: &mut Self)` on a generic struct takes its
  // params too.
  if (dot == std::string::npos && f.destructor_target.empty()) {
    return;
  }
  const auto owner =
      f.destructor_target.empty() ? f.name.substr(0, dot) : f.destructor_target;
  const std::vector<GenericParam>* owner_params = nullptr;
  bool local_owner = false;
  bool owner_ref_struct = false;
  for (const auto& s : module.structures) {
    local_owner = local_owner || s.name == owner;
    if (s.name == owner && !s.generics.empty()) {
      owner_params = &s.generics;
      owner_ref_struct = s.ref_struct;
    }
  }
  for (const auto& e : module.enumerations) {
    local_owner = local_owner || e.name == owner;
    if (e.name == owner && !e.generics.empty()) {
      owner_params = &e.generics;  // c5 slice 4: methods on `enum Opt<T>`
    }
  }
  // R5c.1 (D-R5c.10): `fn Slice.m` takes the view's element param `T`; `Self`
  // in `fn u32.m` is u32. Only shipped std may define them (E0415 in the
  // signature pass).
  const SealedOwner sealed = local_owner || !f.destructor_target.empty() ||
                                     f.conformance_statement ||
                                     f.conformance_qualifier
                                 ? SealedOwner::kNone
                                 : ClassifySealedOwner(program, unit, owner);
  if (sealed == SealedOwner::kView || sealed == SealedOwner::kOptional) {
    owner_params = &SealedViewParams();
  } else if (sealed == SealedOwner::kResult) {
    owner_params = &SealedResultParams();
  }
  local_owner = local_owner || sealed == SealedOwner::kScalar;
  // IS1 A2: `Self.Name` in any `fn T.m` is T's module-scope `type T.Name = X;`
  // (short form, one definition of Name for T; an ambiguous or unknown one
  // stays `Self.Name` and fails to resolve).
  std::map<std::string, Type> associated;
  std::set<std::string> ambiguous;
  // IS1 A6 slice 3 (D722): a qualified member `fn T.I<A>.m` reads `Self.Name`
  // from `type T.I<A>.Name` first; a Name only qualified defs give, for two or
  // more interfaces, is ambiguous in any other method -> E0416.
  std::map<std::string, Type> own;
  std::map<std::string, std::set<std::string>> qualified_defs;
  const auto qualifier = f.conformance_qualifier
                             ? qualifier_text(*f.conformance_qualifier)
                             : std::string();
  for (const auto& d : module.associated_definitions) {
    if (d.owner.name != owner) {
      continue;
    }
    if (d.interface) {
      if (f.conformance_qualifier &&
          qualifier_text(*d.interface) == qualifier) {
        own.emplace(d.name, d.type);
      } else {
        qualified_defs[d.name].insert(qualifier_text(*d.interface));
      }
    } else if (!associated.emplace(d.name, d.type).second) {
      ambiguous.insert(d.name);
    }
  }
  for (const auto& name : ambiguous) {
    associated.erase(name);
  }
  for (auto& [name, type] : own) {
    associated[name] = type;
  }
  for (const auto& [name, interfaces] : qualified_defs) {
    if (source && interfaces.size() > 1 && !associated.contains(name) &&
        (std::ranges::any_of(
             f.parameters,
             [&](const auto& p) { return MentionsSelf(p.type, name); }) ||
         MentionsSelf(f.result, name))) {
      std::string options;
      for (const auto& i : interfaces) {
        options += (options.empty() ? "" : ", ") + i;
      }
      std::string message = "'Self.";
      message += name;
      message += "' is ambiguous for ";
      message += owner;
      message += " (defined for ";
      message += options;
      if (f.conformance_qualifier) {
        // is1-a6c review nit: a qualified member is already the suggested form;
        // what it lacks is its own `type T.I<A>.Name`.
        message += "); define 'type ";
        message += owner;
        message += '.';
        message += qualifier;
        message += '.';
        message += name;
        message += " = ..;' or write the type";
      } else {
        message +=
            "); write the type, or define the method as a qualified member "
            "'fn ";
        message += owner;
        message += ".I<A>.";
        message += f.name.substr(f.name.rfind('.') + 1);
        message += '\'';
      }
      RecordThreadStop(*source, "E0416", std::move(message), f.span);
      return;
    }
  }
  std::vector<GenericParam> stmt_owner_params;
  std::optional<Type> stmt_owner_target;
  if (!owner_params && f.conformance_statement &&
      *f.conformance_statement < module.statement_records.size()) {
    const auto& rec = module.statement_records[*f.conformance_statement];
    if (!rec.statement_generics.empty()) {
      for (const auto& p : rec.statement_generics) {
        GenericParam stripped;
        stripped.name = p.name;
        stripped.span = p.span;
        stripped.const_type = p.const_type;
        stripped.linear = p.linear;
        stripped.ref = p.ref;
        stmt_owner_params.push_back(std::move(stripped));
      }
      owner_params = &stmt_owner_params;
      stmt_owner_target = rec.target;
    }
  }
  // D1071: a bare re-spell (no bounds, no const type) reports through
  // reject_explicit_owner_args; a const-annotated re-spell without bounds (`fn
  // InlineList<T, const N: usize>.m`) narrows `linear` if the owner has a
  // `linear` parameter, else fails E0419 below.
  const bool any_bounds = std::ranges::any_of(
      f.owner_bounds, [](const auto& p) { return !p.bounds.empty(); });
  const bool any_const = std::ranges::any_of(
      f.owner_bounds, [](const auto& p) { return p.const_type.has_value(); });
  const bool any_linear =
      owner_params && std::ranges::any_of(*owner_params, [](const auto& p) {
        return p.linear;
      });
  const bool respell = !f.owner_bounds.empty() && !any_bounds && !any_const;
  if (!f.owner_bounds.empty() && !any_bounds && any_const && !any_linear &&
      source) {
    RecordThreadStop(*source, "E0419",
                     "parameters come from `" + owner + "`; write `fn " +
                         owner + "." + f.name.substr(f.name.find('.') + 1) +
                         "`",
                     f.owner_bounds_span);
    return;
  }
  if (!owner_params && !f.owner_bounds.empty() && source && !respell) {
    std::string message = "`";
    message += owner;
    message +=
        "` takes no parameters here; a bounded member needs a generic owner";
    RecordThreadStop(*source, "E0419", std::move(message), f.owner_bounds_span);
    return;
  }
  if (!owner_params) {
    // IS1 A2: `Self` in a non-generic `fn T.m` names T. A statement's method
    // names a foreign or primitive owner: `Self` is the statement's written
    // target.
    if ((f.conformance_statement || local_owner) &&
        f.destructor_target.empty()) {
      const Type with =
          f.conformance_statement
              ? module.statement_records[*f.conformance_statement].target
              : Type{owner};
      SelfRewriter(owner, with, associated).Rewrite(f);
    }
    return;
  }
  if (f.owner_generics) {
    f.generics.erase(
        f.generics.begin(),
        f.generics.begin() + static_cast<ptrdiff_t>(f.owner_generics));
  }
  std::vector<GenericParam> generics;
  auto self = std::make_shared<std::vector<TypeArgument>>();
  for (const auto& p : *owner_params) {
    GenericParam copy;
    copy.name = p.name;
    copy.span = p.span;
    copy.bounds = p.bounds;
    copy.bound_args = p.bound_args;
    if (owner_ref_struct) {
      copy.fn_bound = p.fn_bound;
    }
    copy.const_type = p.const_type;
    copy.linear =
        p.linear;      // D824: `struct S<linear T>` methods admit linear T too
    copy.ref = p.ref;  // DF.3a: and `struct S<ref T>` methods borrowed T
    generics.push_back(std::move(copy));
    self->push_back(TypeArgument{Type{p.name}, nullptr, p.span});
  }
  if (!f.owner_bounds.empty()) {
    MergeOwnerBounds(f, owner, generics, respell ? nullptr : source);
    if (HasThreadBail()) {
      return;
    }
  }
  f.owner_generics = generics.size();
  for (auto& p : f.generics) {
    generics.push_back(std::move(p));
  }
  f.generics = std::move(generics);
  Type with{owner};
  if (sealed == SealedOwner::kView) {
    // The parser's spelling of `Slice<T>` / `SliceMut<T>`: a reference to
    // `T[]`.
    with = Type::compose(
        owner == "Slice" ? Type::SharedReference : Type::MutableReference,
        Type::array(Type{"T"}, Type::unsized));
  } else if (sealed == SealedOwner::kOptional) {
    with =
        Type::compose(Type::Optional, Type{"T"});  // `fn Option.m`: Self = `T?`
  } else if (sealed == SealedOwner::kResult) {
    with = Type::result(Type{"T"},
                        Type{"E"});  // `fn Result.m`: Self = `T fails E`
  } else if (stmt_owner_target && stmt_owner_target->name == "Option" &&
             stmt_owner_params.size() == 1 && !HasScopeItem(unit, "Option")) {
    with = Type::compose(Type::Optional, Type{stmt_owner_params[0].name});
  } else if (stmt_owner_target && stmt_owner_target->name == "Result" &&
             stmt_owner_params.size() == 2 && !HasScopeItem(unit, "Result")) {
    with = Type::result(Type{stmt_owner_params[0].name},
                        Type{stmt_owner_params[1].name});
  } else if (stmt_owner_target) {
    with = *stmt_owner_target;
    with.args = std::move(self);
  } else {
    with.args = std::move(self);
  }
  SelfRewriter(owner, with, associated).Rewrite(f);
}

}  // namespace Agni
