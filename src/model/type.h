#ifndef AGNI_SRC_MODEL_TYPE_H_
#define AGNI_SRC_MODEL_TYPE_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "abi/CallingConvention.hpp"
#include "language/Capabilities.hpp"
#include "language/LangItems.hpp"
#include "model/traits.h"
#include "model/type_name.h"
#include "source/Span.hpp"

namespace Agni {

struct Expr;

struct TypeArgument;
struct Type;
// The recursive facts of one composite type (contains_result / _linear /
// _borrow), memoized per distinct type while check_borrows runs
// (borrow/replay.cc, TypeFlagsScope): the borrow checker asks them of every
// value's type, and a deep alias chain (`type A4000 = A3999[1]`) would cost its
// depth per question, D x U over U uses. Null outside that scope and for a type
// holding a type parameter (the same spelling names other parameters in other
// bodies).
struct TypeFlags {
  Caps caps;
};
struct TypeFlagsMemo;
extern thread_local TypeFlagsMemo* active_type_flags;
const TypeFlags* memoized_type_flags(const Type& type);
// This thread's memo for check_borrows run `run` (emptied when the run
// changes).
TypeFlagsMemo* type_flags_for_run(uint64_t run);
uint64_t type_flags_run(const TypeFlagsMemo& memo);
struct Type {
  enum Form : uint8_t {
#define CRUX_CAPABILITY(name, storage, leaf) name,
#include "language/capabilities.inc"
#undef CRUX_CAPABILITY
  } form = Named;
  // R4c c5 slice 5: the parser's `Self` substitution in an impl method (written
  // `Self`, not the target's name): only these become the parametric
  // `Holder<T>` of a generic target.
  bool self_spelled = false;
  // Stable declaration identity for opaque parameters. Keep name bare for
  // substitution.
  CompactString parameter_scope;
  // Array length; `unsized` marks the internal `T[]` referent of a `Slice<T>`
  // view.
  static constexpr uint64_t unsized = UINT64_MAX;
  TypeName name = TypeName::void_name();
  uint64_t length = 0;
  // Unresolved array length spelling (display only) from the parser.
  CompactString length_text;
  // Type alias spelling of this (top-level) type, display only; identity is
  // `name`.
  CompactString spelling;
  // Unresolved array length: a constant expression folded during type
  // resolution.
  std::shared_ptr<const Expr> length_expr;
  std::shared_ptr<const Type> element;
  std::shared_ptr<const Type> error;
  std::shared_ptr<TypeTraits> traits;
  // R4c c1 (D114): `Name<A, B>` type arguments as parsed; the checker refuses
  // them (E0901) until generics are checked, so no resolved type carries them.
  std::shared_ptr<const std::vector<TypeArgument>> args;
  // R4d d2: a FnPointer's parameter types (null for every other form).
  std::shared_ptr<const std::vector<Type>> params;
  Type() = default;
  explicit Type(TypeName name) : name(std::move(name)) {}
  Type(const Type&) = default;
  Type(Type&&) noexcept = default;
  Type& operator=(Type value) noexcept {
    std::swap(form, value.form);
    std::swap(self_spelled, value.self_spelled);
    parameter_scope.Swap(value.parameter_scope);
    name.swap(value.name);
    std::swap(length, value.length);
    length_text.Swap(value.length_text);
    spelling.Swap(value.spelling);
    length_expr.swap(value.length_expr);
    element.swap(value.element);
    error.swap(value.error);
    traits.swap(value.traits);
    args.swap(value.args);
    params.swap(value.params);
    return *this;
  }
  // R4d d2: `fn(params): result` (not interned: equality is by the spelled
  // name). R6a.7: `c_abi` = `extern C fn(params): result`, called with the C
  // convention (the name starts with "extern C ", so a C and a native pointer
  // of one signature differ). H9.1a (D-C78): `variadic` = `extern C fn(A, ...)`
  // (C only), spelled with a `...` row. H6.1: `abi` names the convention
  // (`extern win64 fn(..)`); pointers of two ABIs differ.
  static Type function_pointer(std::vector<Type> params, Type result,
                               bool c_abi = false, bool variadic = false,
                               Agni::Abi abi = Agni::Abi::C);
  // L2.1 (D633): parsed `(A, B, ...)` tuple type (2+ elements).
  static Type tuple(std::vector<Type> elements);
  bool is_tuple_type() const {
    return (form == Named || form == Tuple) && params != nullptr;
  }
  // R4d d3 slice 3: the `Fn(params): result` interface leaf (`kind` = Fn /
  // FnMut / FnOnce).
  static Type fn_interface_type(const std::string& kind,
                                std::vector<Type> params, Type result,
                                bool transfer = false);
  // RF2.d.2 (F-035): a `fn(..)` pointer or `Fn(..)` interface leaf with each
  // parameter and the result mapped by `map` (the name re-spelled); any other
  // type unchanged.
  Type map_signature(const std::function<Type(const Type&)>& map) const;
  // RF2.d.2 (F-035): a signature leaf (`fn(..)` / `Fn(..)`) whose parameter
  // types matter.
  bool signature_leaf() const {
    return params && (form == FnPointer || form == Interface);
  }
  bool fn_pointer() const { return form == FnPointer; }
  bool c_fn_pointer() const {
    return form == FnPointer && name.str().starts_with("extern ");
  }
  // H6.1: the convention of an `extern <abi> fn(..)` pointer (C for any other
  // type).
  Agni::Abi fn_abi() const;
  // H9.1a (D-C78): an `extern C fn(A, ...)` pointer: its own parameter list
  // ends in `...`.
  bool c_variadic() const;
  // H4.2c (D889): `T*?` / `(const T*)?` / `(extern C fn ..)?` is one pointer
  // word with a null niche (None = null; a `T*` / C code pointer is never null
  // by type), as C stores it.
  bool null_niche() const {
    return form == Optional && element &&
           (element->form == Pointer || element->form == ConstPointer ||
            element->c_fn_pointer());
  }
  // Composite builders. Without an unresolved length spelling they are interned
  // per thread by the identity of the parts' names (see
  // interned_type_name_bytes): the same parts return the same shared Type.
  static Type compose(Form form, Type element);
  static Type array(Type element, uint64_t length,
                    std::string_view length_text = {});
  static Type result(Type value, Type error);
  static Type make_composite(Form form, Type element);
  static Type make_array(Type element, uint64_t length,
                         std::string_view length_text);
  static Type make_result(Type value, Type error);
  // Whether a value of this type carries result obligations. A reference does
  // not: the obligation stays with the owner of the referent (R4a.7, D148).
  bool contains_result() const { return caps().m_Results; }
  // DF.4a (spec 9 Linear): whether a value of this type holds a linear value (a
  // must-consume obligation that only a move ends). References and pointers
  // never own their referent.
  bool contains_linear() const { return caps().m_Linear; }
  // D1092: cleanup may release a linear value. An erased callback can
  // capture a suspended frame even when the signature reveals no owner.
  bool contains_released_linear() const { return caps().m_ReleasedLinear; }
  // The borrow checker's obligation positions: results (E0301) and linear
  // values (E0208).
  bool contains_obligation() const {
    const auto c = caps();
    return c.m_Results || c.m_Linear;
  }
  // GE.1b: whether a value of this type holds an InteriorMut (mutable behind
  // `&`), so its storage may change while only shared borrows exist: never
  // `readonly` / `noalias`. A reference or raw pointer does not (its own slot
  // is not written through it).
  bool contains_interior_mut() const { return caps().m_Interior; }
  bool reference() const {
    return form == SharedReference || form == MutableReference;
  }
  bool pointer() const { return form == Pointer || form == ConstPointer; }
  // R4d d1: `&I` / `&mut I`, a fat `{data, vtable}` borrow (dynamic dispatch).
  bool interface_reference() const {
    return reference() && element && element->form == Interface;
  }
  // R4d d3 slice 3 (D748): the referent of `&Fn(A): R` / `&mut FnMut(A): R`, an
  // Interface leaf carrying the signature like a FnPointer (`params`, `element`
  // = result); `name` spells `Fn(..)` / `FnMut(..)` / `FnOnce(..)`. Its vtable
  // has one call slot.
  bool fn_interface() const { return form == Interface && params != nullptr; }
  bool fn_interface_mutable() const {
    return fn_interface() && name.str().starts_with("FnMut(");
  }
  bool fn_interface_once() const {
    return fn_interface() && name.str().starts_with("FnOnce(");
  }
  bool fn_interface_transfer() const {
    return fn_interface() && name.str().ends_with("+Transfer");
  }
  // R4d d4 slice 3 (D753): `own Fn(A): R` (FnMut / FnOnce), an owned fat {env,
  // vtable}; the only Owner that is not one thin pointer.
  bool owned_closure() const {
    return form == Owner && element && element->fn_interface();
  }
  bool contains_borrow() const { return caps().m_Borrows; }
  // DF.3b K20 (D763): dropping the value may run a destructor that reads the
  // loans it holds: an own `drop fn`, or a field whose drop does (`loan_drop`);
  // an owned field without one cannot reach the loans. A generic body is
  // checked once for all instances, so a non-Copy type parameter (`ref T`) or a
  // generic struct over one counts as reading (conservative there only).
  bool drop_reads_loans() const { return caps().m_LoanDrop; }
  // R4b b6: a `ref struct` value (borrowed fields; storage limited, spec 6).
  // DF.3a (D122): a `<ref T>` parameter's value counts as one too (an opaque
  // loan set, same storage sites).
  bool ref_struct() const {
    return (form == Named || form == Parameter) && traits && traits->borrows;
  }
  // DF.3a (D122): a `<ref T>` parameter's value; its loans have no field
  // structure.
  bool borrow_parameter() const {
    return form == Parameter && traits && traits->borrows;
  }
  bool contains_ref_struct() const {
    return ref_struct() || (!pointer() && !fn_pointer() && element &&
                            (element->contains_ref_struct() ||
                             (error && error->contains_ref_struct())));
  }
  bool contains_mutable_borrow() const { return caps().m_MutableBorrows; }
  bool slice() const {
    // Any view: Slice<T> (shared) or SliceMut<T> (mutable) reference to an
    // unsized array.
    return reference() && element->form == Array && element->length == unsized;
  }
  Caps caps() const {
    if (element && active_type_flags) {
      if (const auto* flags = memoized_type_flags(*this)) {
        return flags->caps;
      }
    }
    return Caps::Of(*this);
  }
  // Seed the unrequested bit at its final value to keep single-property
  // queries short-circuiting independently across Result arms.
  bool copyable() const {
    Caps value{true, true};
    value.Include(*this);
    return value.m_Copyable;
  }
  bool needs_cleanup() const {
    Caps value{false, false};
    value.Include(*this);
    return value.m_Cleanup;
  }
  int bits() const;
  bool floating() const {
    return name == "f32" || name == "f64" || name == "f16" || name == "bf16";
  }
  // H7.2: `f16` / `bf16`, stored as IR half / bfloat, computed in f32 per
  // operation.
  bool half() const { return name == "f16" || name == "bf16"; }
  // H7.3 (history.md#simd): `Simd<T, N>` (alias `TxN`), a compiler-known Named
  // leaf spelled "Simd<T, N>" with `element` = the lane type and `length` = N;
  // IR `<N x T>`.
  static Type simd_of(const Type& lane, uint64_t lanes);
  bool simd() const {
    return form == Named && element && name.str().starts_with("Simd<");
  }
  // `char`: a Unicode scalar value held as u32 (R2 step 1); compares only, no
  // arithmetic (D534).
  bool character() const { return form == Named && name == "char"; }
  // `std::string::StringView` (R2 step 3; D780 lang item): `pub ref struct
  // StringView { data: Slice<u8> }` (D781) in the leaf `std::string::view`,
  // marked
  // `@runtime::lang_item("StringView")`. The compiler names it as a text
  // literal's type; its loans follow the generic ref struct rules.
  // `string_view_path` is the spelling users import
  // (`std::string::StringView`).
  static constexpr const char* string_view_path = "std.string.StringView";
  LiteralRole literal_role() const {
    return form == Named && traits ? traits->literal : LiteralRole::None;
  }
  bool string_view() const { return literal_role() == LiteralRole::Text; }
  // R6a.9f (D-C262): `c"..."` is a `std::ffi::CStr` (NUL-terminated bytes,
  // `.ptr(): const c_char*`) and `w"..."` a `std::ffi::WStr` (NUL-terminated
  // UTF-16 units, `.ptr(): const u16*`). SA.5 (D785): lang item ref structs `{
  // data: Slice<u8> / Slice<u16> }` (len without the NUL) in the leaf
  // std::ffi::cstr, like StringView; their accessors are std source. `*_path`
  // is the spelling users import (`std::ffi::CStr`).
  static constexpr const char* cstr_path = "std.ffi.CStr";
  static constexpr const char* wstr_path = "std.ffi.WStr";
  bool c_string() const {
    return literal_role() == LiteralRole::CText ||
           literal_role() == LiteralRole::WText;
  }
  bool integer() const {
    return bits() != 0 && name != "bool" && !floating() && !character();
  }
  bool numeric() const { return integer() || floating(); }
  bool signed_int() const { return integer() && name[0] == 'i'; }
  bool operator==(const Type& other) const {
    return form == other.form &&
           (form == Named || form == Parameter || form == Interface ||
                    form == FnPointer
                ? name == other.name
                // Shared children (interned resolved types) compare by
                // identity, so a doubling alias chain is not walked as a tree.
                : (element == other.element || *element == *other.element) &&
                      (form != Result || error == other.error ||
                       *error == *other.error) &&
                      (form != Array ||
                       (!length_expr && !other.length_expr
                            ? length == other.length
                            : length_expr && other.length_expr &&
                                  length_text == other.length_text)));
  }
};
inline constexpr std::array storage_rules{
#define CRUX_CAPABILITY(name, storage, leaf) StorageRule::storage,
#include "language/capabilities.inc"
#undef CRUX_CAPABILITY
};
static_assert(storage_rules.size() == Type::Tuple + 1);
inline constexpr StorageRule storage_rule(Type::Form form) {
  return storage_rules[form];
}

inline constexpr std::array cap_leaf_rules{
#define CRUX_CAPABILITY(name, storage, leaf) CapLeafRule::leaf,
#include "language/capabilities.inc"
#undef CRUX_CAPABILITY
};
static_assert(cap_leaf_rules.size() == Type::Tuple + 1);
inline constexpr CapLeafRule cap_leaf_rule(Type::Form form) {
  return cap_leaf_rules[form];
}

inline void Caps::Include(const Type& field) {
  // Only follow stored parts. In particular, recursive owners terminate
  // here, and equal parameter spellings may have different bounds.
  const Type* part = &field;
  while (m_Copyable || !m_Cleanup) {
    switch (storage_rule(part->form)) {
      case StorageRule::Nominal:
        if (part->traits) {
          m_Copyable = m_Copyable && part->traits->copyable;
          m_Cleanup = m_Cleanup || part->traits->cleanup;
        }
        return;
      case StorageRule::Parameter:
        m_Copyable = m_Copyable && part->traits && part->traits->copyable;
        return;
      case StorageRule::Copy:
        return;
      case StorageRule::Exclusive:
        m_Copyable = false;
        return;
      case StorageRule::Owner:
        m_Copyable = false;
        m_Cleanup = true;
        return;
      case StorageRule::Element:
        part = part->element.get();
        break;
      case StorageRule::Both:
        Include(*part->element);
        part = part->error.get();
        break;
    }
  }
}

bool simd_no_padding(const Type& simd);

inline Caps Caps::Combine(const Type& type, const Caps* element_caps,
                          const Caps* error_caps) {
  Caps c;
  switch (cap_leaf_rule(type.form)) {
    case CapLeafRule::Nominal:
      if (type.traits) {
        c.m_Copyable = type.traits->copyable;
        c.m_Cleanup = type.traits->cleanup;
        c.m_Results = type.traits->results;
        c.m_Linear = type.traits->linear;
        c.m_ReleasedLinear = type.traits->released_linear;
        c.m_Interior = type.traits->interior;
        c.m_Borrows = type.traits->borrows;
        c.m_MutableBorrows = type.traits->mutable_borrows;
        c.m_LoanDrop = type.traits->borrows &&
                      (type.traits->destructor || type.traits->loan_drop ||
                       type.traits->parametric);
        c.m_Share = type.traits->share;
        c.m_Transfer = type.traits->transfer;
        c.m_ReloadSafe = type.traits->reload_safe;
        c.m_Plain = type.traits->plain;
        c.m_ZeroValid = type.traits->zero_valid;
      } else {
        const bool int_or_float = type.integer() || type.floating();
        const bool simd = type.simd();
        c.m_Plain = int_or_float || (simd && simd_no_padding(type));
        c.m_ZeroValid =
            int_or_float || simd || type.name == "bool" || type.name == "char";
      }
      return c;
    case CapLeafRule::Parameter:
      if (type.traits) {
        c.m_Copyable = type.traits->copyable;
        c.m_Linear = type.traits->linear;
        c.m_Borrows = type.traits->borrows;
        c.m_MutableBorrows = type.traits->mutable_borrows;
        c.m_LoanDrop = type.traits->borrows && !type.traits->copyable;
        c.m_Share = type.traits->share;
        c.m_Transfer = type.traits->transfer;
        c.m_ReloadSafe = type.traits->reload_safe;
        c.m_Plain = type.traits->plain;
      } else {
        c.m_Copyable = false;
        c.m_Share = false;
        c.m_Transfer = false;
        c.m_ReloadSafe = false;
      }
      return c;
    case CapLeafRule::RawPointer:
      c.m_Share = false;
      c.m_Transfer = false;
      c.m_ReloadSafe = false;
      c.m_NullableZeroValid = true;
      return c;
    case CapLeafRule::FnPointer:
      c.m_ReloadSafe = false;
      c.m_NullableZeroValid = type.c_fn_pointer();
      return c;
    case CapLeafRule::Interface:
      c.m_Share = false;
      c.m_Transfer = false;
      c.m_ReloadSafe = false;
      return c;
    case CapLeafRule::SharedRef: {
      const Caps elem = element_caps ? *element_caps : Caps::Of(*type.element);
      const bool iface = type.element && type.element->form == Type::Interface;
      c.m_Borrows = true;
      // A shared handle is Copy, but its referent can still carry exclusive
      // loans.
      c.m_MutableBorrows = elem.m_MutableBorrows;
      c.m_Share = !iface && elem.m_Share;
      c.m_Transfer = !iface && elem.m_Share;
      c.m_ReloadSafe = false;
      return c;
    }
    case CapLeafRule::MutRef: {
      const Caps elem = element_caps ? *element_caps : Caps::Of(*type.element);
      const bool iface = type.element && type.element->form == Type::Interface;
      c.m_Copyable = false;
      c.m_Borrows = true;
      c.m_MutableBorrows = true;
      c.m_Share = !iface && elem.m_Share;
      c.m_Transfer = (!iface && elem.m_Transfer) ||
                   (type.element && type.element->fn_interface_transfer());
      c.m_ReloadSafe = false;
      return c;
    }
    case CapLeafRule::Owner: {
      const Caps elem = element_caps ? *element_caps : Caps::Of(*type.element);
      const bool iface = type.element && type.element->form == Type::Interface;
      c.m_Copyable = false;
      c.m_Cleanup = true;
      c.m_Results = elem.m_Results;
      c.m_Linear = elem.m_Linear;
      c.m_ReleasedLinear = type.owned_closure() || elem.m_ReleasedLinear;
      c.m_Interior = elem.m_Interior;
      c.m_Borrows = elem.m_Borrows;
      c.m_MutableBorrows = elem.m_MutableBorrows;
      c.m_LoanDrop = elem.m_LoanDrop;
      c.m_Share = !iface && elem.m_Share;
      c.m_Transfer = (!iface && elem.m_Transfer) ||
                   (type.element && type.element->fn_interface_transfer());
      c.m_ReloadSafe = !iface && elem.m_ReloadSafe;
      return c;
    }
    case CapLeafRule::Optional: {
      c = element_caps ? *element_caps : Caps::Of(*type.element);
      c.m_Plain = false;
      c.m_ZeroValid = c.m_NullableZeroValid;
      c.m_NullableZeroValid = false;
      return c;
    }
    case CapLeafRule::Array: {
      c = element_caps ? *element_caps : Caps::Of(*type.element);
      const bool sized = type.length != Type::unsized;
      c.m_Plain = sized && c.m_Plain;
      c.m_ZeroValid = sized && c.m_ZeroValid;
      c.m_NullableZeroValid = false;
      return c;
    }
    case CapLeafRule::Result: {
      const Caps a = element_caps ? *element_caps : Caps::Of(*type.element);
      const Caps b = error_caps ? *error_caps : Caps::Of(*type.error);
      c.m_Copyable = a.m_Copyable && b.m_Copyable;
      c.m_Cleanup = a.m_Cleanup || b.m_Cleanup;
      c.m_Results = true;
      c.m_Linear = a.m_Linear || b.m_Linear;
      c.m_ReleasedLinear = a.m_ReleasedLinear || b.m_ReleasedLinear;
      c.m_Interior = a.m_Interior || b.m_Interior;
      c.m_Borrows = a.m_Borrows || b.m_Borrows;
      c.m_MutableBorrows = a.m_MutableBorrows || b.m_MutableBorrows;
      c.m_LoanDrop = a.m_LoanDrop || b.m_LoanDrop;
      c.m_Share = a.m_Share && b.m_Share;
      c.m_Transfer = a.m_Transfer && b.m_Transfer;
      c.m_ReloadSafe = a.m_ReloadSafe && b.m_ReloadSafe;
      return c;
    }
    case CapLeafRule::Tuple:
      if (type.params) {
        for (const auto& p : *type.params) {
          const Caps pc = Caps::Of(p);
          c.m_Copyable = c.m_Copyable && pc.m_Copyable;
          c.m_Cleanup = c.m_Cleanup || pc.m_Cleanup;
          c.m_Results = c.m_Results || pc.m_Results;
          c.m_Linear = c.m_Linear || pc.m_Linear;
          c.m_ReleasedLinear = c.m_ReleasedLinear || pc.m_ReleasedLinear;
          c.m_Interior = c.m_Interior || pc.m_Interior;
          c.m_Borrows = c.m_Borrows || pc.m_Borrows;
          c.m_MutableBorrows = c.m_MutableBorrows || pc.m_MutableBorrows;
          c.m_Share = c.m_Share && pc.m_Share;
          c.m_Transfer = c.m_Transfer && pc.m_Transfer;
          c.m_ReloadSafe = c.m_ReloadSafe && pc.m_ReloadSafe;
        }
      }
      return c;
  }
  return c;
}

inline Caps Caps::Of(const Type& type) {
  const Caps* elem_ptr = nullptr;
  const Caps* err_ptr = nullptr;
  Caps elem_val;
  Caps err_val;
  if (type.form != Type::Named && type.form != Type::Parameter &&
      type.form != Type::Pointer && type.form != Type::ConstPointer &&
      type.form != Type::FnPointer && type.form != Type::Interface &&
      type.form != Type::Tuple) {
    if (type.element) {
      elem_val = type.element->caps();
      elem_ptr = &elem_val;
    }
    if (type.form == Type::Result && type.error) {
      err_val = type.error->caps();
      err_ptr = &err_val;
    }
  }
  return Caps::Combine(type, elem_ptr, err_ptr);
}

// 8-byte boxed optional<Type>: avoids embedding a full ~144-byte Type when
// absent (Stmt::annotation, Function::method_type / receiver_path /
// conformance_qualifier, GenericParam, etc.).
class OptionalType {
  std::unique_ptr<Type> ptr;

