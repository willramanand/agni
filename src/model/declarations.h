#ifndef AGNI_SRC_MODEL_DECLARATIONS_H_
#define AGNI_SRC_MODEL_DECLARATIONS_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "language/Capabilities.hpp"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/type.h"
#include "model/wide_constant.h"
#include "source/Span.hpp"

namespace Agni {

struct Constant {
  std::string name, link_name;
  Type type;
  E expr;
  Span span;
  bool public_symbol;
  int symbol = -1;
  std::vector<TargetPredicate> target_conditions = {};
  bool poisoned = false;  // failed to check; uses abort silently (D201)
  bool placeholder =
      false;  // failed to parse; kept by name, poisoned (R3b.2, D227)
  bool late =
      false;      // D671 layout-query const: checked after signatures (D690)
  Span doc = {};  // `///` block directly above (doc::attach_doc_comments);
                  // empty = none
};
// RF1.c (D1029): a static view constant's literal (`const B: Slice<u8> =
// @build::embed(..)`, `const N: StringView = "x"`): each use of the constant is
// this literal; else nullptr.
inline const Expr* static_view_literal(const Constant& c) {
  const Expr& x = *c.expr;
  const bool view =
      x.literal == Expr::Literal::Bytes || x.literal == Expr::Literal::Text ||
      x.literal == Expr::Literal::CText || x.literal == Expr::Literal::WText ||
      x.literal == Expr::Literal::DirEntries;
  return x.kind == Expr::Integer && view ? &x : nullptr;
}
// PF1.c (P-007): a composite constant (`const ZERO: f32[4] = [0.0; 4]`, a
// struct literal of constants): no global; each use is a copy of its checked
// literal tree. RF2.d.2 (F-041): a `null` of an optional type (`target: Key? =
// null`) is one too.
inline bool composite_constant(const Constant& c) {
  const Expr& x = *c.expr;
  return !x.constant && !x.floating_constant &&
         (x.kind == Expr::ArrayLiteral || x.kind == Expr::ArrayRepeat ||
          x.kind == Expr::Initializer || x.kind == Expr::Variant ||
          ((x.kind == Expr::Null || x.kind == Expr::Present) &&
           c.type.form == Type::Optional));
}
struct Import {
  std::string path, alias;
  Span span;
  std::vector<TargetPredicate> target_conditions = {};
  bool public_symbol =
      false;  // R5.3d `pub import a::X;`: re-exports X (same identity)
  std::string c_header =
      {};  // G0.3 Phase 2B: header spec for `import c` / `@import_c`
};
struct Field {
  std::string name;
  Type type;
  Span span;
  bool public_symbol = false;
  // D1106: `pub(pkg)` (public_symbol is set too): other packages see the field
  // as private.
  bool package_only = false;
  Span doc = {};  // `///` block directly above (doc::attach_doc_comments);
                  // empty = none
  std::vector<BuiltinAnnotation> annotations = {};
  std::vector<UserAnnotation> user_annotations = {};
  // RF1.a (spec section 9 field defaults): `name: T = const_expr;` -- the
  // parser adds the hidden module constant `default_constant_name(struct,
  // field)` holding the value.
  bool has_default = false;
};
struct Expr;
// RF1.j (F-016, D1028): the root pointer place of a checked pointer-method
// chain
// (`p.cast<u8>()`, `p.add(n).cast<u8>()`): a local / parameter or a field path
// of one (no index), else nullptr. An unanchored raw view of the chain borrows
// that place.
const Expr* raw_view_pointer_root(const Expr& pointer);
// RF1.a: the hidden constant of a field default (`$` keeps it out of user
// namespaces).
inline std::string default_constant_name(const std::string& structure,
                                         const std::string& field) {
  return "$default$" + structure + '$' + field;
}
struct Module;
struct Structure {
  Function* destructor = nullptr;
  // R4c c5 slice 5: an instance of a generic struct keeps its destructor on the
  // template.
  bool has_destructor() const {
    return destructor || (instance_of && instance_of->destructor);
  }
  // R4c c2 slice 2: methods from `impl I for T` in I's module (not T's), by
  // method name, with the module that defines them (for visibility). The
  // checker's signature pass fills it. Allocated on first use: a map member
  // would make Structure's moves throwing.
  std::unique_ptr<std::map<std::string, std::pair<Function*, const Module*>>>
      interface_methods;
  // R4c c5 (D471): a generic template's unit and its fields as written
  // (instances re-resolve them with the arguments bound); an instance's
  // template and its concrete arguments.
  Unit* generic_unit = nullptr;
  const Structure* instance_of = nullptr;
  size_t instance_depth =
      0;  // D481: instance nesting through args (`Holder<Holder<u8>>` = 2)
  // R4d d3 (D746): the anonymous ref struct of a capturing closure literal
  // (fields = the captures as `&T` / `&mut T`); calling a value of it calls
  // `closure` with `&v` / `&mut v`.
  Function* closure = nullptr;
  // R9 step 3 (docs/history.md#async 2.1): the anonymous operation type a call
  // of this `async fn` returns (no fields until the async transform lays out
  // its frame).
  const Function* async_fn = nullptr;
  // R9 step 4 (async_transform.cpp): the frame's slots: field 0 is the `$state`
  // word; each local symbol of the body (parameters, bindings, temporaries,
  // awaited children) has a value field and, when it needs cleanup, a drop-flag
  // field (`flag`; SIZE_MAX = none). The drop glue drops exactly the
  // flagged-live fields, so dropping in any state cancels (R9-3).
  struct AsyncSlot {
    int symbol = -1;
    size_t value = 0, flag = SIZE_MAX;
  };
  std::vector<AsyncSlot> async_slots = {};
  // The number of suspension points (await states) of the body; `$state` = 0
  // before the first poll, k at await k, async_done after completion.
  size_t async_states = 0;
  static constexpr uint32_t async_done = 0xFFFFFFFFu;
  Span span;
  Span doc = {};  // `///` block directly above (doc::attach_doc_comments);
                  // empty = none
  std::vector<Field> fields;
  std::vector<GenericParam>
      generics;  // R4c c5: type params (Type::Parameter fields)
  std::vector<Type> written_fields = {};
  std::vector<Type> instance_args = {};
  std::vector<TargetPredicate> target_conditions = {};
  std::vector<BuiltinAnnotation> annotations = {};
  std::vector<UserAnnotation> user_annotations = {};
  // UA.1: bitmask of valid targets declared by `@meta::annotation(...)` (0 =
  // not an annotation). Bits: 0=struct, 1=enum, 2=field, 3=variant, 4=fn.
  uint8_t meta_annotation_targets = 0;
  struct CEnumMember {
    std::string name,
        value;  // value = the integer literal as written (sign included)
    Span span;
  };
  std::vector<CEnumMember> c_enum_members = {};
  std::vector<std::string> linear_consumers =
      {};  // DF.4a: `T.m` names E0208 suggests (D-DF2)
  std::string name, module_name;
  Type type;
  bool public_symbol = false;
  // Made while a check phase visited units[0] (Program::checking_unit), for a
  // use in it, or outside any phase: forget_root_checking drops root-only
  // instances (when !non_root_used).
  bool root_made = false;
  bool non_root_used = false;
  bool poisoned = false;  // failed to check; uses abort silently (D201)
  bool placeholder =
      false;  // failed to parse; kept by name, poisoned (R3b.2, D227)
  // H3.1b2 (D-C57): `c struct`: target C layout (natural C = native order +
  // natural alignment until packed / bits land), C-compatible fields only, no
  // destructor (E0609).
  bool c_layout = false;
  // L-7 slice 1 (spec 13): `reflect struct`; std::reflect::info / fields name
  // it (D1052).
  bool reflect = false;
  // H3.1b3 (D701): `c union` (c_layout too): every member at offset 0, size =
  // max rounded to max align, member access unsafe (E0612), an initializer
  // names exactly one member.
  bool c_union = false;
  // R4b b6 (D113, spec 6): `ref struct`: borrowed fields allowed, storage
  // limited (E0207).
  bool ref_struct = false;
  // L2.1 (D633): anonymous structural tuple record (`(A, B, ...)`, fields
  // `"0"`, `"1"`, ...).
  bool tuple = false;
  // DF.4a (spec 9 Linear): `linear struct`: every value must be consumed
  // (E0208).
  bool linear = false;
  bool closure_mutable = false;
  // R4d d4 (D751): the body moves an owned capture out: FnOnce, the closure fn
  // takes the env by value and a call consumes the closure.
  bool closure_once = false;
  // H3.1c (spec section 5, D-C63): `distinct D: T;` = a nominal record of one
  // hidden field `repr: T` that lowers to T itself (size / align / call ABI =
  // T, never a wrapper). Built via `D.from_repr(t)`, read via `d.repr()`; `==`
  // / `!=` from T, nothing else.
  bool distinct = false;
  // R6a.7 slice 3 (spec 14 C enums): `c enum E[: T] { a = 1, .. }` = a distinct
  // E: T (T = c_int unless spelled, D-C240) that is open: `E.from_raw(t)` /
  // `e.raw()` (from_repr / repr too), `E.a` constants, `== != & | ^` within E,
  // a match needs `_` (E0604).
  bool c_enum = false;
  // R6a.7 slice 3 (spec 14 incomplete types): `c opaque N;` = no size, fields
  // or value; only `N*` / `const N*` (E0607 elsewhere).
  bool c_opaque = false;
  // H4.1 (spec 12 rule 7, history.md#memory-model E): `impl unsafe Share` /
  // `impl unsafe Transfer` in the declaration's list: every instance has the
  // marker whatever its fields hold.
  bool unsafe_share = false, unsafe_transfer = false,
       unsafe_reload_safe = false;
  bool not_share = false, not_transfer = false, not_reload_safe = false,
       not_copy = false;
  Span not_share_span = {}, not_transfer_span = {}, not_reload_safe_span = {},
       not_copy_span = {};
  bool promised_copy = false, promised_plain = false;
  Span promised_copy_span = {}, promised_plain_span = {};
  // H4.1b (D-H4.2): the conditional statement `S<T: Transfer> impl unsafe
  // Share;` grants the marker to an instance whose argument i has the markers
  // needs[i] names (MarkerNeed bits). Empty with the flag set = every instance
  // (the list form).
  std::vector<uint8_t> share_needs = {}, transfer_needs = {},
                       reload_safe_needs = {};
  std::vector<uint8_t> copy_needs = {}, plain_needs = {};
  CapFormulas cap_formulas = {};
  bool snapshot_hydrated = false;
};
struct Variant {
  std::string name;
  Span span;
  std::vector<Field> fields;
  Span doc = {};       // `///` block directly above (doc::attach_doc_comments);
                       // empty = none
  bool wraps = false;  // R4b b3: `name wraps E` (fields = {cause: E})
  // H5.4b (Rhift H5-2): a gated variant. An inactive one keeps its place (its
  // discriminant, D-H5.10) with no payload, and every use of it is an
  // unresolved name (D-H5.11).
  std::vector<TargetPredicate> target_conditions = {};
  bool inactive = false;
  std::vector<UserAnnotation> user_annotations = {};
  std::shared_ptr<const Expr> discriminant = {};
  bool has_discriminant = false;
  Wide discriminant_value = 0;
};
struct Enumeration {
  std::string name, module_name;
  Type type;
  Span span;
  OptionalType repr_type = std::nullopt;
  Span repr_span = {};
  bool has_backing_int() const { return repr_type.has_value(); }
  std::vector<Variant> variants;
  std::vector<BuiltinAnnotation> annotations = {};
  std::vector<UserAnnotation> user_annotations = {};
  std::vector<GenericParam>
      generics;  // R4c c5: type params (Type::Parameter payloads)
  // R4c c5 (D471): as Structure (written payload types per variant, in field
  // order).
  Unit* generic_unit = nullptr;
  std::vector<std::vector<Type>> written_fields = {};
  const Enumeration* instance_of = nullptr;
  std::vector<Type> instance_args = {};
  size_t instance_depth = 0;  // D481: as Structure
  // c5 slice 7 (D486): `drop fn Opt(self: &mut Self)`; instances keep it on the
  // template.
  Function* destructor = nullptr;
  bool has_destructor() const {
    return destructor || (instance_of && instance_of->destructor);
  }
  std::vector<TargetPredicate> target_conditions = {};
  Span doc = {};  // `///` block directly above (doc::attach_doc_comments);
                  // empty = none
  Span not_share_span = {}, not_transfer_span = {}, not_reload_safe_span = {},
       not_copy_span = {};
  Span promised_copy_span = {}, promised_plain_span = {};
  std::vector<uint8_t> share_needs = {}, transfer_needs = {},
                       reload_safe_needs = {};
  std::vector<uint8_t> copy_needs = {}, plain_needs = {};
  CapFormulas cap_formulas = {};
  // Result shapes only (Program::result_shapes; D242). `import_phase`:
  // the earliest check phase (Program::phase_*) in which a unit other than
  // units[0] resolved it; a root-created shape with one survives a root
  // recheck, marked `reclaim` by forget_root_checking until the new root
  // resolves it. `root_seen`: the recheck's root resolved it (its first
  // resolution decides who a full check would create it with).
  int import_phase = 5;  // Program::phase_never
  bool public_symbol = false;
  // Made while a check phase visited units[0] (Program::checking_unit), for a
  // use in it, or outside any phase: forget_root_checking drops root-only
  // instances (when !non_root_used).
  bool root_made = false;
  bool non_root_used = false;
  // R4-13 (D948, spec 6): `ref enum`: payloads may borrow, storage limited as a
  // ref struct.
  bool ref_enum = false;
  // R4-13 (spec 9 Linear): `linear [ref] enum`: every value must be consumed
  // (E0208).
  bool linear = false;
  bool poisoned = false;  // failed to check; uses abort silently (D201)
  bool placeholder =
      false;  // failed to parse; kept by name, poisoned (R3b.2, D227)
  bool reclaim = false;
  bool root_seen = false;
  bool post_check_only =
      false;  // Created post-check by partition()'s instance_result_shape
  // H4.1: as Structure (`enum E impl unsafe Share { .. }`); H4.1b conditions
  // too.
  bool unsafe_share = false, unsafe_transfer = false,
       unsafe_reload_safe = false;
  bool not_share = false, not_transfer = false, not_reload_safe = false,
       not_copy = false;
  bool promised_copy = false, promised_plain = false;
  bool snapshot_hydrated = false;
};
// H4.1b: the markers a conditional override or promise needs of one type
// argument.
enum MarkerNeed : uint8_t {
  marker_need_share = 1,
  marker_need_transfer = 2,
  marker_need_reload_safe = 4,
  marker_need_copy = 8,
  marker_need_plain = 16,
};
struct GlobalDeclaration {
  std::string name;
  Span span;
  OptionalType annotation;
  E initializer;  // null for `extern C let / var` (R6a.7 slice 4)
  // R6a.7 slice 4 (spec 14 Foreign storage): `extern C let / var name: T;`, a C
  // global the program reads (and for `var` writes) in unsafe code; `type` =
  // the resolved T, the symbol = name. `dllimport` = `@link::dllimport`
  // (Windows: through `__imp_name`, D-C241).
  Type type = {};
  // R6a.8: the C symbol (`@link::name("sym")`, else name); set by the checker.
  std::string link_name = {};
  std::vector<TargetPredicate> target_conditions = {};
  std::vector<BuiltinAnnotation> annotations = {};
  std::vector<UserAnnotation> user_annotations = {};
  // UA.1: bitmask of valid targets declared by `@meta::annotation(...)` (0 =
  // not an annotation). Bits: 0=struct, 1=enum, 2=field, 3=variant, 4=fn.
  uint8_t meta_annotation_targets = 0;
  Span doc = {};  // `///` block directly above (doc::attach_doc_comments);
                  // empty = none
  bool mutable_binding = false, public_symbol = false;
  bool c_extern = false, dllimport = false, poisoned = false;
  // H4.3 (spec 12 rule 8): `static NAME: T = init;`. The checker fills `image`
  // (the initializer's bytes, size_of<T> long; empty = all zero), `align` (T's
  // alignment raised by
  // `@layout::align`) and `writable` (T holds an InteriorMut: .data / .bss,
  // else .rodata). R8.5: `per_thread` = `thread_local static` (one copy per
  // thread, LLVM thread_local).
  bool is_static = false, writable = false, per_thread = false;
  std::uint64_t size = 0, align = 1;
  std::string image = {};
  size_t unit =
      0;  // the defining unit (program.units index), set by the checker
};
// R4c c2 (spec 11): `type Name;` in an interface (no type) / `type Name = T;`
// in an impl.
struct AssociatedType {
  std::string name;
  OptionalType type;
  Span span;
  OptionalType resolved =
      {};            // checker: an impl's `type Name = X;` target (D475)
  bool ref = false;  // DF.3b (D124): `ref type Name;` (an impl may give a
                     // borrowed type)
  Span doc = {};     // `///` block directly above (doc::attach_doc_comments);
                     // empty = none
  size_t head = std::string::npos;  // interface member: start of `[ref] type`;
                                    // npos = unset
  // R4-2 (D1013): `type Name: B1 + B2;` = one parameter named Name holding the
  // written bounds (parser), resolved once in the interface's unit (checker,
  // `bound_resolved`).
  mutable std::vector<GenericParam> bound = {};
  mutable bool bound_resolved = false;
};
// R4-11 (D1011): `const NAME: T;` in an interface; a conformance gives `const
// X.NAME: T = v;`.
struct AssociatedConst {
  std::string name;
  Type type;
  Span span;
  Span doc = {};
  size_t head = std::string::npos;  // start of `const`
  OptionalType resolved = {};       // checker: `type` in the interface's unit
};
// `[pub] interface I { fn m(self: &Self, ..): R; type Item; }`: requirement
// signatures only (bodies are empty statements); `Self` / `Self.Name` stay
// unresolved, the impl check substitutes the implementing type.
struct Interface {
  std::string name, module_name;
  Span span;
  bool public_symbol = false;
  std::vector<GenericParam> generics;  // E0901 until c3
  std::vector<Function> requirements;
  std::vector<AssociatedType> types;
  std::vector<AssociatedConst> constants = {};  // R4-11
  std::vector<TargetPredicate> target_conditions = {};
  bool poisoned = false;
  bool placeholder = false;
  // R5.7b (D840): `unsafe interface I` = implementing it is the unsafe act;
  // every conformance writes `impl unsafe I` (E0422 without), calls stay safe.
  bool unsafe_interface = false;
  Span doc = {};
  std::vector<BuiltinAnnotation> annotations = {};
  bool has_async_requirement() const {
    return std::ranges::any_of(
        requirements, [](const Function& r) { return r.async_function; });
  }
};
// A module-level `static_assert(cond, "msg");` item: expr = the Call; span =
// annotations through
// `;`. `@target::..` conditions gate it like any item (c-static-assert-ed4:
// were dropped).
struct StaticAssertion {
  E expr;
  Span span;
  std::vector<TargetPredicate> target_conditions = {};
};
// IS1 A3 / A5 (D715, D724): the checker's record of one statement `T impl I;`
// (desugar_statements makes it once per parse;
// ConformanceDecl::statement_record). The module's `fn T.m` methods are
// ordinary functions in Module::functions (Function::conformance_statement =
// index here), so method lookup finds them like inherent ones; `types` = its
// `type T.Name = X;` definitions (checked in check_statements).
struct StatementRecord {
  Type interface_type, target;
  Span span, interface_span, target_span;
  std::vector<AssociatedType> types;
  std::vector<TargetPredicate> target_conditions = {};
  // D-C294: foreign generic / `Option` conditional conformance head parameters.
  std::vector<GenericParam> statement_generics = {};
  OptionalType resolved_target;  // set by the checker's signature pass
  bool poisoned = false;
  bool unsafe_marker = false;  // the statement's `impl unsafe I` (R5.7b, D840)
};
// IS1 A1 (spec 11 / 20 `conf_list`, `conformance_stmt`): one `impl [unsafe]
// I<..>` item of a struct / enum head (`struct T impl I, J { .. }`) or of a
// module-scope statement
// (`u32 impl Hash;`, statement = true). A2 checks list items
// (check_conformances); A3 checks a statement through a StatementRecord
// (desugar_statements, D700 placement).
struct ConformanceDecl {
  Type interface_type, target;
  Span span, interface_span, target_span;
  Span statement_span = {};
  bool unsafe_marker = false;
  bool negated = false;
  bool statement = false;
  std::vector<TargetPredicate> target_conditions = {};
  // H4.1b (D-H4.2): a bounded statement head `Mutex<T: Transfer> impl ..;`
  // (target = `Mutex`).
  std::vector<GenericParam> statement_generics = {};
  Span doc = {};  // a statement's `///` block (the marker invariant;
                  // doc::attach_doc_comments)
  OptionalType resolved_target = {};  // checker (A2)
  // IS1 A3: a statement's Module::statement_records index (checker, once per
  // parse).
  std::optional<size_t> statement_record = {};
  // A list item's declaration: index in Module::structures
  // (Module::enumerations when owner_enumeration); its generics (`struct
  // Wrap<T> impl Tag<T>`) are in scope in the interface arguments. Unset for
  // statements. Invariant: the index stays valid because a module's declaration
  // vectors are append-only after parse (check_conformances asserts the indexed
  // declaration's name equals target.name).
  std::optional<size_t> owner = {};
  bool owner_enumeration = false;
  bool poisoned = false;
};
// IS1 A1 (spec 20 `assoc_def`): `type T.Name = X;` / `type T.I<A>.Name = X;` at
// module scope. owner = the receiver path (`q.Sq` for `q::Sq`); interface = the
// qualifier when written.
struct AssociatedDefinition {
  Type owner;
  OptionalType interface;
  std::string name;
  Type type;
  Span span;
  std::vector<TargetPredicate> target_conditions = {};
  OptionalType resolved = {};  // checker (A2)
  // IS1 A3: copied into a statement's StatementRecord::types (checked there).
  bool statement = false;
  bool poisoned = false;
};
// `[pub] type Name = Target;`: a transparent name for Target, resolved on first
// use in the declaring unit and memoized; `active` detects cycles.
struct TypeAlias {
  std::string name;
  Type target;
  Span span;
  bool public_symbol = false;
  std::vector<TargetPredicate> target_conditions = {};
  std::vector<GenericParam> generics =
      {};  // R4c c1: parsed only, E0901 in the checker
  OptionalType resolved = {};
  bool active = false;
  // After resolution: 1 + deepest alias chain the target names; structural
  // depth of `resolved`.
  size_t level = 0;
  size_t depth = 0;
  // Nested result positions of `resolved`, counted with multiplicity
  // (saturating).
  size_t result_positions = 0;
  bool poisoned = false;  // failed to check; uses abort silently (D201)
  bool placeholder =
      false;      // failed to parse; kept by name, poisoned (R3b.2, D227)
  Span doc = {};  // `///` block directly above (doc::attach_doc_comments);
                  // empty = none
};

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_DECLARATIONS_H_
