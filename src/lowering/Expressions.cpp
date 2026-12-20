#include "ir/Reflection.hpp"
#include "lowering/SourcePaths.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/Backend.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeIdentity.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "source/Span.hpp"
#include "target.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lowering {
// A runtime allocation (crux_allocate / crux_try_allocate) is untyped memory that now holds
// the payload: the one escape both `new` paths share.
Addr allocation(IrTypes& types, const Value& pointer, IrType payload) {
    return Addr::assume(types, pointer, payload);
}
Addr Backend::referent(const Expr& reference, const Type& type) {
    // A reference erases its referent's type in the IR.
    return Addr::assume(types, expression(reference), ir(type));
}
Addr Backend::address(const Expr& e) {
    switch (e.m_Kind) {
    case Expr::Kind::Name:
        return e.m_LinkName.Empty() ? place(e.m_Symbol) : constant(e.m_LinkName);
    case Expr::Kind::PlaceValue:
        if (!compound_place && compound_late) {
            compound_place = address(*std::exchange(compound_late, nullptr));
        }
        if (!compound_place) {
            fail_internal("internal error: compound operand outside its assignment");
            return {};
        }
        return *compound_place;
    case Expr::Kind::Dereference: {
        // The pointer operand is a value (loads in it are accesses, checked: expression()
        // clears raw_place).
        const bool skip = raw_place;
        auto target = referent(*e.m_Args[0], e.m_Type);
        if (e.m_Args[0]->m_Type.Pointer() && !skip) {
            aligned(target.value(types), e.m_Type, e.m_Span); // H2.4a: `*p` accesses the pointee
        }
        return target;
    }
    case Expr::Kind::Member: {
        auto base = address(*e.m_Args[0]);
        return fn.field(base, e.m_FieldIndices[0]);
    }
    case Expr::Kind::Index: {
        // PF1.c inlines a composite `const` as its literal: a constant literal base indexes its
        // shared read-only global in place, no per-use copy of the whole array (a 16 KiB QPACK
        // Huffman table was copied per decode).
        const Expr* base = e.m_Args[0].Get();
        if (base->m_Kind == Expr::Kind::Temporary && !base->m_Type.NeedsCleanup()) {
            base = base->m_Args[0].Get();
        }
        if (auto global = array_constant(*base)) {
            const auto index = expression(*e.m_Args[1]);
            const auto length = fn.integer(types.i64(), std::to_string(base->m_Type.m_Length));
            guard(fn.icmp(Pred::Uge, index, length), "P0006", e.m_Span);
            return fn.element(*global, index, true);
        }
        auto [pointer, length] = array_storage(*e.m_Args[0]);
        const auto index = expression(*e.m_Args[1]); // a value: raw_place cleared
        auto outside = fn.icmp(Pred::Uge, index, length);
        guard(outside, "P0006", e.m_Span);
        if (e.m_Args[0]->m_Type.m_Length == Type::k_Unsized) {
            return fn.offset(pointer, index);
        }
        return fn.element(pointer, index, true);
    }
    case Expr::Kind::Temporary: {
        // A checker temporary (rvalue receiver, array base, owner dereference) lives until its
        // statement ends, where pending temporaries are dropped: a statement slot when in memory.
        statement_local(e.m_Symbol, e.m_Type);
        const auto& local = locals.at(e.m_Symbol);
        if (memory(e.m_Type)) {
            into(*e.m_Args[0], local.slot);
        } else {
            fn.store(expression(*e.m_Args[0]), local.slot);
        }
        consume(*e.m_Args[0]);
        if (e.m_Type.NeedsCleanup()) {
            fn.store(fn.boolean(true), local.live);
            pending_temporaries.push_back(local_resource(e.m_Symbol, e.m_Type));
        }
        return local.slot;
    }
    default:
        fail_internal("internal error: non-place address requested");
        return {};
    }
}
Addr Backend::box_label(const Type& payload) {
    if (payload.m_Form == Type::Form::Named) {
        const auto found = program.m_Structures->find(payload.m_Name.Str());
        if (found != program.m_Structures->end() && found->second->m_Closure) {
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
    if (e.m_Constant) {
        return *e.m_Constant >= 0 ? std::optional<Wide>(*e.m_Constant) : std::nullopt;
    }
    if (e.m_Kind != Expr::Kind::Binary || e.m_Args.size() != 2 || !e.m_Type.Integer()) {
        return std::nullopt;
    }
    const auto& left = *e.m_Args[0];
    const auto& right = *e.m_Args[1];
    if (e.m_Text == "&") {
        const auto a = known_bound(left), b = known_bound(right);
        if (a && b) {
            return std::min(*a, *b);
        }
        return a ? a : b;
    }
    if (e.m_Text == "%" && !e.m_Type.SignedInt() && right.m_Constant && *right.m_Constant > 0) {
        return *right.m_Constant - 1;
    }
    if (e.m_Text == ">>" && !e.m_Type.SignedInt() && right.m_Constant && *right.m_Constant >= 0 &&
        *right.m_Constant < e.m_Type.Bits()) {
        return known_bound(left).value_or(Maximum(left.m_Type)) >> static_cast<int>(*right.m_Constant);
    }
    return std::nullopt;
}
// A pointer to `e`'s value, readable until other user code runs. Places are not copied.
Addr Backend::view(const Expr& e) {
    if (e.m_IsPlace) {
        return address(e);
    }
    if (e.m_Type.NeedsCleanup()) {
        // The owned temporary stays authoritative until a consumer clears its flag.
        const auto& resource = owned_temporary(e);
        construct(e, resource.pointer);
        fn.store(fn.boolean(true), resource.flag);
        pending_temporaries.push_back(resource);
        return resource.pointer;
    }
    if (e.m_Kind == Expr::Kind::Member) {
        return field(e);
    }
    auto dest = scratch(e.m_Type);
    if (!memory(e.m_Type)) {
        // H4.2c: a scalar rvalue (a niche `T*?` call result) is spilled, not constructed.
        fn.store(expression(e), dest);
        return dest;
    }
    construct(e, dest);
    return dest;
}
// The field of an rvalue struct, read in place from its materialised base.
Addr Backend::field(const Expr& e) {
    auto base = view(*e.m_Args[0]);
    return fn.field(base, e.m_FieldIndices[0]);
}
Value Backend::expression(const Expr& e) {
    if (has_failure()) {
        return {};
    }
    if (memory(e.m_Type)) {
        fail_internal("internal error: memory value lowered as an SSA value");
        return {};
    }
    const ValueScope value_scope(raw_place); // H2.4a nit: a value is never a `&raw` operand
    const DebugRestore at(*this, e.m_Span.m_Start);
    // Claim the owned slot before the operands so slot numbering stays pre-order.
    const bool owned = e.m_Kind != Expr::Kind::Temporary && e.m_Type.NeedsCleanup() && !e.m_IsPlace;
    const ResourceSlot* resource = owned ? &owned_temporary(e) : nullptr;
    // A scalar result never points into scratch (borrows reach places or Temporary slots), so
    // the copies built for it, such as `make().tag`'s struct, are dead once it is computed.
    const auto mark = taken_scratch.size();
    auto value = expression_value(e);
    release_scratch(mark);
    if (has_failure()) {
        if (failure_kind_ == LowerFailureKind::None && fn.has_error()) {
            fail_internal(std::string(fn.error()));
        }
        return {};
    }
    // The producer's own result type against the Agni type: a producer that emitted the wrong
    // width is a lowering bug, caught here rather than by every consumer.
    if (e.m_Type.m_Name == "void") {
        if (value || value.ref) {
            fail_internal(type_mismatch_message(
                "expression", "no value",
                value.type ? value.type.text() : std::string("untyped value"),
                fn.function()));
            return {};
        }
    } else if (value.type != ir(e.m_Type)) {
        if (has_failure()) {
            return {};
        }
        fail_internal(type_mismatch_message(
            "expression", ir(e.m_Type).text(),
            value.type ? value.type.text() : std::string("no value"),
            fn.function()));
        return {};
    }
    if (resource) {
        fn.store(value, resource->pointer);
        fn.store(fn.boolean(true), resource->flag);
        pending_temporaries.push_back(*resource);
    }
    return value;
}
Value Backend::expression_value(const Expr& e) {
    if (e.m_Constant) {
        // Fault injection (ir-width): the constant at the wrong width.
        return fn.integer(options.width_fault ? types.i64() : ir(e.m_Type), WideDecimal(*e.m_Constant));
    }
    if (e.m_FloatingConstant) {
        return fn.floating_constant(ir(e.m_Type), FloatingBits(*e.m_FloatingConstant));
    }
    if (e.m_Kind == Expr::Kind::Integer &&
        (e.m_Literal == Expr::Literal::Text || e.m_Literal == Expr::Literal::Bytes)) {
        // L4: `@build::embed` bytes share the static text constant ({ptr, len} like StringView).
        return text_view(e.m_Text);
    }
    if (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::DirEntries) {
        return embed_dir_view(e);
    }
    switch (e.m_Kind) {
    case Expr::Kind::Await:
        fail_internal("internal error: await outside its suspension statement");
        return {};
    case Expr::Kind::Try:
        return attempt(e);
    case Expr::Kind::Match:
        return match_expression(e);
    case Expr::Kind::New: {
        // The payload is fully built before allocation, so nested `new` allocates first.
        const auto& payload = *e.m_Type.m_Element;
        const bool in_memory = memory(payload);
        Addr built;
        Value value;
        if (in_memory) {
            built = view(*e.m_Args[0]);
        } else {
            value = expression(*e.m_Args[0]);
        }
        auto [ln, col] = source->Position(e.m_Span.m_Start);
        const auto label = box_label(payload).value(types);
        // R5.1a: the payload's own alignment (`@layout::align(64)` gets a 64-aligned block).
        const auto held = ir(payload);
        auto allocated = fn.call(
            module.callee("crux_allocate"),
            {fn.size_of(held), fn.integer(types.i64(), std::to_string(types.alignment(held))),
             label, source_global.value(types), fn.integer(types.i32(), std::to_string(ln)),
             fn.integer(types.i32(), std::to_string(col))});
        auto pointer = allocation(types, *allocated, ir(payload));
        if (in_memory) {
            copy(pointer, built);
        } else {
            fn.store(value, pointer);
        }
        consume(*e.m_Args[0]);
        return pointer.value(types);
    }
    case Expr::Kind::Borrow:
        if (e.m_ParamsPack && e.m_Args[0]->m_Args[0]->m_Args.empty()) {
            // R5.8a (D617): `f()` on a `params` fn = an empty view, no array: a dangling
            // pointer aligned for the element (never null: `Slice<T>?` may use the niche).
            const auto align = types.alignment(ir(*e.m_Type.m_Element->m_Element));
            const auto i64 = types.i64();
            auto pointer = fn.pointer_offset(
                fn.null_pointer(), types.i8(),
                fn.integer(i64, std::to_string(std::max<uint64_t>(align, 1))), false);
            auto view = fn.insert(fn.poison(ir(e.m_Type)), pointer, 0);
            return fn.insert(view, fn.integer(i64, "0"), 1);
        }
        if (e.m_Type.Slice()) {
            auto [pointer, length] = array_storage(*e.m_Args[0]);
            auto empty = fn.poison(ir(e.m_Type));
            auto view = fn.insert(empty, pointer.value(types), 0);
            return fn.insert(view, length, 1);
        }
        return address(*e.m_Args[0]).value(types);
    case Expr::Kind::RawAddress: {
        // The place's address, no load (history.md#raw-memory Provenance lowering); no access, so
        // no alignment check on a `*p` inside it (H2.4a). Index bounds checks still run.
        const bool outer = raw_place;
        raw_place = true;
        auto place = address(*e.m_Args[0]).value(types);
        raw_place = outer;
        return place;
    }
    case Expr::Kind::Index:
        return fn.load(address(e));
    case Expr::Kind::Length:
        return array_storage(*e.m_Args[0]).second;
    case Expr::Kind::Subslice:
        return subslice(e);
    case Expr::Kind::PointerMethod: {
        if (!e.m_Type.NullNiche()) {
            return pointer_method(e, nullptr);
        }
        // H4.2c: a `T*?` result (wrapping_* / with_addr, D588) is None exactly at address 0.
        Value present;
        auto pointer = pointer_method(e, &present);
        return present ? fn.select(present, pointer, fn.null_pointer()) : pointer;
    }
    case Expr::Kind::Null:
        if (e.m_Type.NullNiche()) {
            return fn.null_pointer();
        }
        fail_internal("internal error: memory aggregate lowered as an SSA value");
        return {};
    case Expr::Kind::Present:
        if (e.m_Type.NullNiche()) {
            // `some(p)` of a never-null `T*` / code pointer is the word itself.
            if (const auto& inner = *e.m_Args[0];
                inner.m_Kind == Expr::Kind::PointerMethod &&
                (inner.m_Text == "with_exposed_provenance" || inner.m_Text == "without_provenance")) {
                Value present;
                auto pointer = pointer_method(inner, &present);
                return fn.select(present, pointer, fn.null_pointer());
            }
            auto value = expression(*e.m_Args[0]);
            consume(*e.m_Args[0]);
            return value;
        }
        fail_internal("internal error: memory aggregate lowered as an SSA value");
        return {};
    case Expr::Kind::ArrayLiteral:
        if (e.m_Type.Simd()) {
            return simd_literal(e);
        }
        fail_internal("internal error: memory aggregate lowered as an SSA value");
        return {};
    case Expr::Kind::Initializer:
    case Expr::Kind::ArrayRepeat:
        fail_internal("internal error: memory aggregate lowered as an SSA value");
        return {};
    case Expr::Kind::Variant: {
        if (e.m_Type.m_Form == Type::Form::Named && program.m_Enumerations) {
            if (const auto en = program.m_Enumerations->find(e.m_Type.m_Name);
                en != program.m_Enumerations->end() && en->second->HasBackingInt()) {
                if (e.m_Symbol < 0) {
                    fail_internal("internal error: variant '" + e.m_Text +
                                  "' has no resolved tag");
                    return {};
                }
                const auto& var = en->second->m_Variants.at(static_cast<size_t>(e.m_Symbol));
                return fn.integer(ir(e.m_Type), WideDecimal(var.m_DiscriminantValue));
            }
        }
        fail_internal("internal error: memory aggregate lowered as an SSA value");
        return {};
    }
    case Expr::Kind::Dereference:
        return fn.load(address(e));
    case Expr::Kind::Move: {
        auto value = expression(*e.m_Args[0]);
        moved_out(*e.m_Args[0]);
        return value;
    }
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue: // c7: `a op= b`'s old value
        return fn.load(address(e));
    case Expr::Kind::OptionalTest: {
        auto optional = view(*e.m_Args[0]);
        auto present = optional_present(optional, e.m_Args[0]->m_Type);
        return e.m_Text == "!=" ? present : fn.binary(BinOp::Xor, present, fn.boolean(true));
    }
    case Expr::Kind::Name:
        if (e.m_DynSlot == Expr::k_FnPointerSlot) {
            return FunctionPointer(e.m_LinkName); // R4d d2
        }
        if (e.m_Type.m_Name == "void") {
            return {}; // a generic R = void local (statements.cpp Binding stores nothing)
        }
        return fn.load(address(e));
    case Expr::Kind::Member: {
        // An integer read cannot retain a borrow of its temporary base. Read the producer's
        // slot directly so expression() can recycle scratch after the load. view() still
        // keeps an owned result alive through statement cleanup. Address-taking uses address().
        const auto& base = *e.m_Args[0];
        if (e.m_Type.Integer() && base.m_Kind == Expr::Kind::Temporary && !async_frame &&
            !base.m_Args[0]->m_IsPlace && memory(base.m_Type)) {
            return fn.load(fn.field(view(*base.m_Args[0]), e.m_FieldIndices[0]));
        }
        return fn.load(e.m_IsPlace ? address(e) : field(e));
    }
    case Expr::Kind::Call:
        return call_value(e, {});
    case Expr::Kind::Cast:
        if (e.m_Type.InterfaceReference() && e.m_LinkName != k_RefOnceVtable &&
            e.m_Args[0]->m_Type.Reference() && e.m_Args[0]->m_Type.m_Element &&
            e.m_Args[0]->m_Type.m_Element->m_Form == Type::Form::Owner && e.m_Args[0]->m_Type.m_Element->m_Element &&
            e.m_Args[0]->m_Type.m_Element->m_Element->m_Form == Type::Form::Interface) {
            // d4 slice 3 (D753) + L-DX.6: `&f` of an `own Fn(..)` / `own I` viewed as `&Fn(..)` /
            // `&I`: the same {data, vtable} fat pair loaded from the owner slot.
            return fn.load(referent(*e.m_Args[0], *e.m_Args[0]->m_Type.m_Element));
        }
        if (e.m_Type.InterfaceReference() || (e.m_Type.m_Form == Type::Form::Owner && e.m_Type.m_Element &&
                                             e.m_Type.m_Element->m_Form == Type::Form::Interface)) {
            return interface_reference(e);
        }
        if (e.m_Args[0]->m_Type.StringView()) {
            // D780: a StringView (lang item struct, in memory) -> its field 0 `Slice<u8>`
            // (text slicing reads the bytes this way).
            return fn.load(fn.field(view(*e.m_Args[0]), 0));
        }
        return cast(expression(*e.m_Args[0]), e.m_Args[0]->m_Type, e.m_Type, e.m_Span,
                    e.m_Args[0]->m_Type.Integer() ? known_bound(*e.m_Args[0]) : std::nullopt);
    case Expr::Kind::Unary: {
        auto a = expression(*e.m_Args[0]);
        if (e.m_Text == "+") {
            return a;
        }
        if (e.m_Type.Simd()) {
            return simd_unary(e, a);
        }
        if (e.m_Text == "!") {
            return fn.binary(BinOp::Xor, a, fn.boolean(true));
        }
        if (e.m_Text == "~") {
            return fn.binary(BinOp::Xor, a, fn.integer(a.type, "-1"));
        }
        if (e.m_Text == "-%") {
            return fn.binary(BinOp::Sub, fn.integer(a.type, "0"), a);
        }
        if (e.m_Type.Floating()) {
            return fn.fneg(a);
        }
        Expr subtract;
        subtract.m_Text = "-";
        subtract.m_Span = e.m_Span;
        auto dummy = MakeExpr();
        dummy->m_Type = e.m_Type;
        subtract.m_Args.push_back(std::move(dummy));
        return arithmetic(subtract, fn.integer(a.type, "0"), a);
    }
    case Expr::Kind::Binary: {
        if (e.m_Text == "??") {
            return coalesce(e);
        }
        auto a = expression(*e.m_Args[0]);
        if (e.m_Text == "&&" || e.m_Text == "||") {
            auto origin = fn.current(), rhs = label(), end = label();
            bool conjunction = e.m_Text == "&&";
            fn.br(a, conjunction ? rhs : end, conjunction ? end : rhs);
            begin(rhs);
            auto b = expression(*e.m_Args[1]);
            auto right_origin = fn.current();
            jump(end);
            begin(end);
            return fn.phi(types.i1(), {{fn.boolean(!conjunction), origin}, {b, right_origin}});
        }
        auto b = expression(*e.m_Args[1]);
        return arithmetic(e, a, b);
    }
    default:
        fail_internal("internal error: unchecked literal reached LLVM lowering");
        return {};
    }
}
// history.md#raw-memory Provenance lowering: `inbounds` GEP only for add / sub / offset; `addr` /
// `with_addr` / `diff` read the address with `ptrtoaddr` (no expose, D580); `ptrtoint` only for
// `expose_provenance`; casts are no-ops on the opaque `ptr`.
Addr Backend::caller_location(const Expr& e) {
    const auto& unit = *program.m_Units[current_unit];
    const auto path =
        RemapSourcePath(unit.m_RuntimePath.empty() ? source->m_Path : unit.m_RuntimePath, options.remap);
    const auto& fn_name = e.m_LinkName;
    const auto [line, column] = source->Position(e.m_Span.m_Start);
    const auto file_sym = text_global_name(path);
    const auto fn_sym = text_global_name(fn_name);
    const auto i32 = types.i32();
    const auto i64 = types.i64();
    const auto record_type = types.literal({types.ptr(), i64, types.ptr(), i64, i32, i32}, true);
    auto init = Init::record(
        record_type, {Init::address(file_sym), Init::integer(std::to_string(path.size())),
                      Init::address(fn_sym), Init::integer(std::to_string(fn_name.Size())),
                      Init::integer(std::to_string(line)), Init::integer(std::to_string(column))});
    // Distinct call sites must keep distinct static record addresses for Caller.id() (VG G4),
    // so emit `private constant` without `unnamed_addr`.
    return module.global("@.caller." + std::to_string(caller_counter++), "private constant",
                         record_type, init);
}
} // namespace Agni::Lowering
