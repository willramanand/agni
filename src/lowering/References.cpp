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

namespace Agni::Lowering
{
// Base pointer and element count of an array place or of a slice's referent: the array itself
// when sized, else its first element.
auto Backend::ArrayStorage(const Expr& base) -> std::pair<Addr, Value>
{
    if (base.m_Type.m_Length == Type::k_Unsized)
    {
        if (base.m_Kind != Expr::Kind::Dereference)
        {
            FailInternal("internal error: unsized array without a slice view");
            return {};
        }
        const auto k_View = Expression(*base.m_Args[0]);
        // Slice data erases its element type in the IR.
        const auto k_Data = Addr::Assume(m_Types, m_Fn.Extract(k_View, 0), Ir(*base.m_Type.m_Element));
        return {k_Data, m_Fn.Extract(k_View, 1)};
    }
    const auto k_Pointer = Address(base);
    return {k_Pointer, m_Fn.Integer(m_Types.I64(), std::to_string(base.m_Type.m_Length))};
}
auto Backend::InterfaceReference(const Expr& coercion) -> Value
{
    std::string tableName = coercion.m_LinkName;
    std::vector<std::string> slotNames = coercion.m_FieldNames;
    const bool k_StaticFn = tableName == k_StaticFnVtable;
    const bool k_OwnedFnptr = tableName == k_OwnedFnPointerVtable;
    const bool k_RefOnce = tableName == k_RefOnceVtable;
    Value data = k_StaticFn ? m_Fn.NullPointer() : Expression(*coercion.m_Args[0]);
    if (k_RefOnce)
    {
        // L7.4: `&mut FnOnce(..)` pairs { data_ptr, flag_ptr } on caller frame; `call_once` clears
        // the caller's live flag if called, else the caller drops on scope exit.
        const Expr* targetExpr = coercion.m_Args[0]->m_Args[0].Get();
        const int k_TargetSym = targetExpr->m_Symbol;
        const bool k_OwnsCleanup = k_TargetSym >= 0 && targetExpr->m_Type.NeedsCleanup();
        const Value k_FlagPtr =
            k_OwnsCleanup ? LocalResource(k_TargetSym, targetExpr->m_Type).m_Flag.Value(m_Types) : m_Fn.NullPointer();
        const IrType k_WrapperType = m_Types.Literal({m_Types.Ptr(), m_Types.Ptr()}, false);
        const Addr k_Wrapper = m_Fn.StackSlot("%refonce$" + std::to_string(m_RefOnceCounter++), k_WrapperType);
        m_Fn.Store(data, m_Fn.Field(k_Wrapper, 0));
        m_Fn.Store(k_FlagPtr, m_Fn.Field(k_Wrapper, 1));
        data = k_Wrapper.Value(m_Types);
        if (coercion.m_Args[0]->m_Type.m_Element->OwnedClosure())
        {
            slotNames = {
                GetOnceThunk(*coercion.m_Type.m_Element, slotNames[0] == "1" ? "$refonce_own1" : "$refonce_own0")};
        }
        else
        {
            slotNames = {GetOnceThunk(*coercion.m_Args[0]->m_Type.m_Element, "$refonce$" + slotNames[0])};
        }
        tableName = "agni_vt$" + slotNames[0];
    }
    else if (tableName == k_FnPointerVtable)
    {
        // d3 slice 6 (D754): `&p` of a `fn(A): R` -> one thunk slot per IR signature.
        slotNames = {GetPointerThunk(*coercion.m_Args[0]->m_Type.m_Element)};
        tableName = "agni_vt$" + slotNames[0];
    }
    else if (k_StaticFn)
    {
        // L-DX.4: fn item or capture-free closure -> `own Fn` with null env pointer, 0 alloc.
        const std::string& targetFn = (!coercion.m_Args.empty() && !coercion.m_Args[0]->m_LinkName.Empty())
                                          ? coercion.m_Args[0]->m_LinkName.Str()
                                          : slotNames[0];
        slotNames = {GetOnceThunk(coercion.m_Args[0]->m_Type, targetFn)};
        tableName = "agni_vt$" + slotNames[0];
    }
    else if (k_OwnedFnptr)
    {
        // L-DX.4: runtime `fn(A): R` pointer -> `own Fn` with code pointer as data, 0 alloc.
        slotNames = {GetOnceThunk(coercion.m_Args[0]->m_Type, "")};
        tableName = "agni_vt$" + slotNames[0];
    }
    if (!k_StaticFn && !k_OwnedFnptr && coercion.m_Type.OwnedClosure() &&
        coercion.m_Type.m_Element->FnInterfaceOnce() && slotNames.size() == 1 && !slotNames[0].empty())
    {
        // d4 slice 4 (D756): an `own FnOnce` call consumes the env through slot 0.
        slotNames = {GetOnceThunk(*coercion.m_Args[0]->m_Type.m_Element, slotNames[0])};
    }
    auto found = m_Vtables.find(tableName);
    if (found == m_Vtables.end())
    {
        std::vector<Callee> slots;
        slots.reserve(slotNames.size() + 1);
        for (const auto& slot : slotNames)
        {
            slots.push_back(slot.empty() ? Callee{} : m_Module.LookupCallee(slot));
        }
        // d1b (D828): trailing release slots after the requirements: T's drop glue (null when
        // T needs no cleanup), then T's size and align, so an erased owner can release T.
        std::vector<uint64_t> words;
        if (k_StaticFn || k_OwnedFnptr || k_RefOnce)
        {
            slots.push_back(Callee{});
            words = {0, 1};
        }
        else
        {
            const Type& concrete = *coercion.m_Args[0]->m_Type.m_Element;
            slots.push_back(concrete.NeedsCleanup() ? m_Module.LookupCallee(DropName(concrete)) : Callee{});
            const auto k_Held = Ir(concrete);
            words = {m_Types.AllocSize(k_Held), m_Types.Alignment(k_Held)};
        }
        found = m_Vtables.emplace(tableName, m_Module.Vtable(tableName, !m_Cgu.m_WholeProgram, slots, words)).first;
    }
    const auto k_Table = found->second.Value(m_Types);
    if (!k_StaticFn && !k_OwnedFnptr && !k_RefOnce)
    {
        Consume(*coercion.m_Args[0]); // d4 slice 3: an `own Env` moves into the `own Fn(..)`
    }
    const auto k_Fat = m_Fn.Insert(m_Fn.Poison(Ir(coercion.m_Type)), data, 0);
    return m_Fn.Insert(k_Fat, k_Table, 1);
}
void Backend::ReleaseOwnedClosure(const Value& fat, bool drop, std::size_t methodSlots, const Type* labelType)
{
    const auto k_Data = m_Fn.Extract(fat, 0);
    const auto k_Table = m_Fn.Extract(fat, 1);
    // Vtable layout: [method_slots.., drop, size, align] (D748 + D828).
    const std::size_t k_Total = methodSlots + 3;
    const auto k_Slot = [&](std::size_t i)
    {
        return VtableSlot(k_Table, k_Total, i);
    };
    if (drop)
    {
        const auto k_GlueSlot = k_Slot(methodSlots);
        const auto k_Yes = Label();
        const auto k_End = Label();
        m_Fn.Br(m_Fn.Icmp(Pred::Ne, k_GlueSlot, m_Fn.NullPointer()), k_Yes, k_End);
        Begin(k_Yes);
        const Callee k_Glue{"agni_drop", m_Types.VoidType(), {m_Types.Ptr()}, {IrType{}}, {}};
        m_Fn.CallIndirect(k_Glue, k_GlueSlot, {Arg(k_Data)});
        Jump(k_End);
        Begin(k_End);
    }
    const auto k_Size = m_Fn.Cast(CastOp::PtrToInt, k_Slot(methodSlots + 1), m_Types.I64());
    const auto k_Nonzero = Label();
    const auto k_Released = Label();
    m_Fn.Br(m_Fn.Icmp(Pred::Ne, k_Size, m_Fn.Integer(m_Types.I64(), "0")), k_Nonzero, k_Released);
    Begin(k_Nonzero);
    const auto k_Align = m_Fn.Cast(CastOp::PtrToInt, k_Slot(methodSlots + 2), m_Types.I64());
    m_Fn.Call(m_Module.LookupCallee("agni_deallocate"),
              {k_Data, k_Size, k_Align, TypeLabel(labelType ? *labelType : Type{"closure"}).Value(m_Types)});
    Jump(k_Released);
    Begin(k_Released);
}
auto Backend::OptionalPresent(const Addr& optional, const Type& type) -> Value
{
    if (type.NullNiche())
    {
        return m_Fn.Icmp(Pred::Ne, m_Fn.Load(optional), m_Fn.NullPointer());
    }
    return m_Fn.Load(m_Fn.Field(optional, 0));
}
auto Backend::OptionalPayload(const Addr& optional, const Type& type) -> Addr
{
    return type.NullNiche() ? optional : m_Fn.Field(optional, 1);
}
void Backend::OptionalNone(const Addr& dest, const Type& type)
{
    if (type.NullNiche())
    {
        m_Fn.Store(m_Fn.NullPointer(), dest);
        return;
    }
    m_Fn.Store(m_Fn.Boolean(false), m_Fn.Field(dest, 0));
}
void Backend::OptionalPointer(const Addr& dest, const Type& type, const Value& present, const Value& pointer)
{
    if (type.NullNiche())
    {
        // The address-0 result of a maker / wrapping_* may keep provenance: None is plain null.
        m_Fn.Store(m_Fn.Select(present, pointer, m_Fn.NullPointer()), dest);
        return;
    }
    m_Fn.Store(present, m_Fn.Field(dest, 0));
    m_Fn.Store(pointer, m_Fn.Field(dest, 1));
}
// `x.slice(start, end)`: base storage, then start, then end; `start > end` or `end > len`
// (unsigned, compared before subtracting) panics P0006. The view is `{ data + start, end -
// start }`, the representation shared by Slice and SliceMut.
auto Backend::Subslice(const Expr& e) -> Value
{
    const auto& base = *e.m_Args[0];
    auto [pointer, length] = ArrayStorage(base);
    const auto k_Start = Expression(*e.m_Args[1]);
    const auto k_End = e.m_Args.size() > 2 ? Expression(*e.m_Args[2]) : length; // `xs[a..]`
    const bool k_Whole = e.m_Args.size() == 2 && e.m_Args[1]->m_Constant && *e.m_Args[1]->m_Constant == 0;
    if (!k_Whole)
    { // `xs[..]` (range `for`) is always in bounds: no guard
        const auto k_Reversed = m_Fn.Icmp(Pred::Ugt, k_Start, k_End);
        const auto k_Beyond = m_Fn.Icmp(Pred::Ugt, k_End, length);
        const auto k_Outside = m_Fn.Binary(BinOp::Or, k_Reversed, k_Beyond);
        Guard(k_Outside, "P0006", e.m_Span);
    }
    if (e.m_Text == "utf8" && !k_Whole)
    {
        // L1 slice 4 (D-C267): `s[a..b]` on text; each end below the length must not land on
        // a UTF-8 continuation byte (0b10xxxxxx), else P0006 like an out-of-range bound.
        const auto k_MidScalar = [&](const Value& at)
        {
            const auto k_Check = Label();
            const auto k_Done = Label();
            const auto k_Entry = m_Fn.Current();
            m_Fn.Br(m_Fn.Icmp(Pred::Ult, at, length), k_Check, k_Done);
            Begin(k_Check);
            const auto k_Byte = m_Fn.Load(m_Fn.Offset(pointer, at));
            const auto k_Top = m_Fn.Binary(BinOp::And, k_Byte, m_Fn.Integer(m_Types.I8(), "192"));
            const auto k_Inner = m_Fn.Icmp(Pred::Eq, k_Top, m_Fn.Integer(m_Types.I8(), "128"));
            const auto k_Checked = m_Fn.Current();
            Jump(k_Done);
            Begin(k_Done);
            return m_Fn.Phi(m_Types.I1(), {{m_Fn.Boolean(false), k_Entry}, {k_Inner, k_Checked}});
        };
        const auto k_First = k_MidScalar(k_Start);
        const auto k_Last = k_MidScalar(k_End);
        Guard(m_Fn.Binary(BinOp::Or, k_First, k_Last), "P0006", e.m_Span);
    }
    const auto k_Count = m_Fn.Binary(BinOp::Sub, k_End, k_Start);
    const auto k_Data =
        base.m_Type.m_Length == Type::k_Unsized ? m_Fn.Offset(pointer, k_Start) : m_Fn.Element(pointer, k_Start, true);
    const auto k_Empty = m_Fn.Poison(Ir(e.m_Type));
    const auto k_View = m_Fn.Insert(k_Empty, k_Data.Value(m_Types), 0);
    return m_Fn.Insert(k_View, k_Count, 1);
}
// `a ?? b`: the payload is copied on the present edge, the fallback built on the other.
auto Backend::Coalesce(const Expr& e, const Addr& dest) -> Value
{
    const auto k_Optional = View(*e.m_Args[0]);
    const auto& optionalType = e.m_Args[0]->m_Type;
    const auto k_Present = OptionalPresent(k_Optional, optionalType);
    Consume(*e.m_Args[0]);
    const auto k_Yes = Label();
    const auto k_No = Label();
    const auto k_End = Label();
    m_Fn.Br(k_Present, k_Yes, k_No);
    Begin(k_Yes);
    const auto k_Payload = OptionalPayload(k_Optional, optionalType);
    Value value;
    if (!dest)
    {
        value = m_Fn.Load(k_Payload);
    }
    else
    {
        Copy(dest, k_Payload);
    }
    auto yesOrigin = m_Fn.Current();
    Jump(k_End);
    Begin(k_No);
    Value fallback;
    if (!dest)
    {
        fallback = Expression(*e.m_Args[1]);
    }
    else
    {
        Into(*e.m_Args[1], dest);
    }
    Consume(*e.m_Args[1]);
    auto noOrigin = m_Fn.Current();
    Jump(k_End);
    Begin(k_End);
    if (dest)
    {
        return {};
    }
    return m_Fn.Phi(Ir(e.m_Type), {{value, yesOrigin}, {fallback, noOrigin}});
}
// `try r`: the error edge builds the function's error result before any cleanup runs.
auto Backend::AttemptNew(const Expr& e, const Addr& dest) -> Value
{
    const auto& made = *e.m_Args[0];
    const auto& payload = *made.m_Type.m_Element->m_Element;
    // As `new`: the payload is fully built before allocation (nested `new` allocates first).
    // A register payload that needs cleanup is spilled, so the failure path can drop it.
    Addr built;
    if (Memory(payload))
    {
        built = View(*made.m_Args[0]);
    }
    else
    {
        const auto k_Value = Expression(*made.m_Args[0]);
        built = Scratch(payload);
        m_Fn.Store(k_Value, built);
    }
    Consume(*made.m_Args[0]);
    const auto k_Held = Ir(payload);
    const auto k_AllocatedOpt =
        m_Fn.Call(m_Module.LookupCallee("agni_try_allocate"),
                  {m_Fn.SizeOf(k_Held), m_Fn.Integer(m_Types.I64(), std::to_string(m_Types.Alignment(k_Held))),
                   BoxLabel(payload).Value(m_Types)});
    if (!k_AllocatedOpt || HasFailure())
    {
        return {};
    }
    const auto k_Allocated = *k_AllocatedOpt;
    const auto k_Failed =
        m_Fn.Icmp(Pred::Eq, m_Fn.Cast(CastOp::PtrToAddr, k_Allocated, m_Types.I64()), m_Fn.Integer(m_Types.I64(), "0"));
    const auto k_Error = Label();
    const auto k_Success = Label();
    m_Fn.Br(k_Failed, k_Error, k_Success);
    Begin(k_Error);
    if (payload.NeedsCleanup())
    {
        DropAt(payload, built);
    }
    m_Fn.Store(m_Fn.Integer(m_Types.I32(), "1"), m_Fn.Field(m_ResultSlot, 0));
    const auto k_ErrorSlot = m_Fn.Field(m_ResultSlot, 2, 0);
    if (e.m_Wrap >= 0)
    {
        // The AllocError becomes `cause` of the wrapping variant (as attempt()).
        m_Fn.Store(m_Fn.Integer(m_Types.I32(), std::to_string(e.m_Wrap)), m_Fn.Field(k_ErrorSlot, 0));
        Into(*made.m_Args[1], m_Fn.Field(k_ErrorSlot, static_cast<size_t>(e.m_Wrap) + 1, 0));
    }
    else
    {
        Into(*made.m_Args[1], k_ErrorSlot);
    }
    RecordErrorTrace(1, e.m_Span.m_Start);
    auto temporaries = m_PendingTemporaries;
    FinishReturn();
    Begin(k_Success);
    m_PendingTemporaries = std::move(temporaries);
    const auto k_Pointer = Allocation(m_Types, k_Allocated, k_Held);
    Copy(k_Pointer, built);
    auto owner = k_Pointer.Value(m_Types);
    if (dest)
    {
        m_Fn.Store(owner, dest);
        return {};
    }
    return owner;
}
auto Backend::AttemptOptional(const Expr& e, const Addr& dest) -> Value
{
    const auto& from = e.m_Args[0]->m_Type;
    const Type& returnType = m_AsyncFrame ? m_AsyncFrame->m_Body->m_Result : m_CurrentReturnType;
    if (from.m_Form != Type::Form::Optional || returnType.m_Form != Type::Form::Optional)
    {
        FailInternal("internal error: optional try requires optional operand and optional return");
        return {};
    }
    const auto k_Optional = View(*e.m_Args[0]);
    const auto k_Present = OptionalPresent(k_Optional, from);
    Consume(*e.m_Args[0]);
    const auto k_Absent = Label();
    const auto k_Success = Label();
    m_Fn.Br(k_Present, k_Success, k_Absent);
    Begin(k_Absent);
    auto temporaries = m_PendingTemporaries;
    if (m_AsyncFrame || Memory(returnType) || m_ResultIndirect || m_CResult.m_Kind == CPass::Kind::Coerce)
    {
        OptionalNone(m_ResultSlot, returnType);
        FinishReturn();
    }
    else
    {
        FlushTemporaries();
        CleanupFrom(0);
        m_Fn.Ret(m_Fn.NullPointer());
        m_Fn.SetEnded(true);
    }
    Begin(k_Success);
    m_PendingTemporaries = std::move(temporaries);
    if (e.m_Type.m_Form == Type::Form::Named && e.m_Type.m_Name == "void")
    {
        return {};
    }
    const auto k_Payload = OptionalPayload(k_Optional, from);
    if (dest)
    {
        Copy(dest, k_Payload);
        return {};
    }
    return m_Fn.Load(k_Payload);
}
auto Backend::Attempt(const Expr& e, const Addr& dest) -> Value
{
    if (e.m_Args[0]->m_Kind == Expr::Kind::New && e.m_Args[0]->m_Text == "try")
    {
        return AttemptNew(e, dest);
    }
    if (e.m_Args[0]->m_Type.m_Form == Type::Form::Optional)
    {
        return AttemptOptional(e, dest);
    }
    const auto& from = e.m_Args[0]->m_Type;
    const auto k_Result = View(*e.m_Args[0]);
    Consume(*e.m_Args[0]);
    const auto k_Tag = m_Fn.Load(m_Fn.Field(k_Result, 0));
    const auto k_Failed = m_Fn.Icmp(Pred::Eq, k_Tag, m_Fn.Integer(m_Types.I32(), "1"));
    const auto k_Error = Label();
    const auto k_Success = Label();
    m_Fn.Br(k_Failed, k_Error, k_Success);
    Begin(k_Error);
    m_Fn.Store(m_Fn.Integer(m_Types.I32(), "1"), m_Fn.Field(m_ResultSlot, 0));
    // One emitting call per statement: argument evaluation order differs between hosts (the
    // Microsoft C++ ABI evaluates right to left). This is the order Windows builds emitted.
    const auto k_ErrorValue = m_Fn.Field(k_Result, 2, 0);
    const auto k_ErrorSlot = m_Fn.Field(m_ResultSlot, 2, 0);
    if (e.m_Wrap >= 0)
    {
        // R4b b3: the error becomes `cause` of the wrapping variant (tag, then payload field 0).
        m_Fn.Store(m_Fn.Integer(m_Types.I32(), std::to_string(e.m_Wrap)), m_Fn.Field(k_ErrorSlot, 0));
        const auto k_Cause = m_Fn.Field(k_ErrorSlot, static_cast<size_t>(e.m_Wrap) + 1, 0);
        Transfer(k_Cause, k_ErrorValue, *from.m_Error);
    }
    else
    {
        Transfer(k_ErrorSlot, k_ErrorValue, *from.m_Error);
    }
    RecordErrorTrace(1, e.m_Span.m_Start);
    auto temporaries = m_PendingTemporaries;
    FinishReturn();
    Begin(k_Success);
    m_PendingTemporaries = std::move(temporaries);
    if (e.m_Type.m_Name == "void")
    {
        return {};
    }
    const auto k_Payload = m_Fn.Field(k_Result, 1, 0);
    if (dest)
    {
        Copy(dest, k_Payload);
        return {};
    }
    return m_Fn.Load(k_Payload);
}

void Backend::RecordErrorTrace(uint32_t kind, size_t offset)
{
    if (!ErrorTracesEnabled() || m_CurrentFunctionName.empty() || !m_Source || m_Fn.Ended())
    {
        return;
    }
    const auto [k_Line, k_Column] = m_Source->Position(offset);
    (void)TextGlobalName(m_CurrentFunctionName);
    const auto k_FnGlobal = m_TextConstants.at(m_CurrentFunctionName).first.Value(m_Types);
    const auto k_FileGlobal = m_SourceGlobal.Value(m_Types);
    m_Fn.Call(m_Module.LookupCallee("agni_error_trace_record"),
              {m_Fn.Integer(m_Types.I32(), std::to_string(kind)), k_FnGlobal, k_FileGlobal,
               m_Fn.Integer(m_Types.I32(), std::to_string(k_Line)),
               m_Fn.Integer(m_Types.I32(), std::to_string(k_Column))});
}
} // namespace Agni::Lowering
