#include "ir/reflection.h"
#include "lowering/backend.hpp"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/type.h"
#include "model/type_identity.h"
#include "model/wide_constant.h"
#include "model/wide_decimal.h"
#include "target.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace crux::lowering {
namespace {
AtomicOrder atomic_order(std::string_view name) {
    if (name == "relaxed") {
        return AtomicOrder::Monotonic;
    }
    if (name == "acquire") {
        return AtomicOrder::Acquire;
    }
    if (name == "release") {
        return AtomicOrder::Release;
    }
    if (name == "acq_rel") {
        return AtomicOrder::AcqRel;
    }
    return AtomicOrder::SeqCst;
}
} // namespace
Value Backend::atomic_operation(const Expr& e, const Addr* dest) {
    const std::string_view op = std::string_view(e.text).substr(std::string_view("atomic.").size());
    const std::string_view orders = e.link_name;
    const auto comma = orders.find(',');
    const AtomicOrder order = atomic_order(orders.substr(0, comma));
    if (op == "fence" || op == "compiler_fence") {
        fn.fence(order, op == "compiler_fence");
        return {};
    }
    const auto pointer = expression(*e.args[0]);
    const IrType value_type = ir(e.cast_type);
    // bool (i1 in SSA) is one byte in memory: the atomic works on the i8.
    const bool flag = value_type == types.i1();
    const IrType cell = flag ? types.i8() : value_type;
    const auto align = static_cast<unsigned>(types.alloc_size(cell));
    const auto widen = [&](const Value& v) { return flag ? fn.cast(CastOp::Zext, v, cell) : v; };
    const auto narrow = [&](const Value& v) {
        return flag ? fn.cast(CastOp::Trunc, v, value_type) : v;
    };
    // H4.2c: a `T*?` operand (`null`, `some(p)`) is a memory value: built, then read as its word.
    const auto operand = [&](const Expr& arg) {
        return widen(memory(arg.type) ? fn.load(view(arg)) : expression(arg));
    };
    if (op == "load") {
        return narrow(fn.atomic_load(cell, pointer, align, order));
    }
    if (op == "store") {
        fn.atomic_store(operand(*e.args[1]), pointer, align, order);
        return {};
    }
    if (op.starts_with("compare_exchange")) {
        if (!dest) {
            // `T fails T` is a memory value: only `into` lowers it (expression() refuses).
            fail_internal("internal error: compare_exchange lowered as an SSA value");
            return {};
        }
        const auto expected = operand(*e.args[1]);
        const auto desired = operand(*e.args[2]);
        const AtomicOrder failure =
            comma == std::string_view::npos ? order : atomic_order(orders.substr(comma + 1));
        const auto pair = fn.cmpxchg(pointer, expected, desired, align, order, failure,
                                     op == "compare_exchange_weak");
        const auto old = narrow(fn.extract(pair, 0));
        const auto success = fn.extract(pair, 1);
        // `T fails T`: tag 0 = ok (the swap happened), 1 = err; both payloads get the old value.
        const auto i32 = types.i32();
        fn.store(fn.select(success, fn.integer(i32, "0"), fn.integer(i32, "1")),
                 fn.field(*dest, 0));
        fn.store(old, fn.field(*dest, 1, 0));
        fn.store(old, fn.field(*dest, 2, 0));
        return {};
    }
    const bool is_signed = e.cast_type->signed_int();
    AtomicRmw rmw = AtomicRmw::Xchg;
    if (op == "fetch_add_wrapping") {
        rmw = AtomicRmw::Add;
    } else if (op == "fetch_sub_wrapping") {
        rmw = AtomicRmw::Sub;
    } else if (op == "fetch_and") {
        rmw = AtomicRmw::And;
    } else if (op == "fetch_or") {
        rmw = AtomicRmw::Or;
    } else if (op == "fetch_xor") {
        rmw = AtomicRmw::Xor;
    } else if (op == "fetch_nand") {
        rmw = AtomicRmw::Nand;
    } else if (op == "fetch_min") {
        rmw = is_signed ? AtomicRmw::Min : AtomicRmw::UMin;
    } else if (op == "fetch_max") {
        rmw = is_signed ? AtomicRmw::Max : AtomicRmw::UMax;
    }
    // bool: and / or / xor / swap keep the byte 0 / 1 (the checker refuses nand and arithmetic).
    return narrow(fn.atomic_rmw(rmw, pointer, operand(*e.args[1]), align, order));
}
Value Backend::pointer_method(const Expr& e, Value* present) {
    const auto& op = e.text;
    if (op.starts_with("atomic.")) {
        return atomic_operation(e, nullptr);
    }
    if (op.starts_with("int.")) {
        return int_method(e);
    }
    if (op.starts_with("float.")) {
        return float_method(e);
    }
    if (op.starts_with("simd.")) {
        return simd_method(e);
    }
    if (op.starts_with("fast.")) {
        return fast_math(e);
    }
    if (op == "distinct_repr") {
        return expression(*e.args[0]); // H3.1c: D and T share one IR type
    }
    if (op.starts_with("arch.vendor.")) {
        return vendor_call(e);
    }
    if (op == "arch.has_feature") {
        // H7.4 (spec 15 SIMD rule 8): a profile feature folds to true; a detected one reads the
        // lazily filled word (runtime/cpu.c): one atomic load, crux_cpu_detect on first use
        // (bit 63 marks it filled, so a filled word is never 0). No constructor runs.
        const auto& name = e.args[0]->text;
        if (program.build.target_feature(name)) {
            return fn.boolean(true);
        }
        const int bit = program.target ? runtime_feature_bit(*program.target, name) : -1;
        if (bit < 0) {
            return fn.boolean(false);
        }
        const auto i64 = types.i64();
        auto& word_place = constants["crux_cpu_features"]; // declared once per CGU
        if (!word_place) {
            word_place = module.external_global("@crux_cpu_features", i64, false);
        }
        const auto loaded = fn.atomic_load(i64, word_place.value(types), 8, AtomicOrder::Acquire);
        const auto from = fn.current();
        const auto detect = label(), done = label();
        const auto zero = fn.integer(i64, "0");
        fn.br(fn.icmp(Pred::Eq, loaded, zero), detect, done);
        begin(detect);
        const auto filled = fn.call(module.callee("crux_cpu_detect"), {}).value_or(Value{});
        const auto detected = fn.current();
        jump(done);
        begin(done);
        const auto word = fn.phi(i64, {{loaded, from}, {filled, detected}});
        const auto mask = fn.integer(i64, std::to_string(std::uint64_t{1} << bit));
        return fn.icmp(Pred::Ne, fn.binary(BinOp::And, word, mask), zero);
    }
    if (op == "assert") {
        // L3 (D638): one message global per site (the checker's text in link_name).
        const auto condition = expression(*e.args[0]);
        const auto message = module.global(
            "@.assert." + std::to_string(assert_messages++), "private unnamed_addr constant",
            types.array(e.link_name.size() + 1, types.i8()), Init::bytes(e.link_name));
        auto [ln, col] = source->position(e.span.start);
        const DebugRestore at(*this, e.span.start);
        fn.guard(fn.icmp(Pred::Eq, condition, fn.boolean(false)), message, source_global, ln, col);
        return {};
    }
    if (auto bytes = byte_operation(e)) {
        return *bytes;
    }
    if (op == "drop_in_place") {
        // A raw pointer erases its pointee like a reference: the same referent Addr.
        const auto& pointee = *e.args[0]->type.element;
        const auto target = referent(*e.args[0], pointee);
        aligned(target.value(types), pointee, e.span);
        drop_at(pointee, target);
        return {};
    }
    if (op.starts_with("write") && memory(e.args[1]->type)) {
        // H2.2b slice 2 (D663, A16): an aggregate write. The value is built in scratch first,
        // so a value that reads `*p` sees the old bytes; the old value is never dropped.
        const auto& value = *e.args[1];
        const auto target = referent(*e.args[0], value.type);
        auto staged = scratch(value.type);
        into(value, staged);
        if (op != "write_unaligned") {
            aligned(target.value(types), value.type, e.span);
        }
        if (op == "write") {
            copy(target, staged);
        } else {
            fn.raw_store(fn.load(staged), target.value(types), op == "write_unaligned" ? 1 : 0,
                         op == "write_volatile");
        }
        consume(value);
        return {};
    }
    // L-7 slice 1: std::reflect's descriptor text / FieldKind code of this instance's type.
    if (op == "reflect_descriptor") {
        std::string why;
        const auto text = ReflectDescriptor(program, e.cast_type, why);
        if (!text) {
            source->record_error("E0102", why, e.span);
            fail_internal(why);
            return {};
        }
        return text_view(*text);
    }
    if (op == "reflect_kind") {
        return fn.integer(ir(e.type), std::to_string(ReflectKind(program, e.cast_type)));
    }
    if (op == "type_name") {
        return text_view(ReflectTypeName(e.cast_type));
    }
    if (op == "meta_fn_has_annotation") {
        bool found_ann = false;
        for (const auto& u : program.units) {
            for (const auto& fn_item : u->module.functions) {
                if (fn_item.link_name == e.link_name) {
                    for (const auto& ua : fn_item.user_annotations) {
                        if (ua.resolved_struct == e.cast_type->name.str()) {
                            found_ann = true;
                            break;
                        }
                    }
                    break;
                }
            }
            if (found_ann) {
                break;
            }
        }
        return fn.boolean(found_ann);
    }
    if (op == "type_id" || op == "layout_id") {
        const auto [hi, lo] = op == "layout_id" ? ReflectLayoutId(program, e.cast_type)
                                                : ReflectTypeId(e.cast_type);
        const auto i64 = types.i64();
        auto val = fn.poison(ir(e.type));
        val = fn.insert(val, fn.integer(i64, std::to_string(hi)), 0);
        val = fn.insert(val, fn.integer(i64, std::to_string(lo)), 1);
        return val;
    }
    if (op == "caller_location") {
        return fn.insert(fn.poison(ir(e.type)), caller_location(e).value(types), 0);
    }
    // H2.3a: a layout query the checker could not fold (`T` a generic parameter, substituted
    // per instance into cast_type).
    if (op == "size_of" || op == "align_of") {
        const auto laid = ir(e.cast_type);
        return fn.integer(ir(e.type), std::to_string(op == "size_of" ? types.alloc_size(laid)
                                                                     : types.alignment(laid)));
    }
    // H2.2c (D573): a view's data pointer, and a view built from (pointer, length); the
    // anchor (D574) is evaluated for its effects only.
    if (op == "as_ptr" || op == "as_mut_ptr") {
        return array_storage(*e.args[0]).first.value(types);
    }
    if (op == "from_raw_parts" || op == "from_raw_parts_mut" || op == "from_raw_parts_split") {
        const size_t first = e.args.size() == 3 ? 1 : 0;
        if (first) {
            expression(*e.args[0]);
        }
        auto data = expression(*e.args[first]);
        auto length = expression(*e.args[first + 1]);
        // H2.4a alignment; H2.4b (A24, D685): a null data pointer and a length past isize::MAX
        // bytes are UB too.
        const auto& element = *e.args[first]->type.element;
        nonzero(data, e.span);
        aligned(data, element, e.span);
        byte_span_checked(length, ir(element), "P0008.slice", e.span);
        auto view = fn.insert(fn.poison(ir(e.type)), data, 0);
        return fn.insert(view, length, 1);
    }
    if (op == "alloc" || op == "free" || op == "realloc") {
        // R5.1b: runtime crux_rt_* (NULL = None). A non-constant align is checked here (P0010,
        // always on: alloc is safe); a constant one was checked by the checker (E0844).
        std::vector<Arg> args;
        args.reserve(e.args.size());
        for (const auto& arg : e.args) {
            args.emplace_back(expression(*arg));
        }
        const size_t align_at = op == "alloc" ? 1 : 2;
        if (!e.args[align_at]->constant) {
            const auto i64 = types.i64();
            const auto align = args[align_at].value;
            const auto low =
                fn.binary(BinOp::And, align, fn.binary(BinOp::Sub, align, fn.integer(i64, "1")));
            const auto zero = fn.integer(i64, "0");
            guard(
                fn.binary(BinOp::Or, fn.icmp(Pred::Eq, align, zero), fn.icmp(Pred::Ne, low, zero)),
                "P0010", e.span);
        }
        // realloc(p, old, align, new) -> crux_rt_reallocate(p, old, align, new): same order.
        // Runtime symbols keep their long names (internal; D823).
        const char* runtime = op == "alloc"  ? "crux_rt_allocate"
                              : op == "free" ? "crux_rt_deallocate"
                                             : "crux_rt_reallocate";
        auto result = fn.call(module.callee(runtime), args);
        if (op == "free") {
            return {};
        }
        if (present) {
            *present = fn.icmp(Pred::Ne, fn.cast(CastOp::PtrToAddr, *result, types.i64()),
                               fn.integer(types.i64(), "0"));
        }
        return *result;
    }
    if (op == "forget") {
        // The operand's owned temporary is never dropped; an aggregate is built in scratch
        // (H2.2b slice 2: `forget(move h)` of a struct is a memory value, never SSA).
        const auto& value = *e.args[0];
        if (memory(value.type)) {
            into(value, scratch(value.type));
        } else {
            expression(value);
        }
        consume(value);
        return {};
    }
    if (op == "black_box") {
        const auto& arg = *e.args[0];
        auto slot = statement_slot(e.type);
        auto value = expression(arg);
        consume(arg);
        fn.store(value, slot);
        fn.black_box_barrier(slot.value(types));
        return fn.load(slot);
    }
    if (op == "meta_variant_is") {
        const auto target = referent(*e.args[0], e.cast_type);
        if (e.cast_type->form == Type::Named && program.enumerations) {
            if (const auto en = program.enumerations->find(e.cast_type->name);
                en != program.enumerations->end() && en->second->has_backing_int()) {
                const auto tag = fn.load(target);
                const auto& var = en->second->variants.at(static_cast<size_t>(e.symbol));
                return fn.icmp(Pred::Eq, tag, fn.integer(tag.type, WideDecimal(var.discriminant_value)));
            }
        }
        const auto tag = fn.load(fn.field(target, 0));
        return fn.icmp(Pred::Eq, tag, fn.integer(types.i32(), std::to_string(e.symbol)));
    }
    auto base = expression(*e.args[0]);
    if (op == "cast" || op == "cast_mut" || op == "cast_const") {
        return base;
    }
    const auto i64 = types.i64();
    // `std::memory` (H2.2a slice 2): `inttoptr` only here; without_provenance is a byte GEP
    // from null (no provenance, no inttoptr).
    if (op == "with_exposed_provenance" || op == "without_provenance") {
        auto made = op == "with_exposed_provenance"
                        ? fn.cast(CastOp::IntToPtr, base, types.ptr())
                        : fn.pointer_offset(fn.null_pointer(), types.i8(), base, false);
        if (present) {
            // Into `T*?` (A14): address 0 = None, no check.
            *present = fn.icmp(Pred::Ne, base, fn.integer(i64, "0"));
        } else {
            nonzero(made, e.span); // H2.4a: a `T*` is never null (D588)
        }
        return made;
    }
    if (op == "copy" || op == "copy_nonoverlapping" || op == "set_bytes") {
        const bool fill = op == "set_bytes";
        auto second = expression(*e.args[1]);
        auto count = expression(*e.args[2]);
        const auto element = ir(fill ? *e.args[0]->type.element : *e.args[1]->type.element);
        auto bytes = fn.binary(BinOp::Mul, count, fn.size_of(element));
        const auto& pointee = fill ? *e.args[0]->type.element : *e.args[1]->type.element;
        aligned(base, pointee, e.span);
        if (!fill) {
            aligned(second, pointee, e.span);
        }
        // H2.6 (D688): before the overlap test
        byte_span_checked(count, element, "P0008.overflow", e.span);
        if (op == "copy_nonoverlapping") {
            disjoint(base, second, bytes, e.span); // H2.4b (A13)
        }
        if (fill) {
            fn.raw_memory("llvm.memset.p0.i64", base, second, bytes);
        } else {
            // memory::copy(src, dst, count): the intrinsic takes (dest, source).
            fn.raw_memory(op == "copy" ? "llvm.memmove.p0.p0.i64" : "llvm.memcpy.p0.p0.i64", second,
                          base, bytes);
        }
        return {};
    }
    if (op.starts_with("read") || op.starts_with("write")) {
        const auto pointee = ir(*e.args[0]->type.element);
        const unsigned align = op.ends_with("_unaligned") ? 1 : 0;
        const bool is_volatile = op.ends_with("_volatile");
        if (!align) {
            aligned(base, *e.args[0]->type.element, e.span); // H2.4a (A1)
        }
        if (op.starts_with("read")) {
            return fn.raw_load(pointee, base, align, is_volatile); // memory reads: construct()
        }
        // H2.2b slice 2 (D663, A16): the old value is overwritten, never dropped (memory
        // values: lowered before `base`, above).
        const auto& value = *e.args[1];
        fn.raw_store(expression(value), base, align, is_volatile);
        consume(value); // the pointee owns a written resource now
        return {};
    }
    if (op == "drop_in_place") {
        return {}; // lowered before `base` (needs the pointer as a referent Addr)
    }
    const auto address_of = [&](const Value& pointer) {
        return fn.cast(CastOp::PtrToAddr, pointer, i64);
    };
    if (op == "addr") {
        return address_of(base);
    }
    if (op == "expose_provenance") {
        return fn.cast(CastOp::PtrToInt, base, i64);
    }
    if (op == "with_addr") {
        // A byte GEP from p (keeps p's provenance), never inbounds: the target may lie outside.
        auto target = expression(*e.args[1]);
        auto delta = fn.binary(BinOp::Sub, target, address_of(base));
        auto result = fn.pointer_offset(base, types.i8(), delta, false);
        if (present) {
            *present = fn.icmp(Pred::Ne, target, fn.integer(i64, "0"));
        }
        return result;
    }
    const auto element = ir(*e.args[0]->type.element);
    if (op == "diff") {
        auto origin = expression(*e.args[1]);
        if (types.alloc_size(element) == 0) {
            return fn.integer(i64, "0"); // D590: ZST pointee, no division by 0
        }
        auto bytes = fn.binary(BinOp::Sub, address_of(base), address_of(origin));
        return fn.binary(BinOp::ExactSDiv, bytes, fn.size_of(element));
    }
    auto count = expression(*e.args[1]);
    if (op == "add" || op == "sub" || op == "offset") {
        offset_checked(base, element, count, op, e.span); // H2.4b (A2); wrapping_* never
    }
    if (op == "sub" || op == "wrapping_sub") {
        count = fn.binary(BinOp::Sub, fn.integer(i64, "0"), count);
    }
    const bool inbounds = !op.starts_with("wrapping_");
    auto result = fn.pointer_offset(base, element, count, inbounds);
    if (present) {
        *present = fn.icmp(Pred::Ne, address_of(result), fn.integer(i64, "0"));
    }
    return result;
}
} // namespace crux::lowering
