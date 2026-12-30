#include "ir/Builder.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir/Sink.hpp"

namespace Agni::Lowering
{
namespace
{
auto Integer(IrType type) -> bool
{
    return type->m_Kind == IrTypeNode::Kind::Int;
}
} // namespace
auto FunctionBuilder::Load(const Addr& from) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!from.m_Pointee)
    {
        m_Types.FailNullType();
        return {};
    }
    if (from.m_Pointee->m_Kind == IrTypeNode::Kind::Void)
    {
        Mismatch("load", "a sized type", from.m_Pointee);
        return {};
    }
    if (from.m_BitWidth != 0)
    {
        return BitLoad(from);
    }
    if (from.m_Align != 0)
    {
        // H3.2a: an under-aligned packed place.
        return {from.m_Pointee,
                Emit().LoadAccess(from.m_Pointee, from.m_Ptr, static_cast<unsigned>(from.m_Align), false)};
    }
    return {from.m_Pointee, Emit().Load(from.m_Pointee, from.m_Ptr)};
}
void FunctionBuilder::Store(const Value& value, const Addr& dest)
{
    if (!Expect("store", dest.m_Pointee, value.m_Type))
    {
        return;
    }
    if (dest.m_BitWidth != 0)
    {
        BitStore(value, dest);
        return;
    }
    if (dest.m_Align != 0)
    {
        Emit().StoreAccess(value.m_Type, value.m_Ref, dest.m_Ptr, static_cast<unsigned>(dest.m_Align), false);
        return;
    }
    Emit().Store(value.m_Type, value.m_Ref, dest.m_Ptr);
}
namespace
{
// H3.2a: a place inside an under-aligned one (`base_align` != 0) keeps at most
// that alignment.
auto InnerAlign(const IrTypes& types, uint64_t baseAlign, uint64_t own, IrType target) -> uint64_t
{
    const uint64_t k_Natural = types.Alignment(target);
    uint64_t align = own != 0 ? own : k_Natural;
    if (baseAlign != 0)
    {
        align = std::min(align, baseAlign);
    }
    return align < k_Natural ? align : 0;
}
} // namespace
namespace
{
auto SmallIndexStr(size_t index, std::string& fallback) -> const std::string&
{
    static const std::array<std::string, 32> k_Digits = {
        "0",  "1",  "2",  "3",  "4",  "5",  "6",  "7",  "8",  "9",  "10", "11", "12", "13", "14", "15",
        "16", "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31",
    };
    if (index < k_Digits.size())
    {
        return k_Digits[index];
    }
    fallback = std::to_string(index);
    return fallback;
}
} // namespace

