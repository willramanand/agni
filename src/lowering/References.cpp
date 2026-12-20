#include "lowering/api/ErrorTraces.hpp"
#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/LinkName.hpp"
#include "model/Type.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering {
// Base pointer and element count of an array place or of a slice's referent: the array itself
// when sized, else its first element.
std::pair<Addr, Value> Backend::array_storage(const Expr& base) {
    if (base.m_Type.m_Length == Type::k_Unsized) {
        if (base.m_Kind != Expr::Kind::Dereference) {
            fail_internal("internal error: unsized array without a slice view");
            return {};
        }
        const auto view = expression(*base.m_Args[0]);
        // Slice data erases its element type in the IR.
        auto data = Addr::assume(types, fn.extract(view, 0), ir(*base.m_Type.m_Element));
        return {data, fn.extract(view, 1)};
    }
    auto pointer = address(base);
    return {pointer, fn.integer(types.i64(), std::to_string(base.m_Type.m_Length))};
}
Value Backend::interface_reference(const Expr& coercion) {
    std::string table_name = coercion.m_LinkName;
    std::vector<std::string> slot_names = coercion.m_FieldNames;
    const bool static_fn = table_name == k_StaticFnVtable;
    const bool owned_fnptr = table_name == k_OwnedFnPointerVtable;
    const bool ref_once = table_name == k_RefOnceVtable;
    Value data = static_fn ? fn.null_pointer() : expression(*coercion.m_Args[0]);
    if (ref_once) {
        // L7.4: `&mut FnOnce(..)` pairs { data_ptr, flag_ptr } on caller frame; `call_once` clears
        // the caller's live flag if called, else the caller drops on scope exit.
        const Expr* target_expr = coercion.m_Args[0]->m_Args[0].Get();
        const int target_sym = target_expr->m_Symbol;
        const bool owns_cleanup = target_sym >= 0 && target_expr->m_Type.NeedsCleanup();
        const Value flag_ptr = owns_cleanup
                                   ? local_resource(target_sym, target_expr->m_Type).flag.value(types)
                                   : fn.null_pointer();
        const IrType wrapper_type = types.literal({types.ptr(), types.ptr()}, false);
        const Addr wrapper = fn.stack_slot(
            "%refonce$" + std::to_string(reinterpret_cast<uintptr_t>(&coercion)), wrapper_type);
        fn.store(data, fn.field(wrapper, 0));
        fn.store(flag_ptr, fn.field(wrapper, 1));
        data = wrapper.value(types);
        if (coercion.m_Args[0]->m_Type.m_Element->OwnedClosure()) {
            slot_names = {GetOnceThunk(*coercion.m_Type.m_Element,
                                     slot_names[0] == "1" ? "$refonce_own1" : "$refonce_own0")};
        } else {
            slot_names = {GetOnceThunk(*coercion.m_Args[0]->m_Type.m_Element, "$refonce$" + slot_names[0])};
        }
        table_name = "crux_vt$" + slot_names[0];
    } else if (table_name == k_FnPointerVtable) {
        // d3 slice 6 (D754): `&p` of a `fn(A): R` -> one thunk slot per IR signature.
        slot_names = {GetPointerThunk(*coercion.m_Args[0]->m_Type.m_Element)};
        table_name = "crux_vt$" + slot_names[0];
    } else if (static_fn) {
        // L-DX.4: fn item or capture-free closure -> `own Fn` with null env pointer, 0 alloc.
        const std::string& target_fn =
            (!coercion.m_Args.empty() && !coercion.m_Args[0]->m_LinkName.Empty())
                ? coercion.m_Args[0]->m_LinkName.Str()
                : slot_names[0];
        slot_names = {GetOnceThunk(coercion.m_Args[0]->m_Type, target_fn)};
        table_name = "crux_vt$" + slot_names[0];
    } else if (owned_fnptr) {
        // L-DX.4: runtime `fn(A): R` pointer -> `own Fn` with code pointer as data, 0 alloc.
        slot_names = {GetOnceThunk(coercion.m_Args[0]->m_Type, "")};
        table_name = "crux_vt$" + slot_names[0];
    }
    if (!static_fn && !owned_fnptr && coercion.m_Type.OwnedClosure() &&
        coercion.m_Type.m_Element->FnInterfaceOnce() && slot_names.size() == 1 &&
        !slot_names[0].empty()) {
        // d4 slice 4 (D756): an `own FnOnce` call consumes the env through slot 0.
        slot_names = {GetOnceThunk(*coercion.m_Args[0]->m_Type.m_Element, slot_names[0])};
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
            const Type& concrete = *coercion.m_Args[0]->m_Type.m_Element;
            slots.push_back(concrete.NeedsCleanup() ? module.callee(drop_name(concrete))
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
        consume(*coercion.m_Args[0]); // d4 slice 3: an `own Env` moves into the `own Fn(..)`
    }
    auto fat = fn.insert(fn.poison(ir(coercion.m_Type)), data, 0);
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
Value Backend::optional_present(const Addr& optional, const Type& type) {
    if (type.NullNiche()) {
        return fn.icmp(Pred::Ne, fn.load(optional), fn.null_pointer());
    }
    return fn.load(fn.field(optional, 0));
}
Addr Backend::optional_payload(const Addr& optional, const Type& type) {
    return type.NullNiche() ? optional : fn.field(optional, 1);
}
void Backend::optional_none(const Addr& dest, const Type& type) {
    if (type.NullNiche()) {
        fn.store(fn.null_pointer(), dest);
        return;
    }
    fn.store(fn.boolean(false), fn.field(dest, 0));
}
void Backend::optional_pointer(const Addr& dest, const Type& type, const Value& present,
                               const Value& pointer) {
    if (type.NullNiche()) {
        // The address-0 result of a maker / wrapping_* may keep provenance: None is plain null.
        fn.store(fn.select(present, pointer, fn.null_pointer()), dest);
        return;
    }
    fn.store(present, fn.field(dest, 0));
    fn.store(pointer, fn.field(dest, 1));
}
// `x.slice(start, end)`: base storage, then start, then end; `start > end` or `end > len`
// (unsigned, compared before subtracting) panics P0006. The view is `{ data + start, end -
// start }`, the representation shared by Slice and SliceMut.
Value Backend::subslice(const Expr& e) {
    const auto& base = *e.m_Args[0];
    auto [pointer, length] = array_storage(base);
    const auto start = expression(*e.m_Args[1]);
    const auto end = e.m_Args.size() > 2 ? expression(*e.m_Args[2]) : length; // `xs[a..]`
    const bool whole = e.m_Args.size() == 2 && e.m_Args[1]->m_Constant && *e.m_Args[1]->m_Constant == 0;
    if (!whole) { // `xs[..]` (range `for`) is always in bounds: no guard
        const auto reversed = fn.icmp(Pred::Ugt, start, end);
        const auto beyond = fn.icmp(Pred::Ugt, end, length);
        const auto outside = fn.binary(BinOp::Or, reversed, beyond);
        guard(outside, "P0006", e.m_Span);
    }
    if (e.m_Text == "utf8" && !whole) {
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
        guard(fn.binary(BinOp::Or, first, last), "P0006", e.m_Span);
    }
    const auto count = fn.binary(BinOp::Sub, end, start);
    const auto data = base.m_Type.m_Length == Type::k_Unsized ? fn.offset(pointer, start)
                                                        : fn.element(pointer, start, true);
    const auto empty = fn.poison(ir(e.m_Type));
    const auto view = fn.insert(empty, data.value(types), 0);
    return fn.insert(view, count, 1);
}
// `a ?? b`: the payload is copied on the present edge, the fallback built on the other.
Value Backend::coalesce(const Expr& e, const Addr& dest) {
    auto optional = view(*e.m_Args[0]);
    const auto& optional_type = e.m_Args[0]->m_Type;
    auto present = optional_present(optional, optional_type);
    consume(*e.m_Args[0]);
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
        fallback = expression(*e.m_Args[1]);
    } else {
        into(*e.m_Args[1], dest);
    }
    consume(*e.m_Args[1]);
    auto no_origin = fn.current();
    jump(end);
    begin(end);
    if (dest) {
        return {};
    }
    return fn.phi(ir(e.m_Type), {{value, yes_origin}, {fallback, no_origin}});
}
// `try r`: the error edge builds the function's error result before any cleanup runs.
Value Backend::attempt_new(const Expr& e, const Addr& dest) {
    const auto& made = *e.m_Args[0];
    const auto& payload = *made.m_Type.m_Element->m_Element;
    // As `new`: the payload is fully built before allocation (nested `new` allocates first).
    // A register payload that needs cleanup is spilled, so the failure path can drop it.
    Addr built;
    if (memory(payload)) {
        built = view(*made.m_Args[0]);
    } else {
        auto value = expression(*made.m_Args[0]);
        built = scratch(payload);
        fn.store(value, built);
    }
    consume(*made.m_Args[0]);
    const auto held = ir(payload);
    const auto allocated_opt =
        fn.call(module.callee("crux_try_allocate"),
                {fn.size_of(held), fn.integer(types.i64(), std::to_string(types.alignment(held))),
                 box_label(payload).value(types)});
    if (!allocated_opt || has_failure()) {
        return {};
    }
    auto allocated = *allocated_opt;
    auto failed = fn.icmp(Pred::Eq, fn.cast(CastOp::PtrToAddr, allocated, types.i64()),
                          fn.integer(types.i64(), "0"));
    auto error = label(), success = label();
    fn.br(failed, error, success);
    begin(error);
    if (payload.NeedsCleanup()) {
        drop_at(payload, built);
    }
    fn.store(fn.integer(types.i32(), "1"), fn.field(result_slot, 0));
    auto error_slot = fn.field(result_slot, 2, 0);
    if (e.m_Wrap >= 0) {
        // The AllocError becomes `cause` of the wrapping variant (as attempt()).
        fn.store(fn.integer(types.i32(), std::to_string(e.m_Wrap)), fn.field(error_slot, 0));
        into(*made.m_Args[1], fn.field(error_slot, static_cast<size_t>(e.m_Wrap) + 1, 0));
    } else {
        into(*made.m_Args[1], error_slot);
    }
    record_error_trace(1, e.m_Span.m_Start);
    auto temporaries = pending_temporaries;
    finish_return();
    begin(success);
    pending_temporaries = std::move(temporaries);
    auto pointer = allocation(types, allocated, held);
    copy(pointer, built);
    auto owner = pointer.value(types);
    if (dest) {
        fn.store(owner, dest);
        return {};
    }
    return owner;
}
Value Backend::attempt(const Expr& e, const Addr& dest) {
    if (e.m_Args[0]->m_Kind == Expr::Kind::New && e.m_Args[0]->m_Text == "try") {
        return attempt_new(e, dest);
    }
    const auto& from = e.m_Args[0]->m_Type;
    auto result = view(*e.m_Args[0]);
    consume(*e.m_Args[0]);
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
    if (e.m_Wrap >= 0) {
        // R4b b3: the error becomes `cause` of the wrapping variant (tag, then payload field 0).
        fn.store(fn.integer(types.i32(), std::to_string(e.m_Wrap)), fn.field(error_slot, 0));
        auto cause = fn.field(error_slot, static_cast<size_t>(e.m_Wrap) + 1, 0);
        transfer(cause, error_value, *from.m_Error);
    } else {
        transfer(error_slot, error_value, *from.m_Error);
    }
    record_error_trace(1, e.m_Span.m_Start);
    auto temporaries = pending_temporaries;
    finish_return();
    begin(success);
    pending_temporaries = std::move(temporaries);
    if (e.m_Type.m_Name == "void") {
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
    const auto [line, column] = source->Position(offset);
    (void)text_global_name(current_function_name);
    const auto fn_global = text_constants.at(current_function_name).first.value(types);
    const auto file_global = source_global.value(types);
    fn.call(module.callee("crux_error_trace_record"),
            {fn.integer(types.i32(), std::to_string(kind)), fn_global, file_global,
             fn.integer(types.i32(), std::to_string(line)),
             fn.integer(types.i32(), std::to_string(column))});
}
} // namespace Agni::Lowering
