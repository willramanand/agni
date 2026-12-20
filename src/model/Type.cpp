#include "model/Type.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "language/Capabilities.hpp"
#include "model/StorageLayout.hpp"
#include "model/TypeName.hpp"
#include "abi/CallingConvention.hpp"

namespace Agni {

namespace {
// Composite types interned by the identity of their parts' names: building
// `Result<A, B>`, `A[4]`, `A?` or `&A` again from the same parts returns the
// first Type (sharing its name and children) instead of spelling the name once
// more. Resolved types reach here with shared names (alias expansions, nominal
// types, canonical primitives), so each use of a long alias costs O(1); only a
// new distinct type spells a new name, and those bytes are counted. The parts'
// alias spellings are part of the key: the stored Type keeps its parts, and a
// diagnostic about `B?` must name `B`, not the alias of whichever use built it
// first.
struct TypePartKey {
  uint64_t name = 0;
  SymbolId spelling = k_EmptySymbolId;
  Type::Form form = Type::Named;
  bool self_spelled = false;
  SymbolId parameter_scope = k_EmptySymbolId;
  const TypeTraits* traits = nullptr;
  const Type* element = nullptr;
  const Type* error = nullptr;
  const std::vector<TypeArgument>* args = nullptr;
  const std::vector<Type>* params = nullptr;
  const Expr* length_expr = nullptr;
  uint64_t length = 0;
  SymbolId length_text = k_EmptySymbolId;
  bool operator==(const TypePartKey&) const = default;
};
inline TypePartKey make_part_key(const Type& t) noexcept {
  return {t.name.memo_key(), t.spelling.Id(),        t.form,
          t.self_spelled,    t.parameter_scope.Id(), t.traits.get(),
          t.element.get(),   t.error.get(),          t.args.get(),
          t.params.get(),    t.length_expr.get(),    t.length,
          t.length_text.Id()};
}
inline size_t hash_part_key(const TypePartKey& p) noexcept {
  size_t h = std::hash<uint64_t>{}(p.name);
  h = h * 1000003u ^ std::hash<SymbolId>{}(p.spelling);
  h = h * 1000003u ^ std::hash<SymbolId>{}(p.parameter_scope);
  h = h * 1000003u ^
      (static_cast<size_t>(p.form) + (p.self_spelled ? 256u : 0u));
  h = h * 1000003u ^ std::hash<const void*>{}(p.traits);
  h = h * 1000003u ^ std::hash<const void*>{}(p.element);
  h = h * 1000003u ^ std::hash<const void*>{}(p.error);
  h = h * 1000003u ^ std::hash<const void*>{}(p.args);
  h = h * 1000003u ^ std::hash<const void*>{}(p.params);
  h = h * 1000003u ^ std::hash<const void*>{}(p.length_expr);
  h = h * 1000003u ^ std::hash<uint64_t>{}(p.length);
  return h * 1000003u ^ std::hash<SymbolId>{}(p.length_text);
}
struct TypeKey {
  Type::Form form;
  TypePartKey element;
  TypePartKey error;
  uint64_t length;
  bool operator==(const TypeKey&) const = default;
};
struct TypeKeyHash {
  size_t operator()(const TypeKey& key) const noexcept {
    size_t h = hash_part_key(key.element);
    h = h * 1000003u ^ hash_part_key(key.error);
    h = h * 1000003u ^ std::hash<uint64_t>{}(key.length);
    return h * 1000003u ^ static_cast<size_t>(key.form);
  }
};
struct TypeTable {
  std::unordered_map<TypeKey, Type, TypeKeyHash> composites;
  std::unordered_map<uint64_t, Type> primitives;
  size_t name_bytes = 0;
};
// Per thread: parsing may run on worker threads; the checker runs on one.
// Function-local so a throwing first construction reaches the caller (not
// thread start-up).
TypeTable& type_table() {
  thread_local TypeTable table;
  return table;
}
template <class Build>
Type interned(const TypeKey& key, Build build) {
  auto found = type_table().composites.find(key);
  if (found != type_table().composites.end()) {
    return found->second;
  }
  Type made = build();
  type_table().name_bytes += made.name.size();
  return type_table().composites.emplace(key, std::move(made)).first->second;
}
}  // namespace
size_t interned_type_name_bytes() { return type_table().name_bytes; }
void reset_type_interning() {
  // Swapped with empty maps, not cleared: clear() keeps the bucket arrays.
  auto& table = type_table();
  decltype(table.composites){}.swap(table.composites);
  decltype(table.primitives){}.swap(table.primitives);
  table.name_bytes = 0;
}
bool IsConstArgument(const Type& t) {
  if (t.form != Type::Named) {
    return false;
  }
  const auto& n = t.name;
  return !n.empty() && (n[0] == '-' || (n[0] >= '0' && n[0] <= '9'));
}

Type canonical_type(const TypeName& name) {
  auto found = type_table().primitives.find(name.memo_key());
  if (found == type_table().primitives.end()) {
    found = type_table().primitives.emplace(name.memo_key(), Type{name}).first;
  }
  return found->second;
}
Type Type::simd_of(const Type& lane, uint64_t lanes) {
  const std::string spelled =
      "Simd<" + lane.name.str() + ", " + std::to_string(lanes) + ">";
  const TypeName key_name(spelled);
  auto found = type_table().primitives.find(key_name.memo_key());
  if (found == type_table().primitives.end()) {
    Type made{key_name};
    made.element = std::make_shared<const Type>(canonical_type(lane.name));
    made.length = lanes;
    found = type_table()
                .primitives.emplace(key_name.memo_key(), std::move(made))
                .first;
  }
  return found->second;
}
StorageLayout simd_layout(const Type& simd) {
  const uint64_t lane = static_cast<uint64_t>((simd.element->bits() + 7) / 8);
  return {std::bit_ceil(lane * simd.length), std::bit_ceil(lane * simd.length)};
}
bool simd_no_padding(const Type& simd) {
  return simd.element &&
         simd_layout(simd).size * 8 ==
             simd.length * static_cast<uint64_t>(simd.element->bits());
}
Type Type::result(Type value, Type error) {
  return interned({Result, make_part_key(value), make_part_key(error), 0}, [&] {
    return make_result(std::move(value), std::move(error));
  });
}
Type Type::array(Type element, uint64_t length, std::string_view length_text) {
  if (!length_text.empty()) {
    // Unresolved parser spelling: carries its own length expression, never
    // shared.
    return make_array(std::move(element), length, length_text);
  }
  return interned({Array, make_part_key(element), {}, length},
                  [&] { return make_array(std::move(element), length, {}); });
}
// Per thread, for one check_borrows run (model/type.h TypeFlags): each distinct
// composite type's facts once, built from its parts' entries, so a deep alias
// costs its depth once per thread instead of once per question. A new run (or
// another program) starts the memo afresh.
struct TypeFlagsMemo {
  struct Entry {
    TypeName name;  // keeps LongTypeName* alive while in the memo (zero ABA)
    TypeFlags flags;
    bool cached =
        false;  // false: the type holds a parameter (never answered from here)
  };
  std::unordered_map<uint64_t, Entry> entries;
  uint64_t run = 0;
};
thread_local TypeFlagsMemo* active_type_flags = nullptr;
namespace {
// Whether `type`'s own node is the same in every body (not a parameter or a
// parametric instance, whose spelling names different parameters in different
// bodies).
bool body_independent(const Type& type) {
  return type.form != Type::Parameter &&
         !(type.form == Type::Named && type.traits && type.traits->parametric);
}
}  // namespace
const TypeFlags* memoized_type_flags(const Type& type) {
  auto& entries = active_type_flags->entries;
  if (auto found = entries.find(type.name.memo_key()); found != entries.end()) {
    return found->second.cached ? &found->second.flags : nullptr;
  }
  // Parts first (a leaf part answers in O(1)); then this node's combine reads
  // their entries.
  bool cached = body_independent(type);
  const TypeFlags* elem_flags = nullptr;
  const TypeFlags* err_flags = nullptr;
  if (type.element) {
    if (type.element->element) {
      elem_flags = memoized_type_flags(*type.element);
      cached = cached && elem_flags != nullptr;
    } else {
      cached = cached && body_independent(*type.element);
    }
  }
  if (type.error) {
    if (type.error->element) {
      err_flags = memoized_type_flags(*type.error);
      cached = cached && err_flags != nullptr;
    } else {
      cached = cached && body_independent(*type.error);
    }
  }
  TypeFlagsMemo::Entry entry{type.name, {}, cached};
  if (cached) {
    Caps elem_caps;
    Caps err_caps;
    const Caps* elem_ptr = nullptr;
    const Caps* err_ptr = nullptr;
    if (type.element) {
      elem_caps = elem_flags ? elem_flags->caps : Caps::Of(*type.element);
      elem_ptr = &elem_caps;
    }
    if (type.error) {
      err_caps = err_flags ? err_flags->caps : Caps::Of(*type.error);
      err_ptr = &err_caps;
    }
    entry.flags.caps = Caps::Combine(type, elem_ptr, err_ptr);
  }
  const auto& stored =
      entries.emplace(type.name.memo_key(), std::move(entry)).first->second;
  return stored.cached ? &stored.flags : nullptr;
}
TypeFlagsMemo* type_flags_for_run(uint64_t run) {
  thread_local TypeFlagsMemo memo;
  if (memo.run != run) {
    memo.entries.clear();
    memo.run = run;
  }
  return &memo;
}
uint64_t type_flags_run(const TypeFlagsMemo& memo) { return memo.run; }
Type Type::compose(Form form, Type element) {
  return interned({form, make_part_key(element), {}, 0},
                  [&] { return make_composite(form, std::move(element)); });
}
// The normal spelling retains the shape. Append the opaque leaves in traversal
// order, with their capabilities at this point in checking. Named instances and
// Results carry their keys.
void append_parameter_key(std::string& name, const Type& t,
                          std::string_view owner) {
  if (t.form == Type::Named || t.form == Type::Result) {
    return;
  }
  if (t.form == Type::Parameter) {
    const auto* traits = t.traits.get();
    const unsigned bits = traits ? 1u | (traits->copyable ? 2u : 0u) |
                                       (traits->borrows ? 4u : 0u) |
                                       (traits->mutable_borrows ? 8u : 0u) |
                                       (traits->linear ? 16u : 0u) |
                                       (traits->linear_root ? 32u : 0u) |
                                       (traits->share ? 64u : 0u) |
                                       (traits->transfer ? 128u : 0u) |
                                       (traits->reload_safe ? 256u : 0u) |
                                       (traits->plain ? 512u : 0u)
                                 : 0u;
    // Same-module instances already start with the fully qualified owner. Keep
    // just the site in that case. Cross-module parameters retain the full
    // module name.
    std::string_view scope = t.parameter_scope;
    if (!owner.empty() && scope.size() > owner.size() &&
        scope[owner.size()] == ':' && scope.starts_with(owner)) {
      scope.remove_prefix(owner.size() + 1);
    }
    name.append("@{")
        .append(scope)
        .append(":")
        .append(std::to_string(bits))
        .append("}");
    return;
  }
  if (t.element) {
    append_parameter_key(name, *t.element, owner);
  }
  if (t.error) {
    append_parameter_key(name, *t.error, owner);
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      append_parameter_key(name, p, owner);
    }
  }
}
Type Type::make_result(Type value, Type error) {
  Type result;
  result.form = Result;
  // result_shape registers the payloads by this name before any enclosing
  // instance is formed. Both the explicit Result<T, E> and the T fails E
  // spelling come here.
  std::string name = "Result<" + value.name;
  append_parameter_key(name, value);
  name += ',';
  name += error.name.str();
  append_parameter_key(name, error);
  name += '>';
  result.name = name;
  result.element = std::make_shared<const Type>(std::move(value));
  result.error = std::make_shared<const Type>(std::move(error));
  result.traits = std::make_shared<TypeTraits>();
  result.traits->enumeration = true;
  return result;
}
Type Type::make_array(Type element, uint64_t length,
                      std::string_view length_text) {
  Type result;
  result.form = Array;
  result.length = length;
  result.length_text = length_text;
  const std::string count = result.length_text.Empty() && length != unsized
                                ? std::to_string(length)
                                : result.length_text.Str();
  result.name = (element.form == Optional || element.reference() ||
                         element.form == Owner || element.form == FnPointer
                     ? '(' + element.name + ')'
                     : element.name.str()) +
                '[' + (length == unsized ? std::string{} : count) + ']';
  result.element = std::make_shared<const Type>(std::move(element));
  return result;
}
Type Type::make_composite(Form form, Type element) {
  Type result;
  result.form = form;
  if ((form == SharedReference || form == MutableReference) &&
      element.form == Array && element.length == unsized) {
    result.name = (form == SharedReference ? "Slice<" : "SliceMut<") +
                  element.element->name + '>';
  } else if (form == Optional) {
    result.name = element.form == Optional || element.form == ConstPointer ||
                          element.form == FnPointer
                      ? '(' + element.name + ")?"
                      : element.name + '?';
  } else if (form == Pointer || form == ConstPointer) {
    // `T*`, `const T*`; `const` qualifies the innermost pointee (spec grammar
    // notes).
    const bool group = element.form == Optional || element.reference() ||
                       element.form == Owner ||
                       (form == ConstPointer && element.pointer());
    result.name = std::string(form == ConstPointer ? "const " : "") +
                  (group ? '(' + element.name + ')' : element.name.str()) + '*';
  } else {
    result.name = std::string(form == SharedReference    ? "&("
                              : form == MutableReference ? "&mut ("
                                                         : "own (") +
                  element.name + ')';
  }
  result.element = std::make_shared<const Type>(std::move(element));
  return result;
}
Agni::Abi Type::fn_abi() const {
  if (!c_fn_pointer()) {
    return Agni::Abi::C;
  }
  const std::string& spelled = name.str();
  const size_t start = std::string_view("extern ").size();
  return Agni::ParseAbi(std::string_view(spelled).substr(
                       start, spelled.find(' ', start) - start))
      .value_or(Agni::Abi::C);
}
Type Type::function_pointer(std::vector<Type> params, Type result, bool c_abi,
                            bool variadic, Agni::Abi abi) {
  Type made;
  made.form = FnPointer;
  std::string name =
      c_abi ? std::string("extern ") + Agni::AbiName(abi) + " fn(" : "fn(";
  for (size_t i = 0; i < params.size(); ++i) {
    name += (i ? "," : "") + params[i].name;
  }
  if (variadic) {
    name += params.empty() ? "..." : ",...";
  }
  name += ')';
  if (result.name != "void") {
    name += ':' + result.name;
  }
  made.name = name;
  made.params = std::make_shared<const std::vector<Type>>(std::move(params));
  made.element = std::make_shared<const Type>(std::move(result));
  return made;
}
bool Type::c_variadic() const {
  if (!c_fn_pointer()) {
    return false;
  }
  // The parameter list's own closing parenthesis (a parameter may be a fn type
  // itself).
  const std::string_view spelled = name.str();
  size_t depth = 0;
  for (size_t i = spelled.find(" fn(") + 3; i < spelled.size(); ++i) {
    if (spelled[i] == '(') {
      ++depth;
    } else if (spelled[i] == ')' && --depth == 0) {
      return spelled.substr(0, i).ends_with("...");
    }
  }
  return false;
}
Type Type::map_signature(const std::function<Type(const Type&)>& map) const {
  if (!signature_leaf()) {
    return *this;
  }
  std::vector<Type> mapped;
  mapped.reserve(params->size());
  for (const auto& p : *params) {
    mapped.push_back(map(p));
  }
  Type result = element ? map(*element) : Type{"void"};
  if (form == Interface) {
    const std::string spelled = name.str();
    return fn_interface_type(spelled.substr(0, spelled.find('(')),
                             std::move(mapped), std::move(result),
                             fn_interface_transfer());
  }
  return function_pointer(std::move(mapped), std::move(result), c_fn_pointer(),
                          c_variadic(), fn_abi());
}
Type Type::fn_interface_type(const std::string& kind, std::vector<Type> params,
                             Type result, bool transfer) {
  Type made = function_pointer(std::move(params), std::move(result));
  made.form = Interface;
  made.name = kind + made.name.str().substr(2) +
              (transfer ? "+Transfer" : "");  // `fn(..)` -> `Fn(..)`
  return made;
}
Type Type::tuple(std::vector<Type> elements) {
  Type made;
  made.form = Tuple;
  std::string name = "(";
  for (size_t i = 0; i < elements.size(); ++i) {
    if (i) {
      name += ", ";
    }
    name += elements[i].name.str();
  }
  name += ')';
  made.name = name;
  made.params = std::make_shared<const std::vector<Type>>(std::move(elements));
  return made;
}
// Hot in lowering (every IR type query): dispatch on the length first, then
// compare against fixed-length views, instead of a chain of strlen + compare
// calls.
int Type::bits() const {
  using namespace std::string_view_literals;
  const std::string_view n = name.str();
  switch (n.size()) {
    case 2:
      return n == "i8"sv || n == "u8"sv ? 8 : 0;
    case 3:
      if (n == "i16"sv || n == "u16"sv || n == "f16"sv) {
        return 16;
      }
      if (n == "i32"sv || n == "u32"sv || n == "f32"sv) {
        return 32;
      }
      return n == "i64"sv || n == "u64"sv || n == "f64"sv ? 64 : 0;
    case 4:
      if (n == "i128"sv || n == "u128"sv) {
        return 128;
      }
      if (n == "char"sv) {
        return 32;
      }
      if (n == "bf16"sv) {
        return 16;
      }
      return n == "bool"sv ? 1 : 0;
    case 5:
      return n == "isize"sv || n == "usize"sv ? 64 : 0;
    default:
      return 0;
  }
}

}  // namespace Agni
