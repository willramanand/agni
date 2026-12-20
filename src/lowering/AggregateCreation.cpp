#include "ir/reflection.h"
#include "lowering/backend.hpp"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/type.h"
#include "model/type_identity.h"
#include "model/wide_constant.h"
#include "model/wide_decimal.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace crux::lowering {
bool Backend::memory(const Type& type) const {
    if (type.form == Type::Array) {
        return type.length != Type::unsized;
    }
    if (type.null_niche()) {
        return false; // H4.2c (D889): one pointer word, an SSA value like `T*`
    }
    if (type.form == Type::Optional || type.form == Type::Result) {
        return true;
    }
    return type.form == Type::Named && memory_names.contains(type.name.str());
}
// Writes `e`'s value into `dest`, which nothing else can reach until the consumer marks it live.
void Backend::into(const Expr& e, const Addr& dest) {
    if (has_failure()) {
        return;
    }
    const ValueScope value_scope(raw_place); // H2.4a nit: a value is never a `&raw` operand
    const DebugRestore at(*this, e.span.start);
    if (!memory(e.type)) {
        auto value = expression(e);
        bit_range(value, dest, e.span);
        fn.store(value, dest);
    } else if (e.is_place || e.type.needs_cleanup()) {
        copy(dest, view(e));
    } else {
        construct(e, dest);
    }
}
// Whether `init` is all-zero bits. +0.0 is; -0.0 (0x8000...) is not and keeps its global.
static bool zero_bits(const Init& init) {
    static const auto positive_zero = floating_bits(0.0);
    switch (init.kind) {
    case Init::Kind::Zero:
        return true;
    case Init::Kind::Integer:
        return init.text == "0";
    case Init::Kind::Floating:
        return init.text == positive_zero;
    case Init::Kind::Bytes:
    case Init::Kind::Array:
    case Init::Kind::Address:
    case Init::Kind::Struct:
        return false;
    }
    return false;
}
// The global initializer of a literal built only from compile-time scalars.
std::optional<Init> Backend::constant_init(const Expr& e) {
    if (e.constant) {
        return Init::integer(WideDecimal(*e.constant));
    }
    if (e.floating_constant) {
        return Init::floating(floating_bits(*e.floating_constant));
    }
    if (e.kind == Expr::ArrayRepeat) {
        // Only an all-zero repeat is constant: spelling out N elements would make the IR
        // grow with N.
        auto element = constant_init(*e.args[0]);
        if (element && zero_bits(*element)) {
            return Init::zero();
        }
        return std::nullopt;
    }
    if (e.kind != Expr::ArrayLiteral) {
        return std::nullopt;
    }
    if (e.args.empty()) {
        return Init::zero();
    }
    std::vector<Init> elements;
    elements.reserve(e.args.size());
    bool all_zero = true;
    for (const auto& arg : e.args) {
        auto element = constant_init(*arg);
        if (!element) {
            return std::nullopt;
        }
        all_zero = all_zero && zero_bits(*element);
        elements.push_back(std::move(*element));
    }
    // An all-zero literal is a memset, not a global as large as the value.
    return all_zero ? Init::zero() : Init::array(ir(*e.type.element), std::move(elements));
}
// UA-11: constant initializer for evaluated annotation values placed in static .rodata tables.
std::optional<Init> Backend::const_annotation_init(const Expr& e) {
    if (e.type.string_view() && e.kind == Expr::Integer) {
        const auto sv_ir = ir(e.type);
        const auto slice_ir = types.fields(sv_ir)->at(0);
        const auto sym = text_global_name(e.text);
        return Init::record(
            sv_ir, {Init::record(slice_ir, {Init::address(sym),
                                            Init::integer(std::to_string(e.text.size()))})});
    }
    if (e.constant) {
        return Init::integer(WideDecimal(*e.constant));
    }
    if (e.floating_constant) {
        return Init::floating(floating_bits(*e.floating_constant));
    }
    if (e.kind == Expr::Variant) {
        if (e.symbol < 0) {
            return std::nullopt;
        }
        if (e.type.form == Type::Named && program.enumerations) {
            if (const auto en = program.enumerations->find(e.type.name);
                en != program.enumerations->end() && en->second->has_backing_int()) {
                const auto& var = en->second->variants.at(static_cast<size_t>(e.symbol));
                return Init::integer(WideDecimal(var.discriminant_value));
            }
        }
        const auto enum_ir = ir(e.type);
        const auto* ir_fields = types.fields(enum_ir);
        if (!ir_fields || ir_fields->empty()) {
            return std::nullopt;
        }
        std::vector<Init> parts(ir_fields->size(), Init::zero());
        parts[0] = Init::integer(std::to_string(e.symbol));
        return Init::record(enum_ir, std::move(parts));
    }
    if (e.kind == Expr::ArrayLiteral) {
        if (e.args.empty()) {
            return Init::zero();
        }
        std::vector<Init> elements;
        elements.reserve(e.args.size());
        for (const auto& arg : e.args) {
            auto el = const_annotation_init(*arg);
            if (!el) {
                return std::nullopt;
            }
            elements.push_back(std::move(*el));
        }
        return Init::array(ir(*e.type.element), std::move(elements));
    }
    if (e.kind == Expr::Initializer) {
        const auto st_ir = ir(e.type);
        const auto* ir_fields = types.fields(st_ir);
        if (!ir_fields) {
            return std::nullopt;
        }
        if (ir_fields->empty()) {
            return Init::zero();
        }
        std::vector<Init> parts(ir_fields->size(), Init::zero());
        for (size_t i = 0; i < e.args.size(); ++i) {
            auto val = const_annotation_init(*e.args[i]);
            if (!val) {
                return std::nullopt;
            }
            const size_t logical = i < e.field_indices.size() ? e.field_indices[i] : i;
            parts[types.physical(st_ir, logical)] = std::move(*val);
        }
        return Init::record(st_ir, std::move(parts));
    }
    return std::nullopt;
}
std::optional<Addr> Backend::array_constant(const Expr& e) {
    if (e.kind != Expr::ArrayLiteral || e.args.empty()) {
        return std::nullopt;
    }
    auto constant = constant_init(e);
    if (!constant || constant->kind == Init::Kind::Zero) {
        return std::nullopt;
    }
    auto text = ty(e.type) + ' ' + init_text(types, ir(e.type), *constant);
    auto found = array_constants.find(text);
    if (found == array_constants.end()) {
        auto name = "@.array." + std::to_string(array_constants.size());
        auto global = module.global(name, "private unnamed_addr constant", ir(e.type), *constant);
        found = array_constants.emplace(text, global).first;
    }
    return found->second;
}
// Builds the memory-typed rvalue `e` in the fresh slot `dest`.
void Backend::construct(const Expr& e, const Addr& dest) {
    if (e.type.string_view() && e.kind == Expr::Integer) {
        // D780: a text literal's StringView holds the static text's {ptr, len} as field 0.
        fn.store(text_view(e.text), fn.field(dest, 0));
        return;
    }
    if (e.type.c_string() && e.kind == Expr::Integer) {
        // SA.5: a `c"..."` / `w"..."` literal's CStr / WStr holds the NUL-terminated global's
        // {ptr, len without the NUL} as field 0.
        fn.store(e.literal == Expr::Literal::WText ? wide_text_view(e.text) : text_view(e.text),
                 fn.field(dest, 0));
        return;
    }
    if (e.type.string_view() && e.kind == Expr::Cast && e.args[0]->type.slice()) {
        // D556 `StringView.from_utf8_unchecked` / a text slice: the bytes become field 0.
        fn.store(expression(*e.args[0]), fn.field(dest, 0));
        return;
    }
    switch (e.kind) {
    case Expr::PlaceValue: // c7: `a op= b`'s old value (a copyable type)
        copy(dest, address(e));
        return;
    case Expr::Initializer:
        if (e.args.empty()) {
            zero(dest);
            return;
        }
        if (!dest.pointee->bit_members.empty()) {
            // H3.3a: bitfield writes read-modify-write their bytes: start from zero bytes
            // (padding bits too).
            zero(dest);
        }
        for (size_t i = 0; i < e.args.size(); ++i) {
            into(*e.args[i], fn.field(dest, e.field_indices[i]));
        }
        for (const auto& arg : e.args) {
            consume(*arg);
        }
        return;
    case Expr::ArrayLiteral: {
        if (e.args.empty()) {
            zero(dest);
            return;
        }
        // A constant literal is one shared global copied in: no per-element stores.
        if (auto global = array_constant(e)) {
            copy(dest, *global);
            return;
        }
        if (auto constant = constant_init(e); constant && constant->kind == Init::Kind::Zero) {
            zero(dest);
            return;
        }
        for (size_t i = 0; i < e.args.size(); ++i) {
            auto index = fn.integer(types.i64(), std::to_string(i));
            into(*e.args[i], fn.element(dest, index, true));
        }
        // DF.1a: built elements stay droppable owned temporaries until the whole literal is
        // built, so a `try` exit midway drops them in reverse (as a struct initializer does).
        for (const auto& arg : e.args) {
            consume(*arg);
        }
        return;
    }
    case Expr::ArrayRepeat:
        repeat(e, dest);
        return;
    case Expr::Move:
        into(*e.args[0], dest);
        moved_out(*e.args[0]);
        return;
    case Expr::Member:
        copy(dest, e.is_place ? address(e) : field(e));
        return;
    case Expr::Variant:
        // Inactive payload bytes stay uninitialised: drops and matches switch on the tag first.
        if (e.symbol < 0) { // RF2.d.1 (F-034): never store an unresolved tag as -1
            fail_internal("internal error: variant '" + e.text + "' has no resolved tag");
            return;
        }
        fn.store(fn.integer(types.i32(), std::to_string(e.symbol)), fn.field(dest, 0));
        for (size_t i = 0; i < e.args.size(); ++i) {
            into(*e.args[i], fn.field(dest, static_cast<size_t>(e.symbol) + 1, e.field_indices[i]));
        }
        for (const auto& arg : e.args) {
            consume(*arg);
        }
        if (e.type.form == Type::Result && e.symbol == 1) {
            record_error_trace(0, e.span.start);
        }
        return;
    case Expr::Present:
        if (const auto& inner = *e.args[0];
            inner.kind == Expr::PointerMethod &&
            (inner.text == "with_exposed_provenance" || inner.text == "without_provenance")) {
            // A14 / D588: a pointer maker into `T*?` is None at address 0 (no P0008 check).
            Value present;
            auto pointer = pointer_method(inner, &present);
            optional_pointer(dest, e.type, present, pointer);
            return;
        }
        if (!e.type.null_niche()) {
            fn.store(fn.boolean(true), fn.field(dest, 0));
        }
        into(*e.args[0], optional_payload(dest, e.type));
        consume(*e.args[0]);
        return;
    case Expr::Cast: {
        // `char.from_u32(x)`: present iff x < 0xD800 or 0xE000 <= x <= 0x10FFFF (D535).
        auto value = expression(*e.args[0]);
        auto low = fn.icmp(Pred::Ult, value, fn.integer(value.type, "55296"));
        auto high =
            fn.binary(BinOp::And, fn.icmp(Pred::Uge, value, fn.integer(value.type, "57344")),
                      fn.icmp(Pred::Ule, value, fn.integer(value.type, "1114111")));
        fn.store(fn.binary(BinOp::Or, low, high), fn.field(dest, 0));
        fn.store(value, fn.field(dest, 1));
        return;
    }
    case Expr::Null:
        optional_none(dest, e.type);
        return;
    case Expr::PointerMethod: {
        if (e.text == "distinct_repr") {
            into(*e.args[0], dest); // H3.1c: D and T share one IR type
            return;
        }
        if (e.text == "enum_from_raw") {
            auto raw = expression(*e.args[0]);
            const auto& en = *program.enumerations->at(e.cast_type->name);
            std::vector<Wide> vals;
            for (const auto& v : en.variants) {
                if (!v.inactive && v.has_discriminant) {
                    vals.push_back(v.discriminant_value);
                }
            }
            std::sort(vals.begin(), vals.end());
            const bool contiguous = !vals.empty() && (vals.back() - vals.front() + Wide{1}) ==
                                                         static_cast<Wide>(vals.size());
            if (contiguous) {
                const Wide lo = vals.front(), span = vals.back() - lo;
                const Wide full_span = (Wide{1} << en.repr_type->bits()) - Wide{1};
                Value valid;
                if (span == full_span) {
                    valid = fn.boolean(true);
                } else {
                    const Value off =
                        lo == 0 ? raw
                                : fn.binary(BinOp::Sub, raw, fn.integer(raw.type, WideDecimal(lo)));
                    valid = fn.icmp(Pred::Ule, off, fn.integer(raw.type, WideDecimal(span)));
                }
                fn.store(valid, fn.field(dest, 0));
                fn.store(raw, fn.field(dest, 1));
                return;
            }
            auto hit = label(), miss = label(), done = label();
            std::vector<std::pair<Value, std::string>> cases;
            cases.reserve(vals.size());
            for (const Wide& val : vals) {
                cases.emplace_back(fn.integer(raw.type, WideDecimal(val)), hit);
            }
            fn.switch_(raw, miss, cases);
            begin(hit);
            fn.store(fn.boolean(true), fn.field(dest, 0));
            fn.store(raw, fn.field(dest, 1));
            jump(done);
            begin(miss);
            optional_none(dest, e.type);
            jump(done);
            begin(done);
            return;
        }
        if (e.text == "uninit_value") {
            return; // H2.3c: Uninit.new leaves the slot unwritten (no store at all)
        }
        if (e.text == "black_box") {
            into(*e.args[0], dest);
            consume(*e.args[0]);
            fn.black_box_barrier(dest.value(types));
            return;
        }
        if (e.text == "reflect_descriptor" || e.text == "type_name") {
            // H9.2b / VG G11: the StringView holds the static text's {ptr, len} as field 0 (D780).
            fn.store(pointer_method(e, nullptr), fn.field(dest, 0));
            return;
        }
        if (e.text == "type_id" || e.text == "layout_id") {
            const auto [hi, lo] = e.text == "layout_id" ? ReflectLayoutId(program, e.cast_type)
                                                        : ReflectTypeId(e.cast_type);
            fn.store(fn.integer(types.i64(), std::to_string(hi)), fn.field(dest, 0));
            fn.store(fn.integer(types.i64(), std::to_string(lo)), fn.field(dest, 1));
            return;
        }
        if (e.text == "caller_location") {
            fn.store(caller_location(e).value(types), fn.field(dest, 0));
            return;
        }
        if (e.text.starts_with("int.")) {
            fn.store(int_method(e), dest); // H7.1 `to_*_bytes(): u8[N]`
            return;
        }
        if (e.text == "float.sin_cos") {
            float_sin_cos(e, dest); // H7.7 `[sin, cos]`
            return;
        }
        if (e.text == "fast.sin_cos") {
            fast_sin_cos(e, dest); // H7.8 `[sin, cos]`, one reduction
            return;
        }
        if (e.text == "simd.to_array") {
            simd_to_array(e, dest);
            return;
        }
        if (auto bytes = byte_operation(e)) {
            fn.store(*bytes, dest); // an aggregate target (Plain array / struct)
            return;
        }
        if (e.text.starts_with("atomic.")) {
            // H4.2 compare_exchange*: `T fails T` is the only memory-valued atomic (a niche
            // `T*?` load / swap is an SSA word, H4.2c), written straight into `dest`.
            atomic_operation(e, &dest);
            return;
        }
        if (e.text == "meta_fn_annotation") {
            const Type& ann = *e.type.element;
            const UserAnnotation* hit = nullptr;
            for (const auto& u : program.units) {
                for (const auto& fn_item : u->module.functions) {
                    if (fn_item.link_name == e.link_name) {
                        for (const auto& ua : fn_item.user_annotations) {
                            if (ua.resolved_struct == ann.name.str()) {
                                hit = &ua;
                                break;
                            }
                        }
                        break;
                    }
                }
                if (hit) {
                    break;
                }
            }
            if (hit && hit->evaluated) {
                fn.store(fn.boolean(true), fn.field(dest, 0));
                into(*hit->evaluated, optional_payload(dest, e.type));
            } else {
                optional_none(dest, e.type);
            }
            return;
        }
        if (e.text == "reflect_type_annotation") {
            const Type& ann = *e.type.element;
            const std::vector<UserAnnotation>* list = nullptr;
            if (e.cast_type->form == Type::Named) {
                if (const auto st = program.structures->find(e.cast_type->name);
                    st != program.structures->end()) {
                    list = &st->second->user_annotations;
                } else if (const auto en = program.enumerations->find(e.cast_type->name);
                           en != program.enumerations->end()) {
                    list = &en->second->user_annotations;
                }
            }
            const UserAnnotation* hit = nullptr;
            if (list) {
                for (const auto& ua : *list) {
                    if (ua.resolved_struct == ann.name.str()) {
                        hit = &ua;
                        break;
                    }
                }
            }
            if (hit && hit->evaluated) {
                fn.store(fn.boolean(true), fn.field(dest, 0));
                into(*hit->evaluated, optional_payload(dest, e.type));
            } else {
                optional_none(dest, e.type);
            }
            return;
        }
        if (e.text == "reflect_field_annotation" || e.text == "reflect_variant_annotation") {
            const Type& ann = *e.type.element;
            const auto opt_ir = ir(e.type);
            const auto idx = expression(*e.args[0]);
            std::vector<Init> entries;
            bool any_present = false;
            const auto append_ua = [&](const std::vector<UserAnnotation>& list) {
                for (const auto& ua : list) {
                    if (ua.resolved_struct == ann.name.str() && ua.evaluated) {
                        if (auto val = const_annotation_init(*ua.evaluated)) {
                            entries.push_back(
                                Init::record(opt_ir, {Init::integer("1"), std::move(*val)}));
                            any_present = true;
                            return;
                        }
                    }
                }
                entries.push_back(Init::zero());
            };
            if (e.text == "reflect_field_annotation") {
                std::string why;
                if (!ReflectDescriptor(program, e.cast_type, why)) {
                    source->record_error("E0102", why, e.span);
                    fail_internal(why);
                    return;
                }
                const auto& st = *program.structures->at(e.cast_type->name);
                for (const auto& f : st.fields) {
                    if (f.public_symbol) {
                        append_ua(f.user_annotations);
                    }
                }
            } else {
                if (!program.IsConcreteEnum(e.cast_type)) {
                    const std::string msg = "type " + display_type(e.cast_type) + " is not an enum";
                    source->record_error("E0102", msg, e.span);
                    fail_internal(msg);
                    return;
                }
                const auto& en = *program.enumerations->at(e.cast_type->name);
                for (const auto& v : en.variants) {
                    append_ua(v.user_annotations);
                }
            }
            if (!any_present || entries.empty()) {
                optional_none(dest, e.type);
                return;
            }
            const size_t entry_count = entries.size();
            const auto arr_ir = types.array(entry_count, opt_ir);
            const auto table = module.global(
                "@.reflect.ann." + std::to_string(reflect_ann_counter++),
                "private unnamed_addr constant", arr_ir, Init::array(opt_ir, std::move(entries)));
            const auto in_bounds =
                fn.icmp(Pred::Ult, idx, fn.integer(idx.type, std::to_string(entry_count)));
            auto hit = label(), miss = label(), done = label();
            fn.br(in_bounds, hit, miss);
            begin(hit);
            copy(dest, fn.element(table, idx, true));
            jump(done);
            begin(miss);
            optional_none(dest, e.type);
            jump(done);
            begin(done);
            return;
        }
        if (e.text == "meta_variant_field" || e.text == "meta_variant_field_mut") {
            const auto target = referent(*e.args[0], e.cast_type);
            const auto tag = fn.load(fn.field(target, 0));
            const auto present =
                fn.icmp(Pred::Eq, tag, fn.integer(types.i32(), std::to_string(e.symbol)));
            const auto payload =
                fn.field(target, static_cast<size_t>(e.symbol) + 1, e.field_indices[0]);
            optional_pointer(dest, e.type, present, payload.value(types));
            return;
        }
        if (e.text.starts_with("read")) {
            // H2.2b slice 2 (D663, A15): a bitwise copy out of `*p`; the pointee keeps its
            // bytes, so the caller owns the only live copy by contract.
            // The pointer erases its pointee like a reference: the same referent Addr.
            const auto pointee = referent(*e.args[0], e.type);
            if (e.text != "read_unaligned") {
                aligned(pointee.value(types), e.type, e.span);
            }
            if (e.text == "read") {
                copy(dest, pointee);
            } else {
                const unsigned align = e.text == "read_unaligned" ? 1 : 0;
                fn.store(
                    fn.raw_load(ir(e.type), pointee.value(types), align, e.text == "read_volatile"),
                    dest);
            }
            return;
        }
        // `T*?` from wrapping_* / with_addr (D588): None when the address is 0.
        Value present;
        auto pointer = pointer_method(e, &present);
        optional_pointer(dest, e.type, present, pointer);
        return;
    }
    case Expr::Match:
        match_expression(e, dest);
        return;
    case Expr::Await:
        fail_internal("internal error: await outside its suspension statement");
        return;
    case Expr::Try:
        attempt(e, dest);
        return;
    case Expr::Binary:
        coalesce(e, dest);
        return;
    case Expr::Call: {
        // An Indirect result is built by the callee straight into `dest` (sret).
        auto value = call_value(e, dest);
        if (const auto* c = c_callee(e)) {
            if (c->c_result.kind == CPass::Kind::Coerce) {
                c_store_result(c->c_result, value, dest);
            }
        } else if (returning(e.type) == Passing::Direct) {
            fn.store_leaves(value, dest);
        }
        return;
    }
    default:
        fail_internal("internal error: memory value without a constructor");
        return;
    }
}
// `[v; N]`: `v` is evaluated once, also when N is 0, then copied N times by a counted loop, so
// the IR does not grow with N. An all-zero repeat is one memset.
void Backend::repeat(const Expr& e, const Addr& dest) {
    const auto& value = *e.args[0];
    const auto& element = *e.type.element;
    const uint64_t count = e.type.length;
    if (constant_init(e)) {
        zero(dest);
        return;
    }
    if (count == 0) {
        // No element to write into: evaluate `v` into a scratch slot (or as a value) instead.
        if (memory(element)) {
            into(value, scratch(element));
        } else {
            expression(value);
        }
        return;
    }
    const auto i64 = types.i64();
    if (!memory(element)) {
        const auto scalar = expression(value);
        consume(value); // DF.1a: `[null; N]` of a cleanup type
        if (count == 1) {
            fn.store(scalar, fn.element(dest, fn.integer(i64, "0"), true));
            return;
        }
        fn.counter_loop(fn.integer(i64, std::to_string(count)), [&](const Value& index) {
            fn.store(scalar, fn.element(dest, index, true));
        });
        return;
    }
    const auto first = fn.element(dest, fn.integer(i64, "0"), true);
    into(value, first);
    consume(value);
    if (count == 1) {
        return;
    }
    fn.counter_loop(fn.integer(i64, std::to_string(count - 1)), [&](const Value& index) {
        const auto next = fn.binary(BinOp::Add, index, fn.integer(i64, "1"));
        copy(fn.element(dest, next, true), first);
    });
}
} // namespace crux::lowering