void FunctionBuilder::Memcpy(const Addr& dest, const Addr& from)
{
    if (!Expect("memcpy", dest.m_Pointee, from.m_Pointee))
    {
        return;
    }
    if (!m_Module.m_MemcpyCallee)
    {
        auto ptr = m_Types.Ptr();
        m_Module.m_MemcpyCallee = &m_Module.Intrinsic({"llvm.memcpy.p0.p0.i64",
                                                       m_Types.VoidType(),
                                                       {ptr, ptr, m_Types.I64(), m_Types.I1()},
                                                       {{}, {}, {}, {}},
                                                       {}});
    }
    Call(*m_Module.m_MemcpyCallee, {dest.Value(m_Types), from.Value(m_Types), SizeOf(dest.m_Pointee), Boolean(false)});
}
void FunctionBuilder::Memset0(const Addr& dest)
{
    if (HasError())
    {
        return;
    }
    if (!m_Module.m_MemsetCallee)
    {
        m_Module.m_MemsetCallee = &m_Module.Intrinsic({"llvm.memset.p0.i64",
                                                       m_Types.VoidType(),
                                                       {m_Types.Ptr(), m_Types.I8(), m_Types.I64(), m_Types.I1()},
                                                       {{}, {}, {}, {}},
                                                       {}});
    }
    static const std::string k_Zero = "0";
    Call(*m_Module.m_MemsetCallee,
         {dest.Value(m_Types), Integer(m_Types.I8(), k_Zero), SizeOf(dest.m_Pointee), Boolean(false)});
}
namespace
{
// What a field index out of range expected: "a struct with at least N fields".
auto FieldCount(size_t index) -> std::string
{
    return "a struct with at least " + std::to_string(index + 1) + " fields";
}
} // namespace
auto FunctionBuilder::Field(const Addr& base, size_t logical, std::optional<size_t> inner) -> Addr
{
    if (HasError())
    {
        return {};
    }
    if (!base.m_Pointee)
    {
        m_Types.FailNullType();
        return {};
    }
    if (const auto* members = IrTypes::UnionMembers(base.m_Pointee))
    {
        // H3.1b3: a `c union` member starts at the union's address (no GEP).
        if (logical >= members->size() || inner)
        {
            Mismatch("union member " + std::to_string(logical), "a c union member", base.m_Pointee);
            return {};
        }
        return {base.m_Ptr, (*members)[logical], base.m_Root,
                InnerAlign(m_Types, base.m_Align, 0, (*members)[logical])};
    }
    if (!base.m_Pointee->m_VariantPayloads.empty() && logical >= 1)
    {
        const size_t k_VariantIdx = logical - 1;
        if (k_VariantIdx >= base.m_Pointee->m_VariantPayloads.size())
        {
            Mismatch("field " + std::to_string(logical), FieldCount(logical), base.m_Pointee);
            return {};
        }
        const IrType k_VariantType = base.m_Pointee->m_VariantPayloads[k_VariantIdx];
        const auto* outerFields = m_Types.Fields(base.m_Pointee);
        if (!outerFields || outerFields->size() < 2)
        {
            if (inner)
            {
                const auto* variantFields = m_Types.Fields(k_VariantType);
                if (!variantFields || *inner >= variantFields->size())
                {
                    Mismatch("field " + std::to_string(*inner), FieldCount(*inner), k_VariantType);
                    return {};
                }
                return {base.m_Ptr, (*variantFields)[*inner], base.m_Root, 0};
            }
            return {base.m_Ptr, k_VariantType, base.m_Root, 0};
        }
        static const std::string k_Zero = "0";
        static const std::string k_One = "1";
        m_GepIndicesBuf.clear();
        m_GepIndicesBuf.emplace_back(m_Types.I32(), m_Sink.Integer(m_Types.I32(), k_Zero));
        m_GepIndicesBuf.emplace_back(m_Types.I32(), m_Sink.Integer(m_Types.I32(), k_One));
        const Ref k_PayloadPtr = Gep(base.m_Pointee, base.m_Ptr, m_GepIndicesBuf, true);
        if (!inner)
        {
            return {k_PayloadPtr, k_VariantType, base.m_Root, InnerAlign(m_Types, base.m_Align, 0, k_VariantType)};
        }
        const auto* variantFields = m_Types.Fields(k_VariantType);
        if (!variantFields || *inner >= variantFields->size())
        {
            Mismatch("field " + std::to_string(*inner), FieldCount(*inner), k_VariantType);
            return {};
        }
        const IrType k_FieldType = (*variantFields)[*inner];
        if (*inner == 0)
        {
            return {k_PayloadPtr, k_FieldType, base.m_Root, InnerAlign(m_Types, base.m_Align, 0, k_FieldType)};
        }
        std::string fallbackInner;
        m_GepIndicesBuf.clear();
        m_GepIndicesBuf.emplace_back(m_Types.I32(), m_Sink.Integer(m_Types.I32(), k_Zero));
        m_GepIndicesBuf.emplace_back(m_Types.I32(),
                                     m_Sink.Integer(m_Types.I32(), SmallIndexStr(*inner, fallbackInner)));
        return {Gep(k_VariantType, k_PayloadPtr, m_GepIndicesBuf, true), k_FieldType, base.m_Root,
                InnerAlign(m_Types, base.m_Align, 0, k_FieldType)};
    }
    if (!base.m_Pointee->m_BitMembers.empty())
    {
        // H3.3a: a bitfield record's field sits at its engine byte (`gep i8`).
        if (logical >= base.m_Pointee->m_BitMembers.size() || inner)
        {
            Mismatch("bitfield record field " + std::to_string(logical), "a field of the record", base.m_Pointee);
            return {};
        }
        const auto& member = base.m_Pointee->m_BitMembers[logical];
        Addr place{Gep(m_Types.I8(), base.m_Ptr,
                       {{m_Types.I64(), m_Sink.Integer(m_Types.I64(), std::to_string(member.m_ByteOffset))}}, true),
                   member.m_Shape, base.m_Root,
                   member.m_Width != 0 ? 0 : InnerAlign(m_Types, base.m_Align, 0, member.m_Shape)};
        place.m_BitOffset = member.m_BitOffset;
        place.m_BitWidth = member.m_Width;
        place.m_BitSigned = member.m_IsSigned;
        return place;
    }
    const auto* outer = m_Types.Fields(base.m_Pointee);
    if (!outer)
    {
        Mismatch("field", "a struct with a body", base.m_Pointee);
        return {};
    }
    const size_t k_Index = m_Types.Physical(base.m_Pointee, logical);
    if (k_Index >= outer->size())
    {
        Mismatch("field " + std::to_string(k_Index), FieldCount(k_Index), base.m_Pointee);
        return {};
    }
    auto target = (*outer)[k_Index];
    uint64_t own = 0;
    if (!base.m_Pointee->m_PackedMembers.empty())
    {
        // H3.2a: the body member may be a byte stand-in; the place has the field's
        // own shape.
        if (logical >= base.m_Pointee->m_PackedMembers.size())
        {
            Mismatch("field " + std::to_string(logical), FieldCount(logical), base.m_Pointee);
            return {};
        }
        const auto& member = base.m_Pointee->m_PackedMembers[logical];
        target = member.m_Shape;
        own = member.m_Align;
    }
    static const std::string k_Zero = "0";
    std::string fallback1;
    std::string fallback2;
    m_GepIndicesBuf.clear();
    m_GepIndicesBuf.emplace_back(m_Types.I32(), m_Sink.Integer(m_Types.I32(), k_Zero));
    m_GepIndicesBuf.emplace_back(m_Types.I32(), m_Sink.Integer(m_Types.I32(), SmallIndexStr(k_Index, fallback1)));
    if (inner)
    {
        const auto* fields = m_Types.Fields(target);
        if (!fields)
        {
            Mismatch("field", "a struct with a body", target);
            return {};
        }
        if (*inner >= fields->size())
        {
            Mismatch("field " + std::to_string(*inner), FieldCount(*inner), target);
            return {};
        }
        if (!target->m_PackedMembers.empty() || !base.m_Pointee->m_PackedMembers.empty())
        {
            Mismatch("field", "a two-level field path outside packed records", target);
            return {};
        }
        target = (*fields)[*inner];
        m_GepIndicesBuf.emplace_back(m_Types.I32(), m_Sink.Integer(m_Types.I32(), SmallIndexStr(*inner, fallback2)));
    }
    return {Gep(base.m_Pointee, base.m_Ptr, m_GepIndicesBuf, true), target, base.m_Root,
            InnerAlign(m_Types, base.m_Align, own, target)};
}
auto FunctionBuilder::At(const Addr& base, const std::vector<size_t>& path) -> Addr
{
    if (HasError())
    {
        return {};
    }
    if (!base.m_Pointee)
    {
        m_Types.FailNullType();
        return {};
    }
    auto target = base.m_Pointee;
    static const std::string k_Zero = "0";
    std::string fallback;
    m_GepIndicesBuf.clear();
    m_GepIndicesBuf.emplace_back(m_Types.I32(), m_Sink.Integer(m_Types.I32(), k_Zero));
    for (const auto k_Index : path)
    {
        const auto* fields = m_Types.Fields(target);
        if (!fields || k_Index >= fields->size())
        {
            Mismatch("field " + std::to_string(k_Index), FieldCount(k_Index), target);
            return {};
        }
        if (!target->m_PackedMembers.empty())
        {
            Mismatch("field path", "no packed record on a physical path", target);
            return {};
        }
        target = (*fields)[k_Index];
        m_GepIndicesBuf.emplace_back(m_Types.I32(), m_Sink.Integer(m_Types.I32(), SmallIndexStr(k_Index, fallback)));
    }
    return {Gep(base.m_Pointee, base.m_Ptr, m_GepIndicesBuf, true), target, base.m_Root,
            InnerAlign(m_Types, base.m_Align, 0, target)};
}
void FunctionBuilder::StoreLeaves(const Value& flat, const Addr& dest)
{
    if (HasError())
    {
        return;
    }
    if (!dest.m_Pointee)
    {
        m_Types.FailNullType();
        return;
    }
    if (!Expect("store_leaves", m_Types.Flat(dest.m_Pointee), flat.m_Type))
    {
        return;
    }
    const auto& leaves = m_Types.Leaves(dest.m_Pointee);
    if (HasError())
    {
        return;
    }
    for (size_t i = 0; i < leaves.size(); ++i)
    {
        const auto k_Value = Extract(flat, i);
        Store(k_Value, At(dest, leaves[i].m_Path));
        if (HasError())
        {
            return;
        }
    }
}
auto FunctionBuilder::LoadLeaves(const Addr& from) -> std::vector<Value>
{
    if (HasError())
    {
        return {};
    }
    if (!from.m_Pointee)
    {
        m_Types.FailNullType();
        return {};
    }
    const auto& all = m_Types.Leaves(from.m_Pointee);
    if (HasError())
    {
        return {};
    }
    std::vector<Value> out;
    out.reserve(all.size());
    for (const auto& leaf : all)
    {
        out.push_back(Load(At(from, leaf.m_Path)));
        if (HasError())
        {
            return {};
        }
    }
    return out;
}
auto FunctionBuilder::Gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices, bool inbounds)
    -> Ref
{
    auto built = m_Sink.Gep(source, base, indices, inbounds);
    if (!m_Sink.Folded(built))
    {
        ++m_Module.m_Counted.m_Instructions;
    }
    return built;
}
auto FunctionBuilder::Element(const Addr& array, const Value& index, bool inbounds) -> Addr
{
    if (HasError())
    {
        return {};
    }
    if (!array.m_Pointee)
    {
        m_Types.FailNullType();
        return {};
    }
    if (array.m_Pointee->m_Kind == IrTypeNode::Kind::Vector)
    {
        // H7.3: lane i of an in-memory `<N x T>` sits at byte i * size(T)
        // (history.md#simd Lane semantics), so a lane place is a `T` offset from
        // the vector's start.
        if (!Expect("lane index", m_Types.I64(), index.m_Type))
        {
            return {};
        }
        const std::vector<std::pair<IrType, Ref>> k_Indices{{m_Types.I64(), index.m_Ref}};
        const auto k_Lane = array.m_Pointee->m_Element;
        return {Gep(k_Lane, array.m_Ptr, k_Indices, inbounds), k_Lane, array.m_Root,
                InnerAlign(m_Types, array.m_Align, 0, k_Lane)};
    }
    if (array.m_Pointee->m_Kind != IrTypeNode::Kind::Array)
    {
        Mismatch("element", "an array", array.m_Pointee);
        return {};
    }
    if (!Expect("element index", m_Types.I64(), index.m_Type))
    {
        return {};
    }
    const std::vector<std::pair<IrType, Ref>> k_Indices{{m_Types.I64(), m_Sink.Integer(m_Types.I64(), "0")},
                                                        {m_Types.I64(), index.m_Ref}};
    return {Gep(array.m_Pointee, array.m_Ptr, k_Indices, inbounds), array.m_Pointee->m_Element, array.m_Root,
            InnerAlign(m_Types, array.m_Align, 0, array.m_Pointee->m_Element)};
}
auto FunctionBuilder::Offset(const Addr& base, const Value& index) -> Addr
{
    if (!Expect("offset index", m_Types.I64(), index.m_Type))
    {
        return {};
    }
    if (!base.m_Pointee)
    {
        m_Types.FailNullType();
        return {};
    }
    const std::vector<std::pair<IrType, Ref>> k_Indices{{m_Types.I64(), index.m_Ref}};
    return {Gep(base.m_Pointee, base.m_Ptr, k_Indices, true), base.m_Pointee, base.m_Root};
}

