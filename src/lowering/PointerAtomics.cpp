#include "ir/Reflection.hpp"
#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Type.hpp"
#include "model/TypeIdentity.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "Target.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::Lowering
{
namespace
{
auto ParseAtomicOrder(std::string_view name) -> AtomicOrder
{
    if (name == "relaxed")
    {
        return AtomicOrder::Monotonic;
    }
    if (name == "acquire")
    {
        return AtomicOrder::Acquire;
    }
    if (name == "release")
    {
        return AtomicOrder::Release;
    }
    if (name == "acq_rel")
    {
        return AtomicOrder::AcqRel;
    }
    return AtomicOrder::SeqCst;
}
} // namespace
auto Backend::AtomicOperation(const Expr& e, const Addr* dest) -> Value
{
    const std::string_view k_Op = std::string_view(e.m_Text).substr(std::string_view("atomic.").size());
    const std::string_view k_Orders = e.m_LinkName;
    const auto k_Comma = k_Orders.find(',');
    const AtomicOrder k_Order = ParseAtomicOrder(k_Orders.substr(0, k_Comma));
    if (k_Op == "fence" || k_Op == "compiler_fence")
    {
        m_Fn.Fence(k_Order, k_Op == "compiler_fence");
        return {};
    }
    const auto k_Pointer = Expression(*e.m_Args[0]);
    const class IrType k_ValueType = Ir(e.m_CastType);
    // bool (i1 in SSA) is one byte in memory: the atomic works on the i8.
    const bool k_Flag = k_ValueType == m_Types.I1();
    const class IrType k_Cell = k_Flag ? m_Types.I8() : k_ValueType;
    const auto k_Align = static_cast<unsigned>(m_Types.AllocSize(k_Cell));
    const auto k_Widen = [&](const Value& v)
    {
        return k_Flag ? m_Fn.Cast(CastOp::Zext, v, k_Cell) : v;
    };
    const auto k_Narrow = [&](const Value& v)
    {
        return k_Flag ? m_Fn.Cast(CastOp::Trunc, v, k_ValueType) : v;
    };
    // H4.2c: a `T*?` operand (`null`, `some(p)`) is a memory value: built, then read as its word.
    const auto k_Operand = [&](const Expr& arg)
    {
        return k_Widen(Memory(arg.m_Type) ? m_Fn.Load(View(arg)) : Expression(arg));
    };
    if (k_Op == "load")
    {
        return k_Narrow(m_Fn.AtomicLoad(k_Cell, k_Pointer, k_Align, k_Order));
    }
    if (k_Op == "store")
    {
        m_Fn.AtomicStore(k_Operand(*e.m_Args[1]), k_Pointer, k_Align, k_Order);
        return {};
    }
    if (k_Op.starts_with("compare_exchange"))
    {
        if (!dest)
        {
            // `T fails T` is a memory value: only `into` lowers it (expression() refuses).
            FailInternal("internal error: compare_exchange lowered as an SSA value");
            return {};
        }
        const auto k_Expected = k_Operand(*e.m_Args[1]);
        const auto k_Desired = k_Operand(*e.m_Args[2]);
        const AtomicOrder k_Failure =
            k_Comma == std::string_view::npos ? k_Order : ParseAtomicOrder(k_Orders.substr(k_Comma + 1));
        const auto k_Pair = m_Fn.Cmpxchg(k_Pointer, k_Expected, k_Desired, k_Align, k_Order, k_Failure,
                                         k_Op == "compare_exchange_weak");
        const auto k_Old = k_Narrow(m_Fn.Extract(k_Pair, 0));
        const auto k_Success = m_Fn.Extract(k_Pair, 1);
        // `T fails T`: tag 0 = ok (the swap happened), 1 = err; both payloads get the old value.
        const auto k_I32 = m_Types.I32();
        m_Fn.Store(m_Fn.Select(k_Success, m_Fn.Integer(k_I32, "0"), m_Fn.Integer(k_I32, "1")), m_Fn.Field(*dest, 0));
        m_Fn.Store(k_Old, m_Fn.Field(*dest, 1, 0));
        m_Fn.Store(k_Old, m_Fn.Field(*dest, 2, 0));
        return {};
    }
    const bool k_IsSigned = e.m_CastType->SignedInt();
    AtomicRmw rmw = AtomicRmw::Xchg;
    if (k_Op == "fetch_add_wrapping")
    {
        rmw = AtomicRmw::Add;
    }
    else if (k_Op == "fetch_sub_wrapping")
    {
        rmw = AtomicRmw::Sub;
    }
    else if (k_Op == "fetch_and")
    {
        rmw = AtomicRmw::And;
    }
    else if (k_Op == "fetch_or")
    {
        rmw = AtomicRmw::Or;
    }
    else if (k_Op == "fetch_xor")
    {
        rmw = AtomicRmw::Xor;
    }
    else if (k_Op == "fetch_nand")
    {
        rmw = AtomicRmw::Nand;
    }
    else if (k_Op == "fetch_min")
    {
        rmw = k_IsSigned ? AtomicRmw::Min : AtomicRmw::UMin;
    }
    else if (k_Op == "fetch_max")
    {
        rmw = k_IsSigned ? AtomicRmw::Max : AtomicRmw::UMax;
    }
    // bool: and / or / xor / swap keep the byte 0 / 1 (the checker refuses nand and arithmetic).
    return k_Narrow(m_Fn.AtomicRmw(rmw, k_Pointer, k_Operand(*e.m_Args[1]), k_Align, k_Order));
}
auto Backend::PointerMethod(const Expr& e, Value* present) -> Value
{
    const auto& op = e.m_Text;
    if (op.starts_with("atomic."))
    {
        return AtomicOperation(e, nullptr);
    }
    if (op.starts_with("int."))
    {
        return IntMethod(e);
    }
    if (op.starts_with("float."))
    {
        return FloatMethod(e);
    }
    if (op.starts_with("simd."))
    {
        return SimdMethod(e);
    }
    if (op.starts_with("fast."))
    {
        return FastMath(e);
    }
    if (op == "distinct_repr")
    {
        return Expression(*e.m_Args[0]); // H3.1c: D and T share one IR type
    }
    if (op.starts_with("arch.vendor."))
    {
        return VendorCall(e);
    }
    if (op == "arch.has_feature")
    {
        // H7.4 (spec 15 SIMD rule 8): a profile feature folds to true; a detected one reads the
        // lazily filled word (runtime/cpu.c): one atomic load, agni_cpu_detect on first use
        // (bit 63 marks it filled, so a filled word is never 0). No constructor runs.
        const auto& name = e.m_Args[0]->m_Text;
        if (m_Program.m_Build.TargetFeature(name))
        {
            return m_Fn.Boolean(true);
        }
        const int k_Bit = m_Program.m_Target ? RuntimeFeatureBit(*m_Program.m_Target, name) : -1;
        if (k_Bit < 0)
        {
            return m_Fn.Boolean(false);
        }
        const auto k_I64 = m_Types.I64();
        const auto k_Zero = m_Fn.Integer(k_I64, "0");
        const auto k_Mask = m_Fn.Integer(k_I64, std::to_string(std::uint64_t{1} << static_cast<unsigned>(k_Bit)));
        if (m_Options.m_UseCpuDetectCall)
        {
            const auto k_Word = m_Fn.Call(m_Module.LookupCallee("agni_cpu_detect"), {}).value_or(Value{});
            return m_Fn.Icmp(Pred::Ne, m_Fn.Binary(BinOp::And, k_Word, k_Mask), k_Zero);
        }
        auto& wordPlace = m_Constants["agni_cpu_features"]; // declared once per CGU
        if (!wordPlace)
        {
            wordPlace = m_Module.ExternalGlobal("@agni_cpu_features", k_I64, false);
        }
        const auto k_Loaded = m_Fn.AtomicLoad(k_I64, wordPlace.Value(m_Types), 8, AtomicOrder::Acquire);
        const auto k_From = m_Fn.Current();
        const auto k_Detect = Label();
        const auto k_Done = Label();
        m_Fn.Br(m_Fn.Icmp(Pred::Eq, k_Loaded, k_Zero), k_Detect, k_Done);
        Begin(k_Detect);
        const auto k_Filled = m_Fn.Call(m_Module.LookupCallee("agni_cpu_detect"), {}).value_or(Value{});
        const auto k_Detected = m_Fn.Current();
        Jump(k_Done);
        Begin(k_Done);
        const auto k_Word = m_Fn.Phi(k_I64, {{k_Loaded, k_From}, {k_Filled, k_Detected}});
        return m_Fn.Icmp(Pred::Ne, m_Fn.Binary(BinOp::And, k_Word, k_Mask), k_Zero);
    }
    if (op == "assert")
    {
        const auto k_Condition = Expression(*e.m_Args[0]);
        auto [ln, col] = m_Source->Position(e.m_Span.m_Start);
        const DebugRestore k_At(*this, e.m_Span.m_Start);
        if (e.m_Args.size() == 2)
        {
            // FR-334/483/520: lazy runtime message — evaluated only inside the cold failure block.
            const auto k_Fail = Label();
            const auto k_Pass = Label();
            const auto k_I8 = m_Types.I8();
            const auto k_I32 = m_Types.I32();
            const auto k_I64 = m_Types.I64();
            m_Fn.BrWeighted(m_Fn.Icmp(Pred::Eq, k_Condition, m_Fn.Boolean(false)), k_Fail, k_Pass, 1, 1000);
            Begin(k_Fail);
            const size_t k_SavedTemps = m_PendingTemporaries.size();
            const auto k_SvAddr = View(*e.m_Args[1]);
            const auto k_SliceAddr = m_Fn.Field(k_SvAddr, 0);
            const auto k_Data = m_Fn.Load(m_Fn.Field(k_SliceAddr, 0));
            const auto k_Len = m_Fn.Load(m_Fn.Field(k_SliceAddr, 1));
            constexpr size_t k_BufSize = 1024;
            const std::string k_Prefix = "P0009: assertion failed: ";
            const std::string k_Suffix = " (" + e.m_LinkName.Str() + ")";
            const size_t k_PrefixLen = k_Prefix.size();
            const size_t k_SuffixLen = k_Suffix.size();
            const size_t k_MaxMsg =
                k_BufSize > k_PrefixLen + k_SuffixLen + 1 ? k_BufSize - k_PrefixLen - k_SuffixLen - 1 : 0;
            const auto k_BufType = m_Types.Array(k_BufSize, k_I8);
            const auto k_Buf = SpareSlot(k_BufType);
            const auto k_Site = std::to_string(m_AssertMessages++);
            const auto k_PrefixGlob = m_Module.Global("@.assert.p." + k_Site, "private unnamed_addr constant",
                                                      m_Types.Array(k_PrefixLen + 1, k_I8), Init::Bytes(k_Prefix));
            const auto k_SuffixGlob = m_Module.Global("@.assert.s." + k_Site, "private unnamed_addr constant",
                                                      m_Types.Array(k_SuffixLen + 1, k_I8), Init::Bytes(k_Suffix));
            const auto k_BufPtr = k_Buf.Value(m_Types);
            const auto k_Zero = m_Fn.Integer(k_I64, "0");
            const auto k_PLenVal = m_Fn.Integer(k_I64, std::to_string(k_PrefixLen));
            const auto k_SLenVal = m_Fn.Integer(k_I64, std::to_string(k_SuffixLen));
            const auto k_MaxMsgVal = m_Fn.Integer(k_I64, std::to_string(k_MaxMsg));
            m_Fn.RawMemory("llvm.memcpy.p0.p0.i64", k_BufPtr, k_PrefixGlob.Value(m_Types), k_PLenVal);
            const auto k_CopyLen = m_Fn.Select(m_Fn.Icmp(Pred::Ult, k_Len, k_MaxMsgVal), k_Len, k_MaxMsgVal);
            const auto k_MsgDst = m_Fn.PointerOffset(k_BufPtr, k_I8, k_PLenVal, true);
            const auto k_HasMsg = Label();
            const auto k_AfterMsg = Label();
            m_Fn.Br(m_Fn.Icmp(Pred::Ne, k_CopyLen, k_Zero), k_HasMsg, k_AfterMsg);
            Begin(k_HasMsg);
            m_Fn.RawMemory("llvm.memcpy.p0.p0.i64", k_MsgDst, k_Data, k_CopyLen);
            Jump(k_AfterMsg);
            Begin(k_AfterMsg);
            const auto k_SufDst = m_Fn.PointerOffset(k_MsgDst, k_I8, k_CopyLen, true);
            m_Fn.RawMemory("llvm.memcpy.p0.p0.i64", k_SufDst, k_SuffixGlob.Value(m_Types), k_SLenVal);
            const auto k_NulPtr = m_Fn.PointerOffset(k_SufDst, k_I8, k_SLenVal, true);
            m_Fn.RawStore(m_Fn.Integer(k_I8, "0"), k_NulPtr, 1, false);
            m_Fn.Call(m_Module.LookupCallee("agni_panic"),
                      {Arg{k_BufPtr}, Arg{m_SourceGlobal.Value(m_Types)}, Arg{m_Fn.Integer(k_I32, std::to_string(ln))},
                       Arg{m_Fn.Integer(k_I32, std::to_string(col))}});
            m_Fn.Unreachable();
            m_PendingTemporaries.resize(k_SavedTemps);
            m_SpareScratch[k_BufType].push_back(k_Buf);
            Begin(k_Pass);
            return {};
        }
        // L3 (D638): one message global per site (the checker's text in link_name).
        const auto k_Message =
            m_Module.Global("@.assert." + std::to_string(m_AssertMessages++), "private unnamed_addr constant",
                            m_Types.Array(e.m_LinkName.Size() + 1, m_Types.I8()), Init::Bytes(e.m_LinkName));
        m_Fn.Guard(m_Fn.Icmp(Pred::Eq, k_Condition, m_Fn.Boolean(false)), k_Message, m_SourceGlobal, ln, col);
        return {};
    }
    if (auto bytes = ByteOperation(e))
    {
        return *bytes;
    }
    if (op == "drop_in_place")
    {
        // A raw pointer erases its pointee like a reference: the same referent Addr.
        const auto& pointee = *e.m_Args[0]->m_Type.m_Element;
        const auto k_Target = Referent(*e.m_Args[0], pointee);
        Aligned(k_Target.Value(m_Types), pointee, e.m_Span);
        DropAt(pointee, k_Target);
        return {};
    }
    if (op.starts_with("write") && Memory(e.m_Args[1]->m_Type))
    {
        // H2.2b slice 2 (D663, A16): an aggregate write. The value is built in scratch first,
        // so a value that reads `*p` sees the old bytes; the old value is never dropped.
        const auto& value = *e.m_Args[1];
        const auto k_Target = Referent(*e.m_Args[0], value.m_Type);
        const auto k_Staged = Scratch(value.m_Type);
        Into(value, k_Staged);
        if (op != "write_unaligned")
        {
            Aligned(k_Target.Value(m_Types), value.m_Type, e.m_Span);
        }
        if (op == "write")
        {
            Copy(k_Target, k_Staged);
        }
        else
        {
            m_Fn.RawStore(m_Fn.Load(k_Staged), k_Target.Value(m_Types), op == "write_unaligned" ? 1 : 0,
                          op == "write_volatile");
        }
        Consume(value);
        return {};
    }
    // L-7 slice 1: std::reflect's descriptor text / FieldKind code of this instance's type.
    if (op == "reflect_descriptor")
    {
        std::string why;
        const auto k_Text = ReflectDescriptor(m_Program, e.m_CastType, why);
        if (!k_Text)
        {
            FailDiagnostic("E0102", why, e.m_Span);
            return {};
        }
        return TextView(*k_Text);
    }
    if (op == "reflect_kind")
    {
        return m_Fn.Integer(Ir(e.m_Type), std::to_string(ReflectKind(m_Program, e.m_CastType)));
    }
    if (op == "type_name")
    {
        return TextView(ReflectTypeName(e.m_CastType));
    }
    if (op == "meta_fn_has_annotation")
    {
        bool foundAnn = false;
        for (const auto& u : m_Program.m_Units)
        {
            for (const auto& fnItem : u->m_Module.m_Functions)
            {
                if (fnItem.m_LinkName == e.m_LinkName)
                {
                    for (const auto& ua : fnItem.m_UserAnnotations)
                    {
                        if (ua.m_ResolvedStruct == e.m_CastType->m_Name.Str())
                        {
                            foundAnn = true;
                            break;
                        }
                    }
                    break;
                }
            }
            if (foundAnn)
            {
                break;
            }
        }
        return m_Fn.Boolean(foundAnn);
    }
    if (op == "type_id" || op == "layout_id")
    {
        const auto [k_Hi, k_Lo] =
            op == "layout_id" ? ReflectLayoutId(m_Program, e.m_CastType) : ReflectTypeId(e.m_CastType);
        const auto k_I64 = m_Types.I64();
        auto val = m_Fn.Poison(Ir(e.m_Type));
        val = m_Fn.Insert(val, m_Fn.Integer(k_I64, std::to_string(k_Hi)), 0);
        val = m_Fn.Insert(val, m_Fn.Integer(k_I64, std::to_string(k_Lo)), 1);
        return val;
    }
    if (op == "caller_location")
    {
        return m_Fn.Insert(m_Fn.Poison(Ir(e.m_Type)), CallerLocation(e).Value(m_Types), 0);
    }
    // H2.3a: a layout query the checker could not fold (`T` a generic parameter, substituted
    // per instance into cast_type).
    if (op == "size_of" || op == "align_of")
    {
        const auto k_Laid = Ir(e.m_CastType);
        return m_Fn.Integer(Ir(e.m_Type),
                            std::to_string(op == "size_of" ? m_Types.AllocSize(k_Laid) : m_Types.Alignment(k_Laid)));
    }
    // H2.2c (D573): a view's data pointer, and a view built from (pointer, length); the
    // anchor (D574) is evaluated for its effects only.
    if (op == "as_ptr" || op == "as_mut_ptr")
    {
        return ArrayStorage(*e.m_Args[0]).first.Value(m_Types);
    }
    if (op == "from_raw_parts" || op == "from_raw_parts_mut" || op == "from_raw_parts_split")
    {
        const size_t k_First = e.m_Args.size() == 3 ? 1 : 0;
        if (k_First)
        {
            Expression(*e.m_Args[0]);
        }
        const auto k_Data = Expression(*e.m_Args[k_First]);
        const auto k_Length = Expression(*e.m_Args[k_First + 1]);
        // H2.4a alignment; H2.4b (A24, D685): a null data pointer and a length past isize::MAX
        // bytes are UB too.
        const auto& element = *e.m_Args[k_First]->m_Type.m_Element;
        Nonzero(k_Data, e.m_Span);
        Aligned(k_Data, element, e.m_Span);
        ByteSpanChecked(k_Length, Ir(element), "P0008.slice", e.m_Span);
        const auto k_View = m_Fn.Insert(m_Fn.Poison(Ir(e.m_Type)), k_Data, 0);
        return m_Fn.Insert(k_View, k_Length, 1);
    }
    if (op == "alloc" || op == "free" || op == "realloc")
    {
        // R5.1b: runtime agni_rt_* (NULL = None). A non-constant align is checked here (P0010,
        // always on: alloc is safe); a constant one was checked by the checker (E0844).
        std::vector<Arg> args;
        args.reserve(e.m_Args.size());
        for (const auto& arg : e.m_Args)
        {
            args.emplace_back(Expression(*arg));
        }
        const size_t k_AlignAt = op == "alloc" ? 1 : 2;
        if (!e.m_Args[k_AlignAt]->m_Constant)
        {
            const auto k_I64 = m_Types.I64();
            const auto k_Align = args[k_AlignAt].m_Value;
            const auto k_Low =
                m_Fn.Binary(BinOp::And, k_Align, m_Fn.Binary(BinOp::Sub, k_Align, m_Fn.Integer(k_I64, "1")));
            const auto k_Zero = m_Fn.Integer(k_I64, "0");
            Guard(m_Fn.Binary(BinOp::Or, m_Fn.Icmp(Pred::Eq, k_Align, k_Zero), m_Fn.Icmp(Pred::Ne, k_Low, k_Zero)),
                  "P0010", e.m_Span);
        }
        // realloc(p, old, align, new) -> agni_rt_reallocate(p, old, align, new): same order.
        // Runtime symbols keep their long names (internal; D823).
        const char* runtime = op == "alloc"  ? "agni_rt_allocate"
                              : op == "free" ? "agni_rt_deallocate"
                                             : "agni_rt_reallocate";
        auto result = m_Fn.Call(m_Module.LookupCallee(runtime), args);
        if (op == "free")
        {
            return {};
        }
        if (!result)
        {
            return {};
        }
        if (present)
        {
            *present = m_Fn.Icmp(Pred::Ne, m_Fn.Cast(CastOp::PtrToAddr, *result, m_Types.I64()),
                                 m_Fn.Integer(m_Types.I64(), "0"));
        }
        return *result;
    }
    if (op == "forget")
    {
        // The operand's owned temporary is never dropped; an aggregate is built in scratch
        // (H2.2b slice 2: `forget(move h)` of a struct is a memory value, never SSA).
        const auto& value = *e.m_Args[0];
        if (Memory(value.m_Type))
        {
            Into(value, Scratch(value.m_Type));
        }
        else
        {
            Expression(value);
        }
        Consume(value);
        return {};
    }
    if (op == "black_box")
    {
        const auto& arg = *e.m_Args[0];
        const auto k_Slot = StatementSlot(e.m_Type);
        const auto k_Value = Expression(arg);
        Consume(arg);
        m_Fn.Store(k_Value, k_Slot);
        m_Fn.BlackBoxBarrier(k_Slot.Value(m_Types));
        return m_Fn.Load(k_Slot);
    }
    if (op == "spin_loop")
    {
        m_Fn.SpinLoop();
        return {};
    }
    if (op == "meta_enum_tag")
    {
        const auto k_Target = Referent(*e.m_Args[0], e.m_CastType);
        const auto k_Usize = Ir(e.m_Type);
        const auto k_Tag = [&]
        {
            if (e.m_CastType->m_Form == Type::Form::Named && m_Program.m_Enumerations)
            {
                if (const auto k_En = m_Program.m_Enumerations->find(e.m_CastType->m_Name);
                    k_En != m_Program.m_Enumerations->end() && k_En->second->HasBackingInt())
                {
                    return m_Fn.Load(k_Target);
                }
            }
            return m_Fn.Load(m_Fn.Field(k_Target, 0));
        }();
        if (k_Tag.m_Type == k_Usize)
        {
            return k_Tag;
        }
        return k_Tag.m_Type->m_Bits < k_Usize->m_Bits ? m_Fn.Cast(CastOp::Zext, k_Tag, k_Usize)
                                                      : m_Fn.Cast(CastOp::Trunc, k_Tag, k_Usize);
    }
    if (op == "meta_variant_is")
    {
        const auto k_Target = Referent(*e.m_Args[0], e.m_CastType);
        if (e.m_CastType->m_Form == Type::Form::Named && m_Program.m_Enumerations)
        {
            if (const auto k_En = m_Program.m_Enumerations->find(e.m_CastType->m_Name);
                k_En != m_Program.m_Enumerations->end() && k_En->second->HasBackingInt())
            {
                const auto k_Tag = m_Fn.Load(k_Target);
                const auto& var = k_En->second->m_Variants.at(static_cast<size_t>(e.m_Symbol));
                return m_Fn.Icmp(Pred::Eq, k_Tag, m_Fn.Integer(k_Tag.m_Type, WideDecimal(var.m_DiscriminantValue)));
            }
        }
        const auto k_Tag = m_Fn.Load(m_Fn.Field(k_Target, 0));
        return m_Fn.Icmp(Pred::Eq, k_Tag, m_Fn.Integer(m_Types.I32(), std::to_string(e.m_Symbol)));
    }
    auto base = Expression(*e.m_Args[0]);
    if (op == "cast" || op == "cast_mut" || op == "cast_const")
    {
        return base;
    }
    const auto k_I64 = m_Types.I64();
    // `std::memory` (H2.2a slice 2): `inttoptr` only here; without_provenance is a byte GEP
    // from null (no provenance, no inttoptr).
    if (op == "with_exposed_provenance" || op == "without_provenance")
    {
        auto made = op == "with_exposed_provenance" ? m_Fn.Cast(CastOp::IntToPtr, base, m_Types.Ptr())
                                                    : m_Fn.PointerOffset(m_Fn.NullPointer(), m_Types.I8(), base, false);
        if (present)
        {
            // Into `T*?` (A14): address 0 = None, no check.
            *present = m_Fn.Icmp(Pred::Ne, base, m_Fn.Integer(k_I64, "0"));
        }
        else
        {
            Nonzero(made, e.m_Span); // H2.4a: a `T*` is never null (D588)
        }
        return made;
    }
    if (op == "copy" || op == "copy_nonoverlapping" || op == "set_bytes")
    {
        const bool k_Fill = op == "set_bytes";
        const auto k_Second = Expression(*e.m_Args[1]);
        const auto k_Count = Expression(*e.m_Args[2]);
        const auto k_Element = Ir(k_Fill ? *e.m_Args[0]->m_Type.m_Element : *e.m_Args[1]->m_Type.m_Element);
        const auto k_Bytes = m_Fn.Binary(BinOp::Mul, k_Count, m_Fn.SizeOf(k_Element));
        const auto& pointee = k_Fill ? *e.m_Args[0]->m_Type.m_Element : *e.m_Args[1]->m_Type.m_Element;
        Aligned(base, pointee, e.m_Span);
        if (!k_Fill)
        {
            Aligned(k_Second, pointee, e.m_Span);
        }
        // H2.6 (D688): before the overlap test
        ByteSpanChecked(k_Count, k_Element, "P0008.overflow", e.m_Span);
        if (op == "copy_nonoverlapping")
        {
            Disjoint(base, k_Second, k_Bytes, e.m_Span); // H2.4b (A13)
        }
        if (k_Fill)
        {
            m_Fn.RawMemory("llvm.memset.p0.i64", base, k_Second, k_Bytes);
        }
        else
        {
            // memory::copy(src, dst, count): the intrinsic takes (dest, source).
            m_Fn.RawMemory(op == "copy" ? "llvm.memmove.p0.p0.i64" : "llvm.memcpy.p0.p0.i64", k_Second, base, k_Bytes);
        }
        return {};
    }
    if (op.starts_with("read") || op.starts_with("write"))
    {
        const auto k_Pointee = Ir(*e.m_Args[0]->m_Type.m_Element);
        const unsigned k_Align = op.ends_with("_unaligned") ? 1 : 0;
        const bool k_IsVolatile = op.ends_with("_volatile");
        if (!k_Align)
        {
            Aligned(base, *e.m_Args[0]->m_Type.m_Element, e.m_Span); // H2.4a (A1)
        }
        if (op.starts_with("read"))
        {
            return m_Fn.RawLoad(k_Pointee, base, k_Align, k_IsVolatile); // memory reads: construct()
        }
        // H2.2b slice 2 (D663, A16): the old value is overwritten, never dropped (memory
        // values: lowered before `base`, above).
        const auto& value = *e.m_Args[1];
        m_Fn.RawStore(Expression(value), base, k_Align, k_IsVolatile);
        Consume(value); // the pointee owns a written resource now
        return {};
    }
    if (op == "drop_in_place")
    {
        return {}; // lowered before `base` (needs the pointer as a referent Addr)
    }
    const auto k_AddressOf = [&](const Value& pointer)
    {
        return m_Fn.Cast(CastOp::PtrToAddr, pointer, k_I64);
    };
    if (op == "addr")
    {
        return k_AddressOf(base);
    }
    if (op == "expose_provenance")
    {
        return m_Fn.Cast(CastOp::PtrToInt, base, k_I64);
    }
    if (op == "with_addr")
    {
        // A byte GEP from p (keeps p's provenance), never inbounds: the target may lie outside.
        const auto k_Target = Expression(*e.m_Args[1]);
        const auto k_Delta = m_Fn.Binary(BinOp::Sub, k_Target, k_AddressOf(base));
        auto result = m_Fn.PointerOffset(base, m_Types.I8(), k_Delta, false);
        if (present)
        {
            *present = m_Fn.Icmp(Pred::Ne, k_Target, m_Fn.Integer(k_I64, "0"));
        }
        return result;
    }
    const auto k_Element = Ir(*e.m_Args[0]->m_Type.m_Element);
    if (op == "diff")
    {
        const auto k_Origin = Expression(*e.m_Args[1]);
        if (m_Types.AllocSize(k_Element) == 0)
        {
            return m_Fn.Integer(k_I64, "0"); // D590: ZST pointee, no division by 0
        }
        const auto k_Bytes = m_Fn.Binary(BinOp::Sub, k_AddressOf(base), k_AddressOf(k_Origin));
        return m_Fn.Binary(BinOp::ExactSDiv, k_Bytes, m_Fn.SizeOf(k_Element));
    }
    auto count = Expression(*e.m_Args[1]);
    if (op == "add" || op == "sub" || op == "offset")
    {
        OffsetChecked(base, k_Element, count, op, e.m_Span); // H2.4b (A2); wrapping_* never
    }
    if (op == "sub" || op == "wrapping_sub")
    {
        count = m_Fn.Binary(BinOp::Sub, m_Fn.Integer(k_I64, "0"), count);
    }
    const bool k_Inbounds = !op.starts_with("wrapping_");
    auto result = m_Fn.PointerOffset(base, k_Element, count, k_Inbounds);
    if (present)
    {
        *present = m_Fn.Icmp(Pred::Ne, k_AddressOf(result), m_Fn.Integer(k_I64, "0"));
    }
    return result;
}
} // namespace Agni::Lowering