 public:
  OptionalType() noexcept = default;
  OptionalType(std::nullopt_t) noexcept {}
  OptionalType(const Type& v) : ptr(std::make_unique<Type>(v)) {}
  OptionalType(Type&& v) : ptr(std::make_unique<Type>(std::move(v))) {}
  OptionalType(const OptionalType& o)
      : ptr(o.ptr ? std::make_unique<Type>(*o.ptr) : nullptr) {}
  OptionalType(OptionalType&&) noexcept = default;
  OptionalType(const std::optional<Type>& o)
      : ptr(o ? std::make_unique<Type>(*o) : nullptr) {}
  OptionalType(std::optional<Type>&& o)
      : ptr(o ? std::make_unique<Type>(std::move(*o)) : nullptr) {}
  OptionalType& operator=(std::nullopt_t) noexcept {
    ptr.reset();
    return *this;
  }
  OptionalType& operator=(const std::optional<Type>& o) {
    if (o) {
      *this = *o;
    } else {
      ptr.reset();
    }
    return *this;
  }
  OptionalType& operator=(std::optional<Type>&& o) {
    if (o) {
      *this = std::move(*o);
    } else {
      ptr.reset();
    }
    return *this;
  }
  operator std::optional<Type>() const {
    if (ptr) {
      return *ptr;
    }
    return std::nullopt;
  }
  OptionalType& operator=(const Type& v) {
    if (ptr) {
      *ptr = v;
    } else {
      ptr = std::make_unique<Type>(v);
    }
    return *this;
  }
  OptionalType& operator=(Type&& v) {
    if (ptr) {
      *ptr = std::move(v);
    } else {
      ptr = std::make_unique<Type>(std::move(v));
    }
    return *this;
  }
  OptionalType& operator=(const OptionalType& o) {
    if (this != &o) {
      if (o.ptr) {
        if (ptr) {
          *ptr = *o.ptr;
        } else {
          ptr = std::make_unique<Type>(*o.ptr);
        }
      } else {
        ptr.reset();
      }
    }
    return *this;
  }
  OptionalType& operator=(OptionalType&&) noexcept = default;
  explicit operator bool() const noexcept { return ptr != nullptr; }
  bool has_value() const noexcept { return ptr != nullptr; }
  Type& operator*() & noexcept { return *ptr; }
  const Type& operator*() const& noexcept { return *ptr; }
  Type&& operator*() && noexcept { return std::move(*ptr); }
  Type* operator->() noexcept { return ptr.get(); }
  const Type* operator->() const noexcept { return ptr.get(); }
  Type& value() & noexcept {
    if (!ptr) {
      std::fputs("internal error: OptionalType::value() on empty value\n",
                 stderr);
      std::fflush(stderr);
      std::abort();
    }
    return *ptr;
  }
  const Type& value() const& noexcept {
    if (!ptr) {
      std::fputs("internal error: OptionalType::value() on empty value\n",
                 stderr);
      std::fflush(stderr);
      std::abort();
    }
    return *ptr;
  }
  template <class... Args>
  Type& emplace(Args&&... args) {
    ptr = std::make_unique<Type>(std::forward<Args>(args)...);
    return *ptr;
  }
  void reset() noexcept { ptr.reset(); }
  friend bool operator==(const OptionalType& a, const OptionalType& b) {
    return (!a.ptr && !b.ptr) || (a.ptr && b.ptr && *a.ptr == *b.ptr);
  }
  friend bool operator==(const OptionalType& a, std::nullopt_t) noexcept {
    return a.ptr == nullptr;
  }
};
// 8-byte boxed Type defaulting to plain `void` when null: saves ~136 bytes per
// Expr node on Expr::cast_type, which is only populated on Cast / Simd /
// bound-call nodes (<2% of Exprs).
class CompactType {
  std::unique_ptr<Type> ptr;
  static const Type& default_type() noexcept {
    static const Type t;
    return t;
  }
  static bool is_plain_default(const Type& v) noexcept {
    return v.form == Type::Named && v.name == "void" && !v.self_spelled &&
           v.length == 0 && v.length_text.Empty() && v.spelling.Empty() &&
           !v.length_expr && !v.element && !v.error && !v.traits && !v.args &&
           !v.params;
  }