auto FunctionBuilder::PointerOffset(const Value& base, IrType element, const Value& index, bool inbounds) -> Value
{
    if (!Expect("pointer offset base", m_Types.Ptr(), base.m_Type) ||
        !Expect("pointer offset index", m_Types.I64(), index.m_Type))
    {
        return {};
    }
    if (!element)
    {
        m_Types.FailNullType();
        return {};
    }
    const std::vector<std::pair<IrType, Ref>> k_Indices{{m_Types.I64(), index.m_Ref}};
    return {m_Types.Ptr(), Gep(element, base.m_Ref, k_Indices, inbounds)};
}
auto FunctionBuilder::RawLoad(IrType type, const Value& pointer, unsigned align, bool isVolatile) -> Value
{
    if (!Expect("raw load pointer", m_Types.Ptr(), pointer.m_Type))
    {
        return {};
    }
    if (!type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (type->m_Kind == IrTypeNode::Kind::Void)
    {
        Mismatch("raw load", "a sized type", type);
        return {};
    }
    return {type, Emit().LoadAccess(type, pointer.m_Ref, align, isVolatile)};
}
void FunctionBuilder::RawStore(const Value& value, const Value& pointer, unsigned align, bool isVolatile)
{
    if (!Expect("raw store pointer", m_Types.Ptr(), pointer.m_Type))
    {
        return;
    }
    if (!value.m_Type)
    {
        m_Types.FailNullType();
        return;
    }
    Emit().StoreAccess(value.m_Type, value.m_Ref, pointer.m_Ref, align, isVolatile);
}
namespace
{
auto AtomicOperand(IrType type) -> bool
{
    return Lowering::Integer(type) || type->m_Kind == IrTypeNode::Kind::Ptr;
}
} // namespace
auto FunctionBuilder::AtomicLoad(IrType type, const Value& pointer, unsigned align, AtomicOrder order) -> Value
{
    if (!Expect("atomic load pointer", m_Types.Ptr(), pointer.m_Type))
    {
        return {};
    }
    if (!type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (!AtomicOperand(type))
    {
        Mismatch("atomic load", "an integer or ptr", type);
        return {};
    }
    return {type, Emit().AtomicLoad(type, pointer.m_Ref, align, order)};
}
void FunctionBuilder::AtomicStore(const Value& value, const Value& pointer, unsigned align, AtomicOrder order)
{
    if (!Expect("atomic store pointer", m_Types.Ptr(), pointer.m_Type))
    {
        return;
    }
    if (!value.m_Type)
    {
        m_Types.FailNullType();
        return;
    }
    if (!AtomicOperand(value.m_Type))
    {
        Mismatch("atomic store", "an integer or ptr", value.m_Type);
        return;
    }
    Emit().AtomicStore(value.m_Type, value.m_Ref, pointer.m_Ref, align, order);
}
auto FunctionBuilder::AtomicRmw(enum AtomicRmw op, const Value& pointer, const Value& value, unsigned align,
                                AtomicOrder order) -> Value
{
    if (!Expect("atomicrmw pointer", m_Types.Ptr(), pointer.m_Type))
    {
        return {};
    }
    if (!value.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (!Lowering::Integer(value.m_Type) && (op != AtomicRmw::Xchg || value.m_Type->m_Kind != IrTypeNode::Kind::Ptr))
    {
        Mismatch("atomicrmw", "an integer (or ptr for xchg)", value.m_Type);
        return {};
    }
    return {value.m_Type, Emit().AtomicRmw(op, value.m_Type, pointer.m_Ref, value.m_Ref, align, order)};
}
auto FunctionBuilder::Cmpxchg(const Value& pointer, const Value& expected, const Value& desired, unsigned align,
                              AtomicOrder success, AtomicOrder failure, bool weak) -> Value
{
    if (!Expect("cmpxchg pointer", m_Types.Ptr(), pointer.m_Type))
    {
        return {};
    }
    if (!expected.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (!AtomicOperand(expected.m_Type))
    {
        Mismatch("cmpxchg", "an integer or ptr", expected.m_Type);
        return {};
    }
    if (!Expect("cmpxchg desired", expected.m_Type, desired.m_Type))
    {
        return {};
    }
    const auto k_Pair = m_Types.Literal({expected.m_Type, m_Types.I1()}, true);
    return {k_Pair, Emit().Cmpxchg(expected.m_Type, pointer.m_Ref, expected.m_Ref, desired.m_Ref, align, success,
                                   failure, weak)};
}
void FunctionBuilder::Fence(AtomicOrder order, bool singleThread)
{
    if (HasError())
    {
        return;
    }
    Emit().Fence(order, singleThread);
}
void FunctionBuilder::BlackBoxBarrier(const Value& pointer)
{
    if (HasError())
    {
        return;
    }
    Emit().BlackBoxBarrier(pointer.m_Ref);
}
void FunctionBuilder::SpinLoop()
{
    if (HasError())
    {
        return;
    }
    Emit().SpinLoop();
}
void FunctionBuilder::RawMemory(const char* intrinsic, const Value& dest, const Value& source, const Value& bytes)
{
    if (!Expect("raw memory dest", m_Types.Ptr(), dest.m_Type) ||
        !Expect("raw memory size", m_Types.I64(), bytes.m_Type))
    {
        return;
    }
    if (!source.m_Type)
    {
        m_Types.FailNullType();
        return;
    }
    const auto& callee = m_Module.Intrinsic({intrinsic,
                                             m_Types.VoidType(),
                                             {m_Types.Ptr(), source.m_Type, m_Types.I64(), m_Types.I1()},
                                             {{}, {}, {}, {}},
                                             {}});
    Call(callee, {dest, source, bytes, Boolean(false)});
}
} // namespace Agni::Lowering
