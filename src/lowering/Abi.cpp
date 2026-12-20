#include "ir/ArrayPassing.hpp"
#include "ir/DataLayout.hpp"
#include "ir/OperandText.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Projection.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "target.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lowering {
namespace {
Attributes layout_attributes(std::vector<Attribute> kinds, const StorageLayout& layout) {
    Attributes attributes{std::move(kinds)};
    if (layout.m_Align > 1) {
        attributes.align = layout.m_Align;
    }
    if (layout.m_Size > 0) {
        attributes.dereferenceable = layout.m_Size;
    }
    return attributes;
}
StorageLayout referent_layout(const Program& program, const Type& element) {
    if (element.m_Form == Type::Form::Named && !element.m_Args && program.m_Structures) {
        if (const auto found = program.m_Structures->find(element.m_Name.Str());
            found != program.m_Structures->end() && found->second->m_COpaque) {
            return {};
        }
    }
    return storage_layout(program, element);
}
} // namespace

Backend::Passing Backend::passing(const Type& type) const {
    if (!memory(type)) {
        return Passing::Scalar;
    }
    if (type.m_Form == Type::Form::Named && !type.m_Element) {
        const std::string_view key = type.m_Name.Str();
        if (const auto it = passing_named_cache.find(key); it != passing_named_cache.end()) {
            return static_cast<Passing>(it->second);
        }
        const Passing res =
            !ContainsArray(program, type) && storage_layout(program, type).m_Size <= direct_limit
                ? Passing::Direct
                : Passing::Indirect;
        passing_named_cache.emplace(std::string(key), static_cast<uint8_t>(res));
        return res;
    }
    return !ContainsArray(program, type) && storage_layout(program, type).m_Size <= direct_limit
               ? Passing::Direct
               : Passing::Indirect;
}
Backend::Passing Backend::returning(const Type& type) {
    const auto how = passing(type);
    if (how != Passing::Direct) {
        return how;
    }
    // D47: count 8-byte register words, not leaves: an i128 leaf takes two.
    size_t words = 0;
    for (const auto& leaf : types.leaves(ir(type))) {
        words += std::max<uint64_t>(1, (types.alloc_size(leaf.type) + 7) / 8);
    }
    return words > direct_result_leaves ? Passing::Indirect : how;
}
// The IR signature of `f`: an Indirect result becomes a leading sret pointer, an Indirect
// parameter a pointer to the caller's copy. Computes types only; prints nothing.
Callee Backend::signature(const Function& f) {
    if (f.m_CAbi != Function::CAbi::None) {
        return c_signature(f); // R6a.1: the C convention lives apart (c_abi.cpp)
    }
    const auto& returned = lowered_result(f);
    const auto result = returning(returned);
    Callee callee{f.m_LinkName,
                  result == Passing::Indirect ? types.void_type()
                  : result == Passing::Direct ? types.flat(ir(returned))
                                              : ir(returned),
                  {},
                  {},
                  result == Passing::Indirect ? ir(returned) : IrType()};
    if (callee.result == types.i1()) {
        callee.result_attributes = {{Attribute::ZeroExt}};
    }
    if (result == Passing::Indirect) {
        callee.sret_attributes = layout_attributes({Attribute::NonNull, Attribute::NoUndef},
                                                   storage_layout(program, returned));
    }
    const auto add = [&](IrType type, IrType pointee, Attributes attributes) {
        const bool boolean = type == types.i1();
        callee.params.push_back(boolean ? types.i8() : type);
        callee.pointees.push_back(pointee);
        if (boolean) {
            attributes.kinds.push_back(Attribute::ZeroExt);
        }
        callee.param_attributes.push_back(std::move(attributes));
    };
    for (const auto& p : f.m_Parameters) {
        const auto how = passing(p.m_Type);
        if (how == Passing::Direct) {
            for (const auto& leaf : types.leaves(ir(p.m_Type))) {
                add(leaf.type, IrType(), {});
            }
            continue;
        }
        if (how == Passing::Indirect) {
            add(types.ptr(), ir(p.m_Type),
                layout_attributes({Attribute::NonNull, Attribute::NoUndef},
                                  storage_layout(program, p.m_Type)));
            continue;
        }
        if (p.m_Type.Slice()) {
            const auto& elem = *p.m_Type.m_Element->m_Element;
            const auto elem_layout = referent_layout(program, elem);
            std::vector<Attribute> ptr_kinds;
            if (p.m_Type.m_Form == Type::Form::MutableReference) {
                ptr_kinds = {Attribute::NoAlias, Attribute::NoUndef};
            } else if (!elem.ContainsInteriorMut()) {
                ptr_kinds = {Attribute::NoAlias, Attribute::ReadOnly, Attribute::NoUndef};
            } else {
                ptr_kinds = {Attribute::NoUndef};
            }
            Attributes ptr_attrs{std::move(ptr_kinds)};
            if (elem_layout.m_Align > 1) {
                ptr_attrs.align = elem_layout.m_Align;
            }
            add(types.ptr(), IrType(), std::move(ptr_attrs));
            add(types.i64(), IrType(), Attributes{{Attribute::NoUndef}});
            continue;
        }
        Attributes attributes;
        if (p.m_Type.Reference() && !p.m_Type.InterfaceReference() && !p.m_Type.Slice()) {
            std::vector<Attribute> kinds;
            if (p.m_Type.m_Form == Type::Form::MutableReference) {
                kinds = {Attribute::NoAlias, Attribute::NonNull, Attribute::NoUndef};
            } else if (!p.m_Type.m_Element->ContainsInteriorMut()) {
                kinds = {Attribute::NoAlias, Attribute::ReadOnly, Attribute::NonNull,
                         Attribute::NoUndef};
            } else {
                kinds = {Attribute::NonNull, Attribute::NoUndef};
            }
            attributes =
                layout_attributes(std::move(kinds), referent_layout(program, *p.m_Type.m_Element));
        }
        add(ir(p.m_Type), IrType(), std::move(attributes));
    }
    return callee;
}
Value Backend::widen_bool(const Value& value) {
    if (const auto known = fn.known_bool(value)) {
        return fn.integer(types.i8(), *known ? "1" : "0");
    }
    return fn.cast(CastOp::Zext, value, types.i8());
}
void Backend::begin_function(const Function& f) {
    const auto& returned = lowered_result(f);
    const auto result = returning(returned);
    partial_moves = &f.m_PartialMoves;
    // R6a.6: a C fn's records / Win64 i128 follow its CPass rows, not the native rule.
    const auto& own = module.callee(f.m_LinkName);
    const auto c_how = [&](size_t i) {
        return own.c_abi ? own.c_params[i].kind : CPass::Kind::Scalar;
    };
    std::vector<Parameter> parameters;
    for (size_t i = 0; i < f.m_Parameters.size(); ++i) {
        const auto& p = f.m_Parameters[i];
        if (c_how(i) == CPass::Kind::Coerce) {
            parameters.push_back({{}, "%arg" + std::to_string(i)});
            if (own.c_params[i].coerce_hi) {
                parameters.push_back({{}, "%arg" + std::to_string(i) + ".hi"});
            }
            continue;
        }
        if (c_how(i) == CPass::Kind::Indirect) {
            parameters.push_back({{}, SlotName(p.m_Symbol)});
            continue;
        }
        // An Indirect parameter is the caller's fresh copy: the callee uses it as its slot. Only
        // assignment through a `var` binding or a drop writes it, and no reference to a local
        // outlives the call, so an immutable one without cleanup is readonly and not captured.
        // `&raw` of the parameter (catalogue A23) can carry its address past the call: then it
        // stays readonly (a write through `cast_mut` is UB, D586) but is not `captures(none)`.
        // GE.1b (spec 12 Atomics rule 6): a type holding an InteriorMut is written through `&`
        // (`Cell.set` on the parameter), so its slot gets no `noalias` / `readonly` promise.
        const auto how = passing(p.m_Type);
        if (how == Passing::Indirect && p.m_Type.ContainsInteriorMut()) {
            parameters.push_back({{}, SlotName(p.m_Symbol)});
        } else if (how == Passing::Indirect) {
            const bool written = p.m_MutableBinding || p.m_Type.NeedsCleanup();
            Attributes kept = written ? Attributes{{Attribute::NoAlias}}
                              : p.m_RawAddress
                                  ? Attributes{{Attribute::NoAlias, Attribute::ReadOnly}}
                                  : Attributes{{Attribute::NoAlias, Attribute::ReadOnly,
                                                Attribute::CapturesNone}};
            parameters.push_back({std::move(kept), SlotName(p.m_Symbol)});
        } else if (how == Passing::Direct) {
            const auto count = types.leaves(ir(p.m_Type)).size();
            for (size_t j = 0; j < count; ++j) {
                parameters.push_back({{}, "%arg" + std::to_string(i) + "." + std::to_string(j)});
            }
        } else if (!own.c_abi && p.m_Type.Slice()) {
            parameters.push_back({{}, "%arg" + std::to_string(i) + ".0"});
            parameters.push_back({{}, "%arg" + std::to_string(i) + ".1"});
        } else {
            parameters.push_back({{}, "%arg" + std::to_string(i)});
        }
    }
    Attributes attributes;
    if (f.m_InlineHint == "inline") {
        attributes.kinds.push_back(Attribute::InlineHint);
    } else if (f.m_InlineHint == "noinline") {
        attributes.kinds.push_back(Attribute::NoInline);
    }
    if (f.m_NeverResult) {
        attributes.kinds.push_back(Attribute::NoReturn);
    }
    if (!f.m_TargetFeatures.empty()) {
        attributes.strings.emplace_back("target-features",
                                        llvm_function_features(program.m_Build, f.m_TargetFeatures));
    }
    // Large frames (arrays) must touch each guard page: Windows uses __chkstk; other
    // targets need explicit probes so a frame cannot skip past the stack guard.
    if (std::string_view{program.m_Target->os} != "windows") {
        attributes.strings.emplace_back("probe-stack", "inline-asm");
    }
    const auto& callee = module.callee(f.m_LinkName);
    fn.define(Linkage(f), callee, parameters, attributes);
    if (debug()) {
        // Before the parameter stores, so they carry the declaration's position (H1.1).
        // H1.2c (D293): the real signature at full; `lines` keeps the empty subroutine type.
        DebugSignature signature;
        if (options.debug == LoweringOptions::Debug::Full) {
            signature.push_back(returned.m_Name == "void" && returned.m_Form == Type::Form::Named
                                    ? nullptr
                                    : debug_type(returned));
            for (const auto& p : f.m_Parameters) {
                signature.push_back(debug_type(p.m_Type));
            }
        }
        sink.debug_function(f.m_Name, f.m_LinkName, source->Position(f.m_Span.m_Start).first, signature);
        locate_at(f.m_Span.m_Start);
    }
    result_slot = {};
    c_result = callee.c_abi ? callee.c_result : CPass{};
    result_indirect =
        callee.c_abi ? c_result.kind == CPass::Kind::Indirect : result == Passing::Indirect;
    if (result_indirect) {
        result_slot = fn.parameter("%ret", callee.sret);
    } else if (callee.c_abi ? c_result.kind == CPass::Kind::Coerce : result == Passing::Direct) {
        result_slot = fn.stack_slot("%retslot", ir(returned));
    }
    for (size_t i = 0; i < f.m_Parameters.size(); ++i) {
        const auto& p = f.m_Parameters[i];
        auto& local = locals[p.m_Symbol];
        const auto how = passing(p.m_Type);
        if (c_how(i) == CPass::Kind::Coerce) {
            // The record's bytes arrive as one integer: spilled into its own slot.
            local.slot = fn.stack_slot(SlotName(p.m_Symbol), ir(p.m_Type));
            const auto& how_c = callee.c_params[i];
            const auto lo = fn.argument("%arg" + std::to_string(i));
            if (how_c.coerce_hi) {
                const auto hi = fn.argument("%arg" + std::to_string(i) + ".hi");
                c_store_parts(how_c, lo, &hi, local.slot);
            } else {
                c_store_parts(how_c, lo, nullptr, local.slot);
            }
        } else if (c_how(i) == CPass::Kind::Indirect || how == Passing::Indirect) {
            // The caller's copy is the slot (a C fn's scalars are never native Indirect).
            local.slot = fn.parameter(SlotName(p.m_Symbol), ir(p.m_Type));
        } else if (how == Passing::Direct) {
            // One scalar parameter per leaf, stored straight into the slot.
            local.slot = fn.stack_slot(SlotName(p.m_Symbol), ir(p.m_Type));
            const auto& leaves = types.leaves(ir(p.m_Type));
            for (size_t j = 0; j < leaves.size(); ++j) {
                // A bool leaf arrives as `i8` (signature()).
                auto arg = fn.argument("%arg" + std::to_string(i) + "." + std::to_string(j));
                if (leaves[j].type == types.i1()) {
                    arg = fn.cast(CastOp::Trunc, arg, types.i1());
                }
                fn.store(arg, fn.at(local.slot, leaves[j].path));
            }
        } else if (!callee.c_abi && p.m_Type.Slice()) {
            local.slot = fn.stack_slot(SlotName(p.m_Symbol), ir(p.m_Type));
            fn.store(fn.argument("%arg" + std::to_string(i) + ".0"), fn.field(local.slot, 0));
            fn.store(fn.argument("%arg" + std::to_string(i) + ".1"), fn.field(local.slot, 1));
        } else if (ir(p.m_Type) == types.i1()) {
            // A widened bool: back to `i1` in the body, before the slot store.
            local.slot = fn.stack_slot(SlotName(p.m_Symbol), types.i1());
            fn.store(fn.cast(CastOp::Trunc, fn.argument("%arg" + std::to_string(i)), types.i1()),
                     local.slot);
        } else {
            local.slot = fn.stack_slot(SlotName(p.m_Symbol), ir(p.m_Type));
            fn.frame_store(fn.argument("%arg" + std::to_string(i)), local.slot);
        }
        if (debug()) {
            debug_variable(p.m_Name, p.m_Span.m_Start, p.m_Type, local.slot.ptr,
                           static_cast<unsigned>(i + 1));
        }
        if (p.m_Type.NeedsCleanup()) {
            local.live = fn.stack_slot(live(p.m_Symbol), types.i1());
            fn.frame_store(fn.boolean(true), local.live);
            moved_slots(p.m_Symbol);
            scopes.back().push_back(local_resource(p.m_Symbol, p.m_Type));
        }
    }
}
std::vector<Arg> Backend::operands(const Expr& call) {
    std::vector<Arg> out;
    out.reserve(call.m_Args.size());
    const auto* c = c_callee(call);
    const auto append = [&](size_t i, std::vector<Arg>& into_out) {
        const auto& arg = *call.m_Args[i];
        const auto& type = arg.m_Type;
        if (c && c->c_params[i].kind != CPass::Kind::Scalar) {
            // R6a.6: a C record (or Win64 i128) goes through a fresh caller copy.
            auto copy = scratch(type);
            if (memory(type)) {
                into(arg, copy);
            } else {
                fn.store(expression(arg), copy);
            }
            c_arguments(c->c_params[i], copy, into_out);
            return;
        }
        switch (passing(type)) {
        case Passing::Scalar: {
            auto value = expression(arg);
            if (!c && type.Slice()) {
                into_out.emplace_back(fn.extract(value, 0));
                into_out.emplace_back(fn.extract(value, 1));
                break;
            }
            if (value.type == types.i1()) {
                value = widen_bool(value);
            }
            into_out.emplace_back(value);
            break;
        }
        case Passing::Direct: {
            // Read at the argument's position: later arguments may mutate the place.
            auto place = view(arg);
            for (auto& leaf : fn.load_leaves(place)) {
                into_out.emplace_back(leaf.type == types.i1() ? widen_bool(leaf) : leaf);
            }
            break;
        }
        case Passing::Indirect: {
            auto copy = scratch(type);
            into(arg, copy);
            into_out.emplace_back(copy, types);
            break;
        }
        }
    };
    if (call.m_OperandsFirst && call.m_Args.size() > 1) {
        // c7 slice 4: the arguments after the first run first (the borrow engine's order); the
        // IR operands stay in parameter order.
        std::vector<std::vector<Arg>> parts(call.m_Args.size());
        for (size_t step = 1; step <= call.m_Args.size(); ++step) {
            const size_t i = step % call.m_Args.size();
            append(i, parts[i]);
        }
        for (auto& part : parts) {
            out.insert(out.end(), part.begin(), part.end());
        }
    } else {
        for (size_t i = 0; i < call.m_Args.size(); ++i) {
            append(i, out);
        }
    }
    for (const auto& arg : call.m_Args) {
        consume(*arg);
    }
    return out;
}
const Function* Backend::projection_callee(const std::string& link_name) {
    if (current_unit >= program.m_Units.size()) {
        return nullptr;
    }
    if (const auto known = projections.find(link_name); known != projections.end()) {
        return known->second;
    }
    const Function* found = nullptr;
    if (const auto callee = partition.functions.find(link_name);
        callee != partition.functions.end() && InlineProjection(*callee->second)) {
        // The callee's unit by address: the caller's own (its source is in the CGU key, as a
        // provider's is for an instance) or a direct import whose interface_text printed the
        // body: only a public_symbol gets an `inline` line, so a private callee reached through
        // an import (a generic instance's helper) stays a call rather than risk a stale key.
        const auto* target = callee->second;
        const auto within = [&](size_t unit) {
            const auto& fns = program.m_Units[unit]->m_Module.m_Functions;
            return !fns.empty() && target >= fns.data() && target < fns.data() + fns.size();
        };
        const auto import_order = DeepImportOrder(program, current_unit);
        if (!import_order) {
            std::fputs("internal error: invalid import graph in ABI lookup\n", stderr);
            std::fflush(stderr);
            std::abort();
        }
        if (within(current_unit) ||
            (target->m_PublicSymbol &&
             std::ranges::any_of(*import_order, within))) {
            found = target;
        }
    }
    projections.emplace(link_name, found);
    return found;
}
std::optional<Value> Backend::inline_call(const Expr& call) {
    if (call.m_DynSlot != -1 || call.m_LinkName.Empty() || call.m_OperandsFirst || memory(call.m_Type)) {
        return std::nullopt;
    }
    const auto* f = projection_callee(call.m_LinkName);
    if (!f || f->m_Parameters.size() != call.m_Args.size()) {
        return std::nullopt;
    }
    // Each argument once, in order, into a slot the body's parameter names read: a lone memory
    // argument in place (the body only reads), else a copy taken at the argument's position
    // (a later argument may write the place). A body name may share a symbol number with a
    // caller local: the caller's entry is restored after.
    std::vector<std::pair<int, std::optional<Local>>> saved;
    saved.reserve(call.m_Args.size());
    std::vector<Addr> slots;
    slots.reserve(call.m_Args.size());
    // The argument copies are dead once the scalar body value is computed (a projection never
    // yields an address into them): hand them back here, like call_value's Indirect copies,
    // so a statement of many inlined calls reuses one slot per type.
    const auto mark = taken_scratch.size();
    for (const auto& arg : call.m_Args) {
        if (memory(arg->m_Type) && call.m_Args.size() == 1) {
            slots.push_back(view(*arg));
        } else if (memory(arg->m_Type)) {
            auto slot = scratch(arg->m_Type);
            into(*arg, slot);
            slots.push_back(slot);
        } else {
            auto slot = scratch(arg->m_Type);
            fn.store(expression(*arg), slot);
            slots.push_back(slot);
        }
    }
    for (const auto& arg : call.m_Args) {
        consume(*arg);
    }
    for (size_t i = 0; i < slots.size(); ++i) {
        const int symbol = f->m_Parameters[i].m_Symbol;
        const auto old = locals.find(symbol);
        saved.emplace_back(symbol,
                           old == locals.end() ? std::nullopt : std::optional<Local>(old->second));
        locals[symbol] = Local{slots[i], {}};
    }
    ++inlining;
    auto value = expression(*InlineProjection(*f));
    --inlining;
    for (auto& [symbol, old] : saved) {
        if (old) {
            locals[symbol] = *old;
        } else {
            locals.erase(symbol);
        }
    }
    release_scratch(mark);
    return value;
}
Value Backend::call_value(const Expr& call, const Addr& dest) {
    if (auto inlined = inline_call(call)) {
        return *inlined;
    }
    auto args = operands(call);
    if (has_failure()) {
        return {};
    }
    auto value = invoke(call, args, dest);
    if (has_failure()) {
        return {};
    }
    if (const auto* c = c_callee(call)) {
        // R6a.6: C argument copies are freed with the statement's scratch. A Coerce scalar
        // result (Win64 `i128` as `<2 x i64>`) is reread through a scratch slot.
        if (c->c_result.kind == CPass::Kind::Coerce && !memory(call.m_Type)) {
            auto spill = scratch(call.m_Type);
            c_store_result(c->c_result, value, spill);
            return fn.load(spill);
        }
        return value;
    }
    // args holds one entry per IR parameter: a Direct argument spans its leaves.
    size_t index = 0;
    for (size_t i = 0; i < call.m_Args.size(); ++i) {
        const auto how = passing(call.m_Args[i]->m_Type);
        if (how == Passing::Direct) {
            index += types.leaves(ir(call.m_Args[i]->m_Type)).size();
            continue;
        }
        if (call.m_Args[i]->m_Type.Slice()) {
            index += 2;
            continue;
        }
        const auto at = index++;
        if (how == Passing::Indirect) {
            const auto slot = args[at].slot;
            auto taken = std::find_if(taken_scratch.rbegin(), taken_scratch.rend(),
                                      [&](const Addr& entry) { return entry.ptr == slot; });
            if (taken == taken_scratch.rend()) {
                fail_internal("internal error: argument copy released twice");
                return {};
            }
            const auto freed = *taken;
            taken_scratch.erase(std::next(taken).base());
            spare_scratch[ir(call.m_Args[i]->m_Type)].push_back(freed);
        }
    }
    return value;
}
Value Backend::vtable_slot(const Value& table, std::size_t count, std::size_t index) {
    const auto slots = Addr::assume(types, table, types.array(count, types.ptr()));
    return fn.load(fn.element(slots, fn.integer(types.i64(), std::to_string(index)), true));
}
Value Backend::dynamic_call(const Expr& call, const std::vector<Arg>& operands, const Addr& dest) {
    // The signature from the call's own argument and result types; the `&I` receiver (Scalar
    // {ptr, ptr}) becomes the thin data pointer the implementing method takes.
    Function shape;
    shape.m_Result = call.m_Type;
    for (const auto& arg : call.m_Args) {
        Agni::Parameter p{};
        p.m_Type = arg->m_Type;
        shape.m_Parameters.push_back(std::move(p));
    }
    shape.m_LinkName = "dyn";
    auto signature = this->signature(shape);
    signature.params[0] = types.ptr();
    const auto fat = operands[0].value;
    const auto data = fn.extract(fat, 0);
    const auto table = fn.extract(fat, 1);
    // d3 slice 3: a `&Fn(..)` call (no Interface) uses slot 0 of a one-call-slot vtable.
    const auto count = call.m_DynInterface ? call.m_DynInterface->m_Requirements.size() : 1;
    const auto target = vtable_slot(table, count, static_cast<std::size_t>(call.m_DynSlot));
    std::vector<Arg> arguments = operands;
    arguments[0] = Arg(data);
    auto result = fn.call_indirect(signature, target, arguments, signature.sret ? &dest : nullptr);
    if (call.m_Args[0]->m_Type.OwnedClosure()) {
        // d4 slice 3 (D753): an `own FnOnce(..)` call consumed `f`: free its box now. d4
        // slice 4 (D756): slot 0 (once_thunk) consumed the env itself, so no drop here.
        release_owned_closure(fat, false);
    }
    return result ? *result : Value{};
}
// R4d d2: a call through a `fn(..)` pointer (args[0], one Scalar `ptr` operand). The signature
// comes from the call's own argument and result types, which equal the pointer type's
// (coerced by the checker), so it is the ABI of the named function it points at.
Value Backend::pointer_call(const Expr& call, const std::vector<Arg>& operands, const Addr& dest) {
    if (const auto* c = c_callee(call)) {
        // R6a.7: `extern C fn(..)`: the C convention of the pointer's type (operands were
        // built by the C rows of c_callee, args[0] included).
        const std::vector<Arg> arguments(operands.begin() + 1, operands.end());
        auto result = fn.call_indirect(*c, operands[0].value, arguments, c->sret ? &dest : nullptr);
        return result ? *result : Value{};
    }
    Function shape;
    shape.m_Result = call.m_Type;
    for (size_t i = 1; i < call.m_Args.size(); ++i) {
        Agni::Parameter p{};
        p.m_Type = call.m_Args[i]->m_Type;
        shape.m_Parameters.push_back(std::move(p));
    }
    shape.m_LinkName = "fnptr";
    const auto signature = this->signature(shape);
    const auto target = operands[0].value;
    const std::vector<Arg> arguments(operands.begin() + 1, operands.end());
    auto result = fn.call_indirect(signature, target, arguments, signature.sret ? &dest : nullptr);
    return result ? *result : Value{};
}
Value Backend::invoke(const Expr& f, const std::vector<Arg>& operands, const Addr& dest) {
    if (f.m_DynSlot >= 0) {
        return dynamic_call(f, operands, dest);
    }
    if (f.m_DynSlot == Expr::k_FnPointerSlot) {
        return pointer_call(f, operands, dest);
    }
    const auto* variadic = module.callee(f.m_LinkName).variadic ? c_callee(f) : nullptr;
    const auto& callee = variadic ? *variadic : module.callee(f.m_LinkName);
    auto result = fn.call(callee, operands, callee.sret ? &dest : nullptr);
    return result ? *result : Value{};
}
// The Direct result as the IR return type (IrTypes::flat). A nested result is copied leaf by
// leaf into `%retflat` and loaded whole: never a load of the nested `%retslot` as the flat type
// (padding and layout differ), never an insertvalue chain (fast-builds-p1b-plan D26).
Value Backend::direct_result() {
    const auto flat = types.flat(result_slot.pointee);
    if (flat == result_slot.pointee) {
        return fn.load(result_slot);
    }
    auto packed = fn.stack_slot("%retflat", flat);
    const auto& leaves = types.leaves(result_slot.pointee);
    for (size_t i = 0; i < leaves.size(); ++i) {
        auto leaf = fn.load(fn.at(result_slot, leaves[i].path));
        fn.store(leaf, fn.at(packed, {i}));
    }
    return fn.load(packed);
}
void Backend::finish_return() {
    if (async_frame) {
        async_complete(); // R9 step 4: `try` / fallthrough inside a poll body
        return;
    }
    flush_temporaries();
    cleanup_from(0);
    if (result_indirect) {
        fn.ret();
    } else if (c_result.kind == CPass::Kind::Coerce) {
        fn.ret(c_load_result(c_result, result_slot));
    } else {
        fn.ret(direct_result());
    }
}
void Backend::emit_entry_point() {
    if (!options.fuzz_target.empty()) {
        // H1.5 slice 5d (D83): libFuzzer brings `main`; the entry CGU defines its callback.
        module.fuzz_entry_point(module.callee(options.fuzz_target));
        return;
    }
    if (options.test || options.bench) {
        // L3 (D639): every test (and bench smoke under --test, D-GX.2) or bench (under --bench)
        // of the root package's modules, in unit then declaration order.
        std::vector<Callee> entries;
        std::string list;
        size_t smoke_index = 0;
        const auto& root = *program.m_Units[0];
        for (const auto& unit : program.m_Units) {
            if (unit->m_ShippedStd || unit->m_PackageId != root.m_PackageId) {
                continue;
            }
            std::string declared = unit->m_Module.m_Name;
            const std::string prefix = unit->m_PackageId + '.';
            if (!unit->m_PackageId.empty() && declared.starts_with(prefix)) {
                declared.erase(0, prefix.size());
            }
            std::string spelled;
            for (char c : declared) {
                spelled += c == '.' ? std::string("::") : std::string(1, c);
            }
            for (const auto& f : unit->m_Module.m_Functions) {
                if (options.test && f.m_Test) {
                    entries.push_back(module.callee(f.m_LinkName));
                    list += spelled + '\t' + (f.m_TestPanics.empty() ? "-" : f.m_TestPanics) + '\t' +
                            f.m_TestName;
                    if (f.m_TestSerial || !f.m_TestTags.empty()) {
                        list += '\t';
                        bool first_meta = true;
                        if (f.m_TestSerial) {
                            list += "@serial";
                            first_meta = false;
                        }
                        for (const auto& tag : f.m_TestTags) {
                            if (!first_meta) {
                                list += ',';
                            }
                            first_meta = false;
                            list += tag;
                        }
                    }
                    list += '\n';
                } else if (options.test && f.m_Bench) {
                    Callee smoke{"$bench.smoke." + std::to_string(smoke_index++),
                                 types.void_type(),
                                 {},
                                 {},
                                 {}};
                    module.declare(smoke);
                    fn.define("internal", smoke, {}, {});
                    if (debug()) {
                        sink.debug_artificial(smoke.name);
                    }
                    const auto bencher_ir = types.array(8, types.i64());
                    auto slot = fn.stack_slot("%bencher", bencher_ir);
                    fn.memset0(slot);
                    const auto one = fn.integer(types.i64(), "1");
                    fn.store(one, fn.element(slot, fn.integer(types.i64(), "0"), true));
                    fn.store(one, fn.element(slot, fn.integer(types.i64(), "1"), true));
                    fn.call(module.callee(f.m_LinkName), {Arg{slot.value(types)}});
                    fn.ret();
                    fn.close();
                    entries.push_back(smoke);
                    list += spelled + "\t-\tbench " + f.m_TestName + '\n';
                } else if (options.bench && f.m_Bench) {
                    entries.push_back(module.callee(f.m_LinkName));
                    list += spelled + '\t' + f.m_TestName + '\n';
                }
            }
        }
        if (options.bench) {
            module.bench_entry_point(entries, list);
        } else {
            module.test_entry_point(entries, list);
        }
        return;
    }
    // LC7: runtime startup hooks come strictly from `@runtime::hook(...)` on shipped-std
    // declarations.
    StartupHooks hooks;
    const bool posix = std::string_view{program.m_Target->os} != "windows";
    const Function* async_main_runner = nullptr;
    for (const auto& unit : program.m_Units) {
        if (!unit->m_ShippedStd) {
            continue;
        }
        for (const auto& f : unit->m_Module.m_Functions) {
            for (const auto& a : f.m_Annotations) {
                if (a.m_Space != "runtime" || a.m_Name != "hook" || !a.m_Text) {
                    continue;
                }
                if (*a.m_Text == "args") {
                    hooks.args = hooks.args || posix;
                } else if (*a.m_Text == "ignore_sigpipe") {
                    hooks.ignore_sigpipe = hooks.ignore_sigpipe || posix;
                } else if (*a.m_Text == "main_thread") {
                    hooks.main_thread = true;
                } else if (*a.m_Text == "executable") {
                    hooks.executable = true;
                } else if (*a.m_Text == "async_main" && f.m_Generics.empty() && !f.m_AsyncFunction) {
                    async_main_runner = &f;
                }
            }
        }
    }
    for (const auto& unit : program.m_Units) {
        for (const auto& f : unit->m_Module.m_Functions) {
            if (f.m_PanicHook) {
                hooks.panic_hook = f.m_LinkName;
                hooks.panic_hook_external = std::ranges::none_of(
                    cgu.fns, [&](const auto& entry) { return entry.function == &f; });
                break;
            }
        }
        if (!hooks.panic_hook.empty()) {
            break;
        }
    }
    const Function* async_main_entry = nullptr;
    for (const auto& f : program.m_Units[0]->m_Module.m_Functions) {
        if (f.m_Name == "$async_main" && f.m_Parameters.empty() && !f.m_AsyncFunction) {
            async_main_entry = &f;
            break;
        }
    }
    for (const auto& f : program.m_Units[0]->m_Module.m_Functions) {
        if (f.m_Name == "main") {
            hooks.signed_status = !f.m_Result.Integer() || f.m_Result.SignedInt();
            if (f.m_AsyncFunction) {
                if (async_main_entry) {
                    module.entry_point(module.callee(async_main_entry->m_LinkName), hooks);
                    continue;
                }
                if (f.m_AsyncOp && f.m_AsyncPoll && async_main_runner) {
                    const auto ctor = module.callee(f.m_LinkName);
                    const auto runner = module.callee(async_main_runner->m_LinkName);
                    const auto status_ty = (f.m_Result.m_Form == Type::Form::Named && f.m_Result.Integer())
                                               ? ir(f.m_Result)
                                               : types.void_type();
                    Callee wrapper{"$async.main", status_ty, {}, {}, {}};
                    module.declare(wrapper);
                    fn.define("internal", wrapper, {}, {});
                    if (debug()) {
                        sink.debug_artificial(wrapper.name);
                    }
                    auto op_slot = fn.stack_slot("%main.op", ir(f.m_AsyncOp->m_Type));
                    auto ctor_val = fn.call(ctor, {}, ctor.sret ? &op_slot : nullptr);
                    if (!ctor.sret && ctor_val) {
                        if (returning(f.m_AsyncOp->m_Type) == Passing::Direct) {
                            fn.store_leaves(*ctor_val, op_slot);
                        } else {
                            fn.store(*ctor_val, op_slot);
                        }
                    }
                    std::vector<Arg> run_args;
                    run_args.push_back(Arg{op_slot.value(types)});
                    if (runner.params.size() >= 2) {
                        run_args.push_back(
                            Arg{module.function_address(module.callee(f.m_AsyncPoll->m_LinkName))});
                    }
                    auto exit_val = fn.call(runner, run_args);
                    if (status_ty == types.void_type()) {
                        fn.ret();
                    } else if (exit_val && runner.result == status_ty) {
                        fn.ret(*exit_val);
                    } else {
                        fn.ret(fn.integer(status_ty, "0"));
                    }
                    fn.close();
                    module.entry_point(wrapper, hooks);
                    continue;
                }
            }
            module.entry_point(module.callee(f.m_LinkName), hooks);
        }
    }
}
} // namespace Agni::Lowering
