#include "ir/reflection.h"
#include "lowering/SourcePaths.hpp"
#include "lowering/api/error_traces.h"
#include "lowering/api/options.h"
#include "lowering/backend.hpp"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/link_name.h"
#include "model/program.h"
#include "model/type.h"
#include "model/type_identity.h"
#include "model/wide_constant.h"
#include "model/wide_decimal.h"
#include "source/span.h"
#include "target.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::lowering {
namespace {
// A runtime allocation (crux_allocate / crux_try_allocate) is untyped memory that now holds
// the payload: the one escape both `new` paths share.
Addr allocation(const Value& pointer, IrType payload) {
    return Addr::assume(pointer, payload);
}
} // namespace
Addr Backend::referent(const Expr& reference, const Type& type) {
    // A reference erases its referent's type in the IR.
    return Addr::assume(expression(reference), ir(type));
}
Addr Backend::address(const Expr& e) {
    switch (e.kind) {
    case Expr::Name:
        return e.link_name.empty() ? place(e.symbol) : constant(e.link_name);
    case Expr::PlaceValue:
        if (!compound_place && compound_late) {
            compound_place = address(*std::exchange(compound_late, nullptr));
        }
        if (!compound_place) {
            throw std::logic_error("internal error: compound operand outside its assignment");
        }
        return *compound_place;
    case Expr::Dereference: {
        // The pointer operand is a value (loads in it are accesses, checked: expression()
        // clears raw_place).
        const bool skip = raw_place;
        auto target = referent(*e.args[0], e.type);
        if (e.args[0]->type.pointer() && !skip) {
            aligned(target.value(types), e.type, e.span); // H2.4a: `*p` accesses the pointee
        }
        return target;
    }
    case Expr::Member: {
        auto base = address(*e.args[0]);
        return fn.field(base, e.field_indices[0]);
    }
    case Expr::Index: {
        // PF1.c inlines a composite `const` as its literal: a constant literal base indexes its
        // shared read-only global in place, no per-use copy of the whole array (a 16 KiB QPACK
        // Huffman table was copied per decode).
        const Expr* base = e.args[0].get();
        if (base->kind == Expr::Temporary && !base->type.needs_cleanup()) {
            base = base->args[0].get();
        }
        if (auto global = array_constant(*base)) {
            const auto index = expression(*e.args[1]);
            const auto length = fn.integer(types.i64(), std::to_string(base->type.length));
            guard(fn.icmp(Pred::Uge, index, length), "P0006", e.span);
            return fn.element(*global, index, true);
        }
        auto [pointer, length] = array_storage(*e.args[0]);
        const auto index = expression(*e.args[1]); // a value: raw_place cleared
        auto outside = fn.icmp(Pred::Uge, index, length);
        guard(outside, "P0006", e.span);
        if (e.args[0]->type.length == Type::unsized) {
            return fn.offset(pointer, index);
        }
        return fn.element(pointer, index, true);
    }
    case Expr::Temporary: {
        // A checker temporary (rvalue receiver, array base, owner dereference) lives until its
        // statement ends, where pending temporaries are dropped: a statement slot when in memory.
        statement_local(e.symbol, e.type);
        const auto& local = locals.at(e.symbol);
        if (memory(e.type)) {
            into(*e.args[0], local.slot);
        } else {
            fn.store(expression(*e.args[0]), local.slot);
        }
        consume(*e.args[0]);
        if (e.type.needs_cleanup()) {
            fn.store(fn.boolean(true), local.live);
            pending_temporaries.push_back(local_resource(e.symbol, e.type));
        }
        return local.slot;
    }
    default:
        throw std::logic_error("internal error: non-place address requested");
    }
}
// Base pointer and element count of an array place or of a slice's referent: the array itself
// when sized, else its first element.
std::pair<Addr, Value> Backend::array_storage(const Expr& base) {
    if (base.type.length == Type::unsized) {
        if (base.kind != Expr::Dereference) {
            throw std::logic_error("internal error: unsized array without a slice view");
        }
        const auto view = expression(*base.args[0]);
        // Slice data erases its element type in the IR.
        auto data = Addr::assume(fn.extract(view, 0), ir(*base.type.element));
        return {data, fn.extract(view, 1)};
    }
    auto pointer = address(base);
    return {pointer, fn.integer(types.i64(), std::to_string(base.type.length))};
}
Value Backend::interface_reference(const Expr& coercion) {
    std::string table_name = coercion.link_name;
    std::vector<std::string> slot_names = coercion.field_names;
    const bool static_fn = table_name == static_fn_vtable;
    const bool owned_fnptr = table_name == owned_fn_pointer_vtable;
    const bool ref_once = table_name == ref_once_vtable;
    Value data = static_fn ? fn.null_pointer() : expression(*coercion.args[0]);
    if (ref_once) {
        // L7.4: `&mut FnOnce(..)` pairs { data_ptr, flag_ptr } on caller frame; `call_once` clears
        // the caller's live flag if called, else the caller drops on scope exit.
        const Expr* target_expr = coercion.args[0]->args[0].get();
        const int target_sym = target_expr->symbol;
        const bool owns_cleanup = target_sym >= 0 && target_expr->type.needs_cleanup();
        const Value flag_ptr = owns_cleanup
                                   ? local_resource(target_sym, target_expr->type).flag.value(types)
                                   : fn.null_pointer();
        const IrType wrapper_type = types.literal({types.ptr(), types.ptr()}, false);
        const Addr wrapper = fn.stack_slot(
            "%refonce$" + std::to_string(reinterpret_cast<uintptr_t>(&coercion)), wrapper_type);
        fn.store(data, fn.field(wrapper, 0));
        fn.store(flag_ptr, fn.field(wrapper, 1));
        data = wrapper.value(types);
        if (coercion.args[0]->type.element->owned_closure()) {
            slot_names = {GetOnceThunk(*coercion.type.element,
                                     slot_names[0] == "1" ? "$refonce_own1" : "$refonce_own0")};
        } else {
            slot_names = {GetOnceThunk(*coercion.args[0]->type.element, "$refonce$" + slot_names[0])};
        }
        table_name = "crux_vt$" + slot_names[0];
    } else if (table_name == fn_pointer_vtable) {
        // d3 slice 6 (D754): `&p` of a `fn(A): R` -> one thunk slot per IR signature.
        slot_names = {GetPointerThunk(*coercion.args[0]->type.element)};
        table_name = "crux_vt$" + slot_names[0];
    } else if (static_fn) {
        // L-DX.4: fn item or capture-free closure -> `own Fn` with null env pointer, 0 alloc.
        const std::string& target_fn =
            (!coercion.args.empty() && !coercion.args[0]->link_name.empty())
                ? coercion.args[0]->link_name.str()
                : slot_names[0];
        slot_names = {GetOnceThunk(coercion.args[0]->type, target_fn)};
        table_name = "crux_vt$" + slot_names[0];
    } else if (owned_fnptr) {
        // L-DX.4: runtime `fn(A): R` pointer -> `own Fn` with code pointer as data, 0 alloc.
        slot_names = {GetOnceThunk(coercion.args[0]->type, "")};
        table_name = "crux_vt$" + slot_names[0];
    }
    if (!static_fn && !owned_fnptr && coercion.type.owned_closure() &&
        coercion.type.element->fn_interface_once() && slot_names.size() == 1 &&
        !slot_names[0].empty()) {
        // d4 slice 4 (D756): an `own FnOnce` call consumes the env through slot 0.
        slot_names = {GetOnceThunk(*coercion.args[0]->type.element, slot_names[0])};
    }
    auto found = vtables.find(table_name);
    if (found == vtables.end()) {
        std::vector<Callee> slots;
        slots.reserve(slot_names.size() + 1);
        for (const auto& slot : slot_names) {
            slots.push_back(slot.empty() ? Callee{} : module.callee(slot));
        }
        // d1b (D828): trailing release slots after the requirements: T's drop glue (null when
        // T needs no cleanup), then T's size and align, so an erased owner can release T.
        std::vector<uint64_t> words;
        if (static_fn || owned_fnptr || ref_once) {
            slots.push_back(Callee{});
            words = {0, 1};
        } else {
            const Type& concrete = *coercion.args[0]->type.element;
            slots.push_back(concrete.needs_cleanup() ? module.callee(drop_name(concrete))
                                                     : Callee{});
            const auto held = ir(concrete);
            words = {types.alloc_size(held), types.alignment(held)};
        }
        found =
            vtables.emplace(table_name, module.vtable(table_name, !cgu.whole_program, slots, words))
                .first;
    }
    const auto table = found->second.value(types);
    if (!static_fn && !owned_fnptr && !ref_once) {
        consume(*coercion.args[0]); // d4 slice 3: an `own Env` moves into the `own Fn(..)`
    }
    auto fat = fn.insert(fn.poison(ir(coercion.type)), data, 0);
    return fn.insert(fat, table, 1);
}
void Backend::release_owned_closure(const Value& fat, bool drop, std::size_t method_slots,
                                    const Type* label_type) {
    const auto data = fn.extract(fat, 0);
    const auto table = fn.extract(fat, 1);
    // Vtable layout: [method_slots.., drop, size, align] (D748 + D828).
    const std::size_t total = method_slots + 3;
    auto slot = [&](std::size_t i) { return vtable_slot(table, total, i); };
    if (drop) {
        const auto glue_slot = slot(method_slots);
        auto yes = label(), end = label();
        fn.br(fn.icmp(Pred::Ne, glue_slot, fn.null_pointer()), yes, end);
        begin(yes);
        const Callee glue{"crux_drop", types.void_type(), {types.ptr()}, {IrType{}}, {}};
        fn.call_indirect(glue, glue_slot, {Arg(data)});
        jump(end);
        begin(end);
    }
    const auto size = fn.cast(CastOp::PtrToInt, slot(method_slots + 1), types.i64());
    auto nonzero = label(), released = label();
    fn.br(fn.icmp(Pred::Ne, size, fn.integer(types.i64(), "0")), nonzero, released);
    begin(nonzero);
    const auto align = fn.cast(CastOp::PtrToInt, slot(method_slots + 2), types.i64());
    fn.call(
        module.callee("crux_deallocate"),
        {data, size, align, type_label(label_type ? *label_type : Type{"closure"}).value(types)});
    jump(released);
    begin(released);
}
Addr Backend::box_label(const Type& payload) {
    if (payload.form == Type::Named) {
        const auto found = program.structures->find(payload.name.str());
        if (found != program.structures->end() && found->second->closure) {
            return type_label(Type{"closure"});
        }
    }
    return type_label(payload);
}
// RF2.d.6 (F-043): a range [0, bound] an integer operand cannot leave, from its shape:
// `x & C` (C >= 0: the result keeps only C's bits), `x % C` (unsigned, C > 0) and `x >> k`
// (unsigned, constant k). nullopt = unknown. Lets `((raw >> 60) & 0xF) as u8` drop its P0004
// check, so --deny-panic-from sees no panic there.
static std::optional<Wide> known_bound(const Expr& e) {
    if (e.constant) {
        return *e.constant >= 0 ? std::optional<Wide>(*e.constant) : std::nullopt;
    }
    if (e.kind != Expr::Binary || e.args.size() != 2 || !e.type.integer()) {
        return std::nullopt;
    }
    const auto& left = *e.args[0];
    const auto& right = *e.args[1];
    if (e.text == "&") {
        const auto a = known_bound(left), b = known_bound(right);
        if (a && b) {
            return std::min(*a, *b);
        }
        return a ? a : b;
    }
    if (e.text == "%" && !e.type.signed_int() && right.constant && *right.constant > 0) {
        return *right.constant - 1;
    }
    if (e.text == ">>" && !e.type.signed_int() && right.constant && *right.constant >= 0 &&
        *right.constant < e.type.bits()) {
        return known_bound(left).value_or(maximum(left.type)) >> static_cast<int>(*right.constant);
    }
    return std::nullopt;
}
// A pointer to `e`'s value, readable until other user code runs. Places are not copied.
Addr Backend::view(const Expr& e) {
    if (e.is_place) {
        return address(e);
    }
    if (e.type.needs_cleanup()) {
        // The owned temporary stays authoritative until a consumer clears its flag.
        const auto& resource = owned_temporary(e);
        construct(e, resource.pointer);
        fn.store(fn.boolean(true), resource.flag);
        pending_temporaries.push_back(resource);
        return resource.pointer;
    }
    if (e.kind == Expr::Member) {
        return field(e);
    }
    auto dest = scratch(e.type);
    if (!memory(e.type)) {
        // H4.2c: a scalar rvalue (a niche `T*?` call result) is spilled, not constructed.
        fn.store(expression(e), dest);
        return dest;
    }
    construct(e, dest);
    return dest;
}
// The field of an rvalue struct, read in place from its materialised base.
Addr Backend::field(const Expr& e) {
    auto base = view(*e.args[0]);
    return fn.field(base, e.field_indices[0]);
}
Value Backend::expression(const Expr& e) {
    if (memory(e.type)) {
        throw std::logic_error("internal error: memory value lowered as an SSA value");
    }
    const ValueScope value_scope(raw_place); // H2.4a nit: a value is never a `&raw` operand
    const DebugRestore at(*this, e.span.start);
    // Claim the owned slot before the operands so slot numbering stays pre-order.
    const bool owned = e.kind != Expr::Temporary && e.type.needs_cleanup() && !e.is_place;
    const ResourceSlot* resource = owned ? &owned_temporary(e) : nullptr;
    // A scalar result never points into scratch (borrows reach places or Temporary slots), so
    // the copies built for it, such as `make().tag`'s struct, are dead once it is computed.
    const auto mark = taken_scratch.size();
    auto value = expression_value(e);
    release_scratch(mark);
    // The producer's own result type against the Agni type: a producer that emitted the wrong
    // width is a lowering bug, caught here rather than by every consumer.
    if (e.type.name == "void") {
        if (value || value.ref) {
            type_mismatch("expression", "no value",
                          value.type ? value.type.text() : std::string("untyped value"),
                          fn.function());
        }
    } else if (value.type != ir(e.type)) {
        type_mismatch("expression", ir(e.type).text(),
                      value.type ? value.type.text() : std::string("no value"), fn.function());
    }
    if (resource) {
        fn.store(value, resource->pointer);
        fn.store(fn.boolean(true), resource->flag);
        pending_temporaries.push_back(*resource);
    }
    return value;
}
Value Backend::expression_value(const Expr& e) {
    if (e.constant) {
        // Fault injection (ir-width): the constant at the wrong width.
        return fn.integer(options.width_fault ? types.i64() : ir(e.type), WideDecimal(*e.constant));
    }
    if (e.floating_constant) {
        return fn.floating_constant(ir(e.type), floating_bits(*e.floating_constant));
    }
    if (e.kind == Expr::Integer &&
        (e.literal == Expr::Literal::Text || e.literal == Expr::Literal::Bytes)) {
        // L4: `@build::embed` bytes share the static text constant ({ptr, len} like StringView).
        return text_view(e.text);
    }
    if (e.kind == Expr::Integer && e.literal == Expr::Literal::DirEntries) {
        return embed_dir_view(e);
    }
    switch (e.kind) {
    case Expr::Await:
        throw std::logic_error("internal error: await outside its suspension statement");
    case Expr::Try:
        return attempt(e);
    case Expr::Match:
        return match_expression(e);
    case Expr::New: {
        // The payload is fully built before allocation, so nested `new` allocates first.
        const auto& payload = *e.type.element;
        const bool in_memory = memory(payload);
        Addr built;
        Value value;
        if (in_memory) {
            built = view(*e.args[0]);
        } else {
            value = expression(*e.args[0]);
        }
        auto [ln, col] = source->position(e.span.start);
        const auto label = box_label(payload).value(types);
        // R5.1a: the payload's own alignment (`@layout::align(64)` gets a 64-aligned block).
        const auto held = ir(payload);
        auto allocated = fn.call(
            module.callee("crux_allocate"),
            {fn.size_of(held), fn.integer(types.i64(), std::to_string(types.alignment(held))),
             label, source_global.value(types), fn.integer(types.i32(), std::to_string(ln)),
             fn.integer(types.i32(), std::to_string(col))});
        auto pointer = allocation(*allocated, ir(payload));
        if (in_memory) {
            copy(pointer, built);
        } else {
            fn.store(value, pointer);
        }
        consume(*e.args[0]);
        return pointer.value(types);
    }
    case Expr::Borrow:
        if (e.params_pack && e.args[0]->args[0]->args.empty()) {
            // R5.8a (D617): `f()` on a `params` fn = an empty view, no array: a dangling
            // pointer aligned for the element (never null: `Slice<T>?` may use the niche).
            const auto align = types.alignment(ir(*e.type.element->element));
            const auto i64 = types.i64();
            auto pointer = fn.pointer_offset(
                fn.null_pointer(), types.i8(),
                fn.integer(i64, std::to_string(std::max<uint64_t>(align, 1))), false);
            auto view = fn.insert(fn.poison(ir(e.type)), pointer, 0);
            return fn.insert(view, fn.integer(i64, "0"), 1);
        }
        if (e.type.slice()) {
            auto [pointer, length] = array_storage(*e.args[0]);
            auto empty = fn.poison(ir(e.type));
            auto view = fn.insert(empty, pointer.value(types), 0);
            return fn.insert(view, length, 1);
        }
        return address(*e.args[0]).value(types);
    case Expr::RawAddress: {
        // The place's address, no load (history.md#raw-memory Provenance lowering); no access, so
        // no alignment check on a `*p` inside it (H2.4a). Index bounds checks still run.
        const bool outer = raw_place;
        raw_place = true;
        auto place = address(*e.args[0]).value(types);
        raw_place = outer;
        return place;
    }
    case Expr::Index:
        return fn.load(address(e));
    case Expr::Length:
        return array_storage(*e.args[0]).second;
    case Expr::Subslice:
        return subslice(e);
    case Expr::PointerMethod: {
        if (!e.type.null_niche()) {
            return pointer_method(e, nullptr);
        }
        // H4.2c: a `T*?` result (wrapping_* / with_addr, D588) is None exactly at address 0.
        Value present;
        auto pointer = pointer_method(e, &present);
        return present ? fn.select(present, pointer, fn.null_pointer()) : pointer;
    }
    case Expr::Null:
        if (e.type.null_niche()) {
            return fn.null_pointer();
        }
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    case Expr::Present:
        if (e.type.null_niche()) {
            // `some(p)` of a never-null `T*` / code pointer is the word itself.
            if (const auto& inner = *e.args[0];
                inner.kind == Expr::PointerMethod &&
                (inner.text == "with_exposed_provenance" || inner.text == "without_provenance")) {
                Value present;
                auto pointer = pointer_method(inner, &present);
                return fn.select(present, pointer, fn.null_pointer());
            }
            auto value = expression(*e.args[0]);
            consume(*e.args[0]);
            return value;
        }
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    case Expr::ArrayLiteral:
        if (e.type.simd()) {
            return simd_literal(e);
        }
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    case Expr::Initializer:
    case Expr::ArrayRepeat:
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    case Expr::Variant: {
        if (e.type.form == Type::Named && program.enumerations) {
            if (const auto en = program.enumerations->find(e.type.name);
                en != program.enumerations->end() && en->second->has_backing_int()) {
                if (e.symbol < 0) {
                    throw std::logic_error("internal error: variant '" + e.text +
                                           "' has no resolved tag");
                }
                const auto& var = en->second->variants.at(static_cast<size_t>(e.symbol));
                return fn.integer(ir(e.type), WideDecimal(var.discriminant_value));
            }
        }
        throw std::logic_error("internal error: memory aggregate lowered as an SSA value");
    }
    case Expr::Dereference:
        return fn.load(address(e));
    case Expr::Move: {
        auto value = expression(*e.args[0]);
        moved_out(*e.args[0]);
        return value;
    }
    case Expr::Temporary:
    case Expr::PlaceValue: // c7: `a op= b`'s old value
        return fn.load(address(e));
    case Expr::OptionalTest: {
        auto optional = view(*e.args[0]);
        auto present = optional_present(optional, e.args[0]->type);
        return e.text == "!=" ? present : fn.binary(BinOp::Xor, present, fn.boolean(true));
    }
    case Expr::Name:
        if (e.dyn_slot == Expr::fn_pointer_slot) {
            return FunctionPointer(e.link_name); // R4d d2
        }
        if (e.type.name == "void") {
            return {}; // a generic R = void local (statements.cpp Binding stores nothing)
        }
        return fn.load(address(e));
    case Expr::Member: {
        // An integer read cannot retain a borrow of its temporary base. Read the producer's
        // slot directly so expression() can recycle scratch after the load. view() still
        // keeps an owned result alive through statement cleanup. Address-taking uses address().
        const auto& base = *e.args[0];
        if (e.type.integer() && base.kind == Expr::Temporary && !async_frame &&
            !base.args[0]->is_place && memory(base.type)) {
            return fn.load(fn.field(view(*base.args[0]), e.field_indices[0]));
        }
        return fn.load(e.is_place ? address(e) : field(e));
    }
    case Expr::Call:
        return call_value(e, {});
    case Expr::Cast:
        if (e.type.interface_reference() && e.link_name != ref_once_vtable &&
            e.args[0]->type.reference() && e.args[0]->type.element &&
            e.args[0]->type.element->form == Type::Owner && e.args[0]->type.element->element &&
            e.args[0]->type.element->element->form == Type::Interface) {
            // d4 slice 3 (D753) + L-DX.6: `&f` of an `own Fn(..)` / `own I` viewed as `&Fn(..)` /
            // `&I`: the same {data, vtable} fat pair loaded from the owner slot.
            return fn.load(referent(*e.args[0], *e.args[0]->type.element));
        }
        if (e.type.interface_reference() || (e.type.form == Type::Owner && e.type.element &&
                                             e.type.element->form == Type::Interface)) {
            return interface_reference(e);
        }
        if (e.args[0]->type.string_view()) {
            // D780: a StringView (lang item struct, in memory) -> its field 0 `Slice<u8>`
            // (text slicing reads the bytes this way).
            return fn.load(fn.field(view(*e.args[0]), 0));
        }
        return cast(expression(*e.args[0]), e.args[0]->type, e.type, e.span,
                    e.args[0]->type.integer() ? known_bound(*e.args[0]) : std::nullopt);
    case Expr::Unary: {
        auto a = expression(*e.args[0]);
        if (e.text == "+") {
            return a;
        }
        if (e.type.simd()) {
            return simd_unary(e, a);
        }
        if (e.text == "!") {
            return fn.binary(BinOp::Xor, a, fn.boolean(true));
        }
        if (e.text == "~") {
            return fn.binary(BinOp::Xor, a, fn.integer(a.type, "-1"));
        }
        if (e.text == "-%") {
            return fn.binary(BinOp::Sub, fn.integer(a.type, "0"), a);
        }
        if (e.type.floating()) {
            return fn.fneg(a);
        }
        Expr subtract;
        subtract.text = "-";
        subtract.span = e.span;
        auto dummy = make_expr();
        dummy->type = e.type;
        subtract.args.push_back(std::move(dummy));
        return arithmetic(subtract, fn.integer(a.type, "0"), a);
    }
    case Expr::Binary: {
        if (e.text == "??") {
            return coalesce(e);
        }
        auto a = expression(*e.args[0]);
        if (e.text == "&&" || e.text == "||") {
            auto origin = fn.current(), rhs = label(), end = label();
            bool conjunction = e.text == "&&";
            fn.br(a, conjunction ? rhs : end, conjunction ? end : rhs);
            begin(rhs);
            auto b = expression(*e.args[1]);
            auto right_origin = fn.current();
            jump(end);
            begin(end);
            return fn.phi(types.i1(), {{fn.boolean(!conjunction), origin}, {b, right_origin}});
        }
        auto b = expression(*e.args[1]);
        return arithmetic(e, a, b);
    }
    default:
        throw std::runtime_error("internal error: unchecked literal reached LLVM lowering");
    }
}
// `x.slice(start, end)`: base storage, then start, then end; `start > end` or `end > len`
// (unsigned, compared before subtracting) panics P0006. The view is `{ data + start, end -
// start }`, the representation shared by Slice and SliceMut.
// history.md#raw-memory Provenance lowering: `inbounds` GEP only for add / sub / offset; `addr` /
// `with_addr` / `diff` read the address with `ptrtoaddr` (no expose, D580); `ptrtoint` only for
// `expose_provenance`; casts are no-ops on the opaque `ptr`.
Addr Backend::caller_location(const Expr& e) {
    const auto& unit = *program.units[current_unit];
    const auto path =
        RemapSourcePath(unit.runtime_path.empty() ? source->path : unit.runtime_path, options.remap);
    const auto& fn_name = e.link_name;
    const auto [line, column] = source->position(e.span.start);
    const auto file_sym = text_global_name(path);
    const auto fn_sym = text_global_name(fn_name);
    const auto i32 = types.i32();
    const auto i64 = types.i64();
    const auto record_type = types.literal({types.ptr(), i64, types.ptr(), i64, i32, i32}, true);
    auto init = Init::record(
        record_type, {Init::address(file_sym), Init::integer(std::to_string(path.size())),
                      Init::address(fn_sym), Init::integer(std::to_string(fn_name.size())),
                      Init::integer(std::to_string(line)), Init::integer(std::to_string(column))});
    // Distinct call sites must keep distinct static record addresses for Caller.id() (VG G4),
    // so emit `private constant` without `unnamed_addr`.
    return module.global("@.caller." + std::to_string(caller_counter++), "private constant",
                         record_type, init);
}
Value Backend::optional_present(const Addr& optional, const Type& type) {
    if (type.null_niche()) {
        return fn.icmp(Pred::Ne, fn.load(optional), fn.null_pointer());
    }
    return fn.load(fn.field(optional, 0));
}
Addr Backend::optional_payload(const Addr& optional, const Type& type) {
    return type.null_niche() ? optional : fn.field(optional, 1);
}
void Backend::optional_none(const Addr& dest, const Type& type) {
    if (type.null_niche()) {
        fn.store(fn.null_pointer(), dest);
        return;
    }
    fn.store(fn.boolean(false), fn.field(dest, 0));
}
void Backend::optional_pointer(const Addr& dest, const Type& type, const Value& present,
                               const Value& pointer) {
    if (type.null_niche()) {
        // The address-0 result of a maker / wrapping_* may keep provenance: None is plain null.
        fn.store(fn.select(present, pointer, fn.null_pointer()), dest);
        return;
    }
    fn.store(present, fn.field(dest, 0));
    fn.store(pointer, fn.field(dest, 1));
}
Value Backend::subslice(const Expr& e) {
    const auto& base = *e.args[0];
    auto [pointer, length] = array_storage(base);
    const auto start = expression(*e.args[1]);
    const auto end = e.args.size() > 2 ? expression(*e.args[2]) : length; // `xs[a..]`
    const bool whole = e.args.size() == 2 && e.args[1]->constant && *e.args[1]->constant == 0;
    if (!whole) { // `xs[..]` (range `for`) is always in bounds: no guard
        const auto reversed = fn.icmp(Pred::Ugt, start, end);
        const auto beyond = fn.icmp(Pred::Ugt, end, length);
        const auto outside = fn.binary(BinOp::Or, reversed, beyond);
        guard(outside, "P0006", e.span);
    }
    if (e.text == "utf8" && !whole) {
        // L1 slice 4 (D-C267): `s[a..b]` on text; each end below the length must not land on
        // a UTF-8 continuation byte (0b10xxxxxx), else P0006 like an out-of-range bound.
        const auto mid_scalar = [&](const Value& at) {
            auto check = label(), done = label();
            const auto entry = fn.current();
            fn.br(fn.icmp(Pred::Ult, at, length), check, done);
            begin(check);
            const auto byte = fn.load(fn.offset(pointer, at));
            const auto top = fn.binary(BinOp::And, byte, fn.integer(types.i8(), "192"));
            const auto inner = fn.icmp(Pred::Eq, top, fn.integer(types.i8(), "128"));
            const auto checked = fn.current();
            jump(done);
            begin(done);
            return fn.phi(types.i1(), {{fn.boolean(false), entry}, {inner, checked}});
        };
        const auto first = mid_scalar(start);
        const auto last = mid_scalar(end);
        guard(fn.binary(BinOp::Or, first, last), "P0006", e.span);
    }
    const auto count = fn.binary(BinOp::Sub, end, start);
    const auto data = base.type.length == Type::unsized ? fn.offset(pointer, start)
                                                        : fn.element(pointer, start, true);
    const auto empty = fn.poison(ir(e.type));
    const auto view = fn.insert(empty, data.value(types), 0);
    return fn.insert(view, count, 1);
}
// `a ?? b`: the payload is copied on the present edge, the fallback built on the other.
Value Backend::coalesce(const Expr& e, const Addr& dest) {
    auto optional = view(*e.args[0]);
    const auto& optional_type = e.args[0]->type;
    auto present = optional_present(optional, optional_type);
    consume(*e.args[0]);
    auto yes = label(), no = label(), end = label();
    fn.br(present, yes, no);
    begin(yes);
    auto payload = optional_payload(optional, optional_type);
    Value value;
    if (!dest) {
        value = fn.load(payload);
    } else {
        copy(dest, payload);
    }
    auto yes_origin = fn.current();
    jump(end);
    begin(no);
    Value fallback;
    if (!dest) {
        fallback = expression(*e.args[1]);
    } else {
        into(*e.args[1], dest);
    }
    consume(*e.args[1]);
    auto no_origin = fn.current();
    jump(end);
    begin(end);
    if (dest) {
        return {};
    }
    return fn.phi(ir(e.type), {{value, yes_origin}, {fallback, no_origin}});
}
// `try r`: the error edge builds the function's error result before any cleanup runs.
Value Backend::attempt_new(const Expr& e, const Addr& dest) {
    const auto& made = *e.args[0];
    const auto& payload = *made.type.element->element;
    // As `new`: the payload is fully built before allocation (nested `new` allocates first).
    // A register payload that needs cleanup is spilled, so the failure path can drop it.
    Addr built;
    if (memory(payload)) {
        built = view(*made.args[0]);
    } else {
        auto value = expression(*made.args[0]);
        built = scratch(payload);
        fn.store(value, built);
    }
    consume(*made.args[0]);
    const auto held = ir(payload);
    auto allocated =
        *fn.call(module.callee("crux_try_allocate"),
                 {fn.size_of(held), fn.integer(types.i64(), std::to_string(types.alignment(held))),
                  box_label(payload).value(types)});
    auto failed = fn.icmp(Pred::Eq, fn.cast(CastOp::PtrToAddr, allocated, types.i64()),
                          fn.integer(types.i64(), "0"));
    auto error = label(), success = label();
    fn.br(failed, error, success);
    begin(error);
    if (payload.needs_cleanup()) {
        drop_at(payload, built);
    }
    fn.store(fn.integer(types.i32(), "1"), fn.field(result_slot, 0));
    auto error_slot = fn.field(result_slot, 2, 0);
    if (e.wrap >= 0) {
        // The AllocError becomes `cause` of the wrapping variant (as attempt()).
        fn.store(fn.integer(types.i32(), std::to_string(e.wrap)), fn.field(error_slot, 0));
        into(*made.args[1], fn.field(error_slot, static_cast<size_t>(e.wrap) + 1, 0));
    } else {
        into(*made.args[1], error_slot);
    }
    record_error_trace(1, e.span.start);
    auto temporaries = pending_temporaries;
    finish_return();
    begin(success);
    pending_temporaries = std::move(temporaries);
    auto pointer = allocation(allocated, held);
    copy(pointer, built);
    auto owner = pointer.value(types);
    if (dest) {
        fn.store(owner, dest);
        return {};
    }
    return owner;
}
Value Backend::attempt(const Expr& e, const Addr& dest) {
    if (e.args[0]->kind == Expr::New && e.args[0]->text == "try") {
        return attempt_new(e, dest);
    }
    const auto& from = e.args[0]->type;
    auto result = view(*e.args[0]);
    consume(*e.args[0]);
    auto tag = fn.load(fn.field(result, 0));
    auto failed = fn.icmp(Pred::Eq, tag, fn.integer(types.i32(), "1"));
    auto error = label(), success = label();
    fn.br(failed, error, success);
    begin(error);
    fn.store(fn.integer(types.i32(), "1"), fn.field(result_slot, 0));
    // One emitting call per statement: argument evaluation order differs between hosts (the
    // Microsoft C++ ABI evaluates right to left). This is the order Windows builds emitted.
    auto error_value = fn.field(result, 2, 0);
    auto error_slot = fn.field(result_slot, 2, 0);
    if (e.wrap >= 0) {
        // R4b b3: the error becomes `cause` of the wrapping variant (tag, then payload field 0).
        fn.store(fn.integer(types.i32(), std::to_string(e.wrap)), fn.field(error_slot, 0));
        auto cause = fn.field(error_slot, static_cast<size_t>(e.wrap) + 1, 0);
        transfer(cause, error_value, *from.error);
    } else {
        transfer(error_slot, error_value, *from.error);
    }
    record_error_trace(1, e.span.start);
    auto temporaries = pending_temporaries;
    finish_return();
    begin(success);
    pending_temporaries = std::move(temporaries);
    if (e.type.name == "void") {
        return {};
    }
    auto payload = fn.field(result, 1, 0);
    if (dest) {
        copy(dest, payload);
        return {};
    }
    return fn.load(payload);
}

void Backend::record_error_trace(uint32_t kind, size_t offset) {
    if (!ErrorTracesEnabled() || current_function_name.empty() || !source || fn.ended()) {
        return;
    }
    const auto [line, column] = source->position(offset);
    (void)text_global_name(current_function_name);
    const auto fn_global = text_constants.at(current_function_name).first.value(types);
    const auto file_global = source_global.value(types);
    fn.call(module.callee("crux_error_trace_record"),
            {fn.integer(types.i32(), std::to_string(kind)), fn_global, file_global,
             fn.integer(types.i32(), std::to_string(line)),
             fn.integer(types.i32(), std::to_string(column))});
}
} // namespace crux::lowering
