#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace crux {

// H4.2 (history.md#memory-model B, D-H4.3): `Atomic<T>` from std::atomic (an instance), or
// null.
const Structure* Checker::atomic_structure(const Type& type) const {
    const Type* viewed = &type;
    while (viewed->reference() || viewed->form == Type::Owner) {
        viewed = viewed->element.get();
    }
    if (viewed->form != Type::Named) {
        return nullptr;
    }
    const auto found = program.structures->find(viewed->name.str());
    if (found == program.structures->end()) {
        return nullptr;
    }
    const Structure* atomic = found->second;
    if (!program.is_lang_item(LangItem::Atomic, atomic) || atomic->instance_args.size() != 1) {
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
    const Type& value = atomic->instance_args[0];
    if (op->name == "store") {
        return Type{"void"};
    }
    if (op->orders == 2) {
        auto out = ResolveLocalType(program, unit, scopes, Type::result(value, value), span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    return value;
}
// The type `MemoryOrder` (std::atomic), loaded whenever Atomic<T> / a fence is in use.
Type Checker::memory_order_type(Span span) const {
    if (const auto* order = program.lang_enum(LangItem::MemoryOrder)) {
        return order->type;
    }
    // Private helper called only from non-const atomic_order.
    const_cast<Checker*>(this)->fail_nonthrowing(
        s, "E0801", "atomic ordering requires the shipped MemoryOrder declaration", span);
    return Type{};
}
// E0861: an ordering argument must be a `MemoryOrder` case written at the call
// (`.acquire`, `MemoryOrder.acquire`) and valid for the operation (`role`).
std::string Checker::atomic_order(E& arg, std::string_view role) {
    const Type order_type = memory_order_type(arg->span);
    if (aborted()) {
        return {};
    }
    expression(arg, order_type);
    if (aborted()) {
        return {};
    }
    std::string name;
    if (arg->kind == Expr::Variant && arg->args.empty()) {
        const auto dot = arg->text.find_last_of('.');
        name = dot == std::string::npos ? arg->text : arg->text.substr(dot + 1);
    }
    if (name.empty()) {
        fail_nonthrowing(s, "E0861",
                         "a memory order must be a constant `MemoryOrder` case written at the call "
                         "(`.acquire`), not a computed value",
                         arg->span);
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
                         arg->span);
        return {};
    }
    return name;
}
// E0860: only lock-free atomics exist (spec 12 Atomics rule 2, history.md#memory-model B
// table). The type check runs where an `Atomic<T>` instance is made (`AtomicLockFree`), so
// the operation check only has the operation / T match left.
void Checker::atomic_width(const Type& value, const AtomicOperation& op, Span span) {
    if (value.form == Type::Parameter) {
        return; // a generic body: each instance is checked at its own calls
    }
    const bool pointer = value.pointer() || value.null_niche(); // H4.2c: `T*?` too
    const bool flag = value.form == Type::Named && value.name.str() == "bool";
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
// `a.load()`, `a.store_explicit(v, .release)`, ..: rewritten to Expr::PointerMethod
// `atomic.<op>` (args = `&Atomic<T>` + the values, link_name = the orderings `a[,b]`,
// cast_type = T); false when `e` is no Atomic<T> method.
bool Checker::atomic_method(E& e) {
    bool is_explicit = false;
    const AtomicOperation* op = find_atomic_method(e->text, is_explicit);
    if (!op) {
        return false;
    }
    const auto receiver_hint = hint(e->args[0]);
    if (aborted()) {
        return false;
    }
    const Structure* atomic = receiver_hint ? atomic_structure(*receiver_hint) : nullptr;
    if (!atomic) {
        return false;
    }
    const Type value = atomic->instance_args[0];
    const size_t want = 1 + op->values + (is_explicit ? op->orders : 0);
    if (e->type_args) {
        fail_nonthrowing(s, "E0127",
                         std::string(e->text).append(" is not generic; drop the type arguments"),
                         e->span);
        return false;
    }
    if (e->args.size() != want) {
        fail_nonthrowing(s, "E0127",
                         std::string(e->text)
                             .append(" takes ")
                             .append(std::to_string(want - 1))
                             .append(want == 2 ? " argument" : " arguments"),
                         e->span);
        return false;
    }
    atomic_width(value, *op, e->span);
    if (aborted()) {
        return false;
    }
    expression(e->args[0]);
    if (aborted()) {
        return false;
    }
    receiver(e->args[0], Type::compose(Type::SharedReference, atomic->type));
    if (aborted()) {
        return false;
    }
    for (size_t i = 1; i <= op->values; ++i) {
        expression(e->args[i], value);
        if (aborted()) {
            return false;
        }
    }
    std::string orders = "seq_cst";
    if (is_explicit) {
        const std::string_view role = op->name == "load"    ? "load"
                                      : op->name == "store" ? "store"
                                                            : "rmw";
        orders = atomic_order(e->args[1 + op->values], role);
        if (aborted()) {
            return false;
        }
        if (op->orders == 2) {
            orders.append(",").append(atomic_order(e->args[2 + op->values], "failure"));
            if (aborted()) {
                return false;
            }
        }
        e->args.resize(1 + op->values); // constant cases: nothing to evaluate
    } else if (op->orders == 2) {
        orders = "seq_cst,seq_cst";
    }
    e->kind = Expr::PointerMethod;
    e->link_name = orders;
    e->cast_type = value;
    e->is_place = false;
    if (op->name == "store") {
        e->type = Type{"void"};
    } else if (op->orders == 2) {
        e->type = ResolveLocalType(program, unit, scopes, Type::result(value, value), e->span);
        if (aborted()) {
            return false;
        }
    } else {
        e->type = value;
    }
    e->text = std::string("atomic.").append(op->name);
    return true;
}
// `atomic::fence(.acquire)` / `atomic::compiler_fence(.seq_cst)`; false for any other call.
// H4.2b (D867): also the bare `fence(..)` after `import std::atomic::fence;`.
bool Checker::atomic_fence(E& e) {
    if (scopes.HasLocalRoot(e->text)) {
        return false;
    }
    std::string name;
    if (const auto local = functions.find(e->text);
        local != functions.end() && e->text.find('.') == std::string::npos) {
        if (program.builtin_family(*local->second) != BuiltinFamily::Atomic) {
            return false;
        }
        name = local->second->name;
    } else {
        const auto selected = FindModuleMember(program, unit, e->text);
        if (!selected || program.builtin_family(*selected->first, selected->second) !=
                             BuiltinFamily::Atomic) {
            return false;
        }
        name = selected->second;
    }
    if (e->type_args || e->args.size() != 1) {
        fail_nonthrowing(s, "E0127", name + " takes one argument: the MemoryOrder", e->span);
        return false;
    }
    e->link_name = atomic_order(e->args[0], "fence");
    if (aborted()) {
        return false;
    }
    e->args.clear();
    e->kind = Expr::PointerMethod;
    e->text = "atomic." + name;
    e->type = Type{"void"};
    e->is_place = false;
    return true;
}
// Built-in array/view methods: `len()` gives usize; `slice(start, end)` gives a view that is
// mutable when the receiver is a mutable reference (the checker refines this by expectation).
std::optional<Type> Checker::array_method(const Type& receiver, const std::string& name) {
    auto viewed = receiver;
    while (viewed.reference() || viewed.form == Type::Owner) {
        viewed = *viewed.element;
    }
    auto type = receiver;
    while (type.reference() || type.form == Type::Owner) {
        type = *type.element;
    }
    if (type.form != Type::Array) {
        return {};
    }
    if (name == "len") {
        return Type{"usize"};
    }
    if (name == "slice") {
        return Type::compose(receiver.form == Type::MutableReference ? Type::MutableReference
                                                                     : Type::SharedReference,
                             Type::array(*type.element, Type::unsized));
    }
    // H2.2c (D573): a view's data pointer (checked where the call is, raw_view callers).
    if (receiver.slice() && (name == "as_ptr" || name == "as_mut_ptr")) {
        return Type::compose(name == "as_ptr" ? Type::ConstPointer : Type::Pointer,
                             *type.element);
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
        return Type::compose(Type::Optional, receiver);
    }
    if (name == "diff") {
        return Type{"isize"};
    }
    if (name.starts_with("read")) {
        return *receiver.element;
    }
    if (name.starts_with("write") || name == "drop_in_place") {
        return Type{"void"};
    }
    if (name == "addr" || name == "expose_provenance") {
        return Type{"usize"};
    }
    if (name == "cast") {
        if (!type_args || type_args->size() != 1 || (*type_args)[0].value) {
            return {};
        }
        // RF1.k (Rhift F-014): resolve `U*` as a whole, so a `c opaque` U is a pointee
        // (forming `U*` needs no size), not a refused value type (E0607).
        auto out = ResolveLocalType(program, unit, scopes, Type::compose(receiver.form, (*type_args)[0].type),
                                    (*type_args)[0].span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (name == "cast_mut" && receiver.form == Type::ConstPointer) {
        return Type::compose(Type::Pointer, *receiver.element);
    }
    if (name == "cast_const" && receiver.form == Type::Pointer) {
        return Type::compose(Type::ConstPointer, *receiver.element);
    }
    return {};
}
void Checker::pointer_method(E& e) {
    const auto info = *pointer_method_info(e->text);
    expression(e->args[0]);
    if (aborted()) {
        return;
    }
    const Type receiver_type = e->args[0]->type;
    if (!receiver_type.pointer()) {
        fail_nonthrowing(s, "E0102", "'" + e->text + "' is a pointer method", e->span);
        return;
    }
    const bool access = e->text.starts_with("read") || e->text.starts_with("write") ||
                        e->text == "drop_in_place";
    if (info.unsafe && unsafe_depth == 0) {
        record_stop(
            s, diagnostic_rules::error(
                   s, diagnostic_rules::missing_unsafe, e->span,
                   "'p." + e->text + "' requires an `unsafe { }` block (" +
                       (access              ? std::string("p must point to a live, initialized value")
                        : e->text == "diff" ? std::string("both pointers must be in one allocation")
                                            : "the result must stay inside one allocation; wrapping_" +
                                                  e->text + " is the safe form") +
                       ")",
                   "unsafe-operation",
                   "Verify the operation's safety requirements before introducing an unsafe block."));
        return;
    }
    if (access && !e->text.starts_with("read") && receiver_type.form != Type::Pointer) {
        fail_nonthrowing(s, "E0102",
                         "'" + e->text +
                             "' writes through the pointer; it needs a `T*`, not `const T*` "
                             "(cast_mut() if the memory is mutable)",
                         e->span);
        return;
    }
    // H2.2b slice 2 (D663): every sized pointee reads / writes, aggregates and owners too
    // (read = bitwise move out, write = no drop of the old value, A15 / A16); an unsized
    // array pointee never forms (E0102 "unsized arrays exist only behind views").
    if (e->type_args && e->text != "cast") {
        fail_nonthrowing(s, "E0127",
                         "'" + e->text + "' is not generic; drop the type arguments", e->span);
        return;
    }
    const size_t want = info.operand == PointerOperand::None ? 1 : 2;
    if (e->args.size() != want) {
        fail_nonthrowing(s, "E0127",
                         e->text + (want == 1 ? "() takes no arguments" : "() takes one argument"),
                         e->span);
        return;
    }
    const Type& pointee = *receiver_type.element;
    if (const auto opaque = program.structures->find(pointee.name);
        pointee.form == Type::Named && opaque != program.structures->end() &&
        opaque->second->c_opaque && (access || info.arithmetic)) {
        // R6a.7 slice 3: a `c opaque` pointee has no size: no read / write / arithmetic.
        fail_nonthrowing(s, "E0607",
                         "'" + e->text + "' needs a sized pointee; c opaque type '" +
                             opaque->second->name + "' has no size or value",
                         e->span);
        return;
    }
    if (pointer_read_method(e->text) && stores_borrow(pointee)) {
        fail_nonthrowing(s, "E0102",
                         "'" + e->text + "' copies `" + display_type(pointee) +
                             "` out of raw memory with no lifetime; a pointee holding a borrow cannot "
                             "be read; reborrow the pointee with `&*p` instead",
                         e->span);
        return;
    }
    if (info.arithmetic && pointee == Type{"void"}) {
        fail_nonthrowing(s, "E0102",
                         std::string(access ? "'" + e->text + "' needs a sized pointee to access"
                                            : "pointer arithmetic needs a sized pointee") +
                             "; cast `void*` with cast<u8>() first",
                         e->span);
        return;
    }
    switch (info.operand) {
    case PointerOperand::Count:
    case PointerOperand::Address:
        expression(e->args[1], Type{"usize"});
        break;
    case PointerOperand::Offset:
        expression(e->args[1], Type{"isize"});
        break;
    case PointerOperand::Origin:
        expression(e->args[1], Type::compose(Type::ConstPointer, pointee));
        break;
    case PointerOperand::Value:
        expression(e->args[1], pointee);
        break;
    case PointerOperand::None:
        break;
    }
    if (aborted()) {
        return;
    }
    auto method_type = pointer_method_type(receiver_type, e->text, e->type_args.get());
    if (aborted()) {
        return;
    }
    if (!method_type) {
        if (e->text == "cast") {
            fail_nonthrowing(s, e->type_args && e->type_args->size() == 1 ? "E0102" : "E0127",
                             "cast takes one type argument: p.cast<U>()", e->span);
            return;
        }
        fail_nonthrowing(
            s, "E0102",
            e->text == "cast_mut"
                ? "cast_mut() turns a `const T*` into `T*`; this pointer is already `T*`"
                : "cast_const() turns a `T*` into `const T*`; this pointer is already const",
            e->span);
        return;
    }
    e->kind = Expr::PointerMethod;
    e->type = *method_type;
    e->type_args.reset();
    e->is_place = false;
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
    auto found = program.structures->find(target->name + '.' + member);
    if (found == program.structures->end() || !found->second->c_enum) {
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
            if (auto found = program.structures->find(expected->name);
                found != program.structures->end() && found->second->c_enum) {
                d = found->second;
            }
        }
    } else {
        d = c_enum_named(text.substr(0, dot));
    }
    if (!d) {
        return {};
    }
    for (const auto& member : d->c_enum_members) {
        if (member.name == text.substr(dot + 1)) {
            return {d, &member};
        }
    }
    return {d, nullptr};
}
// The member's value as a checked literal of the representation (sign kept as a unary).
E Checker::c_enum_literal(const Structure::CEnumMember& member, Span span) {
    auto value = make_expr();
    value->kind = Expr::Integer;
    value->span = span;
    const bool negative = member.value.starts_with('-');
    value->text = negative ? member.value.substr(1) : member.value;
    if (!negative) {
        return value;
    }
    auto unary = make_expr();
    unary->kind = Expr::Unary;
    unary->text = "-";
    unary->span = span;
    unary->args.push_back(std::move(value));
    return unary;
}
// `E.member` -> the identity "distinct_repr" over its literal (type E), like E.from_raw(v).
bool Checker::c_enum_constant(E& e, ExpectedType expected) {
    const auto [d, member] = c_enum_member(e->text, expected);
    if (!d) {
        return false;
    }
    if (!member) {
        fail_nonthrowing(s, "E0100",
                         "c enum '" + d->name + "' has no constant '" +
                             e->text.substr(e->text.find_last_of('.') + 1) + "'",
                         e->span);
        return false;
    }
    if (d->module_name != module.name && !d->public_symbol) {
        fail_nonthrowing(s, "E0111", "c enum '" + d->name + "' is private", e->span);
        return false;
    }
    auto literal = c_enum_literal(*member, e->span);
    expression(literal, d->fields[0].type);
    if (aborted()) {
        return false;
    }
    const auto dot = e->text.find_last_of('.');
    if (dot == 0) {
        if (const auto info = FindDeprecation(d->annotations)) {
            EmitDeprecationWarning(program, unit, s, e->span, d->name, *info, d);
        }
    }
    e->type = dot == 0 ? *expected
                       : ResolveType(program, unit, Type{e->text.substr(0, dot)}, e->span);
    if (aborted()) {
        return false;
    }
    e->kind = Expr::PointerMethod;
    e->text = "distinct_repr";
    e->args.clear();
    e->args.push_back(std::move(literal));
    e->is_place = false;
    e->mutable_place = false;
    return true;
}
// H3.1c (D-C63): `D.from_repr(t)` -> D and `d.repr()` -> T, the only conversions of a
// `distinct D: T`. Both become the identity Expr::PointerMethod "distinct_repr" (args =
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
    return d && (!raw || d->c_enum);
}
// `S.b.raw()` / `S.b.repr()`: the call path is a c enum constant plus the read suffix, so
// the receiver is the constant, not a module alias (a local root is the usual receiver).
// RF1.j (F-013): a Call `E.v.m` / `q::E.v.m` whose `E.v` is a payload-less variant of a
// (non-generic) enum or a `c enum` member, and no function has that name.
bool Checker::payloadless_variant_receiver(const Expr& e) {
    if (e.type_args || scopes.HasLocalRoot(e.text) || functions.contains(e.text)) {
        return false;
    }
    const auto last = e.text.find_last_of('.');
    if (last == std::string::npos || last == 0) {
        return false;
    }
    const auto prefix = e.text.substr(0, last);
    const auto tag_dot = prefix.find_last_of('.');
    if (tag_dot == std::string::npos || tag_dot == 0) {
        return false;
    }
    size_t boundary = 0;
    for (size_t i = 0; i < e.module_segments; ++i) {
        boundary = e.text.find('.', boundary + (i == 0 ? 0 : 1));
    }
    if (e.module_segments && tag_dot <= boundary) {
        return false; // `q::v.m`: the variant needs its enum
    }
    if (c_enum_member(prefix, {}).first) {
        return true; // `vk::Bits.B.raw()`, `Bits.B.m()`
    }
    const auto* enumeration = enum_named(prefix.substr(0, tag_dot), e.span);
    if (aborted() || !enumeration || !enumeration->generics.empty()) {
        return false;
    }
    const auto tag = prefix.substr(tag_dot + 1);
    return std::ranges::any_of(enumeration->variants, [&](const auto& v) {
        return v.name == tag && v.fields.empty() && !v.inactive;
    });
}
// Both `q::C.m(..)` and `C.m(..)` after an item import call m on the constant.
// Explicit arguments can belong to m, but a constant cannot take type arguments.
bool Checker::imported_constant_receiver(const Expr& e) {
    const auto last = e.text.find_last_of('.');
    if (last == std::string::npos || last == 0 || e.type_args_on_type ||
        functions.contains(e.text)) {
        return false;
    }
    const auto receiver = e.text.substr(0, last);
    if (!e.module_segments) {
        const auto item = unit.imported_symbols.find(receiver);
        return item != unit.imported_symbols.end() &&
               item->second.kind == Unit::ImportedSymbol::Constant && !scopes.HasLocalRoot(e.text) &&
               !static_bound_param(e.text);
    }
    if (static_cast<size_t>(std::ranges::count(receiver, '.')) != e.module_segments) {
        return false; // The method must follow a dot, not another module separator.
    }
    const auto selected = FindModuleMember(program, unit, receiver);
    if (!selected || !selected->first->constant_index ||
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
    if (const auto from = from_suffix(e.text, raw); e.kind == Expr::Call && !e.type_args &&
                                                    from && !scopes.HasLocalRoot(e.text) &&
                                                    !functions.contains(e.text)) {
        Type d =
            ResolveType(program, unit, Type{e.text.substr(0, e.text.size() - from)}, e.span);
        if (aborted()) {
            return std::nullopt;
        }
        if (conversion_fits(DistinctStructure(program, d), raw)) {
            return d;
        }
        if (raw && BackedEnumeration(program, d)) {
            return Type::compose(Type::Optional, d);
        }
        return std::nullopt;
    }
    std::optional<Type> receiver;
    if (const auto repr = read_suffix(e.text, raw);
        e.kind == Expr::Call && e.args.empty() && repr &&
        (scopes.HasLocalRoot(e.text) || constant_receiver(e.text) ||
         (raw && payloadless_variant_receiver(e)))) {
        if (aborted()) {
            return std::nullopt;
        }
        auto object = make_expr();
        object->kind = Expr::Name;
        object->text = e.text.substr(0, e.text.size() - repr);
        object->module_segments = e.module_segments; // RF1.j `vk::E.V.raw()`
        object->span = e.span;
        receiver = hint_uncached(object);
    } else if (e.kind == Expr::MethodCall && (e.text == "repr" || e.text == "raw") &&
               e.args.size() == 1) {
        raw = e.text == "raw";
        receiver = hint(e.args[0]);
    }
    if (aborted() || !receiver) {
        return std::nullopt;
    }
    const Type recv_base = receiver->reference() ? *receiver->element : *receiver;
    if (const auto* d = DistinctStructure(program, recv_base); conversion_fits(d, raw)) {
        return d->fields[0].type;
    }
    if (raw) {
        if (const auto* backed = BackedEnumeration(program, recv_base)) {
            return *backed->repr_type;
        }
    }
    return std::nullopt;
}
bool Checker::distinct_conversion(E& e) {
    bool raw = false;
    if (const auto from = from_suffix(e->text, raw); e->kind == Expr::Call && !e->type_args &&
                                                     from && !scopes.HasLocalRoot(e->text) &&
                                                     !functions.contains(e->text)) {
        const Type d = ResolveType(program, unit,
                                    Type{e->text.substr(0, e->text.size() - from)}, e->span);
        if (aborted()) {
            return false;
        }
        if (const auto* backed = raw ? BackedEnumeration(program, d) : nullptr) {
            if (backed->module_name != module.name && !backed->public_symbol) {
                fail_nonthrowing(s, "E0111", "enum '" + backed->name + "' is private", e->span);
                return false;
            }
            if (e->args.size() != 1) {
                fail_nonthrowing(s, "E0127",
                                 e->text + " takes one " + display_type(*backed->repr_type) +
                                     " value",
                                 e->span);
                return false;
            }
            expression(e->args[0], *backed->repr_type);
            if (aborted()) {
                return false;
            }
            e->type = Type::compose(Type::Optional, d);
            e->kind = Expr::PointerMethod;
            e->text = "enum_from_raw";
            e->cast_type = d;
            e->is_place = false;
            return true;
        }
        const auto* target = DistinctStructure(program, d);
        if (!conversion_fits(target, raw)) {
            return false;
        }
        if (target->module_name != module.name && !target->public_symbol) {
            fail_nonthrowing(s, "E0111", "distinct type '" + target->name + "' is private",
                             e->span);
            return false;
        }
        if (e->args.size() != 1) {
            fail_nonthrowing(s, "E0127",
                             e->text + " takes one " + display_type(target->fields[0].type) +
                                 " value",
                             e->span);
            return false;
        }
        expression(e->args[0], target->fields[0].type);
        if (aborted()) {
            return false;
        }
        e->type = d;
    } else if (e->kind == Expr::MethodCall && (e->text == "repr" || e->text == "raw") &&
               !e->args.empty()) {
        const auto receiver = hint(e->args[0]);
        if (aborted() || !receiver) {
            return false;
        }
        const Type recv_base = receiver->reference() ? *receiver->element : *receiver;
        if (e->text == "raw") {
            if (const auto* backed = BackedEnumeration(program, recv_base)) {
                if (e->args.size() != 1) {
                    fail_nonthrowing(s, "E0127", "raw() takes no arguments", e->span);
                    return false;
                }
                expression(e->args[0]);
                if (aborted()) {
                    return false;
                }
                dereference(e->args[0]);
                if (aborted()) {
                    return false;
                }
                e->type = *backed->repr_type;
                e->kind = Expr::PointerMethod;
                e->text = "distinct_repr";
                e->is_place = false;
                return true;
            }
        }
        const auto* target = DistinctStructure(program, recv_base);
        if (!conversion_fits(target, e->text == "raw")) {
            return false;
        }
        if (e->args.size() != 1) {
            fail_nonthrowing(s, "E0127", e->text + "() takes no arguments", e->span);
            return false;
        }
        expression(e->args[0]); // a Copy value (the declaration requires a Copy T)
        if (aborted()) {
            return false;
        }
        dereference(e->args[0]);
        if (aborted()) {
            return false;
        }
        e->type = target->fields[0].type;
    } else {
        return false;
    }
    e->kind = Expr::PointerMethod;
    e->text = "distinct_repr";
    e->is_place = false;
    return true;
}
// `X.eq(a, b)` may be a backed enum's static eq only when `X` can name a type: a module
// function (`slice::eq(..)`, member without a dot) is an ordinary call, and resolving its
// module alias as a type would fail E0100.
bool Checker::static_eq_candidate(const E& e) {
    if (!e->text.ends_with(".eq") || e->text.size() <= 3 || e->type_args ||
        scopes.HasLocalRoot(e->text) || functions.contains(e->text)) {
        return false;
    }
    const auto member = FindModuleMember(program, unit, e->text);
    return !member || member->second.find('.') != std::string::npos;
}
bool Checker::backed_enum_eq_method(E& e) {
    const Enumeration* backed = nullptr;
    Type enum_type;
    if (e->kind == Expr::MethodCall && e->text == "eq" && !e->args.empty()) {
        const auto receiver = hint(e->args[0]);
        if (aborted() || !receiver) {
            return false;
        }
        Type base = *receiver;
        while (base.reference()) {
            base = *base.element;
        }
        backed = BackedEnumeration(program, base);
        if (!backed || enum_method(base, "eq", e->span) || aborted() ||
            impl_method(base, "eq", e->span, true) || aborted()) {
            return false;
        }
        enum_type = base;
        if (e->args.size() != 2) {
            fail_nonthrowing(s, "E0127",
                             "eq() takes one &" + display_type(enum_type) + " argument", e->span);
            return false;
        }
        expression(e->args[0]);
        if (aborted()) {
            return false;
        }
        dereference(e->args[0]);
        if (aborted()) {
            return false;
        }
        coerce(e->args[0], enum_type);
        if (aborted()) {
            return false;
        }
        expression(e->args[1], Type::compose(Type::SharedReference, enum_type));
        if (aborted()) {
            return false;
        }
        if (!e->args[1]->type.reference()) {
            fail_nonthrowing(s, "E0102", "eq() argument must be &" + display_type(enum_type),
                             e->args[1]->span);
            return false;
        }
        dereference(e->args[1]);
        if (aborted()) {
            return false;
        }
        coerce(e->args[1], enum_type);
        if (aborted()) {
            return false;
        }
    } else if (e->kind == Expr::Call && static_eq_candidate(e)) {
        const Type d =
            ResolveType(program, unit, Type{e->text.substr(0, e->text.size() - 3)}, e->span);
        if (aborted()) {
            return false;
        }
        backed = BackedEnumeration(program, d);
        if (!backed || enum_method(d, "eq", e->span) || aborted() ||
            impl_method(d, "eq", e->span, true) || aborted()) {
            return false;
        }
        enum_type = d;
        if (backed->module_name != module.name && !backed->public_symbol) {
            fail_nonthrowing(s, "E0111", "enum '" + backed->name + "' is private", e->span);
            return false;
        }
        if (e->args.size() != 2) {
            fail_nonthrowing(s, "E0127",
                             e->text + " takes two &" + display_type(enum_type) + " arguments",
                             e->span);
            return false;
        }
        for (auto& arg : e->args) {
            expression(arg, Type::compose(Type::SharedReference, enum_type));
            if (aborted()) {
                return false;
            }
            if (!arg->type.reference()) {
                fail_nonthrowing(s, "E0102", e->text + " expects &" + display_type(enum_type),
                                 arg->span);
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
    for (auto& arg : e->args) {
        auto wrapped = make_expr();
        wrapped->kind = Expr::PointerMethod;
        wrapped->text = "distinct_repr";
        wrapped->span = arg->span;
        wrapped->type = *backed->repr_type;
        wrapped->args.push_back(std::move(arg));
        arg = std::move(wrapped);
    }
    e->kind = Expr::Binary;
    e->text = "==";
    e->type = Type{"bool"};
    e->is_place = false;
    return true;
}

}  // namespace crux
