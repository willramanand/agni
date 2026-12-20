#include "sema/generics/Owner.hpp"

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
#include "sema/generics/Parameters.hpp"
#include "sema/ImportedSymbols.hpp"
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
  const auto builtin = unit.m_BuiltinTypes.find(owner);
  if (builtin != unit.m_BuiltinTypes.end() &&
      builtin->second == LangItem::StringView &&
      program.LangStruct(builtin->second)) {
    return SealedOwner::kScalar;
  }
  const Type named{owner};
  return named.Numeric() || named.m_Name == "bool" || named.Character()
             ? SealedOwner::kScalar
             : SealedOwner::kNone;
}

namespace {
const std::vector<GenericParam>& SealedViewParams() {
  static const std::vector<GenericParam> kParams = [] {
    GenericParam t;
    t.m_Name = "T";
    return std::vector<GenericParam>{t};
  }();
  return kParams;
}
const std::vector<GenericParam>& SealedResultParams() {
  static const std::vector<GenericParam> kParams = [] {
    GenericParam t;
    t.m_Name = "T";
    GenericParam e;
    e.m_Name = "E";
    return std::vector<GenericParam>{t, e};
  }();
  return kParams;
}
bool MentionsSelf(const Type& t, const std::string& name) {
  if (t.m_Form == Type::Form::Named && !t.m_Args && t.m_Name.Str() == "Self." + name) {
    return true;
  }
  if ((t.m_Element && MentionsSelf(*t.m_Element, name)) ||
      (t.m_Error && MentionsSelf(*t.m_Error, name))) {
    return true;
  }
  return t.m_Args && std::ranges::any_of(*t.m_Args, [&](const auto& a) {
           return MentionsSelf(a.m_Type, name);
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
    for (auto& parameter : function.m_Parameters) {
      Rewrite(parameter.m_Type);
    }
    Rewrite(function.m_Result);
    if (function.m_Body) {
      Rewrite(*function.m_Body);
    }
  }

 private:
  const std::string& owner_;
  const Type& with_;
  const std::map<std::string, Type>& associated_;
  void Rewrite(Type& t) const {
    if (t.m_Form == Type::Form::Named && t.m_Name.StartsWith("Self.") && !t.m_Args) {
      if (auto found = associated_.find(t.m_Name.Str().substr(5));
          found != associated_.end()) {
        t = found->second;
        return;
      }
    }
    if (t.m_Form == Type::Form::Named && (t.m_Name == "Self" || t.m_SelfSpelled) &&
        !t.m_Args) {
      t = with_;
      return;
    }
    if (t.m_Element) {
      Type element = *t.m_Element;
      Rewrite(element);
      t.m_Element = std::make_shared<const Type>(std::move(element));
    }
    if (t.m_Error) {
      Type error = *t.m_Error;
      Rewrite(error);
      t.m_Error = std::make_shared<const Type>(std::move(error));
    }
    if (t.m_Args) {
      auto args = *t.m_Args;
      for (auto& a : args) {
        Rewrite(a.m_Type);
      }
      t.m_Args =
          std::make_shared<const std::vector<TypeArgument>>(std::move(args));
    }
  }

  // c5 slice 6 (D482): `Self` in a generic-struct / enum method's body is the
  // parametric instance `Pair<A, B>`: written types, literals (`Self { .. }`),
  // static calls and variant paths (`Self.make(..)`, `Self.some { .. }`) are
  // rewritten to the owner with its params.
  void Rewrite(Stmt& s) const {
    Rewrite(s.m_Type);
    if (s.m_Annotation) {
      Rewrite(*s.m_Annotation);
    }
    for (E* e : {&s.m_Expr, &s.m_Condition, &s.m_Place}) {
      if (*e) {
        Rewrite(**e);
      }
    }
    for (auto& child : s.m_Statements) {
      Rewrite(*child);
    }
    for (S* child : {&s.m_Body, &s.m_Otherwise, &s.m_Init, &s.m_Increment}) {
      if (*child) {
        Rewrite(**child);
      }
    }
  }
  void Rewrite(Expr& e) const {
    if (e.m_CastType.Present()) {
      Type ct = e.m_CastType.Get();
      Rewrite(ct);
      e.m_CastType = std::move(ct);
    }
    if (e.m_TypeArgs) {
      auto args = *e.m_TypeArgs;
      for (auto& a : args) {
        Rewrite(a.m_Type);
      }
      e.m_TypeArgs = std::make_shared<const TypeArguments>(std::move(args));
    }
    // c5 slice 7: in an impl method the parser already wrote the target for
    // `Self`
    // (`self_spelled`), so `Holder { .. }` / `Holder.make()` there means the
    // instance too.
    const std::string_view head =
        e.m_SelfSpelled ? std::string_view(owner_) : "Self";
    const bool bare = e.m_Text == head && e.m_Kind == Expr::Kind::Initializer;
    const bool path = e.m_Text.size() > head.size() && e.m_Text.starts_with(head) &&
                      e.m_Text[head.size()] == '.' &&
                      (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::Name ||
                       e.m_Kind == Expr::Kind::Initializer || e.m_Kind == Expr::Kind::Variant);
    // A non-generic owner (`fn Sq.m`, IS1 A2) rewrites with no args; only a
    // composed stand-in (`T?` for Option, `&T[]` for a view) keeps the written
    // `Self`.
    if ((bare || path) && !e.m_TypeArgs &&
        (with_.m_Args || with_.m_Form == Type::Form::Named)) {
      e.m_Text = owner_ + e.m_Text.substr(head.size());
      e.m_TypeArgs = with_.m_Args;
      e.m_TypeArgsOnType = path;
    }
    if (e.m_Count) {
      // Declare time: the parser's tree is not shared yet (instance clones come
      // later).
      Rewrite(const_cast<Expr&>(*e.m_Count));
    }
    for (auto& a : e.m_Args) {
      Rewrite(*a);
    }
    for (auto& arm : e.m_Arms) {
      for (auto& t : arm->m_Types) {
        Rewrite(t);
      }
      for (auto& v : arm->m_Values) {
        if (v.m_Low) {
          Rewrite(*v.m_Low);
        }
        if (v.m_High) {
          Rewrite(*v.m_High);
        }
      }
      if (arm->m_Guard) {
        Rewrite(*arm->m_Guard);
      }
      if (arm->m_Expr) {
        Rewrite(*arm->m_Expr);
      }
      if (arm->m_Body) {
        Rewrite(*arm->m_Body);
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
  Module& module = unit.m_Module;
  const auto dot =
      f.m_ConformanceStatement ? f.m_Name.rfind('.') : f.m_Name.find('.');
  // c5 slice 5: `drop fn Holder(self: &mut Self)` on a generic struct takes its
  // params too.
  if (dot == std::string::npos && f.m_DestructorTarget.empty()) {
    return;
  }
  const auto owner =
      f.m_DestructorTarget.empty() ? f.m_Name.substr(0, dot) : f.m_DestructorTarget;
  const std::vector<GenericParam>* owner_params = nullptr;
  bool local_owner = false;
  bool owner_ref_struct = false;
  for (const auto& s : module.m_Structures) {
    local_owner = local_owner || s.m_Name == owner;
    if (s.m_Name == owner && !s.m_Generics.empty()) {
      owner_params = &s.m_Generics;
      owner_ref_struct = s.m_RefStruct;
    }
  }
  for (const auto& e : module.m_Enumerations) {
    local_owner = local_owner || e.m_Name == owner;
    if (e.m_Name == owner && !e.m_Generics.empty()) {
      owner_params = &e.m_Generics;  // c5 slice 4: methods on `enum Opt<T>`
    }
  }
  // R5c.1 (D-R5c.10): `fn Slice.m` takes the view's element param `T`; `Self`
  // in `fn u32.m` is u32. Only shipped std may define them (E0415 in the
  // signature pass).
  const SealedOwner sealed = local_owner || !f.m_DestructorTarget.empty() ||
                                     f.m_ConformanceStatement ||
                                     f.m_ConformanceQualifier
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
  const auto qualifier = f.m_ConformanceQualifier
                             ? QualifierText(*f.m_ConformanceQualifier)
                             : std::string();
  for (const auto& d : module.m_AssociatedDefinitions) {
    if (d.m_Owner.m_Name != owner) {
      continue;
    }
    if (d.m_Interface) {
      if (f.m_ConformanceQualifier &&
          QualifierText(*d.m_Interface) == qualifier) {
        own.emplace(d.m_Name, d.m_Type);
      } else {
        qualified_defs[d.m_Name].insert(QualifierText(*d.m_Interface));
      }
    } else if (!associated.emplace(d.m_Name, d.m_Type).second) {
      ambiguous.insert(d.m_Name);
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
             f.m_Parameters,
             [&](const auto& p) { return MentionsSelf(p.m_Type, name); }) ||
         MentionsSelf(f.m_Result, name))) {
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
      if (f.m_ConformanceQualifier) {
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
        message += f.m_Name.substr(f.m_Name.rfind('.') + 1);
        message += '\'';
      }
      RecordThreadStop(*source, "E0416", std::move(message), f.m_Span);
      return;
    }
  }
  std::vector<GenericParam> stmt_owner_params;
  std::optional<Type> stmt_owner_target;
  if (!owner_params && f.m_ConformanceStatement &&
      *f.m_ConformanceStatement < module.m_StatementRecords.size()) {
    const auto& rec = module.m_StatementRecords[*f.m_ConformanceStatement];
    if (!rec.m_StatementGenerics.empty()) {
      for (const auto& p : rec.m_StatementGenerics) {
        GenericParam stripped;
        stripped.m_Name = p.m_Name;
        stripped.m_Span = p.m_Span;
        stripped.m_ConstType = p.m_ConstType;
        stripped.m_Linear = p.m_Linear;
        stripped.m_Ref = p.m_Ref;
        stmt_owner_params.push_back(std::move(stripped));
      }
      owner_params = &stmt_owner_params;
      stmt_owner_target = rec.m_Target;
    }
  }
  // D1071: a bare re-spell (no bounds, no const type) reports through
  // reject_explicit_owner_args; a const-annotated re-spell without bounds (`fn
  // InlineList<T, const N: usize>.m`) narrows `linear` if the owner has a
  // `linear` parameter, else fails E0419 below.
  const bool any_bounds = std::ranges::any_of(
      f.m_OwnerBounds, [](const auto& p) { return !p.m_Bounds.empty(); });
  const bool any_const = std::ranges::any_of(
      f.m_OwnerBounds, [](const auto& p) { return p.m_ConstType.HasValue(); });
  const bool any_linear =
      owner_params && std::ranges::any_of(*owner_params, [](const auto& p) {
        return p.m_Linear;
      });
  const bool respell = !f.m_OwnerBounds.empty() && !any_bounds && !any_const;
  if (!f.m_OwnerBounds.empty() && !any_bounds && any_const && !any_linear &&
      source) {
    RecordThreadStop(*source, "E0419",
                     "parameters come from `" + owner + "`; write `fn " +
                         owner + "." + f.m_Name.substr(f.m_Name.find('.') + 1) +
                         "`",
                     f.m_OwnerBoundsSpan);
    return;
  }
  if (!owner_params && !f.m_OwnerBounds.empty() && source && !respell) {
    std::string message = "`";
    message += owner;
    message +=
        "` takes no parameters here; a bounded member needs a generic owner";
    RecordThreadStop(*source, "E0419", std::move(message), f.m_OwnerBoundsSpan);
    return;
  }
  if (!owner_params) {
    // IS1 A2: `Self` in a non-generic `fn T.m` names T. A statement's method
    // names a foreign or primitive owner: `Self` is the statement's written
    // target.
    if ((f.m_ConformanceStatement || local_owner) &&
        f.m_DestructorTarget.empty()) {
      const Type with =
          f.m_ConformanceStatement
              ? module.m_StatementRecords[*f.m_ConformanceStatement].m_Target
              : Type{owner};
      SelfRewriter(owner, with, associated).Rewrite(f);
    }
    return;
  }
  if (f.m_OwnerGenerics) {
    f.m_Generics.erase(
        f.m_Generics.begin(),
        f.m_Generics.begin() + static_cast<ptrdiff_t>(f.m_OwnerGenerics));
  }
  std::vector<GenericParam> generics;
  auto self = std::make_shared<std::vector<TypeArgument>>();
  for (const auto& p : *owner_params) {
    GenericParam copy;
    copy.m_Name = p.m_Name;
    copy.m_Span = p.m_Span;
    copy.m_Bounds = p.m_Bounds;
    copy.m_BoundArgs = p.m_BoundArgs;
    if (owner_ref_struct) {
      copy.m_FnBound = p.m_FnBound;
    }
    copy.m_ConstType = p.m_ConstType;
    copy.m_Linear =
        p.m_Linear;      // D824: `struct S<linear T>` methods admit linear T too
    copy.m_Ref = p.m_Ref;  // DF.3a: and `struct S<ref T>` methods borrowed T
    generics.push_back(std::move(copy));
    self->push_back(TypeArgument{Type{p.m_Name}, nullptr, p.m_Span});
  }
  if (!f.m_OwnerBounds.empty()) {
    MergeOwnerBounds(f, owner, generics, respell ? nullptr : source);
    if (HasThreadBail()) {
      return;
    }
  }
  f.m_OwnerGenerics = generics.size();
  for (auto& p : f.m_Generics) {
    generics.push_back(std::move(p));
  }
  f.m_Generics = std::move(generics);
  Type with{owner};
  if (sealed == SealedOwner::kView) {
    // The parser's spelling of `Slice<T>` / `SliceMut<T>`: a reference to
    // `T[]`.
    with = Type::Compose(
        owner == "Slice" ? Type::Form::SharedReference : Type::Form::MutableReference,
        Type::Array(Type{"T"}, Type::k_Unsized));
  } else if (sealed == SealedOwner::kOptional) {
    with =
        Type::Compose(Type::Form::Optional, Type{"T"});  // `fn Option.m`: Self = `T?`
  } else if (sealed == SealedOwner::kResult) {
    with = Type::Result(Type{"T"},
                        Type{"E"});  // `fn Result.m`: Self = `T fails E`
  } else if (stmt_owner_target && stmt_owner_target->m_Name == "Option" &&
             stmt_owner_params.size() == 1 && !HasScopeItem(unit, "Option")) {
    with = Type::Compose(Type::Form::Optional, Type{stmt_owner_params[0].m_Name});
  } else if (stmt_owner_target && stmt_owner_target->m_Name == "Result" &&
             stmt_owner_params.size() == 2 && !HasScopeItem(unit, "Result")) {
    with = Type::Result(Type{stmt_owner_params[0].m_Name},
                        Type{stmt_owner_params[1].m_Name});
  } else if (stmt_owner_target) {
    with = *stmt_owner_target;
    with.m_Args = std::move(self);
  } else {
    with.m_Args = std::move(self);
  }
  SelfRewriter(owner, with, associated).Rewrite(f);
}

}  // namespace Agni