 public:
  CompactType() noexcept = default;
  CompactType(const Type& v)
      : ptr(is_plain_default(v) ? nullptr : std::make_unique<Type>(v)) {}
  CompactType(Type&& v)
      : ptr(is_plain_default(v) ? nullptr
                                : std::make_unique<Type>(std::move(v))) {}
  CompactType(const CompactType& o)
      : ptr(o.ptr ? std::make_unique<Type>(*o.ptr) : nullptr) {}
  CompactType(CompactType&&) noexcept = default;
  CompactType& operator=(const Type& v) {
    if (is_plain_default(v)) {
      ptr.reset();
    } else if (ptr) {
      *ptr = v;
    } else {
      ptr = std::make_unique<Type>(v);
    }
    return *this;
  }
  CompactType& operator=(Type&& v) {
    if (is_plain_default(v)) {
      ptr.reset();
    } else if (ptr) {
      *ptr = std::move(v);
    } else {
      ptr = std::make_unique<Type>(std::move(v));
    }
    return *this;
  }
  CompactType& operator=(const CompactType& o) {
    if (this != &o) {
      if (o.ptr) {
        if (ptr) {
          *ptr = *o.ptr;
        } else {
          ptr = std::make_unique<Type>(*o.ptr);
        }
      } else {
        ptr.reset();
      }
    }
    return *this;
  }
  CompactType& operator=(CompactType&&) noexcept = default;
  bool present() const noexcept { return ptr != nullptr; }
  const Type& get() const noexcept { return ptr ? *ptr : default_type(); }
  operator const Type&() const noexcept { return get(); }
  const Type* operator->() const noexcept { return &get(); }
  void reset() noexcept { ptr.reset(); }
};
// One argument of a parsed `<...>` list (D559): a type, or a constant
// expression (an integer literal or a braced `{ expr }`) for a `const`
// parameter. A bare name parses as a type; the checker decides later whether it
// names a const parameter.
struct TypeArgument {
  Type type;
  std::shared_ptr<const Expr> value;
  Span span;
  // RF2.d.6 (F-031): a checker-made argument already resolved (canonical
  // `mod.Name`, which the calling unit may not be able to spell);
  // instantiate_type takes it as is.
  bool resolved = false;
};
using TypeArguments = std::vector<TypeArgument>;

// Bytes of distinct composite type names this thread has spelled (the interning
// cache's text).
size_t interned_type_name_bytes();
// Empties this thread's interning cache (types already built stay valid: they
// own their names and parts). check() calls it so the cache holds one
// compilation's types, not every compilation a long-lived thread (fuzzer,
// editor service) ever ran.
void reset_type_interning();
// Constant generic arguments carry their decimal spelling in a named Type.
// This tag test leaves validation of external spellings to the decoder.
bool IsConstArgument(const Type& t);
// The shared Type of a primitive or other leaf name, so composites built on it
// intern.
Type canonical_type(const TypeName& name);

void append_parameter_key(std::string& name, const Type& type,
                          std::string_view owner = {});

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_TYPE_H_
