#include "ir/Reflection.hpp"
#include "lowering/Backend.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Type.hpp"
#include "model/TypeIdentity.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering {
bool Backend::memory(const Type& type) const {
    if (type.m_Form == Type::Form::Array) {
        return type.m_Length != Type::k_Unsized;
    }
    if (type.NullNiche()) {
        return false; // H4.2c (D889): one pointer word, an SSA value like `T*`
    }
    if (type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Result) {
        return true;
    }
    return type.m_Form == Type::Form::Named && memory_names.contains(type.m_Name.Str());
}
// Writes `e`'s value into `dest`, which nothing else can reach until the consumer marks it live.
void Backend::into(const Expr& e, const Addr& dest) {
    if (has_failure()) {
        return;
    }
    const ValueScope value_scope(raw_place); // H2.4a nit: a value is never a `&raw` operand
    const DebugRestore at(*this, e.m_Span.m_Start);
    if (!memory(e.m_Type)) {
        auto value = expression(e);
        bit_range(value, dest, e.m_Span);
        fn.store(value, dest);
    } else if (e.m_IsPlace || e.m_Type.NeedsCleanup()) {
        copy(dest, view(e));
    } else {
        construct(e, dest);
    }
}
// Whether `init` is all-zero bits. +0.0 is; -0.0 (0x8000...) is not and keeps its global.
static bool zero_bits(const Init& init) {
    static const auto positive_zero = FloatingBits(0.0);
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
    if (e.m_Constant) {
        return Init::integer(WideDecimal(*e.m_Constant));
    }
    if (e.m_FloatingConstant) {
        return Init::floating(FloatingBits(*e.m_FloatingConstant));
    }
    if (e.m_Kind == Expr::Kind::ArrayRepeat) {
        // Only an all-zero repeat is constant: spelling out N elements would make the IR
        // grow with N.
        auto element = constant_init(*e.m_Args[0]);
        if (element && zero_bits(*element)) {
            return Init::zero();
        }
        return std::nullopt;
    }
    if (e.m_Kind != Expr::Kind::ArrayLiteral) {
        return std::nullopt;
    }
    if (e.m_Args.empty()) {
        return Init::zero();
    }
    std::vector<Init> elements;
    elements.reserve(e.m_Args.size());
    bool all_zero = true;
    for (const auto& arg : e.m_Args) {
        auto element = constant_init(*arg);
        if (!element) {
            return std::nullopt;
        }
        all_zero = all_zero && zero_bits(*element);
        elements.push_back(std::move(*element));
    }
    // An all-zero literal is a memset, not a global as large as the value.
    return all_zero ? Init::zero() : Init::array(ir(*e.m_Type.m_Element), std::move(elements));
}
// UA-11: constant initializer for evaluated annotation values placed in static .rodata tables.
std::optional<Init> Backend::const_annotation_init(const Expr& e) {
    if (e.m_Type.StringView() && e.m_Kind == Expr::Kind::Integer) {
        const auto sv_ir = ir(e.m_Type);
        const auto slice_ir = types.fields(sv_ir)->at(0);
        const auto sym = text_global_name(e.m_Text);
        return Init::record(
            sv_ir, {Init::record(slice_ir, {Init::address(sym),
                                            Init::integer(std::to_string(e.m_Text.size()))})});
    }
    if (e.m_Constant) {
        return Init::integer(WideDecimal(*e.m_Constant));
    }
    if (e.m_FloatingConstant) {
        return Init::floating(FloatingBits(*e.m_FloatingConstant));
    }
    if (e.m_Kind == Expr::Kind::Variant) {
        if (e.m_Symbol < 0) {
            return std::nullopt;
        }
        if (e.m_Type.m_Form == Type::Form::Named && program.m_Enumerations) {
            if (const auto en = program.m_Enumerations->find(e.m_Type.m_Name);
                en != program.m_Enumerations->end() && en->second->HasBackingInt()) {
                const auto& var = en->second->m_Variants.at(static_cast<size_t>(e.m_Symbol));
                return Init::integer(WideDecimal(var.m_DiscriminantValue));
            }
        }
        const auto enum_ir = ir(e.m_Type);
        const auto* ir_fields = types.fields(enum_ir);
        if (!ir_fields || ir_fields->empty()) {
            return std::nullopt;
        }
        std::vector<Init> parts(ir_fields->size(), Init::zero());
        parts[0] = Init::integer(std::to_string(e.m_Symbol));
        return Init::record(enum_ir, std::move(parts));
    }
    if (e.m_Kind == Expr::Kind::ArrayLiteral) {
        if (e.m_Args.empty()) {
            return Init::zero();
        }
        std::vector<Init> elements;
        elements.reserve(e.m_Args.size());
        for (const auto& arg : e.m_Args) {
            auto el = const_annotation_init(*arg);
            if (!el) {
                return std::nullopt;
            }
            elements.push_back(std::move(*el));
        }
        return Init::array(ir(*e.m_Type.m_Element), std::move(elements));
    }
    if (e.m_Kind == Expr::Kind::Initializer) {
        const auto st_ir = ir(e.m_Type);
        const auto* ir_fields = types.fields(st_ir);
        if (!ir_fields) {
            return std::nullopt;
        }
        if (ir_fields->empty()) {
            return Init::zero();
        }
        std::vector<Init> parts(ir_fields->size(), Init::zero());
        for (size_t i = 0; i < e.m_Args.size(); ++i) {
            auto val = const_annotation_init(*e.m_Args[i]);
            if (!val) {
                return std::nullopt;
            }
            const size_t logical = i < e.m_FieldIndices.size() ? e.m_FieldIndices[i] : i;
            parts[types.physical(st_ir, logical)] = std::move(*val);
        }
        return Init::record(st_ir, std::move(parts));
    }
    return std::nullopt;
}
std::optional<Addr> Backend::array_constant(const Expr& e) {
    if (e.m_Kind != Expr::Kind::ArrayLiteral || e.m_Args.empty()) {
        return std::nullopt;
    }
    auto constant = constant_init(e);
    if (!constant || constant->kind == Init::Kind::Zero) {
        return std::nullopt;
    }
    auto text = ty(e.m_Type) + ' ' + init_text(types, ir(e.m_Type), *constant);
    auto found = array_constants.find(text);
    if (found == array_constants.end()) {
        auto name = "@.array." + std::to_string(array_constants.size());
        auto global = module.global(name, "private unnamed_addr constant", ir(e.m_Type), *constant);
        found = array_constants.emplace(text, global).first;
    }
    return found->second;
}
// Builds the memory-typed rvalue `e` in the fresh slot `dest`.
void Backend::construct(const Expr& e, const Addr& dest) {
    if (e.m_Type.StringView() && e.m_Kind == Expr::Kind::Integer) {
        // D780: a text literal's StringView holds the static text's {ptr, len} as field 0.
        fn.store(text_view(e.m_Text), fn.field(dest, 0));
        return;
    }
    if (e.m_Type.CString() && e.m_Kind == Expr::Kind::Integer) {
        // SA.5: a `c"..."` / `w"..."` literal's CStr / WStr holds the NUL-terminated global's
        // {ptr, len without the NUL} as field 0.
        fn.store(e.m_Literal == Expr::Literal::WText ? wide_text_view(e.m_Text) : text_view(e.m_Text),
                 fn.field(dest, 0));
        return;
    }
    if (e.m_Type.StringView() && e.m_Kind == Expr::Kind::Cast && e.m_Args[0]->m_Type.Slice()) {
        // D556 `StringView.from_utf8_unchecked` / a text slice: the bytes become field 0.
        fn.store(expression(*e.m_Args[0]), fn.field(dest, 0));
        return;
    }
    switch (e.m_Kind) {
    case Expr::Kind::PlaceValue: // c7: `a op= b`'s old value (a copyable type)
        copy(dest, address(e));
        return;
    case Expr::Kind::Initializer:
        if (e.m_Args.empty()) {
            zero(dest);
            return;
        }
        if (!dest.pointee->bit_members.empty()) {
            // H3.3a: bitfield writes read-modify-write their bytes: start from zero bytes
            // (padding bits too).
            zero(dest);
        }
        for (size_t i = 0; i < e.m_Args.size(); ++i) {
            into(*e.m_Args[i], fn.field(dest, e.m_FieldIndices[i]));
        }
        for (const auto& arg : e.m_Args) {
            consume(*arg);
        }
        return;
    case Expr::Kind::ArrayLiteral: {
        if (e.m_Args.empty()) {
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
        for (size_t i = 0; i < e.m_Args.size(); ++i) {
            auto index = fn.integer(types.i64(), std::to_string(i));
            into(*e.m_Args[i], fn.element(dest, index, true));
        }
        // DF.1a: built elements stay droppable owned temporaries until the whole literal is
        // built, so a `try` exit midway drops them in reverse (as a struct initializer does).
        for (const auto& arg : e.m_Args) {
            consume(*arg);
        }
        return;
    }
    case Expr::Kind::ArrayRepeat:
        repeat(e, dest);
        return;
    case Expr::Kind::Move:
        into(*e.m_Args[0], dest);
        moved_out(*e.m_Args[0]);
        return;
    case Expr::Kind::Member:
        copy(dest, e.m_IsPlace ? address(e) : field(e));
        return;
    case Expr::Kind::Variant:
        // Inactive payload bytes stay uninitialised: drops and matches switch on the tag first.
        if (e.m_Symbol < 0) { // RF2.d.1 (F-034): never store an unresolved tag as -1
            fail_internal("internal error: variant '" + e.m_Text + "' has no resolved tag");
            return;
        }
        fn.store(fn.integer(types.i32(), std::to_string(e.m_Symbol)), fn.field(dest, 0));
        for (size_t i = 0; i < e.m_Args.size(); ++i) {
            into(*e.m_Args[i], fn.field(dest, static_cast<size_t>(e.m_Symbol) + 1, e.m_FieldIndices[i]));
        }
        for (const auto& arg : e.m_Args) {
            consume(*arg);
        }
        if (e.m_Type.m_Form == Type::Form::Result && e.m_Symbol == 1) {
            record_error_trace(0, e.m_Span.m_Start);
        }
        return;
    case Expr::Kind::Present:
        if (const auto& inner = *e.m_Args[0];
            inner.m_Kind == Expr::Kind::PointerMethod &&
            (inner.m_Text == "with_exposed_provenance" || inner.m_Text == "without_provenance")) {
            // A14 / D588: a pointer maker into `T*?` is None at address 0 (no P0008 check).
            Value present;
            auto pointer = pointer_method(inner, &present);
            optional_pointer(dest, e.m_Type, present, pointer);
            return;
        }
        if (!e.m_Type.NullNiche()) {
            fn.store(fn.boolean(true), fn.field(dest, 0));
        }
        into(*e.m_Args[0], optional_payload(dest, e.m_Type));
        consume(*e.m_Args[0]);
        return;
    case Expr::Kind::Cast: {
        // `char.from_u32(x)`: present iff x < 0xD800 or 0xE000 <= x <= 0x10FFFF (D535).
        auto value = expression(*e.m_Args[0]);
        auto low = fn.icmp(Pred::Ult, value, fn.integer(value.type, "55296"));
        auto high =
            fn.binary(BinOp::And, fn.icmp(Pred::Uge, value, fn.integer(value.type, "57344")),
                      fn.icmp(Pred::Ule, value, fn.integer(value.type, "1114111")));
        fn.store(fn.binary(BinOp::Or, low, high), fn.field(dest, 0));
        fn.store(value, fn.field(dest, 1));
        return;
    }
    case Expr::Kind::Null:
        optional_none(dest, e.m_Type);
        return;
    case Expr::Kind::PointerMethod: {
        if (e.m_Text == "distinct_repr") {
            into(*e.m_Args[0], dest); // H3.1c: D and T share one IR type
            return;
        }
        if (e.m_Text == "enum_from_raw") {
            auto raw = expression(*e.m_Args[0]);
            const auto& en = *program.m_Enumerations->at(e.m_CastType->m_Name);
            std::vector<Wide> vals;
            for (const auto& v : en.m_Variants) {
                if (!v.m_Inactive && v.m_HasDiscriminant) {
                    vals.push_back(v.m_DiscriminantValue);
                }
            }
            std::sort(vals.begin(), vals.end());
            const bool contiguous = !vals.empty() && (vals.back() - vals.front() + Wide{1}) ==
                                                         static_cast<Wide>(vals.size());
            if (contiguous) {
                const Wide lo = vals.front(), span = vals.back() - lo;
                const Wide full_span = (Wide{1} << en.m_ReprType->Bits()) - Wide{1};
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
            optional_none(dest, e.m_Type);
            jump(done);
            begin(done);
            return;
        }
        if (e.m_Text == "uninit_value") {
            return; // H2.3c: Uninit.new leaves the slot unwritten (no store at all)
        }
        if (e.m_Text == "black_box") {
            into(*e.m_Args[0], dest);
            consume(*e.m_Args[0]);
            fn.black_box_barrier(dest.value(types));
            return;
        }
        if (e.m_Text == "reflect_descriptor" || e.m_Text == "type_name") {
            // H9.2b / VG G11: the StringView holds the static text's {ptr, len} as field 0 (D780).
            fn.store(pointer_method(e, nullptr), fn.field(dest, 0));
            return;
        }
        if (e.m_Text == "type_id" || e.m_Text == "layout_id") {
            const auto [hi, lo] = e.m_Text == "layout_id" ? ReflectLayoutId(program, e.m_CastType)
                                                        : ReflectTypeId(e.m_CastType);
            fn.store(fn.integer(types.i64(), std::to_string(hi)), fn.field(dest, 0));
            fn.store(fn.integer(types.i64(), std::to_string(lo)), fn.field(dest, 1));
            return;
        }
        if (e.m_Text == "caller_location") {
            fn.store(caller_location(e).value(types), fn.field(dest, 0));
            return;
        }
        if (e.m_Text.starts_with("int.")) {
            fn.store(int_method(e), dest); // H7.1 `to_*_bytes(): u8[N]`
            return;
        }
        if (e.m_Text == "float.sin_cos") {
            float_sin_cos(e, dest); // H7.7 `[sin, cos]`
            return;
        }
        if (e.m_Text == "fast.sin_cos") {
            fast_sin_cos(e, dest); // H7.8 `[sin, cos]`, one reduction
            return;
        }
        if (e.m_Text == "simd.to_array") {
            simd_to_array(e, dest);
            return;
        }
        if (auto bytes = byte_operation(e)) {
            fn.store(*bytes, dest); // an aggregate target (Plain array / struct)
            return;
        }
        if (e.m_Text.starts_with("atomic.")) {
            // H4.2 compare_exchange*: `T fails T` is the only memory-valued atomic (a niche
            // `T*?` load / swap is an SSA word, H4.2c), written straight into `dest`.
            atomic_operation(e, &dest);
            return;
        }
        if (e.m_Text == "meta_fn_annotation") {
            const Type& ann = *e.m_Type.m_Element;
            const UserAnnotation* hit = nullptr;
            for (const auto& u : program.m_Units) {
                for (const auto& fn_item : u->m_Module.m_Functions) {
                    if (fn_item.m_LinkName == e.m_LinkName) {
                        for (const auto& ua : fn_item.m_UserAnnotations) {
                            if (ua.m_ResolvedStruct == ann.m_Name.Str()) {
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
            if (hit && hit->m_Evaluated) {
                fn.store(fn.boolean(true), fn.field(dest, 0));
                into(*hit->m_Evaluated, optional_payload(dest, e.m_Type));
            } else {
                optional_none(dest, e.m_Type);
            }
            return;
        }
        if (e.m_Text == "reflect_type_annotation") {
            const Type& ann = *e.m_Type.m_Element;
            const std::vector<UserAnnotation>* list = nullptr;
            if (e.m_CastType->m_Form == Type::Form::Named) {
                if (const auto st = program.m_Structures->find(e.m_CastType->m_Name);
                    st != program.m_Structures->end()) {
                    list = &st->second->m_UserAnnotations;
                } else if (const auto en = program.m_Enumerations->find(e.m_CastType->m_Name);
                           en != program.m_Enumerations->end()) {
                    list = &en->second->m_UserAnnotations;
                }
            }
            const UserAnnotation* hit = nullptr;
            if (list) {
                for (const auto& ua : *list) {
                    if (ua.m_ResolvedStruct == ann.m_Name.Str()) {
                        hit = &ua;
                        break;
                    }
                }
            }
            if (hit && hit->m_Evaluated) {
                fn.store(fn.boolean(true), fn.field(dest, 0));
                into(*hit->m_Evaluated, optional_payload(dest, e.m_Type));
            } else {
                optional_none(dest, e.m_Type);
            }
            return;
        }
        if (e.m_Text == "reflect_field_annotation" || e.m_Text == "reflect_variant_annotation") {
            const Type& ann = *e.m_Type.m_Element;
            const auto opt_ir = ir(e.m_Type);
            const auto idx = expression(*e.m_Args[0]);
            std::vector<Init> entries;
            bool any_present = false;
            const auto append_ua = [&](const std::vector<UserAnnotation>& list) {
                for (const auto& ua : list) {
                    if (ua.m_ResolvedStruct == ann.m_Name.Str() && ua.m_Evaluated) {
                        if (auto val = const_annotation_init(*ua.m_Evaluated)) {
                            entries.push_back(
                                Init::record(opt_ir, {Init::integer("1"), std::move(*val)}));
                            any_present = true;
                            return;
                        }
                    }
                }
                entries.push_back(Init::zero());
            };
            if (e.m_Text == "reflect_field_annotation") {
                std::string why;
                if (!ReflectDescriptor(program, e.m_CastType, why)) {
                    fail_diagnostic("E0102", std::move(why), e.m_Span);
                    return;
                }
                const auto& st = *program.m_Structures->at(e.m_CastType->m_Name);
                for (const auto& f : st.m_Fields) {
                    if (f.m_PublicSymbol) {
                        append_ua(f.m_UserAnnotations);
                    }
                }
            } else {
                if (!program.IsConcreteEnum(e.m_CastType)) {
                    fail_diagnostic("E0102", "type " + DisplayType(e.m_CastType) + " is not an enum",
                                    e.m_Span);
                    return;
                }
                const auto& en = *program.m_Enumerations->at(e.m_CastType->m_Name);
                for (const auto& v : en.m_Variants) {
                    append_ua(v.m_UserAnnotations);
                }
            }
            if (!any_present || entries.empty()) {
                optional_none(dest, e.m_Type);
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
            optional_none(dest, e.m_Type);
            jump(done);
            begin(done);
            return;
        }
        if (e.m_Text == "meta_variant_field" || e.m_Text == "meta_variant_field_mut") {
            const auto target = referent(*e.m_Args[0], e.m_CastType);
            const auto tag = fn.load(fn.field(target, 0));
            const auto present =
                fn.icmp(Pred::Eq, tag, fn.integer(types.i32(), std::to_string(e.m_Symbol)));
            const auto payload =
                fn.field(target, static_cast<size_t>(e.m_Symbol) + 1, e.m_FieldIndices[0]);
            optional_pointer(dest, e.m_Type, present, payload.value(types));
            return;
        }
        if (e.m_Text.starts_with("read")) {
            // H2.2b slice 2 (D663, A15): a bitwise copy out of `*p`; the pointee keeps its
            // bytes, so the caller owns the only live copy by contract.
            // The pointer erases its pointee like a reference: the same referent Addr.
            const auto pointee = referent(*e.m_Args[0], e.m_Type);
            if (e.m_Text != "read_unaligned") {
                aligned(pointee.value(types), e.m_Type, e.m_Span);
            }
            if (e.m_Text == "read") {
                copy(dest, pointee);
            } else {
                const unsigned align = e.m_Text == "read_unaligned" ? 1 : 0;
                fn.store(
                    fn.raw_load(ir(e.m_Type), pointee.value(types), align, e.m_Text == "read_volatile"),
                    dest);
            }
            return;
        }
        // `T*?` from wrapping_* / with_addr (D588): None when the address is 0.
        Value present;
        auto pointer = pointer_method(e, &present);
        optional_pointer(dest, e.m_Type, present, pointer);
        return;
    }
    case Expr::Kind::Match:
        match_expression(e, dest);
        return;
    case Expr::Kind::Await:
        fail_internal("internal error: await outside its suspension statement");
        return;
    case Expr::Kind::Try:
        attempt(e, dest);
        return;
    case Expr::Kind::Binary:
        coalesce(e, dest);
        return;
    case Expr::Kind::Call: {
        // An Indirect result is built by the callee straight into `dest` (sret).
        auto value = call_value(e, dest);
        if (const auto* c = c_callee(e)) {
            if (c->c_result.kind == CPass::Kind::Coerce) {
                c_store_result(c->c_result, value, dest);
            }
        } else if (returning(e.m_Type) == Passing::Direct) {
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
    const auto& value = *e.m_Args[0];
    const auto& element = *e.m_Type.m_Element;
    const uint64_t count = e.m_Type.m_Length;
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
} // namespace Agni::Lowering
