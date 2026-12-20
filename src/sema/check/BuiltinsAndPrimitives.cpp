#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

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
    return op->orders == 2 ? ResolveLocalType(program, unit, scopes, Type::result(value, value), span) : value;
}
// The type `MemoryOrder` (std::atomic), loaded whenever Atomic<T> / a fence is in use.
Type Checker::memory_order_type(Span span) const {
    if (const auto* order = program.lang_enum(LangItem::MemoryOrder)) {
        return order->type;
    }
    s.fail("E0801", "atomic ordering requires the shipped MemoryOrder declaration", span);
}
// E0861: an ordering argument must be a `MemoryOrder` case written at the call
// (`.acquire`, `MemoryOrder.acquire`) and valid for the operation (`role`).
std::string Checker::atomic_order(E& arg, std::string_view role) {
    expression(arg, memory_order_type(arg->span));
    std::string name;
    if (arg->kind == Expr::Variant && arg->args.empty()) {
        const auto dot = arg->text.find_last_of('.');
        name = dot == std::string::npos ? arg->text : arg->text.substr(dot + 1);
    }
    if (name.empty()) {
        s.fail("E0861",
               "a memory order must be a constant `MemoryOrder` case written at the call "
               "(`.acquire`), not a computed value",
               arg->span);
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
        s.fail("E0861",
               std::string("invalid memory order .").append(name).append(": ").append(why),
               arg->span);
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
        s.fail("E0102",
               std::string(op.name)
                   .append(" needs an integer Atomic<T>; `")
                   .append(display_type(value))
                   .append(pointer ? "` atomics have load / store / swap / compare_exchange "
                                     "only"
                                   : "` atomics have no arithmetic or nand; use fetch_and / "
                                     "fetch_or / fetch_xor"),
               span);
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
    const Structure* atomic = receiver_hint ? atomic_structure(*receiver_hint) : nullptr;
    if (!atomic) {
        return false;
    }
    const Type value = atomic->instance_args[0];
    const size_t want = 1 + op->values + (is_explicit ? op->orders : 0);
    if (e->type_args) {
        s.fail("E0127", std::string(e->text).append(" is not generic; drop the type arguments"),
               e->span);
    }
    if (e->args.size() != want) {
        s.fail("E0127",
               std::string(e->text)
                   .append(" takes ")
                   .append(std::to_string(want - 1))
                   .append(want == 2 ? " argument" : " arguments"),
               e->span);
    }
    atomic_width(value, *op, e->span);
    expression(e->args[0]);
    receiver(e->args[0], Type::compose(Type::SharedReference, atomic->type));
    for (size_t i = 1; i <= op->values; ++i) {
        expression(e->args[i], value);
    }
    std::string orders = "seq_cst";
    if (is_explicit) {
        const std::string_view role = op->name == "load"    ? "load"
                                      : op->name == "store" ? "store"
                                                            : "rmw";
        orders = atomic_order(e->args[1 + op->values], role);
        if (op->orders == 2) {
            orders.append(",").append(atomic_order(e->args[2 + op->values], "failure"));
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
        s.fail("E0127", name + " takes one argument: the MemoryOrder", e->span);
    }
    e->link_name = atomic_order(e->args[0], "fence");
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
        return ResolveLocalType(program, unit, scopes, Type::compose(receiver.form, (*type_args)[0].type),
                             (*type_args)[0].span);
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
    const Type receiver_type = e->args[0]->type;
    if (!receiver_type.pointer()) {
        s.fail("E0102", "'" + e->text + "' is a pointer method", e->span);
    }
    const bool access = e->text.starts_with("read") || e->text.starts_with("write") ||
                        e->text == "drop_in_place";
    if (info.unsafe && unsafe_depth == 0) {
        diagnostic_rules::require_unsafe(
            s,
            "'p." + e->text + "' requires an `unsafe { }` block (" +
                (access              ? std::string("p must point to a live, initialized value")
                 : e->text == "diff" ? std::string("both pointers must be in one allocation")
                                     : "the result must stay inside one allocation; wrapping_" +
                                           e->text + " is the safe form") +
                ")",
            e->span);
    }
    if (access && !e->text.starts_with("read") && receiver_type.form != Type::Pointer) {
        s.fail("E0102",
               "'" + e->text +
                   "' writes through the pointer; it needs a `T*`, not `const T*` "
                   "(cast_mut() if the memory is mutable)",
               e->span);
    }
    // H2.2b slice 2 (D663): every sized pointee reads / writes, aggregates and owners too
    // (read = bitwise move out, write = no drop of the old value, A15 / A16); an unsized
    // array pointee never forms (E0102 "unsized arrays exist only behind views").
    if (e->type_args && e->text != "cast") {
        s.fail("E0127", "'" + e->text + "' is not generic; drop the type arguments", e->span);
    }
    const size_t want = info.operand == PointerOperand::None ? 1 : 2;
    if (e->args.size() != want) {
        s.fail("E0127",
               e->text + (want == 1 ? "() takes no arguments" : "() takes one argument"),
               e->span);
    }
    const Type& pointee = *receiver_type.element;
    if (const auto opaque = program.structures->find(pointee.name);
        pointee.form == Type::Named && opaque != program.structures->end() &&
        opaque->second->c_opaque && (access || info.arithmetic)) {
        // R6a.7 slice 3: a `c opaque` pointee has no size: no read / write / arithmetic.
        s.fail("E0607",
               "'" + e->text + "' needs a sized pointee; c opaque type '" +
                   opaque->second->name + "' has no size or value",
               e->span);
    }
    if (pointer_read_method(e->text) && stores_borrow(pointee)) {
        s.fail("E0102",
               "'" + e->text + "' copies `" + display_type(pointee) +
                   "` out of raw memory with no lifetime; a pointee holding a borrow cannot "
                   "be read; reborrow the pointee with `&*p` instead",
               e->span);
    }
    if (info.arithmetic && pointee == Type{"void"}) {
        s.fail("E0102",
               std::string(access ? "'" + e->text + "' needs a sized pointee to access"
                                  : "pointer arithmetic needs a sized pointee") +
                   "; cast `void*` with cast<u8>() first",
               e->span);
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
    auto method_type = pointer_method_type(receiver_type, e->text, e->type_args.get());
    if (!method_type) {
        if (e->text == "cast") {
            s.fail(e->type_args && e->type_args->size() == 1 ? "E0102" : "E0127",
                   "cast takes one type argument: p.cast<U>()", e->span);
        }
        s.fail("E0102",
               e->text == "cast_mut"
                   ? "cast_mut() turns a `const T*` into `T*`; this pointer is already `T*`"
                   : "cast_const() turns a `T*` into `const T*`; this pointer is already const",
               e->span);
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
        s.fail("E0100",
               "c enum '" + d->name + "' has no constant '" +
                   e->text.substr(e->text.find_last_of('.') + 1) + "'",
               e->span);
    }
    if (d->module_name != module.name && !d->public_symbol) {
        s.fail("E0111", "c enum '" + d->name + "' is private", e->span);
    }
    auto literal = c_enum_literal(*member, e->span);
    expression(literal, d->fields[0].type);
    const auto dot = e->text.find_last_of('.');
    if (dot == 0) {
        if (const auto info = FindDeprecation(d->annotations)) {
            EmitDeprecationWarning(program, unit, s, e->span, d->name, *info, d);
        }
    }
    e->type = dot == 0 ? *expected
                       : ResolveType(program, unit, Type{e->text.substr(0, dot)}, e->span);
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
    if (!enumeration || !enumeration->generics.empty()) {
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
    return selected && selected->first->constant_index &&
           selected->second.find('.') == std::string::npos &&
           FindConstant(*selected->first, selected->second);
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
    if (!receiver) {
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
        if (const auto* backed = raw ? BackedEnumeration(program, d) : nullptr) {
            if (backed->module_name != module.name && !backed->public_symbol) {
                s.fail("E0111", "enum '" + backed->name + "' is private", e->span);
            }
            if (e->args.size() != 1) {
                s.fail("E0127",
                       e->text + " takes one " + display_type(*backed->repr_type) + " value",
                       e->span);
            }
            expression(e->args[0], *backed->repr_type);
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
            s.fail("E0111", "distinct type '" + target->name + "' is private", e->span);
        }
        if (e->args.size() != 1) {
            s.fail("E0127",
                   e->text + " takes one " + display_type(target->fields[0].type) + " value",
                   e->span);
        }
        expression(e->args[0], target->fields[0].type);
        e->type = d;
    } else if (e->kind == Expr::MethodCall && (e->text == "repr" || e->text == "raw") &&
               !e->args.empty()) {
        const auto receiver = hint(e->args[0]);
        if (!receiver) {
            return false;
        }
        const Type recv_base = receiver->reference() ? *receiver->element : *receiver;
        if (e->text == "raw") {
            if (const auto* backed = BackedEnumeration(program, recv_base)) {
                if (e->args.size() != 1) {
                    s.fail("E0127", "raw() takes no arguments", e->span);
                }
                expression(e->args[0]);
                dereference(e->args[0]);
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
            s.fail("E0127", e->text + "() takes no arguments", e->span);
        }
        expression(e->args[0]); // a Copy value (the declaration requires a Copy T)
        dereference(e->args[0]);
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
        if (!receiver) {
            return false;
        }
        Type base = *receiver;
        while (base.reference()) {
            base = *base.element;
        }
        backed = BackedEnumeration(program, base);
        if (!backed || enum_method(base, "eq", e->span) ||
            impl_method(base, "eq", e->span, true)) {
            return false;
        }
        enum_type = base;
        if (e->args.size() != 2) {
            s.fail("E0127", "eq() takes one &" + display_type(enum_type) + " argument",
                   e->span);
        }
        expression(e->args[0]);
        dereference(e->args[0]);
        coerce(e->args[0], enum_type);
        expression(e->args[1], Type::compose(Type::SharedReference, enum_type));
        if (!e->args[1]->type.reference()) {
            s.fail("E0102", "eq() argument must be &" + display_type(enum_type),
                   e->args[1]->span);
        }
        dereference(e->args[1]);
        coerce(e->args[1], enum_type);
    } else if (e->kind == Expr::Call && static_eq_candidate(e)) {
        const Type d =
            ResolveType(program, unit, Type{e->text.substr(0, e->text.size() - 3)}, e->span);
        backed = BackedEnumeration(program, d);
        if (!backed || enum_method(d, "eq", e->span) || impl_method(d, "eq", e->span, true)) {
            return false;
        }
        enum_type = d;
        if (backed->module_name != module.name && !backed->public_symbol) {
            s.fail("E0111", "enum '" + backed->name + "' is private", e->span);
        }
        if (e->args.size() != 2) {
            s.fail("E0127", e->text + " takes two &" + display_type(enum_type) + " arguments",
                   e->span);
        }
        for (auto& arg : e->args) {
            expression(arg, Type::compose(Type::SharedReference, enum_type));
            if (!arg->type.reference()) {
                s.fail("E0102", e->text + " expects &" + display_type(enum_type), arg->span);
            }
            dereference(arg);
            coerce(arg, enum_type);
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
// `T.from_be(v)` / `T.from_le(v)` / `T.from_{le,be,ne}_bytes(b)` with T an integer type
// name: {T, the member}, else nothing.
std::optional<std::pair<Type, std::string>> Checker::int_static(const Expr& e) const {
    if (!simple_type_member_call(e) || e.type_args || scopes.HasLocalRoot(e.text)) {
        return std::nullopt;
    }
    const auto dot = e.text.find('.');
    if (dot == std::string::npos || e.text.find('.', dot + 1) != std::string::npos) {
        return std::nullopt;
    }
    const Type t{e.text.substr(0, dot)};
    std::string member = e.text.substr(dot + 1);
    if (!t.integer() ||
        (member != "from_be" && member != "from_le" && member != "from_le_bytes" &&
         member != "from_be_bytes" && member != "from_ne_bytes")) {
        return std::nullopt;
    }
    return std::pair{t, std::move(member)};
}
// A const initializer's `K.op(..)` / `(e).op(..)` with op an integer method: checked as
// the method (its constant receiver folds); false leaves `e` untouched.
bool Checker::int_constant_call(E& e) {
    const auto dot = e->text.find_last_of('.');
    const IntegerMethod* info = nullptr;
    if (e->kind == Expr::Call && dot != std::string::npos && !e->type_args) {
        info = FindIntegerMethod(std::string_view(e->text).substr(dot + 1));
        if (!info) {
            return false;
        }
        auto object = make_expr();
        object->kind = Expr::Name;
        object->text = e->text.substr(0, dot);
        object->module_segments = e->module_segments;
        object->span = e->span;
        const auto self_hint = hint_uncached(object);
        if (!self_hint || !IsIntegerReceiver(*self_hint)) {
            return false;
        }
        info->RegisterHint(*self_hint);
        invalidate_hint(e.get());
        e->text = e->text.substr(dot + 1);
        e->kind = Expr::MethodCall;
        e->args.insert(e->args.begin(), std::move(object));
    }
    return e->kind == Expr::MethodCall && int_method(e, info);
}
// `x.count_ones()` .. on an integer receiver (MethodCall) or `T.from_be(v)` .. (Call);
// false when `e` is neither.
// H7.1 (spec 5 SIMD and numeric hardware rule 6, D904): compiler-known bit / byte
// methods on every integer type. `x.op(..)` and `T.from_*(v)` become Expr::PointerMethod
// "int.<op>" (args = the integer or byte array [+ the u32 rotate count], cast_type = the
// integer type T); a constant operand folds here, so constants and run time agree.
bool Checker::int_method(E& e, const IntegerMethod* info) {
    Type t;
    std::string op;
    if (auto found = int_static(*e)) {
        t = found->first;
        op = std::move(found->second);
        if (e->args.size() != 1) {
            s.fail("E0127",
                   e->text + " takes one " +
                       display_type(op.ends_with("_bytes") ? IntegerBytesType(t) : t) + " value",
                   e->span);
        }
        expression(e->args[0], op.ends_with("_bytes") ? IntegerBytesType(t) : t);
        if (op == "from_be" || op == "from_le") {
            dereference(e->args[0]);
        }
    } else if (e->kind == Expr::MethodCall && !e->args.empty()) {
        const auto self_hint = hint(e->args[0]);
        if (!self_hint || !IsIntegerReceiver(*self_hint)) {
            return false;
        }
        if (!info) {
            info = FindIntegerMethod(e->text);
            if (!info) {
                return false;
            }
        }
        info->RegisterHint(*self_hint);
        op = e->text;
        if (e->type_args) {
            s.fail("E0127", "'" + op + "' is not generic; drop the type arguments", e->span);
        }
        if (e->args.size() != (info->count ? 2u : 1u)) {
            s.fail("E0127",
                   op + (info->count ? " takes one u32 argument" : " takes no arguments"),
                   e->span);
        }
        expression(e->args[0]);
        dereference(e->args[0]);
        t = e->args[0]->type;
        if (info->unsigned_only && t.signed_int()) {
            s.fail("E0102",
                   op + " needs an unsigned integer; `" + display_type(t) +
                       "` is signed (cast to the unsigned type of the same width)",
                   e->span);
        }
        if (info->count) {
            expression(e->args[1], Type{"u32"});
            dereference(e->args[1]);
        }
    } else {
        return false;
    }
    e->kind = Expr::PointerMethod;
    e->type = info ? info->ResultType(t) : t;
    e->cast_type = t;
    e->is_place = false;
    e->text = "int." + op;
    if (e->type.integer() || e->type.name == "bool") {
        const auto& arg = e->args[0];
        const bool counted = e->args.size() == 2;
        if (arg->constant && (!counted || e->args[1]->constant)) {
            if (const auto folded = FoldIntegerMethod(
                    program, s, op, *arg->constant, counted ? *e->args[1]->constant : Wide{0},
                    t, e->span)) {
                e->constant = *folded;
            }
        } else if (op.ends_with("_bytes") && op.starts_with("from_") &&
                   arg->kind == Expr::ArrayLiteral) {
            if (const auto folded = FoldIntegerBytes(op, *arg, t)) {
                e->constant = *folded;
            }
        }
    }
    return true;
}
// H7.7 (D-H7.10, D920-D923): compiler-known math methods on `f32` / `f64`.
// `x.op(..)` becomes Expr::PointerMethod "float.<op>" (args = the receiver + its operands,
// cast_type = the float type). Transcendentals call the correctly-rounded crux_math_*
// runtime members; the rest are exact IEEE operations. f16 / bf16 have none yet (debt).
Type Checker::float_method_type(Type receiver, const FloatMethod& method, Span span) {
    while (receiver.reference()) {
        receiver = *receiver.element;
    }
    if (method.returns_pair) {
        return program.navigating ? Type::tuple({receiver, receiver})
                                  : MakeTuple(program, &unit, {receiver, receiver}, span);
    }
    return receiver;
}
// `x.sqrt()` .. on an f32 / f64 receiver; false when `e` is not one.
bool Checker::float_method(E& e) {
    if (e->kind != Expr::MethodCall || e->args.empty()) {
        return false;
    }
    const auto self_hint = hint(e->args[0]);
    const auto* method = self_hint ? FindFloatMethod(*self_hint, e->text) : nullptr;
    if (!method) {
        return false;
    }
    // Register the inferred pair before argument checking, including on failures.
    if (method->returns_pair) {
        float_method_type(*self_hint, *method);
    }
    const std::string op = e->text;
    using FloatArgs = FloatMethod::Args;
    const FloatArgs args = method->args;
    if (e->type_args) {
        s.fail("E0127", "'" + op + "' is not generic; drop the type arguments", e->span);
    }
    expression(e->args[0]);
    dereference(e->args[0]);
    const Type t = e->args[0]->type;
    const size_t count = args == FloatArgs::kNone ? 0 : args == FloatArgs::kSameTwo ? 2 : 1;
    const Type operand = args == FloatArgs::kI32 ? Type{"i32"} : t;
    if (e->args.size() != count + 1) {
        s.fail("E0127",
               op + (count == 0   ? std::string(" takes no arguments")
                     : count == 1 ? " takes one " + display_type(operand) + " argument"
                                  : " takes two " + display_type(operand) + " arguments"),
               e->span);
    }
    for (size_t i = 1; i <= count; ++i) {
        expression(e->args[i], operand);
        dereference(e->args[i]);
        if (!(e->args[i]->type == operand)) {
            s.fail("E0102",
                   op + " expects " + display_type(operand) + ", found " +
                       display_type(e->args[i]->type),
                   e->args[i]->span);
        }
    }
    // so-0 (h7-7f nit): constant bounds that always panic P0011 (lo > hi or a NaN bound) are
    // E0501, like the other constant forms of a runtime panic.
    if (op == "clamp" && e->args.size() == 3 && e->args[1]->floating_constant &&
        e->args[2]->floating_constant &&
        !(*e->args[1]->floating_constant <= *e->args[2]->floating_constant)) {
        s.fail("E0501",
               "clamp bounds are constant and always panic P0011: needs lo <= hi, neither NaN",
               e->span);
    }
    e->kind = Expr::PointerMethod;
    e->type = float_method_type(t, *method, e->span);
    e->cast_type = t;
    e->is_place = false;
    e->text = "float." + op;
    return true;
}
// H7.3 (spec SIMD rule 3): a lane-wise binary operator on two values of one Simd type. No
// `==` / `<` (vectors implement neither Eq nor Order): compares are `lanes_*` methods.
void Checker::simd_binary(E& e, bool logical, bool compare, bool shift) {
    const auto& op = e->text;
    const Type t = e->args[0]->type;
    if (logical || compare) {
        s.fail("E0102",
               "Simd values have no '" + op +
                   "'; compare lanes with lanes_eq / lanes_ne / lanes_lt / lanes_le / "
                   "lanes_gt / lanes_ge (a lane mask)",
               e->span);
    }
    // H7.7f (D909 overruled, D928): one operand may be a scalar of the lane type exactly
    // (no implicit conversion); it becomes `simd.splat(x)`, so lowering sees two vectors.
    // A shift count may be a scalar; a shifted scalar may not.
    const Type& right = e->args[1]->type;
    const size_t scalar = !t.simd() ? 0 : !right.simd() ? 1 : 2;
    const Type vector = scalar == 0 ? right : t;
    if (scalar == 2 ? !(right == t)
                    : !vector.simd() || !(e->args[scalar]->type == *vector.element) ||
                          (shift && scalar == 0)) {
        const std::string found =
            "found `" + display_type(t) + "` and `" + display_type(right) + "`";
        if (scalar != 2 && vector.simd() && !(shift && scalar == 0)) {
            s.fail("E0102",
                   "operator '" + op + "' broadcasts a scalar of the lane type `" +
                       display_type(*vector.element) + "` only (no implicit conversion); " +
                       found,
                   e->args[scalar]->span);
        }
        s.fail("E0102",
               "operator '" + op + "' needs two values of one Simd type" +
                   (shift ? std::string(" or a lane-type scalar shift count")
                          : std::string(" or a Simd and a lane-type scalar")) +
                   "; " + found,
               e->span);
    }
    if (scalar != 2) {
        auto splat = make_expr();
        splat->kind = Expr::PointerMethod;
        splat->text = "simd.splat";
        splat->span = e->args[scalar]->span;
        splat->type = vector;
        splat->cast_type = vector;
        splat->is_place = false;
        splat->args.push_back(std::move(e->args[scalar]));
        e->args[scalar] = std::move(splat);
    }
    const Type& lane = *vector.element;
    const bool wrapping = op == "+%" || op == "-%" || op == "*%";
    if (lane.floating() ? op != "+" && op != "-" && op != "*" && op != "/"
                        : !(wrapping || shift || op == "+" || op == "-" || op == "*" ||
                            op == "/" || op == "%" || op == "&" || op == "|" || op == "^")) {
        s.fail("E0102",
               "operator '" + op + "' does not apply to `" + display_type(vector) + "` lanes",
               e->span);
    }
    e->type = vector;
}
// H7.3 (spec 5 SIMD and numeric hardware rules 2-4, history.md#simd Lane semantics):
// compiler-known methods of `Simd<T, N>`. `v.op(..)` and `X.splat(x)` / `X.from_array(a)` (X a
// `TxN` alias) become Expr::PointerMethod "simd.<op>" (args = the receiver first, then the
// arguments; cast_type = the receiver's Simd type). No constant folding: a Simd value is
// never a constant (lowering builds it per lane, also at O0).
Type Checker::simd_receiver(Type receiver) {
    while (receiver.reference()) {
        receiver = *receiver.element;
    }
    return receiver;
}
// `f32x4.splat(x)` / `f32x4.from_array(a)` / `f32x4.load(xs, i)`: {the Simd type, the
// member}, else nothing.
std::optional<std::pair<Type, std::string>> Checker::simd_static(const Expr& e) const {
    if (!simple_type_member_call(e) || e.type_args || scopes.HasLocalRoot(e.text)) {
        return std::nullopt;
    }
    const auto dot = e.text.find('.');
    if (dot == std::string::npos || e.text.find('.', dot + 1) != std::string::npos) {
        return std::nullopt;
    }
    const auto root = e.text.substr(0, dot);
    std::string member = e.text.substr(dot + 1);
    if (member != "splat" && member != "from_array" && member != "load") {
        return std::nullopt;
    }
    if (const auto alias = SimdAlias(root); alias && !ShadowsSimd(program, unit, root)) {
        return std::pair{Type::simd_of(canonical_type(alias->first), alias->second),
                         std::move(member)};
    }
    // `type V3 = Simd<f32, 3>;` names a Simd of any lane count (spec SIMD rule 1): the only
    // spelling with static members when N is not a `TxN` name.
    if (const auto named = FindVisibleAlias(program, unit, root);
        named && named->alias.generics.empty() && named->alias.resolved &&
        named->alias.resolved->simd()) {
        return std::pair{*named->alias.resolved, std::move(member)};
    }
    return std::nullopt;
}
void Checker::simd_arity(const E& e, size_t count, const std::string& what) {
    if (e->args.size() != count + 1) {
        s.fail("E0127", e->text + " takes " + what, e->span);
    }
}
void Checker::simd_lanes_need(const E& e, const Type& t, bool ok, const std::string& what) {
    if (!ok) {
        s.fail("E0102",
               e->text + " needs " + what + " lanes; `" + display_type(t) + "` has " +
                   display_type(*t.element) + " lanes",
               e->span);
    }
}
// `v.op(..)` on a Simd receiver (MethodCall) or `X.splat(x)` / `X.from_array(a)` (Call);
// false when `e` is neither.
bool Checker::simd_method(E& e) {
    Type t;
    std::string op;
    if (auto found = simd_static(*e)) {
        t = found->first;
        op = std::move(found->second);
        if (op == "load") {
            // Bounds-checked unaligned load of lanes xs[i .. i + N] (P0006).
            if (e->args.size() != 2) {
                s.fail("E0127",
                       e->text + " takes a " + display_type(SimdView(t, false)) +
                           " and a usize index",
                       e->span);
            }
            expression(e->args[0], SimdView(t, false));
            expression(e->args[1], Type{"usize"});
            dereference(e->args[1]);
        } else if (e->args.size() != 1) {
            s.fail("E0127",
                   e->text + " takes one " +
                       display_type(op == "splat" ? *t.element
                                                  : Type::array(*t.element, t.length)) +
                       " value",
                   e->span);
        }
        if (op != "load") {
            expression(e->args[0],
                       op == "splat" ? *t.element : Type::array(*t.element, t.length));
        }
        e->kind = Expr::PointerMethod;
        e->type = t;
        e->cast_type = t;
        e->is_place = false;
        e->text = "simd." + op;
        return true;
    }
    if (e->kind != Expr::MethodCall || e->args.empty()) {
        return false;
    }
    const auto self_hint = hint(e->args[0]);
    const auto* method = self_hint ? FindSimdMethod(*self_hint, e->text) : nullptr;
    if (!method) {
        return false;
    }
    method->RegisterHint(*self_hint);
    op = e->text;
    if (e->type_args) {
        s.fail("E0127", "'" + op + "' is not generic; drop the type arguments", e->span);
    }
    expression(e->args[0]);
    dereference(e->args[0]);
    t = e->args[0]->type;
    const Type& lane = *t.element;
    Type produced = method->ResultType(t);
    const auto same_operands = [&](size_t count) {
        simd_arity(e, count,
                   count == 1 ? "one " + display_type(t) + " argument"
                              : std::to_string(count) + " " + display_type(t) + " arguments");
        for (size_t i = 1; i <= count; ++i) {
            expression(e->args[i], t);
            dereference(e->args[i]);
        }
    };
    if (op.starts_with("lanes_") || op == "min" || op == "max") {
        same_operands(1);
    } else if (op == "mul_add") {
        simd_lanes_need(e, t, lane.floating(), "float");
        same_operands(2);
    } else if (const int extra = method->lane_math_args; extra >= 0) {
        // H7.8: per-lane crux_math_* (same bits as the scalar method on each lane).
        simd_lanes_need(e, t, lane.floating() && !lane.half(), "f32 or f64");
        if (extra == 0) {
            simd_arity(e, 0, "no arguments");
        } else {
            same_operands(1);
            if (e->args.size() == 2 && !(e->args[1]->type == t)) {
                s.fail("E0102",
                       op + " expects " + display_type(t) + ", found " +
                           display_type(e->args[1]->type),
                       e->args[1]->span);
            }
        }
    } else if (op == "sqrt" || op == "floor" || op == "ceil" || op == "round" ||
               op == "trunc") {
        simd_lanes_need(e, t, lane.floating(), "float");
        simd_arity(e, 0, "no arguments");
    } else if (op == "abs") {
        simd_lanes_need(e, t, lane.floating() || lane.signed_int(), "signed integer or float");
        simd_arity(e, 0, "no arguments");
    } else if (op == "reduce_and" || op == "reduce_or" || op == "reduce_xor") {
        simd_lanes_need(e, t, lane.integer(), "integer");
        simd_arity(e, 0, "no arguments");
    } else if (op == "store") {
        // Bounds-checked unaligned store of the lanes to ys[i .. i + N] (P0006).
        simd_arity(e, 2, "a " + display_type(SimdView(t, true)) + " and a usize index");
        expression(e->args[1], SimdView(t, true));
        expression(e->args[2], Type{"usize"});
        dereference(e->args[2]);
    } else if (op.starts_with("reduce_") || op == "to_array") {
        simd_arity(e, 0, "no arguments");
    } else if (op == "any" || op == "all") {
        simd_lanes_need(e, t, lane.integer(), "integer (mask)");
        simd_arity(e, 0, "no arguments");
    } else if (op == "select") {
        // D897 / D908: `mask.select(a, b)` picks a's lane where the mask lane's sign bit is
        // set, else b's; a and b are one Simd type with N lanes of the mask's width.
        simd_lanes_need(e, t, lane.integer(), "integer (mask)");
        simd_arity(e, 2, "two Simd arguments of one type");
        expression(e->args[1]);
        dereference(e->args[1]);
        produced = e->args[1]->type;
        if (!produced.simd() || produced.length != t.length ||
            produced.element->bits() != lane.bits()) {
            s.fail("E0102",
                   "select on a `" + display_type(t) + "` mask needs Simd operands of " +
                       std::to_string(t.length) + " lanes of " + std::to_string(lane.bits()) +
                       " bits, found `" + display_type(produced) + "`",
                   e->args[1]->span);
        }
        expression(e->args[2], produced);
        dereference(e->args[2]);
    } else if (op == "shuffle") {
        simd_shuffle(e, t, produced);
    }
    e->kind = Expr::PointerMethod;
    e->type = produced;
    e->cast_type = t;
    e->is_place = false;
    e->text = "simd." + op;
    return true;
}
// `a.shuffle([i0, ..])` / `a.shuffle(b, [i0, ..])` (spec SIMD rule 4): a constant index
// array of M = 1..64 entries, each < N (one input) or < 2N (lanes of a, then b), else
// E0852. The two-input form keeps b; the one-input form passes a twice (lowering). The
// indices land in the array literal's constants; `shuffled` becomes `Simd<T, M>`.
void Checker::simd_shuffle(E& e, const Type& t, Type& shuffled) {
    if (e->args.size() != 2 && e->args.size() != 3) {
        s.fail("E0127", "shuffle takes `[indices]` or `other, [indices]`", e->span);
    }
    const bool pair = e->args.size() == 3;
    if (pair) {
        expression(e->args[1], t);
        dereference(e->args[1]);
    }
    auto& indices = e->args.back();
    if (indices->kind != Expr::ArrayLiteral || indices->args.empty() ||
        indices->args.size() > 64) {
        s.fail("E0852",
               "shuffle indices must be an array literal of 1 to 64 constant lane numbers",
               indices->span);
    }
    const uint64_t limit = pair ? 2 * t.length : t.length;
    for (auto& index : indices->args) {
        expression(index, Type{"usize"});
        if (!index->constant || *index->constant < 0 ||
            *index->constant >= static_cast<Wide>(limit)) {
            s.fail("E0852",
                   index->constant
                       ? "shuffle index " +
                             std::to_string(static_cast<uint64_t>(*index->constant)) +
                             " is outside lanes 0.." + std::to_string(limit - 1)
                       : std::string("shuffle index must be a constant lane number"),
                   index->span);
        }
    }
    indices->type = Type::array(Type{"usize"}, indices->args.size());
    shuffled = Type::simd_of(*t.element, indices->args.size());
}
// H3.1c (D-C63): `a == b` / `a != b` on one distinct D compare the representations (both
// operands wrapped in "distinct_repr", the T compare lowers as usual); any other operator
// is refused: D inherits no arithmetic or ordering.
void Checker::distinct_compare(E& e, const Structure& d, const Type& type) {
    // A borrowed operand (`a: &D`, `a == b`) compares its pointee, as operator_call does.
    for (auto& arg : e->args) {
        if (const auto given = hint(arg); given && given->reference()) {
            expression(arg);
            dereference(arg);
            coerce(arg, type);
        } else {
            expression(arg, type);
        }
    }
    const auto& op = e->text;
    // Walk a distinct-of-distinct chain (`distinct Key: Id; distinct Id: u64`) down to the base
    // representation: one "distinct_repr" per link, so the T compare lowers as usual.
    std::vector<Type> chain;
    std::set<std::string> seen{d.name};
    chain.push_back(d.fields[0].type);
    while (const auto* link = DistinctStructure(program, chain.back())) {
        if (!seen.insert(link->name).second) {
            break; // a cycle is the recursive by-value E0102's to report
        }
        chain.push_back(link->fields[0].type);
    }
    const Type& repr = chain.back();
    // R6a.7 slice 3 (spec 14): a c enum also takes `&` / `|` / `^` within itself (flags);
    // the T operation is wrapped back into E below.
    const bool bitwise = d.c_enum && (op == "&" || op == "|" || op == "^");
    if (op != "==" && op != "!=" && !bitwise) {
        s.fail("E0102",
               "operator '" + op + "' is not defined on distinct type '" + d.name +
                   "' (only == / != come from its representation; use .repr())",
               e->span);
    }
    if (!repr.numeric() && !repr.character() && !repr.pointer() && repr.name != "bool") {
        s.fail("E0102",
               "'" + op + "' on distinct type '" + d.name + "' needs it on " +
                   display_type(repr),
               e->span);
    }
    for (auto& arg : e->args) {
        for (const Type& link : chain) {
            auto wrapped = make_expr();
            wrapped->kind = Expr::PointerMethod;
            wrapped->text = "distinct_repr";
            wrapped->span = arg->span;
            wrapped->type = link;
            wrapped->args.push_back(std::move(arg));
            arg = std::move(wrapped);
        }
    }
    e->type = Type{"bool"};
    if (bitwise) {
        e->type = repr;
        auto wrapped = make_expr();
        wrapped->kind = Expr::PointerMethod;
        wrapped->text = "distinct_repr";
        wrapped->span = e->span;
        wrapped->type = type;
        wrapped->args.push_back(std::move(e));
        e = std::move(wrapped);
    }
}
void Checker::backed_enum_compare(E& e, const Enumeration& en, const Type& type) {
    for (auto& arg : e->args) {
        if (const auto given = hint(arg); given && given->reference()) {
            expression(arg);
            dereference(arg);
            coerce(arg, type);
        } else {
            expression(arg, type);
        }
    }
    for (auto& arg : e->args) {
        auto wrapped = make_expr();
        wrapped->kind = Expr::PointerMethod;
        wrapped->text = "distinct_repr";
        wrapped->span = arg->span;
        wrapped->type = *en.repr_type;
        wrapped->args.push_back(std::move(arg));
        arg = std::move(wrapped);
    }
    e->type = Type{"bool"};
}
// H2.2c (D573, D574, D660): `Slice.from_raw_parts([anchor,] p, len)` /
// `SliceMut.from_raw_parts_mut([anchor,] p, len)`, unsafe. Rewritten to Expr::PointerMethod
// (text = the method name, args as written). The view borrows the anchor reference when
// given, else the pointer's own place (scoped like `&p`), so it never outlives either.
// DF.3c (D772): `SliceMut.from_raw_parts_split(anchor, p, len)` is the split anchor: the
// view holds the anchor's own loans (no new reborrow, anchor not moved), so several views
// cut from one named `&mut` anchor are siblings that never conflict with each other; the
// caller promises they are disjoint (the unsafe obligation).
void Checker::raw_view(E& e) {
    const bool split = e->text == "SliceMut.from_raw_parts_split";
    const bool mut = split || e->text == "SliceMut.from_raw_parts_mut";
    const std::string spelled = e->text;
    if (split && e->args.size() != 3) {
        s.fail("E0127", "SliceMut.from_raw_parts_split takes (anchor, pointer, length)",
               e->span);
    }
    if (split && e->args[0]->kind != Expr::Name) {
        s.fail("E0102",
               "a split anchor must be a named `&mut` reference or view (a local or "
               "parameter), not an expression",
               e->args[0]->span);
    }
    if (unsafe_depth == 0) {
        diagnostic_rules::require_unsafe(
            s,
            "'" + spelled +
                "' requires an `unsafe { }` block (p must be non-null, aligned and point "
                "to len initialized values in one allocation" +
                (mut ? std::string(", not aliased while the view lives") : "") + ")",
            e->span);
    }
    if (e->args.size() != 2 && e->args.size() != 3) {
        s.fail("E0127", spelled + " takes ([anchor,] pointer, length)", e->span);
    }
    const bool anchored = e->args.size() == 3;
    if (anchored) {
        expression(e->args[0]);
        const auto& anchor = e->args[0]->type;
        if (mut ? anchor.form != Type::MutableReference : !anchor.reference()) {
            s.fail("E0102",
                   spelled + "'s anchor must be " +
                       (mut ? "a `&mut` reference" : "a reference") + " the view borrows from",
                   e->args[0]->span);
        }
    }
    auto& pointer = e->args[anchored ? 1 : 0];
    expression(pointer);
    if (!pointer->type.pointer()) {
        s.fail("E0102", spelled + " takes a raw pointer to the first element", pointer->span);
    }
    if (mut && pointer->type.form != Type::Pointer) {
        s.fail("E0102", spelled + " needs a `T*`, not `const T*`", pointer->span);
    }
    const Type element = *pointer->type.element;
    if (element == Type{"void"}) {
        s.fail("E0102", spelled + " needs a sized pointee; cast `void*` with cast<u8>() first",
               pointer->span);
    }
    if (e->type_args) { // RF1.j (F-016): `Slice<T>.from_raw_parts`: T is the element
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            s.fail(code, spelled + " takes one type argument (the element)", e->span);
        }
        const Type written = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (written != element) {
            s.fail("E0102",
                   spelled + "<" + display_type(written) + "> needs a pointer to `" +
                       display_type(written) + "`, found `" + display_type(pointer->type) + "`",
                   pointer->span);
        }
        e->type_args = nullptr;
        e->type_args_on_type = false;
    }
    // RF1.j (F-016, D1028): an unanchored view of `p.cast<u8>()` / `p.add(n)` borrows the
    // root pointer place `p`, as if the chain were bound to a local first.
    if (!anchored && !pointer->is_place && !raw_view_pointer_root(*pointer)) {
        diagnostic_rules::fail(
            s, diagnostic_rules::pointer_anchor, pointer->span,
            "a view without an anchor borrows its pointer; bind the pointer to a local "
            "first or pass an anchor",
            "borrow-pointer",
            "The checker needs a stable pointer location. Bind the pointer before "
            "constructing the view and keep its backing storage alive.",
            {}, {{"expression", pointer->span, "this pointer expression has no tracked root"}});
    }
    expression(e->args[anchored ? 2 : 1], Type{"usize"});
    e->kind = Expr::PointerMethod;
    e->text = split ? "from_raw_parts_split" : mut ? "from_raw_parts_mut" : "from_raw_parts";
    e->type = Type::compose(mut ? Type::MutableReference : Type::SharedReference,
                            Type::array(element, Type::unsized));
    e->is_place = false;
}
// D584 / D659: whether a value of `t` owns a Linear value: a `<linear T>` parameter, or an
// aggregate (array, optional, result, `own`, struct field, enum payload) holding one, or
// an instance whose `<linear T>` argument holds one (D869). Pointers and references never
// own their referent. `seen` stops recursive instances.
bool Checker::holds_linear(const Type& t,
                  std::optional<std::unordered_set<std::string_view>>& seen) const {
    if (t.pointer() || t.reference() || t.signature_leaf()) {
        return false;
    }
    if (t.contains_linear()) {
        return true; // DF.4a: a `linear struct` value (or one holding it)
    }
    if (t.form == Type::Parameter) {
        if (const auto* active_params = ActiveTypeParameters(program)) {
            for (const auto& parameter : *active_params) {
                if (parameter.linear_bound && parameter.type == t) {
                    return true;
                }
            }
        }
        return false;
    }
    if ((t.element && holds_linear(*t.element, seen)) ||
        (t.error && holds_linear(*t.error, seen))) {
        return true;
    }
    // D589: Uninit<Linear> is not Linear (the obligation returns at assume_init).
    if (t.form != Type::Named || !t.traits || !t.traits->parametric || t.traits->never_drops) {
        return false;
    }
    if (!seen) {
        seen.emplace();
    }
    if (!seen->insert(t.name.str()).second) {
        return false;
    }
    if (auto structure = program.structures->find(t.name);
        structure != program.structures->end()) {
        if (!structure->second->closure && linear_argument(*structure->second, seen)) {
            return true;
        }
        for (const auto& field : structure->second->fields) {
            if (holds_linear(field.type, seen)) {
                return true;
            }
        }
    }
    if (auto enumeration = program.enumerations->find(t.name);
        enumeration != program.enumerations->end()) {
        if (linear_argument(*enumeration->second, seen)) {
            return true;
        }
        for (const auto& variant : enumeration->second->variants) {
            for (const auto& field : variant.fields) {
                if (holds_linear(field.type, seen)) {
                    return true;
                }
            }
        }
    }
    return false;
}
std::optional<lowering::IrType> Checker::layout_type(const Type& t, std::set<std::string>& open) {
    return CheckedIrShape(layout_types, program, t, open);
}
// H9.2b (D-C69): E0872 unless `t` is a table type (symbol_table_shape); `call` names
// the call in the message.
void Checker::link_table_check(const Type& t, Span span, const std::string& call) {
    std::string why;
    if (!symbol_table_shape(program, t, why)) {
        s.fail("E0872", why + " ('" + call + "')", span);
    }
}
// L-7 slice 1: E0102 unless `t` is a reflect struct (reflect_descriptor).
void Checker::reflect_check(const Type& t, Span span) {
    std::string why;
    if (!ReflectDescriptor(program, t, why)) {
        s.fail("E0102", why, span);
    }
}
void Checker::validate_meta_annotation_type(const Type& ann, Span span) {
    if (TypeMentionsParameter(ann)) {
        return;
    }
    const auto found = ann.form == Type::Named ? program.structures->find(ann.name)
                                               : program.structures->end();
    if (found == program.structures->end() || found->second->meta_annotation_targets == 0) {
        s.fail("E0801", "type " + display_type(ann) + " is not a `@meta::annotation` struct",
               span);
    }
}
std::string Checker::meta_short_type_name(const Program& program, const Type& t) {
    if (t.form == Type::Named) {
        if (const auto st = program.structures->find(t.name); st != program.structures->end()) {
            return st->second->name;
        }
        if (const auto en = program.enumerations->find(t.name);
            en != program.enumerations->end()) {
            return en->second->name;
        }
    }
    return crux::display_type(t);
}
void Checker::fold_meta_fn_query(E& e, bool has_only, const Function& target_fn, const Type& ann_type) {
    if (!TypeMentionsParameter(ann_type) && user_annotations_checked) {
        const UserAnnotation* hit = nullptr;
        for (const auto& ua : target_fn.user_annotations) {
            if (ua.resolved_struct == ann_type.name.str()) {
                hit = &ua;
                break;
            }
        }
        if (has_only) {
            const bool found_ann = hit != nullptr;
            e->kind = Expr::Boolean;
            e->text = found_ann ? "true" : "false";
            e->constant = Wide{found_ann ? 1 : 0};
            e->type = Type{"bool"};
            e->args.clear();
            e->type_args.reset();
            e->is_place = false;
            return;
        }
        const Type opt_type = Type::compose(Type::Optional, ann_type);
        e->args.clear();
        e->type_args.reset();
        e->is_place = false;
        if (hit && hit->evaluated) {
            e->kind = Expr::Present;
            e->type = opt_type;
            e->args.push_back(clone_constant(*hit->evaluated, e->span));
        } else {
            e->kind = Expr::Null;
            e->type = opt_type;
        }
        return;
    }
    e->kind = Expr::PointerMethod;
    e->text = has_only ? "meta_fn_has_annotation" : "meta_fn_annotation";
    e->type = has_only ? Type{"bool"} : Type::compose(Type::Optional, ann_type);
    e->cast_type = ann_type;
    e->link_name = target_fn.link_name;
    e->args.clear();
    e->type_args.reset();
    e->is_place = false;
}
void Checker::fold_meta_type_query(E& e, const std::string& method, const Type& target,
                          const Type* ann_type) {
    if (method == "Type.name") {
        e->kind = Expr::Integer;
        e->literal = Expr::Literal::Text;
        e->text = meta_short_type_name(program, target);
        e->type = StringViewType(program, s, e->span);
        e->args.clear();
        e->instance_call.reset();
        e->type_args.reset();
        e->is_place = false;
        return;
    }
    const std::vector<UserAnnotation>* list = nullptr;
    if (target.form == Type::Named) {
        if (const auto st = program.structures->find(target.name);
            st != program.structures->end()) {
            list = &st->second->user_annotations;
        } else if (const auto en = program.enumerations->find(target.name);
                   en != program.enumerations->end()) {
            list = &en->second->user_annotations;
        }
    }
    const UserAnnotation* hit = nullptr;
    if (list && ann_type) {
        for (const auto& ua : *list) {
            if (ua.resolved_struct == ann_type->name.str()) {
                hit = &ua;
                break;
            }
        }
    }
    if (method == "Type.has") {
        const bool found_ann = hit != nullptr;
        e->kind = Expr::Boolean;
        e->text = found_ann ? "true" : "false";
        e->constant = Wide{found_ann ? 1 : 0};
        e->type = Type{"bool"};
        e->args.clear();
        e->instance_call.reset();
        e->type_args.reset();
        e->is_place = false;
        return;
    }
    if (!ann_type) { // only `Type.name` passes none, and it returned above
        return;
    }
    const Type opt_type = Type::compose(Type::Optional, *ann_type);
    e->args.clear();
    e->instance_call.reset();
    e->type_args.reset();
    e->is_place = false;
    if (hit && hit->evaluated) {
        e->kind = Expr::Present;
        e->type = opt_type;
        e->args.push_back(clone_constant(*hit->evaluated, e->span));
    } else {
        e->kind = Expr::Null;
        e->type = opt_type;
    }
}
// std::reflect's builtins: `reflect_descriptor<T>(): StringView` (T's descriptor text) and
// `reflect_kind<V>(): u32` (V's FieldKind code). PointerMethod lowering answers per
// instance (cast_type = T, a parameter in a generic body); a concrete T is checked here.
void Checker::reflect_builtin(E& e, const std::string& name) {
    if (name == "fn_annotation") {
        if (const auto* code = BuiltinArgumentError(*e, 1, 1)) {
            s.fail(code,
                   "reflect::fn_annotation<A>(f) takes one type argument and one function path",
                   e->span);
        }
        const Type ann_type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        validate_meta_annotation_type(ann_type, e->span);
        const auto& arg = e->args[0];
        Function* target_fn = nullptr;
        if (arg && arg->kind == Expr::Name && !scopes.HasLocalRoot(arg->text)) {
            target_fn = find_function(arg->text, arg->span);
        }
        if (!target_fn) {
            s.fail(
                "E0805",
                "`reflect::fn_annotation<A>(f)` requires a function path, not a runtime value",
                arg ? arg->span : e->span);
        }
        fold_meta_fn_query(e, false, *target_fn, ann_type);
        return;
    }
    if (name == "reflect_type_annotation" || name == "reflect_field_annotation" ||
        name == "reflect_variant_annotation") {
        const bool takes_index = name != "reflect_type_annotation";
        if (const auto* code = BuiltinArgumentError(*e, 2, takes_index ? 1 : 0)) {
            s.fail(code, name + "<T, A> takes two type arguments", e->span);
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        const Type ann = ResolveLocalType(program, unit, scopes, (*e->type_args)[1].type, (*e->type_args)[1].span);
        validate_meta_annotation_type(ann, e->span);
        if (!TypeMentionsParameter(t)) {
            if (name == "reflect_field_annotation") {
                reflect_check(t, e->span);
            } else if (name == "reflect_variant_annotation" && !is_meta_enum(program, t)) {
                s.fail("E0102",
                       "type " + display_type(t) + " is not an enum (expected an `enum`)",
                       e->span);
            }
        }
        if (takes_index) {
            expression(e->args[0], Type{"usize"});
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = Type::compose(Type::Optional, ann);
        e->cast_type = t;
        e->type_args.reset();
        e->is_place = false;
        return;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
        s.fail(code, name + "<T>() takes one type argument", e->span);
    }
    const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    if (name == "reflect_descriptor" && t.form != Type::Parameter) {
        reflect_check(t, e->span);
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    if (name == "type_id" || name == "layout_id") {
        const auto id = name == "layout_id" ? LangItem::LayoutId : LangItem::TypeId;
        e->type = LangItemType(program, id, s, e->span);
    } else {
        e->type = name == "reflect_kind" ? Type{"u32"} : StringViewType(program, s, e->span);
    }
    e->cast_type = t;
    e->type_args.reset();
    e->is_place = false;
}
// UA.2 / UA.6: std::meta free builtins.
std::optional<std::string> Checker::meta_builtin_name(const std::string& text) const {
    if (scopes.HasLocalRoot(text)) {
        return std::nullopt;
    }
    const auto selected = FindModuleMember(program, unit, text);
    if (!selected) {
        return std::nullopt;
    }
    if (program.builtin_family(*selected->first, selected->second) != BuiltinFamily::Meta) {
        return std::nullopt;
    }
    if (selected->second == "fields" || selected->second == "variants" ||
        selected->second == "methods" || selected->second == "has_hidden" ||
        selected->second == "of" || selected->second == "annotation" ||
        selected->second == "has_annotation") {
        return selected->second;
    }
    return std::nullopt;
}
bool Checker::meta_builtin(E& e) {
    const auto found = meta_builtin_name(e->text);
    if (!found) {
        return false;
    }
    if (*found == "fields") {
        s.fail("E0805",
               "'meta::fields<T>()' can only appear as the iterable of a `const for` statement",
               e->span);
    }
    if (*found == "variants") {
        s.fail(
            "E0805",
            "'meta::variants<E>()' can only appear as the iterable of a `const for` statement",
            e->span);
    }
    if (*found == "methods") {
        s.fail(
            "E0805",
            "'meta::methods<T>()' can only appear as the iterable of a `const for` statement",
            e->span);
    }
    if (*found == "of") {
        if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
            s.fail(code, "meta::of<T>() takes one type argument and no arguments", e->span);
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        const auto* type_template = RequireLangStruct(program, LangItem::Type, s, e->span);
        const Type type_inst =
            InstantiateType(program, type_template, nullptr, {t}, &unit, e->span);
        auto zero = make_expr();
        zero->kind = Expr::Integer;
        zero->literal = Expr::Literal::Number;
        zero->text = "0";
        zero->constant = Wide{0};
        zero->type = Type{"u8"};
        zero->span = e->span;
        e->kind = Expr::Initializer;
        e->text = type_inst.name.str();
        e->type = type_inst;
        e->args.clear();
        e->field_names = {"_sealed"};
        e->field_indices = {0};
        e->args.push_back(std::move(zero));
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    if (*found == "annotation" || *found == "has_annotation") {
        const bool has_only = *found == "has_annotation";
        if (const auto* code = BuiltinArgumentError(*e, 1, 1)) {
            s.fail(code,
                   "meta::" + *found + "<A>(f) takes one type argument and one function path",
                   e->span);
        }
        const Type ann_type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        validate_meta_annotation_type(ann_type, e->span);
        const auto& arg = e->args[0];
        Function* target_fn = nullptr;
        if (arg && arg->kind == Expr::Name && !scopes.HasLocalRoot(arg->text)) {
            target_fn = find_function(arg->text, arg->span);
        }
        if (!target_fn) {
            s.fail("E0805",
                   "`meta::" + *found + "<A>(f)` requires a function path, not a runtime value",
                   arg ? arg->span : e->span);
        }
        fold_meta_fn_query(e, has_only, *target_fn, ann_type);
        return true;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
        s.fail(code, "meta::has_hidden<T>() takes one type argument and no arguments", e->span);
    }
    const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    if (!is_meta_record(program, t) && !is_self_record_ok(t)) {
        s.fail("E0102",
               "type " + display_type(t) +
                   " does not implement meta::Record (expected a `struct` or `c struct`)",
               e->span);
    }
    if (!TypeMentionsParameter(t)) {
        const bool hidden = meta_has_hidden(program, t, module.name);
        e->kind = Expr::Boolean;
        e->text = hidden ? "true" : "false";
        e->constant = Wide{hidden ? 1 : 0};
        e->type = Type{"bool"};
        e->args.clear();
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    e->kind = Expr::PointerMethod;
    e->text = "meta_has_hidden";
    e->type = Type{"bool"};
    e->cast_type = t;
    e->args.clear();
    e->type_args.reset();
    e->is_place = false;
    return true;
}
// `memory::size_of<T>()` / `memory::align_of<T>()` (spec section 13 Static assertions and
// layout queries): a usize constant when `T` is laid out here, else (a generic `T`) the
// PointerMethod lowering answers per instance (cast_type = T). No unsafe needed.
void Checker::layout_query(E& e, const std::string& name) {
    const std::string spelled = "memory::" + name;
    if (!e->args.empty()) {
        s.fail("E0127", spelled + "<T>() takes no arguments", e->span);
    }
    if (const auto* code = BuiltinArgumentError(*e, 1)) {
        s.fail(code, spelled + " takes one type argument: " + spelled + "<T>()", e->span);
    }
    const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    if (t == Type{"void"} || (t.form == Type::Array && t.length == Type::unsized)) {
        s.fail("E0102", spelled + " needs a sized type; `" + display_type(t) + "` has no size",
               e->span);
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    e->type = Type{"usize"};
    e->cast_type = t;
    e->type_args.reset();
    e->is_place = false;
    e->layout_query = true;
    std::set<std::string> open;
    if (auto laid = layout_type(t, open)) {
        e->constant = Wide(name == "size_of" ? layout_types.alloc_size(*laid)
                                             : layout_types.alignment(*laid));
    }
}
// c-static-assert-ed4: each `.f` of a checked offset_of path links to its field
// declaration (go-to-def / hover / references), like `x.f` (EditorLinks::IndexMember); OffsetPath
// already proved every step a visible struct field.
void Checker::index_offset_path(const Expr& path, Type at) {
    if (!program.resolutions) {
        return;
    }
    std::vector<const Expr*> steps;
    for (const Expr* step = &path; step;
         step = step->kind == Expr::Member ? step->args[0].get() : nullptr) {
        steps.push_back(step);
    }
    std::reverse(steps.begin(), steps.end());
    for (const Expr* step : steps) {
        const auto found = program.structures->find(at.name);
        if (at.form != Type::Named || found == program.structures->end()) {
            return;
        }
        const auto& structure = *found->second;
        const auto name = step->kind == Expr::Member ? step->text : step->text.substr(1);
        const auto field = std::find_if(structure.fields.begin(), structure.fields.end(),
                                        [&](const Field& f) { return f.name == name; });
        if (field == structure.fields.end()) {
            return;
        }
        const auto use = MemberAfter(
            s.text, step->kind == Expr::Member ? step->args[0]->span.end : step->span.start);
        if (const auto* owner = FindUnitByModule(program, structure.module_name)) {
            IndexLink(program, s, use, describe(*owner, structure, *field));
        }
        at = field->type;
    }
}
// `memory::offset_of<T>(.field.path)`: a usize constant (OffsetPath, D669).
void Checker::offset_query(E& e) {
    if (const auto* code = BuiltinArgumentError(*e, 1)) {
        s.fail(code, "memory::offset_of takes one type argument: memory::offset_of<T>(.f)",
               e->span);
    }
    if (e->args.size() != 1) {
        s.fail("E0834", "memory::offset_of<T>(.field.path) takes one field path", e->span);
    }
    const Type root = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    const uint64_t offset = OffsetPath(program, unit, root, *e);
    index_offset_path(*e->args[0], root);
    e->kind = Expr::Integer;
    e->literal = Expr::Literal::Number;
    e->text = std::to_string(offset);
    e->type = Type{"usize"};
    e->constant = Wide(offset);
    e->args.clear();
    e->type_args.reset();
    e->is_place = false;
    e->layout_query = true;
}
// `static_assert(condition, "message");` (spec section 13): a section 5 constant bool;
// false or not constant = E0835 with the message. A block statement becomes the constant
// `true` (no code); a module item is checked after the bodies' signatures resolve.
// keep_operands: the checked condition stays so the LSP can hover the folded layout queries
// inside it (c-static-assert-ed3 module items, c-raw-mem-ed4 block statements).
// L3 (D638): `assert(cond)` / `assert(cond, "message")`, a builtin on in every profile:
// false panics P0009 at the call with the message and the condition's source text. Becomes
// Expr::PointerMethod "assert" (args = the condition); link_name carries the whole panic
// text, fixed at compile time (a lazy `$"..."` message waits, hardening-debt L3).
void Checker::assertion(E& e) {
    const bool wrong_count = e->args.empty() || e->args.size() > 2;
    if (wrong_count || (e->args.size() == 2 && (e->args[1]->literal != Expr::Literal::Text ||
                                                e->args[1]->kind != Expr::Integer))) {
        s.fail(wrong_count ? "E0127" : "E0102",
               "assert takes a condition and an optional string literal message", e->span);
    }
    expression(e->args[0], Type{"bool"});
    const auto& span = e->args[0]->span;
    std::string condition = s.text.substr(span.start, span.end - span.start);
    for (auto& c : condition) {
        c = c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
    }
    std::string text = "P0009: assertion failed: ";
    text += e->args.size() == 2 ? e->args[1]->text + " (" + condition + ")" : condition;
    e->args.resize(1);
    e->kind = Expr::PointerMethod;
    e->text = "assert";
    e->link_name = text;
    e->type = Type{"void"};
    e->is_place = false;
}
// RF2.d.6 (D1099): whether `e` reads a field / element of a literal aggregate (a composite
// constant's copied tree: `P.x`, `ARR[1]`).
bool Checker::reads_literal_part(const Expr& e) {
    if (e.kind == Expr::Variant || (e.kind == Expr::PointerMethod &&
                                    (e.text == "distinct_repr" || e.text == "enum_from_raw"))) {
        return true;
    }
    if ((e.kind == Expr::Member || e.kind == Expr::Index) && !e.args.empty() && e.args[0]) {
        const Expr* base = e.args[0].get();
        // Rvalue field and array access materialize the copied literal in a temporary.
        while ((base->kind == Expr::Member || base->kind == Expr::Index ||
                base->kind == Expr::Temporary) &&
               !base->args.empty() && base->args[0]) {
            base = base->args[0].get();
        }
        if (base->kind == Expr::Initializer || base->kind == Expr::ArrayLiteral ||
            base->kind == Expr::ArrayRepeat) {
            return true;
        }
    }
    return std::any_of(e.args.begin(), e.args.end(),
                       [](const E& arg) { return arg && reads_literal_part(*arg); });
}
// UA2 / P1: `e` asks `meta::has_hidden`, a `meta::Type` query, or a generic `const fn`
// call about a type that mentions a type parameter, so it folds only per instance. A bare
// generic layout query (`size_of<T>` etc.) stays E0835 (test_static_assert pins it).
bool Checker::asks_generic_query(const Expr& e) const {
    if (e.kind == Expr::PointerMethod && e.text == "meta_has_hidden" &&
        TypeMentionsParameter(e.cast_type)) {
        return true;
    }
    if (e.kind == Expr::Call && e.instance_call && e.instance_call->generic) {
        const Function* g = e.instance_call->generic;
        const bool meta_type_query = g->builtin &&
                                     program.builtin_family(*g) == BuiltinFamily::Meta &&
                                     g->name.starts_with("Type.");
        const bool parametric_arg =
            std::ranges::any_of(e.instance_call->args,
                                [](const Type& t) { return TypeMentionsParameter(t); }) ||
            (!e.args.empty() && e.args[0] && TypeMentionsParameter(e.args[0]->type));
        if (meta_type_query && parametric_arg) {
            return true;
        }
        if (const_callee(e, true) != nullptr &&
            std::ranges::any_of(e.instance_call->args,
                                [](const Type& t) { return TypeMentionsParameter(t); })) {
            return true;
        }
    }
    return std::any_of(e.args.begin(), e.args.end(),
                       [this](const auto& a) { return a && asks_generic_query(*a); });
}
void Checker::static_assertion(E& e, bool keep_operands) {
    const bool wrong_count = e->args.size() != 2;
    if (wrong_count || e->args[1]->literal != Expr::Literal::Text ||
        e->args[1]->kind != Expr::Integer) {
        s.fail(wrong_count ? "E0127" : "E0102",
               "static_assert takes a condition and a string literal message", e->span);
    }
    expression(e->args[0], Type{"bool"});
    const std::string& message = e->args[1]->text;
    const bool defer_generic =
        keep_operands && current_function && asks_generic_query(*e->args[0]);
    if (!defer_generic) {
        run_const_calls(e->args[0], "static_assert"); // L-7 slice 3: const fn calls
        if (!e->args[0]->constant && reads_literal_part(*e->args[0])) {
            // RF2.d.6 (D1099): a field / element of a composite constant (`P.x == 1`, its use a
            // copied literal tree) folds through the interpreter; anything else stays E0835.
            const auto hooks = const_generics();
            const auto outcome = const_eval::expression(
                *e->args[0], [&](const Expr& call) { return const_callee(call, false); },
                &hooks);
            if (outcome.error.empty() && outcome.value) {
                e->args[0]->constant = *outcome.value;
            }
        }
    }
    if (!e->args[0]->constant && defer_generic) {
        // UA2: the condition holds per instance (`!meta::has_hidden<Self>()` in a default
        // interface body); the program pass checks it at each conformance / concrete call.
        fn_static_assert_reqs.push_back(
            {current_function, e->args[0].get(), message, module.name});
        e->kind = Expr::Boolean;
        e->text = "true";
        // The instantiator re-checks it in every instance it clones (codegen/instances.cpp),
        // which also covers instances this pass cannot see (a generic conformance's target,
        // a generic caller forwarding its parameter).
        e->link_name = std::string(deferred_static_assert_mark);
        e->type = Type{"bool"};
        e->constant = Wide(1);
        e->is_place = false;
        return;
    }
    if (!e->args[0]->constant) {
        s.fail("E0835", "static_assert condition is not a constant: " + message,
               e->args[0]->span);
    }
    if (*e->args[0]->constant == 0) {
        s.fail("E0835", "static_assert failed: " + message, e->args[0]->span);
    }
    e->kind = Expr::Boolean;
    e->text = "true";
    if (!keep_operands) {
        e->args.clear();
    }
    e->type = Type{"bool"};
    e->constant = Wide(1);
    e->is_place = false;
}
// H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): the byte-level operations, rewritten
// to Expr::PointerMethod (text = the name, cast_type = the target / element type).
// `bitcast<U>(v)` / `zeroed<T>()` / `bytes_of[_mut](&v)` / `read_from<T>(bytes, offset)`
// are safe for Plain types only (E0832); `transmute<U>(v)` is unsafe (E0830) for any type.
// A size mismatch is E0831; a generic side cannot be sized here, so it is E0831 too (D674).
bool Checker::byte_operation_name(std::string_view name) {
    static constexpr std::array<std::string_view, 7> names{
        "bitcast", "transmute", "bytes_of", "bytes_of_mut", "zeroed", "c_zeroed", "read_from"};
    return std::find(names.begin(), names.end(), name) != names.end();
}
void Checker::byte_operation(E& e, const std::string& name) {
    const std::string spelled = "memory::" + name;
    const bool cast = name == "bitcast" || name == "transmute";
    const bool view = name == "bytes_of" || name == "bytes_of_mut";
    if (name == "transmute" && unsafe_depth == 0) {
        diagnostic_rules::require_unsafe(
            s,
            "'memory::transmute' requires an `unsafe { }` block (the bytes must be a "
            "valid value of the target type); use memory::bitcast for Plain types",
            e->span);
    }
    const size_t want = name == "zeroed" || name == "c_zeroed" ? 0
                        : name == "read_from"                  ? 2
                                                               : 1;
    if (e->args.size() != want) {
        s.fail("E0127",
               spelled + " takes " +
                   (want == 0   ? std::string("no arguments")
                    : want == 1 ? std::string("one argument")
                                : std::string("two arguments: (bytes, offset)")),
               e->span);
    }
    std::optional<Type> target;
    if (e->type_args) {
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            s.fail(code, spelled + " takes one type argument", e->span);
        }
        target = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    } else if (!view) {
        s.fail("E0127", spelled + " needs its type argument: " + spelled + "<T>(..)", e->span);
    }
    const auto not_plain = [&](const Type& t, Span span) {
        s.fail("E0832",
               spelled +
                   " needs a Plain type (every bit pattern valid: integers, floats, "
                   "arrays and padding-free structs of them); `" +
                   display_type(t) + "` is not Plain" + PlainFailureTail(program, t),
               span);
    };
    const auto sized = [&](const Type& t) -> std::optional<uint64_t> {
        std::set<std::string> open;
        if (auto laid = layout_type(t, open)) {
            return layout_types.alloc_size(*laid);
        }
        return std::nullopt;
    };
    Type produced{"void"};
    if (cast) {
        if (!target || *target == Type{"void"}) {
            s.fail("E0102", spelled + " needs a sized target type", e->span);
        }
        expression(e->args[0]);
        const Type& from = e->args[0]->type;
        if (name == "bitcast") {
            if (!PlainType(program, from)) {
                not_plain(from, e->args[0]->span);
            }
            if (!PlainType(program, *target)) {
                not_plain(*target, e->span);
            }
        }
        const auto a = sized(from), b = sized(*target);
        // RF1.d (D1027): a side naming a type parameter is sized per instance
        // (byte_cast_instance_error, run by the generic clone pass).
        const bool generic_side =
            (!a && TypeMentionsParameter(from)) || (!b && TypeMentionsParameter(*target));
        if (generic_side) {
            produced = *target;
        } else if (!a || !b || *a != *b) {
            s.fail("E0831",
                   spelled + " needs equal sizes: `" + display_type(from) + "` is " +
                       (a ? std::to_string(*a) + " bytes" : std::string("not sized here")) +
                       ", `" + display_type(*target) + "` is " +
                       (b ? std::to_string(*b) + " bytes" : std::string("not sized here")),
                   e->span);
        }
        produced = *target;
    } else if (view) {
        const bool mut = name == "bytes_of_mut";
        expression(e->args[0]);
        const Type& reference = e->args[0]->type;
        if (mut ? reference.form != Type::MutableReference : !reference.reference()) {
            s.fail("E0102",
                   spelled + " takes " + (mut ? "a `&mut` reference" : "a reference") + ": " +
                       spelled + (mut ? "(&mut v)" : "(&v)"),
                   e->args[0]->span);
        }
        const Type& pointee = *reference.element;
        if (target && *target != pointee) {
            s.fail("E0102",
                   spelled + "<" + display_type(*target) + "> takes a reference to `" +
                       display_type(*target) + "`",
                   e->args[0]->span);
        }
        if (!PlainType(program, pointee)) {
            not_plain(pointee, e->args[0]->span);
        }
        target = pointee;
        produced = Type::compose(mut ? Type::MutableReference : Type::SharedReference,
                                 Type::array(Type{"u8"}, Type::unsized));
    } else if (name == "c_zeroed") {
        std::set<std::string> open;
        if (const auto why = ZeroValidFailure(program, *target, open); !why.empty()) {
            s.fail("E0832",
                   spelled +
                       " needs a type whose all-zero bytes are a valid value (numbers, "
                       "nullable pointers, c enums, records and arrays of them; padding "
                       "is fine); `" +
                       display_type(*target) + "` is not: " + why,
                   e->span);
        }
        produced = *target;
    } else {
        if (!PlainType(program, *target)) {
            not_plain(*target, e->span);
        }
        if (name == "read_from") {
            expression(e->args[0], Type::compose(Type::SharedReference,
                                                 Type::array(Type{"u8"}, Type::unsized)));
            expression(e->args[1], Type{"usize"});
        }
        produced = *target;
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    e->type = produced;
    e->cast_type = *target;
    e->type_args.reset();
    e->is_place = false;
}
// H2.2a slice 2 + H2.2b: the compiler-provided `std::memory` functions (history.md#raw-memory
// Unsafe operations rows 5 / 6, Provenance lowering). Rewritten to Expr::PointerMethod
// (text = the function name, args as written); false for any other call.
// SA.6 slice 3 (D-C296): calls bind by the `@runtime::builtin` declaration (std::memory::core
// declares them bodiless; the facade re-exports them), not by a name list.
bool Checker::memory_intrinsic_declared(const Module& owner, const std::string& name) const {
    const auto family = program.builtin_family(owner, name);
    return family == BuiltinFamily::Memory || family == BuiltinFamily::Arch ||
           family == BuiltinFamily::Hint || family == BuiltinFamily::Reflect;
}
std::optional<std::string> Checker::memory_intrinsic_name(const std::string& text) {
    // H2.3c: `uninit_value<T>()` = a T with no store (Uninit.new's body); std::memory only.
    // GE.1b: std::memory's own bodies name its operations unqualified (`forget(..)`).
    if (text.find('.') == std::string::npos && memory_intrinsic_declared(module, text)) {
        return text;
    }
    // An import binds by the declaration it names (`import std::memory::size_of;`), exactly
    // like the qualified spelling; a local of that name shadows it.
    if (scopes.HasLocalRoot(text)) {
        return std::nullopt;
    }
    auto selected = FindModuleMember(program, unit, text);
    if (!selected && (text == "size_of" || text == "align_of" || text == "offset_of") &&
        !ModuleShadowsName(unit, text)) {
        selected = FindModuleMember(program, unit, "$" + text);
    }
    if (!selected || !memory_intrinsic_declared(*selected->first, selected->second)) {
        return std::nullopt;
    }
    return selected->second;
}
// R5.1b (history.md#r5-alloc-collections): the raw allocation trio. `alloc(size, align): u8*?`
// is safe (None on failure); `free(p, size, align)` / `realloc(p, old, align,
// new): u8*?` are unsafe (p must come from this trio with the same size + align). A
// constant align that is not a power of two is E0844; a runtime one panics P0010.
void Checker::raw_allocation(E& e, const std::string& name) {
    const std::string spelled = "memory::" + name;
    if (name != "alloc" && unsafe_depth == 0) {
        diagnostic_rules::require_unsafe(
            s,
            "'" + spelled +
                "' requires an `unsafe { }` block (the pointer must come from "
                "memory::alloc / realloc with the same size and align)",
            e->span);
    }
    if (e->type_args) {
        s.fail("E0127", spelled + " takes no type arguments", e->span);
    }
    const size_t want = name == "alloc" ? 2 : name == "free" ? 3 : 4;
    if (e->args.size() != want) {
        s.fail("E0127", spelled + " takes " + std::to_string(want) + " arguments", e->span);
    }
    const auto byte_pointer = Type::compose(Type::Pointer, Type{"u8"});
    size_t align_at = 1;
    if (name != "alloc") {
        expression(e->args[0], byte_pointer);
        align_at = 2;
    }
    for (size_t i = name == "alloc" ? 0 : 1; i < want; ++i) {
        expression(e->args[i], Type{"usize"});
    }
    if (const auto& align = e->args[align_at]->constant) {
        const Wide value = *align;
        if (value <= 0 || (value & (value - 1)) != 0) {
            s.fail("E0844", spelled + " alignment must be a power of two (1, 2, 4, ..)",
                   e->args[align_at]->span);
        }
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    e->type = name == "free" ? Type{"void"} : Type::compose(Type::Optional, byte_pointer);
    e->is_place = false;
}
bool Checker::memory_intrinsic(E& e, const std::optional<Type>& expected) {
    const auto found = memory_intrinsic_name(e->text);
    if (!found) {
        return false;
    }
    const std::string& name = *found;
    if (name == "size_of" || name == "align_of") {
        layout_query(e, name);
        return true;
    }
    if (name == "offset_of") {
        offset_query(e);
        return true;
    }
    if (byte_operation_name(name)) {
        byte_operation(e, name);
        return true;
    }
    if (name == "has_feature") {
        has_feature_call(e);
        return true;
    }
    if (name == "reflect_descriptor" || name == "reflect_kind" || name == "type_id" ||
        name == "layout_id" || name == "type_name" || name == "reflect_type_annotation" ||
        name == "reflect_field_annotation" || name == "reflect_variant_annotation" ||
        name == "fn_annotation") {
        reflect_builtin(e, name);
        return true;
    }
    if (name == "uninit_value") {
        if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
            s.fail(code, "uninit_value<T>() takes one type argument", e->span);
        }
        e->kind = Expr::PointerMethod;
        e->type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        e->cast_type = e->type;
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    if (name == "black_box") {
        if (e->args.size() != 1) {
            s.fail("E0127", "hint::black_box takes one argument", e->span);
        }
        std::optional<Type> explicit_type;
        if (e->type_args) {
            if (const auto* code = BuiltinArgumentError(*e, 1)) {
                s.fail(code, "hint::black_box takes at most one type argument", e->span);
            }
            explicit_type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        }
        const auto inner_expected = explicit_type ? explicit_type : expected;
        expression(e->args[0], inner_expected);
        const Type result_type = explicit_type ? *explicit_type : e->args[0]->type;
        if (result_type.name == "void") {
            s.fail("E0102", "hint::black_box cannot take void", e->span);
        }
        e->kind = Expr::PointerMethod;
        e->text = "black_box";
        e->type = result_type;
        e->cast_type = result_type;
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    if (name == "alloc" || name == "free" || name == "realloc") {
        raw_allocation(e, name);
        return true;
    }
    const bool maker = name == "with_exposed_provenance" || name == "without_provenance";
    const std::string spelled = "memory::" + name;
    if (name != "forget" && unsafe_depth == 0) {
        diagnostic_rules::require_unsafe(
            s,
            "'" + spelled + "' requires an `unsafe { }` block (" +
                (maker ? "the address must belong to an exposed allocation or "
                         "non-Agni memory"
                       : "both ranges must be live and aligned for count elements") +
                ")",
            e->span);
    }
    const size_t want = maker || name == "forget" ? 1 : 3;
    if (e->args.size() != want) {
        s.fail("E0127",
               spelled + (want == 1 ? " takes one argument" : " takes three arguments"),
               e->span);
    }
    std::optional<Type> element;
    if (e->type_args) {
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            s.fail(code, spelled + " takes one type argument", e->span);
        }
        element = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
    } else if (maker) {
        s.fail("E0127", spelled + " needs the pointee type: " + spelled + "<T>(address)",
               e->span);
    }
    Type call_type{"void"};
    if (maker) {
        expression(e->args[0], Type{"usize"});
        call_type = Type::compose(Type::Pointer, *element);
    } else if (name == "forget") {
        if (element) {
            expression(e->args[0], *element);
        } else {
            expression(e->args[0]);
        }
        // D584: a Linear value ends only through its consuming API, never a safe leak.
        // D659: checked on the value's whole type, so wrapping it does not hide it.
        std::optional<std::unordered_set<std::string_view>> seen;
        if (holds_linear(e->args[0]->type, seen)) {
            s.fail("E0102",
                   "memory::forget cannot end a Linear value (or one holding a Linear "
                   "value); use its consuming API",
                   e->span);
        }
        // D1092: only drop glue can release optional linear fields and
        // cancel opaque frames. A safe leak would skip it.
        if (e->args[0]->type.contains_released_linear()) {
            s.fail("E0102",
                   "memory::forget cannot end a value whose cleanup may release a Linear "
                   "value; let it drop",
                   e->span);
        }
    } else {
        // copy(src: const T*, dst: T*, count) / set_bytes(dst: T*, value: u8, count).
        const bool fill = name == "set_bytes";
        if (element) {
            expression(e->args[0],
                       Type::compose(fill ? Type::Pointer : Type::ConstPointer, *element));
        } else {
            expression(e->args[0]);
            if (!e->args[0]->type.pointer()) {
                s.fail("E0102", spelled + " takes a pointer first", e->args[0]->span);
            }
            element = *e->args[0]->type.element;
        }
        if (fill && e->args[0]->type.form != Type::Pointer) {
            s.fail("E0102", "memory::set_bytes writes; it needs a `T*`, not `const T*`",
                   e->args[0]->span);
        }
        if (*element == Type{"void"}) {
            s.fail("E0102",
                   spelled + " needs a sized pointee; cast `void*` with cast<u8>() first",
                   e->span);
        }
        if (fill) {
            expression(e->args[1], Type{"u8"});
        } else {
            expression(e->args[1], Type::compose(Type::Pointer, *element));
        }
        expression(e->args[2], Type{"usize"});
    }
    e->kind = Expr::PointerMethod;
    e->text = name;
    e->type = call_type;
    e->type_args.reset();
    e->is_place = false;
    return true;
}

}  // namespace crux
