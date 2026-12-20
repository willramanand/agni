#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace Agni {

// H4.2 (history.md#memory-model B, D-H4.3): `Atomic<T>` from std::atomic (an instance), or
// null.
const Structure* Checker::atomic_structure(const Type& type) const {
    const Type* viewed = &type;
    while (viewed->Reference() || viewed->m_Form == Type::Form::Owner) {
        viewed = viewed->m_Element.get();
    }
    if (viewed->m_Form != Type::Form::Named) {
        return nullptr;
    }
    const auto found = program.m_Structures->find(viewed->m_Name.Str());
    if (found == program.m_Structures->end()) {
        return nullptr;
    }
    const Structure* atomic = found->second;
    if (!program.IsLangItem(LangItem::Atomic, atomic) || atomic->m_InstanceArgs.size() != 1) {
        return nullptr;
    }
    return atomic;
}
// The result type of an Atomic<T> method (hints), or nothing.
std::optional<Type> Checker::atomic_method_type(const Type& receiver, const std::string& name,
                                       Span span) {
    const Structure* atomic = atomic_structure(receiver);
    bool is_explicit = false;
    const auto* op = atomic ? find_atomic_method(name, is_explicit) : nullptr;
    if (!op) {
        return std::nullopt;
    }
    const Type& value = atomic->m_InstanceArgs[0];
    if (op->name == "store") {
        return Type{"void"};
    }
    if (op->orders == 2) {
        auto out = ResolveLocalType(program, unit, scopes, Type::Result(value, value), span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    return value;
}
// The type `MemoryOrder` (std::atomic), loaded whenever Atomic<T> / a fence is in use.
Type Checker::memory_order_type(Span span) const {
    if (const auto* order = program.LangEnum(LangItem::MemoryOrder)) {
        return order->m_Type;
    }
    // Private helper called only from non-const atomic_order.
    const_cast<Checker*>(this)->fail_nonthrowing(
        s, "E0801", "atomic ordering requires the shipped MemoryOrder declaration", span);
    return Type{};
}
// E0861: an ordering argument must be a `MemoryOrder` case written at the call
// (`.acquire`, `MemoryOrder.acquire`) and valid for the operation (`role`).
std::string Checker::atomic_order(E& arg, std::string_view role) {
    const Type order_type = memory_order_type(arg->m_Span);
    if (aborted()) {
        return {};
    }
    expression(arg, order_type);
    if (aborted()) {
        return {};
    }
    std::string name;
    if (arg->m_Kind == Expr::Kind::Variant && arg->m_Args.empty()) {
        const auto dot = arg->m_Text.find_last_of('.');
        name = dot == std::string::npos ? arg->m_Text : arg->m_Text.substr(dot + 1);
    }
    if (name.empty()) {
        fail_nonthrowing(s, "E0861",
                         "a memory order must be a constant `MemoryOrder` case written at the call "
                         "(`.acquire`), not a computed value",
                         arg->m_Span);
        return {};
    }
    const bool release_like = name == "release" || name == "acq_rel";
    const bool acquire_like = name == "acquire" || name == "acq_rel";
    std::string_view why;
    if (role == "load" && release_like) {
        why = "a load cannot release; use .acquire, .relaxed or .seq_cst";
    } else if (role == "store" && acquire_like) {
        why = "a store cannot acquire; use .release, .relaxed or .seq_cst";
    } else if (role == "failure" && release_like) {
        why = "a failed compare_exchange only loads, so its failure order cannot release; "
              "use .acquire, .relaxed or .seq_cst";
    } else if (role == "fence" && name == "relaxed") {
        why = "a relaxed fence orders nothing; use .acquire, .release, .acq_rel or .seq_cst";
    }
    if (!why.empty()) {
        fail_nonthrowing(s, "E0861",
                         std::string("invalid memory order .").append(name).append(": ").append(why),
                         arg->m_Span);
        return {};
    }
    return name;
}
// E0860: only lock-free atomics exist (spec 12 Atomics rule 2, history.md#memory-model B
// table). The type check runs where an `Atomic<T>` instance is made (`AtomicLockFree`), so
// the operation check only has the operation / T match left.
void Checker::atomic_width(const Type& value, const AtomicOperation& op, Span span) {
    if (value.m_Form == Type::Form::Parameter) {
        return; // a generic body: each instance is checked at its own calls
    }
    const bool pointer = value.Pointer() || value.NullNiche(); // H4.2c: `T*?` too
    const bool flag = value.m_Form == Type::Form::Named && value.m_Name.Str() == "bool";
    if (!atomic_method_allowed(op, pointer, flag)) {
        fail_nonthrowing(s, "E0102",
                         std::string(op.name)
                             .append(" needs an integer Atomic<T>; `")
                             .append(display_type(value))
                             .append(pointer ? "` atomics have load / store / swap / compare_exchange "
                                               "only"
                                             : "` atomics have no arithmetic or nand; use fetch_and / "
                                               "fetch_or / fetch_xor"),
                         span);
        return;
    }
}
// `a.load()`, `a.store_explicit(v, .release)`, ..: rewritten to Expr::Kind::PointerMethod
// `atomic.<op>` (args = `&Atomic<T>` + the values, link_name = the orderings `a[,b]`,
// cast_type = T); false when `e` is no Atomic<T> method.
bool Checker::atomic_method(E& e) {
    bool is_explicit = false;
    const AtomicOperation* op = find_atomic_method(e->m_Text, is_explicit);
    if (!op) {
        return false;
    }
    const auto receiver_hint = hint(e->m_Args[0]);
    if (aborted()) {
        return false;
    }
    const Structure* atomic = receiver_hint ? atomic_structure(*receiver_hint) : nullptr;
    if (!atomic) {
        return false;
    }
    const Type value = atomic->m_InstanceArgs[0];
    const size_t want = 1 + op->values + (is_explicit ? op->orders : 0);
    if (e->m_TypeArgs) {
        fail_nonthrowing(s, "E0127",
                         std::string(e->m_Text).append(" is not generic; drop the type arguments"),
                         e->m_Span);
        return false;
    }
    if (e->m_Args.size() != want) {
        fail_nonthrowing(s, "E0127",
                         std::string(e->m_Text)
                             .append(" takes ")
                             .append(std::to_string(want - 1))
                             .append(want == 2 ? " argument" : " arguments"),
                         e->m_Span);
        return false;
    }
    atomic_width(value, *op, e->m_Span);
    if (aborted()) {
        return false;
    }
    expression(e->m_Args[0]);
    if (aborted()) {
        return false;
    }
    receiver(e->m_Args[0], Type::Compose(Type::Form::SharedReference, atomic->m_Type));
    if (aborted()) {
        return false;
    }
    for (size_t i = 1; i <= op->values; ++i) {
        expression(e->m_Args[i], value);
        if (aborted()) {
            return false;
        }
    }
    std::string orders = "seq_cst";
    if (is_explicit) {
        const std::string_view role = op->name == "load"    ? "load"
                                      : op->name == "store" ? "store"
                                                            : "rmw";
        orders = atomic_order(e->m_Args[1 + op->values], role);
        if (aborted()) {
            return false;
        }
        if (op->orders == 2) {
            orders.append(",").append(atomic_order(e->m_Args[2 + op->values], "failure"));
            if (aborted()) {
                return false;
            }
        }
        e->m_Args.resize(1 + op->values); // constant cases: nothing to evaluate
    } else if (op->orders == 2) {
        orders = "seq_cst,seq_cst";
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_LinkName = orders;
    e->m_CastType = value;
    e->m_IsPlace = false;
    if (op->name == "store") {
        e->m_Type = Type{"void"};
    } else if (op->orders == 2) {
        e->m_Type = ResolveLocalType(program, unit, scopes, Type::Result(value, value), e->m_Span);
        if (aborted()) {
            return false;
        }
    } else {
        e->m_Type = value;
    }
    e->m_Text = std::string("atomic.").append(op->name);
    return true;
}
// `atomic::fence(.acquire)` / `atomic::compiler_fence(.seq_cst)`; false for any other call.
// H4.2b (D867): also the bare `fence(..)` after `import std::atomic::fence;`.
bool Checker::atomic_fence(E& e) {
    if (scopes.HasLocalRoot(e->m_Text)) {
        return false;
    }
    std::string name;
    if (const auto local = functions.find(e->m_Text);
        local != functions.end() && e->m_Text.find('.') == std::string::npos) {
        if (program.BuiltinFamily(*local->second) != BuiltinFamily::Atomic) {
            return false;
        }
        name = local->second->m_Name;
    } else {
        const auto selected = FindModuleMember(program, unit, e->m_Text);
        if (!selected || program.BuiltinFamily(*selected->first, selected->second) !=
                             BuiltinFamily::Atomic) {
            return false;
        }
        name = selected->second;
    }
    if (e->m_TypeArgs || e->m_Args.size() != 1) {
        fail_nonthrowing(s, "E0127", name + " takes one argument: the MemoryOrder", e->m_Span);
        return false;
    }
    e->m_LinkName = atomic_order(e->m_Args[0], "fence");
    if (aborted()) {
        return false;
    }
    e->m_Args.clear();
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "atomic." + name;
    e->m_Type = Type{"void"};
    e->m_IsPlace = false;
    return true;
}
// Built-in array/view methods: `len()` gives usize; `slice(start, end)` gives a view that is
// mutable when the receiver is a mutable reference (the checker refines this by expectation).
std::optional<Type> Checker::array_method(const Type& receiver, const std::string& name) {
    auto viewed = receiver;
    while (viewed.Reference() || viewed.m_Form == Type::Form::Owner) {
        viewed = *viewed.m_Element;
    }
    auto type = receiver;
    while (type.Reference() || type.m_Form == Type::Form::Owner) {
        type = *type.m_Element;
    }
    if (type.m_Form != Type::Form::Array) {
        return {};
    }
    if (name == "len") {
        return Type{"usize"};
    }
    if (name == "slice") {
        return Type::Compose(receiver.m_Form == Type::Form::MutableReference ? Type::Form::MutableReference
                                                                     : Type::Form::SharedReference,
                             Type::Array(*type.m_Element, Type::k_Unsized));
    }
    // H2.2c (D573): a view's data pointer (checked where the call is, raw_view callers).
    if (receiver.Slice() && (name == "as_ptr" || name == "as_mut_ptr")) {
        return Type::Compose(name == "as_ptr" ? Type::Form::ConstPointer : Type::Form::Pointer,
                             *type.m_Element);
    }
    return {};
}
std::optional<Checker::PointerMethodInfo> Checker::pointer_method_info(const std::string& name) {
    using O = PointerOperand;
    static const std::map<std::string, PointerMethodInfo, std::less<>> table{
        {"add", {true, true, O::Count}},
        {"sub", {true, true, O::Count}},
        {"offset", {true, true, O::Offset}},
        {"wrapping_add", {false, true, O::Count}},
        {"wrapping_sub", {false, true, O::Count}},
        {"wrapping_offset", {false, true, O::Offset}},
        {"diff", {true, true, O::Origin}},
        {"addr", {false, false, O::None}},
        {"with_addr", {false, false, O::Address}},
        {"expose_provenance", {false, false, O::None}},
        {"cast", {false, false, O::None}},
        {"cast_mut", {false, false, O::None}},
        {"cast_const", {false, false, O::None}},
        // H2.2b access (spec 15 Raw memory rule 3): all unsafe, all need a sized pointee.
        {"read", {true, true, O::None}},
        {"read_unaligned", {true, true, O::None}},
        {"read_volatile", {true, true, O::None}},
        {"write", {true, true, O::Value}},
        {"write_unaligned", {true, true, O::Value}},
        {"write_volatile", {true, true, O::Value}},
        {"drop_in_place", {true, true, O::None}},
    };
    const auto found = table.find(name);
    return found == table.end() ? std::nullopt : std::optional{found->second};
}
// The result type of `receiver.name(..)` (receiver a pointer, name in the table); nothing
// when it depends on a missing or wrong `cast<U>` argument or a wrong cast direction.
std::optional<Type> Checker::pointer_method_type(const Type& receiver, const std::string& name,
                                        const TypeArguments* type_args) {
    if (name == "add" || name == "sub" || name == "offset") {
        return receiver;
    }
    if (name.starts_with("wrapping_") || name == "with_addr") {
        return Type::Compose(Type::Form::Optional, receiver);
    }
    if (name == "diff") {
        return Type{"isize"};
    }
    if (name.starts_with("read")) {
        return *receiver.m_Element;
    }
    if (name.starts_with("write") || name == "drop_in_place") {
        return Type{"void"};
    }
    if (name == "addr" || name == "expose_provenance") {
        return Type{"usize"};
    }
    if (name == "cast") {
        if (!type_args || type_args->size() != 1 || (*type_args)[0].m_Value) {
            return {};
        }
        // RF1.k (Rhift F-014): resolve `U*` as a whole, so a `c opaque` U is a pointee
        // (forming `U*` needs no size), not a refused value type (E0607).
        auto out = ResolveLocalType(program, unit, scopes, Type::Compose(receiver.m_Form, (*type_args)[0].m_Type),
                                    (*type_args)[0].m_Span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (name == "cast_mut" && receiver.m_Form == Type::Form::ConstPointer) {
        return Type::Compose(Type::Form::Pointer, *receiver.m_Element);
    }
    if (name == "cast_const" && receiver.m_Form == Type::Form::Pointer) {
        return Type::Compose(Type::Form::ConstPointer, *receiver.m_Element);
    }
    return {};
}
void Checker::pointer_method(E& e) {
    const auto info = *pointer_method_info(e->m_Text);
    expression(e->m_Args[0]);
    if (aborted()) {
        return;
    }
    const Type receiver_type = e->m_Args[0]->m_Type;
    if (!receiver_type.Pointer()) {
        fail_nonthrowing(s, "E0102", "'" + e->m_Text + "' is a pointer method", e->m_Span);
        return;
    }
    const bool access = e->m_Text.starts_with("read") || e->m_Text.starts_with("write") ||
                        e->m_Text == "drop_in_place";
    if (info.unsafe && unsafe_depth == 0) {
        record_stop(
            s, diagnostic_rules::error(
                   s, diagnostic_rules::missing_unsafe, e->m_Span,
                   "'p." + e->m_Text + "' requires an `unsafe { }` block (" +
                       (access              ? std::string("p must point to a live, initialized value")
                        : e->m_Text == "diff" ? std::string("both pointers must be in one allocation")
                                            : "the result must stay inside one allocation; wrapping_" +
                                                  e->m_Text + " is the safe form") +
                       ")",
                   "unsafe-operation",
                   "Verify the operation's safety requirements before introducing an unsafe block."));
        return;
    }
    if (access && !e->m_Text.starts_with("read") && receiver_type.m_Form != Type::Form::Pointer) {
        fail_nonthrowing(s, "E0102",
                         "'" + e->m_Text +
                             "' writes through the pointer; it needs a `T*`, not `const T*` "
                             "(cast_mut() if the memory is mutable)",
                         e->m_Span);
        return;
    }
    // H2.2b slice 2 (D663): every sized pointee reads / writes, aggregates and owners too
    // (read = bitwise move out, write = no drop of the old value, A15 / A16); an unsized
    // array pointee never forms (E0102 "unsized arrays exist only behind views").
    if (e->m_TypeArgs && e->m_Text != "cast") {
        fail_nonthrowing(s, "E0127",
                         "'" + e->m_Text + "' is not generic; drop the type arguments", e->m_Span);
        return;
    }
    const size_t want = info.operand == PointerOperand::None ? 1 : 2;
    if (e->m_Args.size() != want) {
        fail_nonthrowing(s, "E0127",
                         e->m_Text + (want == 1 ? "() takes no arguments" : "() takes one argument"),
                         e->m_Span);
        return;
    }
    const Type& pointee = *receiver_type.m_Element;
    if (const auto opaque = program.m_Structures->find(pointee.m_Name);
        pointee.m_Form == Type::Form::Named && opaque != program.m_Structures->end() &&
        opaque->second->m_COpaque && (access || info.arithmetic)) {
        // R6a.7 slice 3: a `c opaque` pointee has no size: no read / write / arithmetic.
        fail_nonthrowing(s, "E0607",
                         "'" + e->m_Text + "' needs a sized pointee; c opaque type '" +
                             opaque->second->m_Name + "' has no size or value",
                         e->m_Span);
        return;
    }
    if (PointerReadMethod(e->m_Text) && StoresBorrow(pointee)) {
        fail_nonthrowing(s, "E0102",
                         "'" + e->m_Text + "' copies `" + display_type(pointee) +
                             "` out of raw memory with no lifetime; a pointee holding a borrow cannot "
                             "be read; reborrow the pointee with `&*p` instead",
                         e->m_Span);
        return;
    }
    if (info.arithmetic && pointee == Type{"void"}) {
        fail_nonthrowing(s, "E0102",
                         std::string(access ? "'" + e->m_Text + "' needs a sized pointee to access"
                                            : "pointer arithmetic needs a sized pointee") +
                             "; cast `void*` with cast<u8>() first",
                         e->m_Span);
        return;
    }
    switch (info.operand) {
    case PointerOperand::Count:
    case PointerOperand::Address:
        expression(e->m_Args[1], Type{"usize"});
        break;
    case PointerOperand::Offset:
        expression(e->m_Args[1], Type{"isize"});
        break;
    case PointerOperand::Origin:
        expression(e->m_Args[1], Type::Compose(Type::Form::ConstPointer, pointee));
        break;
    case PointerOperand::Value:
        expression(e->m_Args[1], pointee);
        break;
    case PointerOperand::None:
        break;
    }
    if (aborted()) {
        return;
    }
    auto method_type = pointer_method_type(receiver_type, e->m_Text, e->m_TypeArgs.get());
    if (aborted()) {
        return;
    }
    if (!method_type) {
        if (e->m_Text == "cast") {
            fail_nonthrowing(s, e->m_TypeArgs && e->m_TypeArgs->size() == 1 ? "E0102" : "E0127",
                             "cast takes one type argument: p.cast<U>()", e->m_Span);
            return;
        }
        fail_nonthrowing(
            s, "E0102",
            e->m_Text == "cast_mut"
                ? "cast_mut() turns a `const T*` into `T*`; this pointer is already `T*`"
                : "cast_const() turns a `T*` into `const T*`; this pointer is already const",
            e->m_Span);
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Type = *method_type;
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
}
// R6a.7 slice 3: the `c enum` a path prefix names (`Status`, `m::Status`), else null. No
// failure on a non-type prefix (`local.field`), so Name checking may ask first.
const Structure* Checker::c_enum_named(const std::string& name) {
    if (name.empty() || scopes.HasLocalRoot(name)) {
        return nullptr;
    }
    const Module* target = &module;
    auto member = name;
    if (auto selected = FindModuleMember(program, unit, name)) {
        target = selected->first;
        member = selected->second;
    } else if (name.find('.') != std::string::npos) {
        return nullptr;
    }
    auto found = program.m_Structures->find(target->m_Name + '.' + member);
    if (found == program.m_Structures->end() || !found->second->m_CEnum) {
        return nullptr;
    }
    return found->second;
}
// The constant `E.member` (or `.member` against an expected E) of a c enum, else null.
std::pair<const Structure*, const Structure::CEnumMember*>
Checker::c_enum_member(const std::string& text, ExpectedType expected) {
    const auto dot = text.find_last_of('.');
    if (dot == std::string::npos) {
        return {};
    }
    const Structure* d = nullptr;
    if (dot == 0) {
        if (expected) {
            if (auto found = program.m_Structures->find(expected->m_Name);
                found != program.m_Structures->end() && found->second->m_CEnum) {
                d = found->second;
            }
        }
    } else {
        d = c_enum_named(text.substr(0, dot));
    }
    if (!d) {
        return {};
    }
    for (const auto& member : d->m_CEnumMembers) {
        if (member.m_Name == text.substr(dot + 1)) {
            return {d, &member};
        }
    }
    return {d, nullptr};
}
// The member's value as a checked literal of the representation (sign kept as a unary).
E Checker::c_enum_literal(const Structure::CEnumMember& member, Span span) {
    auto value = make_expr();
    value->m_Kind = Expr::Kind::Integer;
    value->m_Span = span;
    const bool negative = member.m_Value.starts_with('-');
    value->m_Text = negative ? member.m_Value.substr(1) : member.m_Value;
    if (!negative) {
        return value;
    }
    auto unary = make_expr();
    unary->m_Kind = Expr::Kind::Unary;
    unary->m_Text = "-";
    unary->m_Span = span;
    unary->m_Args.push_back(std::move(value));
    return unary;
}
// `E.member` -> the identity "distinct_repr" over its literal (type E), like E.from_raw(v).
bool Checker::c_enum_constant(E& e, ExpectedType expected) {
    const auto [d, member] = c_enum_member(e->m_Text, expected);
    if (!d) {
        return false;
    }
    if (!member) {
        fail_nonthrowing(s, "E0100",
                         "c enum '" + d->m_Name + "' has no constant '" +
                             e->m_Text.substr(e->m_Text.find_last_of('.') + 1) + "'",
                         e->m_Span);
        return false;
    }
    if (d->m_ModuleName != module.m_Name && !d->m_PublicSymbol) {
        fail_nonthrowing(s, "E0111", "c enum '" + d->m_Name + "' is private", e->m_Span);
        return false;
    }
    auto literal = c_enum_literal(*member, e->m_Span);
    expression(literal, d->m_Fields[0].m_Type);
    if (aborted()) {
        return false;
    }
    const auto dot = e->m_Text.find_last_of('.');
    if (dot == 0) {
        if (const auto info = FindDeprecation(d->m_Annotations)) {
            EmitDeprecationWarning(program, unit, s, e->m_Span, d->m_Name, *info, d);
        }
    }
    e->m_Type = dot == 0 ? *expected
                       : ResolveType(program, unit, Type{e->m_Text.substr(0, dot)}, e->m_Span);
    if (aborted()) {
        return false;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "distinct_repr";
    e->m_Args.clear();
    e->m_Args.push_back(std::move(literal));
    e->m_IsPlace = false;
    e->m_MutablePlace = false;
    return true;
}
// H3.1c (D-C63): `D.from_repr(t)` -> D and `d.repr()` -> T, the only conversions of a
// `distinct D: T`. Both become the identity Expr::Kind::PointerMethod "distinct_repr" (args =
// {operand}): D lowers to T, so lowering passes the value through.
// The type a `D.from_repr(..)` / `d.repr()` call has (hint), else nullopt.
// R6a.7 slice 3: a `c enum` also spells them `E.from_raw(t)` / `e.raw()` (spec 14); the
// suffix length of a builder call `D.from_repr` / `D.from_raw`, else 0 (raw = c enum only).
size_t Checker::from_suffix(std::string_view text, bool& raw) {
    static constexpr std::string_view repr = ".from_repr", from_raw = ".from_raw";
    raw = text.ends_with(from_raw);
    return text.ends_with(repr) ? repr.size() : raw ? from_raw.size() : 0;
}
size_t Checker::read_suffix(std::string_view text, bool& raw) {
    static constexpr std::string_view repr = ".repr", read_raw = ".raw";
    raw = text.ends_with(read_raw);
    return text.ends_with(repr) ? repr.size() : raw ? read_raw.size() : 0;
}
bool Checker::conversion_fits(const Structure* d, bool raw) {
    return d && (!raw || d->m_CEnum);
}
// `S.b.raw()` / `S.b.repr()`: the call path is a c enum constant plus the read suffix, so
// the receiver is the constant, not a module alias (a local root is the usual receiver).
// RF1.j (F-013): a Call `E.v.m` / `q::E.v.m` whose `E.v` is a payload-less variant of a
// (non-generic) enum or a `c enum` member, and no function has that name.
bool Checker::payloadless_variant_receiver(const Expr& e) {
    if (e.m_TypeArgs || scopes.HasLocalRoot(e.m_Text) || functions.contains(e.m_Text)) {
        return false;
    }
    const auto last = e.m_Text.find_last_of('.');
    if (last == std::string::npos || last == 0) {
        return false;
    }
    const auto prefix = e.m_Text.substr(0, last);
    const auto tag_dot = prefix.find_last_of('.');
    if (tag_dot == std::string::npos || tag_dot == 0) {
        return false;
    }
    size_t boundary = 0;
    for (size_t i = 0; i < e.m_ModuleSegments; ++i) {
        boundary = e.m_Text.find('.', boundary + (i == 0 ? 0 : 1));
    }
    if (e.m_ModuleSegments && tag_dot <= boundary) {
        return false; // `q::v.m`: the variant needs its enum
    }
    if (c_enum_member(prefix, {}).first) {
        return true; // `vk::Bits.B.raw()`, `Bits.B.m()`
    }
    const auto* enumeration = enum_named(prefix.substr(0, tag_dot), e.m_Span);
    if (aborted() || !enumeration || !enumeration->m_Generics.empty()) {
        return false;
    }
    const auto tag = prefix.substr(tag_dot + 1);
    return std::ranges::any_of(enumeration->m_Variants, [&](const auto& v) {
        return v.m_Name == tag && v.m_Fields.empty() && !v.m_Inactive;
    });
}
// Both `q::C.m(..)` and `C.m(..)` after an item import call m on the constant.
// Explicit arguments can belong to m, but a constant cannot take type arguments.
bool Checker::imported_constant_receiver(const Expr& e) {
    const auto last = e.m_Text.find_last_of('.');
    if (last == std::string::npos || last == 0 || e.m_TypeArgsOnType ||
        functions.contains(e.m_Text)) {
        return false;
    }
    const auto receiver = e.m_Text.substr(0, last);
    if (!e.m_ModuleSegments) {
        const auto item = unit.m_ImportedSymbols.find(receiver);
        return item != unit.m_ImportedSymbols.end() &&
               item->second.m_Kind == Unit::ImportedSymbol::Kind::Constant && !scopes.HasLocalRoot(e.m_Text) &&
               !static_bound_param(e.m_Text);
    }
    if (static_cast<size_t>(std::ranges::count(receiver, '.')) != e.m_ModuleSegments) {
        return false; // The method must follow a dot, not another module separator.
    }
    const auto selected = FindModuleMember(program, unit, receiver);
    if (!selected || !selected->first->m_ConstantIndex ||
        selected->second.find('.') != std::string::npos) {
        return false;
    }
    return LookupConstantOrAbort(*selected->first, selected->second) !=
           nullptr;
}
bool Checker::constant_receiver(const std::string& text) {
    bool raw = false;
    const auto suffix = read_suffix(text, raw);
    return suffix && text.size() > suffix && !scopes.HasLocalRoot(text) &&
           c_enum_member(text.substr(0, text.size() - suffix), {}).first;
}
std::optional<Type> Checker::distinct_conversion_type(const Expr& e) {
    bool raw = false;
    if (const auto from = from_suffix(e.m_Text, raw); e.m_Kind == Expr::Kind::Call && !e.m_TypeArgs &&
                                                    from && !scopes.HasLocalRoot(e.m_Text) &&
                                                    !functions.contains(e.m_Text)) {
        Type d =
            ResolveType(program, unit, Type{e.m_Text.substr(0, e.m_Text.size() - from)}, e.m_Span);
        if (aborted()) {
            return std::nullopt;
        }
        if (conversion_fits(DistinctStructure(program, d), raw)) {
            return d;
        }
        if (raw && BackedEnumeration(program, d)) {
            return Type::Compose(Type::Form::Optional, d);
        }
        return std::nullopt;
    }
    std::optional<Type> receiver;
    if (const auto repr = read_suffix(e.m_Text, raw);
        e.m_Kind == Expr::Kind::Call && e.m_Args.empty() && repr &&
        (scopes.HasLocalRoot(e.m_Text) || constant_receiver(e.m_Text) ||
         (raw && payloadless_variant_receiver(e)))) {
        if (aborted()) {
            return std::nullopt;
        }
        auto object = make_expr();
        object->m_Kind = Expr::Kind::Name;
        object->m_Text = e.m_Text.substr(0, e.m_Text.size() - repr);
        object->m_ModuleSegments = e.m_ModuleSegments; // RF1.j `vk::E.V.raw()`
        object->m_Span = e.m_Span;
        receiver = hint_uncached(object);
    } else if (e.m_Kind == Expr::Kind::MethodCall && (e.m_Text == "repr" || e.m_Text == "raw") &&
               e.m_Args.size() == 1) {
        raw = e.m_Text == "raw";
        receiver = hint(e.m_Args[0]);
    }
    if (aborted() || !receiver) {
        return std::nullopt;
    }
    const Type recv_base = receiver->Reference() ? *receiver->m_Element : *receiver;
    if (const auto* d = DistinctStructure(program, recv_base); conversion_fits(d, raw)) {
        return d->m_Fields[0].m_Type;
    }
    if (raw) {
        if (const auto* backed = BackedEnumeration(program, recv_base)) {
            return *backed->m_ReprType;
        }
    }
    return std::nullopt;
}
bool Checker::distinct_conversion(E& e) {
    bool raw = false;
    if (const auto from = from_suffix(e->m_Text, raw); e->m_Kind == Expr::Kind::Call && !e->m_TypeArgs &&
                                                     from && !scopes.HasLocalRoot(e->m_Text) &&
                                                     !functions.contains(e->m_Text)) {
        const Type d = ResolveType(program, unit,
                                    Type{e->m_Text.substr(0, e->m_Text.size() - from)}, e->m_Span);
        if (aborted()) {
            return false;
        }
        if (const auto* backed = raw ? BackedEnumeration(program, d) : nullptr) {
            if (backed->m_ModuleName != module.m_Name && !backed->m_PublicSymbol) {
                fail_nonthrowing(s, "E0111", "enum '" + backed->m_Name + "' is private", e->m_Span);
                return false;
            }
            if (e->m_Args.size() != 1) {
                fail_nonthrowing(s, "E0127",
                                 e->m_Text + " takes one " + display_type(*backed->m_ReprType) +
                                     " value",
                                 e->m_Span);
                return false;
            }
            expression(e->m_Args[0], *backed->m_ReprType);
            if (aborted()) {
                return false;
            }
            e->m_Type = Type::Compose(Type::Form::Optional, d);
            e->m_Kind = Expr::Kind::PointerMethod;
            e->m_Text = "enum_from_raw";
            e->m_CastType = d;
            e->m_IsPlace = false;
            return true;
        }
        const auto* target = DistinctStructure(program, d);
        if (!conversion_fits(target, raw)) {
            return false;
        }
        if (target->m_ModuleName != module.m_Name && !target->m_PublicSymbol) {
            fail_nonthrowing(s, "E0111", "distinct type '" + target->m_Name + "' is private",
                             e->m_Span);
            return false;
        }
        if (e->m_Args.size() != 1) {
            fail_nonthrowing(s, "E0127",
                             e->m_Text + " takes one " + display_type(target->m_Fields[0].m_Type) +
                                 " value",
                             e->m_Span);
            return false;
        }
        expression(e->m_Args[0], target->m_Fields[0].m_Type);
        if (aborted()) {
            return false;
        }
        e->m_Type = d;
    } else if (e->m_Kind == Expr::Kind::MethodCall && (e->m_Text == "repr" || e->m_Text == "raw") &&
               !e->m_Args.empty()) {
        const auto receiver = hint(e->m_Args[0]);
        if (aborted() || !receiver) {
            return false;
        }
        const Type recv_base = receiver->Reference() ? *receiver->m_Element : *receiver;
        if (e->m_Text == "raw") {
            if (const auto* backed = BackedEnumeration(program, recv_base)) {
                if (e->m_Args.size() != 1) {
                    fail_nonthrowing(s, "E0127", "raw() takes no arguments", e->m_Span);
                    return false;
                }
                expression(e->m_Args[0]);
                if (aborted()) {
                    return false;
                }
                dereference(e->m_Args[0]);
                if (aborted()) {
                    return false;
                }
                e->m_Type = *backed->m_ReprType;
                e->m_Kind = Expr::Kind::PointerMethod;
                e->m_Text = "distinct_repr";
                e->m_IsPlace = false;
                return true;
            }
        }
        const auto* target = DistinctStructure(program, recv_base);
        if (!conversion_fits(target, e->m_Text == "raw")) {
            return false;
        }
        if (e->m_Args.size() != 1) {
            fail_nonthrowing(s, "E0127", e->m_Text + "() takes no arguments", e->m_Span);
            return false;
        }
        expression(e->m_Args[0]); // a Copy value (the declaration requires a Copy T)
        if (aborted()) {
            return false;
        }
        dereference(e->m_Args[0]);
        if (aborted()) {
            return false;
        }
        e->m_Type = target->m_Fields[0].m_Type;
    } else {
        return false;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "distinct_repr";
    e->m_IsPlace = false;
    return true;
}
// `X.eq(a, b)` may be a backed enum's static eq only when `X` can name a type: a module
// function (`slice::eq(..)`, member without a dot) is an ordinary call, and resolving its
// module alias as a type would fail E0100.
bool Checker::static_eq_candidate(const E& e) {
    if (!e->m_Text.ends_with(".eq") || e->m_Text.size() <= 3 || e->m_TypeArgs ||
        scopes.HasLocalRoot(e->m_Text) || functions.contains(e->m_Text)) {
        return false;
    }
    const auto member = FindModuleMember(program, unit, e->m_Text);
    return !member || member->second.find('.') != std::string::npos;
}
bool Checker::backed_enum_eq_method(E& e) {
    const Enumeration* backed = nullptr;
    Type enum_type;
    if (e->m_Kind == Expr::Kind::MethodCall && e->m_Text == "eq" && !e->m_Args.empty()) {
        const auto receiver = hint(e->m_Args[0]);
        if (aborted() || !receiver) {
            return false;
        }
        Type base = *receiver;
        while (base.Reference()) {
            base = *base.m_Element;
        }
        backed = BackedEnumeration(program, base);
        if (!backed || enum_method(base, "eq", e->m_Span) || aborted() ||
            impl_method(base, "eq", e->m_Span, true) || aborted()) {
            return false;
        }
        enum_type = base;
        if (e->m_Args.size() != 2) {
            fail_nonthrowing(s, "E0127",
                             "eq() takes one &" + display_type(enum_type) + " argument", e->m_Span);
            return false;
        }
        expression(e->m_Args[0]);
        if (aborted()) {
            return false;
        }
        dereference(e->m_Args[0]);
        if (aborted()) {
            return false;
        }
        coerce(e->m_Args[0], enum_type);
        if (aborted()) {
            return false;
        }
        expression(e->m_Args[1], Type::Compose(Type::Form::SharedReference, enum_type));
        if (aborted()) {
            return false;
        }
        if (!e->m_Args[1]->m_Type.Reference()) {
            fail_nonthrowing(s, "E0102", "eq() argument must be &" + display_type(enum_type),
                             e->m_Args[1]->m_Span);
            return false;
        }
        dereference(e->m_Args[1]);
        if (aborted()) {
            return false;
        }
        coerce(e->m_Args[1], enum_type);
        if (aborted()) {
            return false;
        }
    } else if (e->m_Kind == Expr::Kind::Call && static_eq_candidate(e)) {
        const Type d =
            ResolveType(program, unit, Type{e->m_Text.substr(0, e->m_Text.size() - 3)}, e->m_Span);
        if (aborted()) {
            return false;
        }
        backed = BackedEnumeration(program, d);
        if (!backed || enum_method(d, "eq", e->m_Span) || aborted() ||
            impl_method(d, "eq", e->m_Span, true) || aborted()) {
            return false;
        }
        enum_type = d;
        if (backed->m_ModuleName != module.m_Name && !backed->m_PublicSymbol) {
            fail_nonthrowing(s, "E0111", "enum '" + backed->m_Name + "' is private", e->m_Span);
            return false;
        }
        if (e->m_Args.size() != 2) {
            fail_nonthrowing(s, "E0127",
                             e->m_Text + " takes two &" + display_type(enum_type) + " arguments",
                             e->m_Span);
            return false;
        }
        for (auto& arg : e->m_Args) {
            expression(arg, Type::Compose(Type::Form::SharedReference, enum_type));
            if (aborted()) {
                return false;
            }
            if (!arg->m_Type.Reference()) {
                fail_nonthrowing(s, "E0102", e->m_Text + " expects &" + display_type(enum_type),
                                 arg->m_Span);
                return false;
            }
            dereference(arg);
            if (aborted()) {
                return false;
            }
            coerce(arg, enum_type);
            if (aborted()) {
                return false;
            }
        }
    } else {
        return false;
    }
    for (auto& arg : e->m_Args) {
        auto wrapped = make_expr();
        wrapped->m_Kind = Expr::Kind::PointerMethod;
        wrapped->m_Text = "distinct_repr";
        wrapped->m_Span = arg->m_Span;
        wrapped->m_Type = *backed->m_ReprType;
        wrapped->m_Args.push_back(std::move(arg));
        arg = std::move(wrapped);
    }
    e->m_Kind = Expr::Kind::Binary;
    e->m_Text = "==";
    e->m_Type = Type{"bool"};
    e->m_IsPlace = false;
    return true;
}

}  // namespace Agni
