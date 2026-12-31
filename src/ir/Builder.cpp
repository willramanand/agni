#include "ir/Builder.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir/Sink.hpp"
#include "model/Function.hpp"
#include "model/WideConstant.hpp"

namespace Agni::Lowering
{
namespace
{
auto Integer(IrType type) -> bool
{
    return type->m_Kind == IrTypeNode::Kind::Int;
}
auto Floating(IrType type) -> bool
{
    return type->m_Kind == IrTypeNode::Kind::Float || type->m_Kind == IrTypeNode::Kind::Double ||
           type->m_Kind == IrTypeNode::Kind::Half || type->m_Kind == IrTypeNode::Kind::BFloat;
}
// Half and BFloat share rank 0: no fpext / fptrunc between them (lowering goes
// through float).
auto FloatRank(IrType type) -> unsigned
{
    return type->m_Kind == IrTypeNode::Kind::Double ? 2 : type->m_Kind == IrTypeNode::Kind::Float ? 1 : 0;
}
// H7.3: the lane of a `<N x T>` vector, else the type itself; lane-wise ops
// check the lane.
auto LaneOf(IrType type) -> IrType
{
    return type->m_Kind == IrTypeNode::Kind::Vector ? type->m_Element : type;
}
auto IntegerLanes(IrType type) -> bool
{
    return Lowering::Integer(LaneOf(type));
}
auto FloatingLanes(IrType type) -> bool
{
    return Floating(LaneOf(type));
}
// Same vector shape (lane count) on both sides of a lane-wise cast, or both
// scalars.
auto SameShape(IrType a, IrType b) -> bool
{
    return (a->m_Kind == IrTypeNode::Kind::Vector) == (b->m_Kind == IrTypeNode::Kind::Vector) &&
           (a->m_Kind != IrTypeNode::Kind::Vector || a->m_Length == b->m_Length);
}
} // namespace

auto Addr::Assume(IrTypes& types, const struct Value& pointer, IrType pointee) -> Addr
{
    if (types.HasError())
    {
        return {};
    }
    if (!pointer.m_Type)
    {
        types.FailNullType();
        return {};
    }
    if (pointer.m_Type->m_Kind != IrTypeNode::Kind::Ptr)
    {
        types.Fail("internal error: IR type mismatch: assume: expected ptr, got " + pointer.m_Type.Text());
        return {};
    }
    return {pointer.m_Ref, pointee, pointer.m_Ref};
}

auto TypeMismatchMessage(const std::string& op, const std::string& expected, const std::string& got,
                         const std::string& function) -> std::string
{
    return "internal error: IR type mismatch: " + op + ": expected " + expected + ", got " + got + " in @" + function;
}

void TypeMismatch(const IrTypes& types, const std::string& op, const std::string& expected, const std::string& got,
                  const std::string& function)
{
    types.Fail(TypeMismatchMessage(op, expected, got, function));
}

void FunctionBuilder::Mismatch(const std::string& op, IrType expected, IrType got) const
{
    TypeMismatch(m_Types, op, expected ? expected.Text() : "nothing", got ? got.Text() : "nothing", m_Name);
}
void FunctionBuilder::Mismatch(const std::string& op, const std::string& expected, IrType got) const
{
    TypeMismatch(m_Types, op, expected, got ? got.Text() : "nothing", m_Name);
}
auto FunctionBuilder::Expect(const char* op, IrType expected, IrType got) const -> bool
{
    if (HasError())
    {
        return false;
    }
    if (!expected || !got)
    {
        m_Types.FailNullType();
        return false;
    }
    if (expected != got)
    {
        const bool k_TaggedResultEquiv =
            expected->m_Kind == IrTypeNode::Kind::Struct && got->m_Kind == IrTypeNode::Kind::Struct &&
            !expected->m_Named && !got->m_Named &&
            (!expected->m_VariantPayloads.empty() || !got->m_VariantPayloads.empty()) && expected.Text() == got.Text();
        if (!k_TaggedResultEquiv)
        {
            Mismatch(op, expected, got);
            return false;
        }
    }
    return true;
}

void FunctionBuilder::Define(const std::string& linkage, const Callee& callee, const std::vector<Parameter>& parameters,
                             const Attributes& attributes)
{
    if (HasError())
    {
        return;
    }
    if (parameters.size() != callee.m_Params.size())
    {
        TypeMismatch(m_Types, "define @" + callee.m_Name, std::to_string(callee.m_Params.size()) + " parameters",
                     std::to_string(parameters.size()), callee.m_Name);
        return;
    }
    const auto& registered = m_Module.LookupCallee(callee.m_Name);
    if (HasError())
    {
        return;
    }
    if (!(registered == callee))
    {
        TypeMismatch(m_Types, "define @" + callee.m_Name, "its registered signature", "a different one", callee.m_Name);
        return;
    }
    m_ParameterTypes.clear();
    // Labels and counters number per function: a function's text never depends on
    // what the CGU lowered before it (fast-builds-p1c 12a).
    m_LabelId = 0;
    m_CounterId = 0;
    for (size_t i = 0; i < parameters.size(); ++i)
    {
        m_ParameterTypes[parameters[i].m_Name] = callee.m_Params[i];
    }
    ++m_Module.m_Counted.m_Functions;
    if (m_Module.m_EveryFunction.Empty())
    {
        m_Sink.Define(linkage, callee, parameters, attributes);
    }
    else
    {
        auto all = attributes;
        all.m_Kinds.insert(all.m_Kinds.end(), m_Module.m_EveryFunction.m_Kinds.begin(),
                           m_Module.m_EveryFunction.m_Kinds.end());
        // H7.4: a fn's own `target-features` (a superset of the module's) wins.
        for (const auto& entry : m_Module.m_EveryFunction.m_Strings)
        {
            if (std::ranges::none_of(attributes.m_Strings,
                                     [&](const auto& own)
                                     {
                                         return own.first == entry.first;
                                     }))
            {
                all.m_Strings.push_back(entry);
            }
        }
        m_Sink.Define(linkage, callee, parameters, all);
    }
    Open(callee.m_Name, callee.m_Result);
}
void FunctionBuilder::Open(const std::string& functionName, IrType resultType)
{
    if (HasError())
    {
        return;
    }
    m_Name = functionName;
    m_Result = resultType;
    m_Sink.Open(functionName, resultType);
    m_Block = "entry";
    m_Terminated = false;
}
void FunctionBuilder::Close()
{
    if (!HasError())
    {
        m_Sink.Close();
    }
    m_Slots.clear();
    m_ParameterTypes.clear();
    m_ChainSuccessors.clear();
}
auto FunctionBuilder::Label() -> std::string
{
    return "b" + std::to_string(m_LabelId++);
}
void FunctionBuilder::begin(const std::string& target)
{
    if (HasError())
    {
        return;
    }
    m_Sink.begin(target);
    m_Block = target;
    m_Terminated = false;
}
void FunctionBuilder::Jump(const std::string& target)
{
    if (HasError())
    {
        return;
    }
    if (!m_Terminated)
    {
        Emit().Br(target);
        m_Terminated = true;
    }
}

auto FunctionBuilder::StackSlot(const std::string& slot, IrType type) -> Addr
{
    if (HasError())
    {
        return {};
    }
    if (!type)
    {
        m_Types.FailNullType();
        return {};
    }
    auto found = m_Slots.find(slot);
    if (found == m_Slots.end())
    {
        found = m_Slots.emplace(slot, Emit().FrameAlloca(slot, type)).first;
    }
    return {found->second, type, found->second};
}
auto FunctionBuilder::Flag(const std::string& slot) -> Addr
{
    if (HasError())
    {
        return {};
    }
    auto found = m_Slots.find(slot);
    if (found == m_Slots.end())
    {
        const auto k_Ref = Emit().FrameAlloca(slot, m_Types.I1());
        Emit().FrameStore(m_Sink.Boolean(false), m_Types.I1(), k_Ref);
        found = m_Slots.emplace(slot, k_Ref).first;
    }
    return {found->second, m_Types.I1(), found->second};
}
void FunctionBuilder::FrameStore(const Value& value, const Addr& dest)
{
    if (!Expect("store", dest.m_Pointee, value.m_Type))
    {
        return;
    }
    Emit().FrameStore(value.m_Ref, value.m_Type, dest.m_Ptr);
}
auto FunctionBuilder::ParamAddr(const std::string& parameterName, IrType pointee) -> Addr
{
    if (HasError())
    {
        return {};
    }
    const auto k_Ref = m_Sink.ParamRef(parameterName);
    return {k_Ref, pointee, k_Ref};
}
auto FunctionBuilder::Argument(const std::string& argumentName) -> Value
{
    if (HasError())
    {
        return {};
    }
    const auto k_Found = m_ParameterTypes.find(argumentName);
    if (k_Found == m_ParameterTypes.end())
    {
        TypeMismatch(m_Types, "argument", "a parameter of @" + m_Name, argumentName, m_Name);
        return {};
    }
    return {k_Found->second, m_Sink.ParamRef(argumentName)};
}

namespace
{
// H3.3a: the bytes covering a bitfield place, as one integer (`span` bits,
// align 1).
auto BitSpan(const Addr& place) -> unsigned
{
    return (place.m_BitOffset + place.m_BitWidth + 7) / 8 * 8;
}
// `~(((1 << width) - 1) << offset)` in a `span`-bit integer, as signed decimal
// digits.
auto KeepMask(unsigned span, unsigned offset, unsigned width) -> std::string
{
    using Bits = Agni::UnsignedWide;
    const Bits k_Ones = ((Bits{1} << width) - 1) << offset;
    const Bits k_Full = (Bits{1} << span) - 1;
    Bits keep = k_Full & ~k_Ones;
    const bool k_Negative = ((keep >> (span - 1)) & Bits{1}) != 0;
    if (k_Negative)
    {
        keep = (k_Full - keep) + 1; // two's complement magnitude
    }
    std::string digits;
    do
    {
        digits += static_cast<char>('0' + static_cast<int>(keep % 10));
        keep /= 10;
    } while (keep != 0);
    if (k_Negative)
    {
        digits += '-';
    }
    return {digits.rbegin(), digits.rend()};
}
} // namespace
auto FunctionBuilder::BitLoad(const Addr& from) -> Value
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
    const unsigned k_Span = BitSpan(from);
    const auto k_Unit = m_Types.Integer(k_Span);
    Value word{k_Unit, Emit().LoadAccess(k_Unit, from.m_Ptr, 1, false)};
    if (from.m_BitOffset != 0)
    {
        word = Binary(BinOp::LShr, word, Integer(k_Unit, std::to_string(from.m_BitOffset)));
    }
    const auto k_Field = from.m_Pointee;
    if (from.m_BitWidth < k_Field->m_Bits)
    {
        if (k_Span > from.m_BitWidth)
        {
            word = Cast(CastOp::Trunc, word, m_Types.Integer(from.m_BitWidth));
        }
        return Cast(from.m_BitSigned ? CastOp::Sext : CastOp::Zext, word, k_Field);
    }
    return k_Span > k_Field->m_Bits ? Cast(CastOp::Trunc, word, k_Field) : word;
}
void FunctionBuilder::BitStore(const Value& value, const Addr& dest)
{
    if (HasError())
    {
        return;
    }
    if (!value.m_Type || !dest.m_Pointee)
    {
        m_Types.FailNullType();
        return;
    }
    const unsigned k_Span = BitSpan(dest);
    const auto k_Unit = m_Types.Integer(k_Span);
    Value bits = value;
    if (value.m_Type->m_Bits > dest.m_BitWidth)
    {
        bits = Cast(CastOp::Trunc, bits, m_Types.Integer(dest.m_BitWidth));
    }
    if (k_Span > dest.m_BitWidth)
    {
        bits = Cast(CastOp::Zext, bits, k_Unit);
        if (dest.m_BitOffset != 0)
        {
            bits = Binary(BinOp::Shl, bits, Integer(k_Unit, std::to_string(dest.m_BitOffset)));
        }
        // Read-modify-write: the neighbours' bits in the covering bytes stay.
        Value old{k_Unit, Emit().LoadAccess(k_Unit, dest.m_Ptr, 1, false)};
        old = Binary(BinOp::And, old, Integer(k_Unit, KeepMask(k_Span, dest.m_BitOffset, dest.m_BitWidth)));
        bits = Binary(BinOp::Or, old, bits);
    }
    if (HasError())
    {
        return;
    }
    Emit().StoreAccess(k_Unit, bits.m_Ref, dest.m_Ptr, 1, false);
}

auto FunctionBuilder::Integer(IrType type, const std::string& digits) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (!Lowering::Integer(type))
    {
        Mismatch("integer constant", "an integer type", type);
        return {};
    }
    return {type, m_Sink.Integer(type, digits)};
}
auto FunctionBuilder::FloatingConstant(IrType type, const std::string& bits) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (!Lowering::Floating(type))
    {
        Mismatch("floating constant", "float or double", type);
        return {};
    }
    return {type, m_Sink.Floating(type, bits)};
}
auto FunctionBuilder::Boolean(bool value) -> Value
{
    if (HasError())
    {
        return {};
    }
    return {m_Types.I1(), m_Sink.Boolean(value)};
}
auto FunctionBuilder::Poison(IrType type) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!type)
    {
        m_Types.FailNullType();
        return {};
    }
    return {type, m_Sink.Poison(type)};
}
auto FunctionBuilder::NullPointer() -> Value
{
    if (HasError())
    {
        return {};
    }
    return {m_Types.Ptr(), m_Sink.NullPointer()};
}
auto FunctionBuilder::SizeOf(IrType type) -> Value
{
    if (HasError())
    {
        return {};
    }
    const uint64_t k_Bytes = m_Types.AllocSize(type);
    if (HasError())
    {
        return {};
    }
    return {m_Types.I64(), m_Sink.Integer(m_Types.I64(), std::to_string(k_Bytes))};
}
auto FunctionBuilder::KnownBool(const Value& value) const -> std::optional<bool>
{
    if (HasError() || value.m_Type != m_Types.I1())
    {
        return std::nullopt;
    }
    return m_Sink.KnownBool(value.m_Ref);
}

auto FunctionBuilder::TruthType(IrType type) -> IrType
{
    if (HasError())
    {
        return {};
    }
    if (!type)
    {
        m_Types.FailNullType();
        return {};
    }
    return type->m_Kind == IrTypeNode::Kind::Vector ? m_Types.Vector(type->m_Length, m_Types.I1()) : m_Types.I1();
}
auto FunctionBuilder::Icmp(Pred pred, const Value& a, const Value& b) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!a.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (!IntegerLanes(a.m_Type) && a.m_Type->m_Kind != IrTypeNode::Kind::Ptr)
    {
        Mismatch("icmp", "an integer or ptr", a.m_Type);
        return {};
    }
    if (!Expect("icmp", a.m_Type, b.m_Type))
    {
        return {};
    }
    return {TruthType(a.m_Type), Emit().Icmp(pred, a.m_Type, a.m_Ref, b.m_Ref)};
}
auto FunctionBuilder::Fcmp(FPred pred, const Value& a, const Value& b) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!a.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (!FloatingLanes(a.m_Type))
    {
        Mismatch("fcmp", "a floating type", a.m_Type);
        return {};
    }
    if (!Expect("fcmp", a.m_Type, b.m_Type))
    {
        return {};
    }
    return {TruthType(a.m_Type), Emit().Fcmp(pred, a.m_Type, a.m_Ref, b.m_Ref)};
}
auto FunctionBuilder::Select(const Value& condition, const Value& a, const Value& b) -> Value
{
    // A vector select takes one i1 per lane (sinks spell `<N x i1>` from the
    // value type).
    if (!Expect("select", TruthType(a.m_Type), condition.m_Type) || !Expect("select", a.m_Type, b.m_Type))
    {
        return {};
    }
    return {a.m_Type, Emit().Select(a.m_Type, condition.m_Ref, a.m_Ref, b.m_Ref)};
}
auto FunctionBuilder::Binary(BinOp op, const Value& a, const Value& b) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!a.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    const bool k_Fp = op == BinOp::FAdd || op == BinOp::FSub || op == BinOp::FMul || op == BinOp::FDiv;
    if (k_Fp ? !FloatingLanes(a.m_Type) : !IntegerLanes(a.m_Type))
    {
        Mismatch(Text(op), k_Fp ? "a floating type" : "an integer type", a.m_Type);
        return {};
    }
    if (!Expect(Text(op), a.m_Type, b.m_Type))
    {
        return {};
    }
    return {a.m_Type, Emit().Binary(op, a.m_Type, a.m_Ref, b.m_Ref)};
}
auto FunctionBuilder::Fneg(const Value& a) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!a.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (!FloatingLanes(a.m_Type))
    {
        Mismatch("fneg", "a floating type", a.m_Type);
        return {};
    }
    return {a.m_Type, Emit().Fneg(a.m_Type, a.m_Ref)};
}
auto FunctionBuilder::Cast(CastOp op, const Value& value, IrType to) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!value.m_Type || !to)
    {
        m_Types.FailNullType();
        return {};
    }
    // H7.3: a lane-wise cast checks the lanes of two vectors of one length.
    const bool k_Shaped = SameShape(value.m_Type, to);
    const auto k_From = LaneOf(value.m_Type);
    const auto k_Whole = to;
    to = LaneOf(to);
    bool ok = false;
    switch (op)
    {
    case CastOp::Sext:
    case CastOp::Zext:
        ok = Lowering::Integer(k_From) && Lowering::Integer(to) && k_From->m_Bits < to->m_Bits;
        break;
    case CastOp::Trunc:
        ok = Lowering::Integer(k_From) && Lowering::Integer(to) && k_From->m_Bits > to->m_Bits;
        break;
    case CastOp::SIToFP:
    case CastOp::UIToFP:
        ok = Lowering::Integer(k_From) && Floating(to);
        break;
    case CastOp::FPToSI:
    case CastOp::FPToUI:
        ok = Floating(k_From) && Lowering::Integer(to);
        break;
    case CastOp::FPTrunc:
        ok = Floating(k_From) && Floating(to) && FloatRank(k_From) > FloatRank(to);
        break;
    case CastOp::FPExt:
        ok = Floating(k_From) && Floating(to) && FloatRank(k_From) < FloatRank(to);
        break;
    case CastOp::PtrToInt:
        ok = k_From->m_Kind == IrTypeNode::Kind::Ptr && Lowering::Integer(to);
        break;
    case CastOp::PtrToAddr:
        // The address type of addrspace 0 is i64 (the only data layout Agni
        // targets).
        ok = k_From->m_Kind == IrTypeNode::Kind::Ptr && to == m_Types.I64();
        break;
    case CastOp::IntToPtr:
        ok = Lowering::Integer(k_From) && to->m_Kind == IrTypeNode::Kind::Ptr;
        break;
    case CastOp::Bitcast:
    {
        const auto k_Bits = [](IrType t) -> uint64_t
        {
            const auto k_Lane = LaneOf(t);
            const uint64_t k_Width = Lowering::Integer(k_Lane)                    ? k_Lane->m_Bits
                                     : k_Lane->m_Kind == IrTypeNode::Kind::Double ? 64
                                     : k_Lane->m_Kind == IrTypeNode::Kind::Float  ? 32
                                     : Floating(k_Lane)                           ? 16
                                                                                  : 0;
            return k_Width * (t->m_Kind == IrTypeNode::Kind::Vector ? t->m_Length : 1);
        };
        ok = k_Bits(value.m_Type) != 0 && k_Bits(value.m_Type) == k_Bits(k_Whole);
        if (!ok)
        {
            Mismatch("bitcast to " + k_Whole.Text(), "an equal-sized type", value.m_Type);
            return {};
        }
        return {k_Whole, Emit().Cast(op, value.m_Type, value.m_Ref, k_Whole)};
    }
    }
    if (!ok || !k_Shaped)
    {
        Mismatch(std::string(Text(op)) + " to " + k_Whole.Text(), "a convertible type", value.m_Type);
        return {};
    }
    return {k_Whole, Emit().Cast(op, value.m_Type, value.m_Ref, k_Whole)};
}
auto FunctionBuilder::Extract(const Value& aggregate, size_t index) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!aggregate.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (aggregate.m_Type->m_Kind == IrTypeNode::Kind::Array && index < aggregate.m_Type->m_Length)
    {
        // R6a.6c: an AArch64 `[2 x i64]` C coercion.
        return {aggregate.m_Type->m_Element, Emit().Extract(aggregate.m_Type, aggregate.m_Ref, index)};
    }
    const auto* fields = m_Types.Fields(aggregate.m_Type);
    if (!fields || index >= fields->size())
    {
        Mismatch("extractvalue " + std::to_string(index), "a struct with that field", aggregate.m_Type);
        return {};
    }
    return {(*fields)[index], Emit().Extract(aggregate.m_Type, aggregate.m_Ref, index)};
}
auto FunctionBuilder::Insert(const Value& aggregate, const Value& value, size_t index) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!aggregate.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (aggregate.m_Type->m_Kind == IrTypeNode::Kind::Array && index < aggregate.m_Type->m_Length)
    {
        if (!Expect("insertvalue", aggregate.m_Type->m_Element, value.m_Type))
        {
            return {};
        }
        return {aggregate.m_Type, Emit().Insert(aggregate.m_Type, aggregate.m_Ref, value.m_Type, value.m_Ref, index)};
    }
    const auto* fields = m_Types.Fields(aggregate.m_Type);
    if (!fields || index >= fields->size())
    {
        Mismatch("insertvalue " + std::to_string(index), "a struct with that field", aggregate.m_Type);
        return {};
    }
    if (!Expect("insertvalue", (*fields)[index], value.m_Type))
    {
        return {};
    }
    return {aggregate.m_Type, Emit().Insert(aggregate.m_Type, aggregate.m_Ref, value.m_Type, value.m_Ref, index)};
}
auto FunctionBuilder::Overflow(enum Overflow op, const Value& a, const Value& b) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!a.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (!IntegerLanes(a.m_Type))
    {
        Mismatch("overflow", "an integer type", a.m_Type);
        return {};
    }
    if (!Expect("overflow", a.m_Type, b.m_Type))
    {
        return {};
    }
    const auto k_Pair = m_Types.Literal({a.m_Type, TruthType(a.m_Type)}, true);
    const auto& callee =
        m_Module.Intrinsic({std::string("llvm.") + Text(op) + ".with.overflow." + IntrinsicSuffix(a.m_Type),
                            k_Pair,
                            {a.m_Type, a.m_Type},
                            {{}, {}},
                            {}});
    const auto k_Res = Call(callee, {a, b});
    return k_Res ? *k_Res : Value{};
}
auto FunctionBuilder::ExtractElement(const Value& vector, const Value& index) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!vector.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (vector.m_Type->m_Kind != IrTypeNode::Kind::Vector)
    {
        Mismatch("extractelement", "a vector", vector.m_Type);
        return {};
    }
    if (!Expect("extractelement index", m_Types.I64(), index.m_Type))
    {
        return {};
    }
    return {vector.m_Type->m_Element, Emit().ExtractElement(vector.m_Type, vector.m_Ref, index.m_Ref)};
}
auto FunctionBuilder::InsertElement(const Value& vector, const Value& value, const Value& index) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!vector.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (vector.m_Type->m_Kind != IrTypeNode::Kind::Vector)
    {
        Mismatch("insertelement", "a vector", vector.m_Type);
        return {};
    }
    if (!Expect("insertelement", vector.m_Type->m_Element, value.m_Type) ||
        !Expect("insertelement index", m_Types.I64(), index.m_Type))
    {
        return {};
    }
    return {vector.m_Type, Emit().InsertElement(vector.m_Type, vector.m_Ref, value.m_Ref, index.m_Ref)};
}
auto FunctionBuilder::Shuffle(const Value& a, const Value& b, const std::vector<uint32_t>& mask) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!a.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    if (a.m_Type->m_Kind != IrTypeNode::Kind::Vector || mask.empty())
    {
        Mismatch("shufflevector", "a vector and a mask", a.m_Type);
        return {};
    }
    if (!Expect("shufflevector", a.m_Type, b.m_Type))
    {
        return {};
    }
    for (const auto k_Index : mask)
    {
        if (k_Index >= 2 * a.m_Type->m_Length)
        {
            Mismatch("shufflevector index " + std::to_string(k_Index), "a lane of the inputs", a.m_Type);
            return {};
        }
    }
    const auto k_Shuffled = m_Types.Vector(mask.size(), a.m_Type->m_Element);
    return {k_Shuffled, Emit().Shuffle(a.m_Type, a.m_Ref, b.m_Ref, k_Shuffled, mask)};
}
auto FunctionBuilder::Splat(const Value& lane, uint64_t lanes) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!lane.m_Type)
    {
        m_Types.FailNullType();
        return {};
    }
    const auto k_Vector = m_Types.Vector(lanes, lane.m_Type);
    const auto k_One = InsertElement(Poison(k_Vector), lane, Integer(m_Types.I64(), "0"));
    return Shuffle(k_One, Poison(k_Vector), std::vector<uint32_t>(lanes, 0));
}
auto FunctionBuilder::IntrinsicCall(const std::string& intrinsic, IrType returns, const std::vector<Value>& arguments)
    -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!returns)
    {
        m_Types.FailNullType();
        return {};
    }
    std::vector<IrType> parameters;
    std::vector<Arg> args;
    parameters.reserve(arguments.size());
    for (const auto& argument : arguments)
    {
        if (!argument.m_Type)
        {
            m_Types.FailNullType();
            return {};
        }
        parameters.push_back(argument.m_Type);
        args.emplace_back(argument);
    }
    const auto& callee =
        m_Module.Intrinsic({intrinsic, returns, parameters, std::vector<IrType>(arguments.size()), {}});
    const auto k_Res = Call(callee, args);
    return k_Res ? *k_Res : Value{};
}
auto FunctionBuilder::Phi(IrType type, const std::vector<std::pair<Value, std::string>>& incoming) -> Value
{
    if (HasError())
    {
        return {};
    }
    if (!type)
    {
        m_Types.FailNullType();
        return {};
    }
    std::vector<std::pair<Ref, std::string>> edges;
    edges.reserve(incoming.size());
    for (const auto& [k_Value, k_From] : incoming)
    {
        if (!Expect("phi", type, k_Value.m_Type))
        {
            return {};
        }
        const auto k_Chained = m_ChainSuccessors.find(k_From);
        if (k_Chained != m_ChainSuccessors.end() &&
            std::find(k_Chained->second.begin(), k_Chained->second.end(), m_Block) == k_Chained->second.end())
        {
            m_Types.Fail("internal error: IR type mismatch: phi in %" + m_Block + " names %" + k_From +
                         ", whose switch was lowered as a compare chain");
            return {};
        }
        edges.emplace_back(k_Value.m_Ref, k_From);
    }
    return {type, Emit().Phi(type, edges)};
}

void FunctionBuilder::Br(const Value& condition, const std::string& yes, const std::string& no)
{
    if (!Expect("br", m_Types.I1(), condition.m_Type))
    {
        return;
    }
    Emit().CondBr(condition.m_Ref, yes, no);
    m_Terminated = true;
}
void FunctionBuilder::BrWeighted(const Value& condition, const std::string& yes, const std::string& no,
                                 uint32_t yesWeight, uint32_t noWeight)
{
    if (!Expect("br", m_Types.I1(), condition.m_Type))
    {
        return;
    }
    Emit().CondBrWeighted(condition.m_Ref, yes, no, yesWeight, noWeight);
    m_Terminated = true;
}
void FunctionBuilder::Switch(const Value& value, const std::string& otherwise,
                             const std::vector<std::pair<Value, std::string>>& cases)
{
    if (HasError())
    {
        return;
    }
    if (!value.m_Type)
    {
        m_Types.FailNullType();
        return;
    }
    if (!Lowering::Integer(value.m_Type))
    {
        Mismatch("switch", "an integer type", value.m_Type);
        return;
    }
    // FastISel selects no `switch`: a few cases become an icmp + br chain, which
    // it does select (simplifycfg turns the chain back into a switch at O2). The
    // chain assumes no case target has a phi naming this block: only the first
    // case (and `otherwise` when there is one case) is still entered from it.
    // phi() enforces that.
    if (cases.size() <= k_SwitchChainLimit)
    {
        if (!cases.empty())
        {
            auto& successors = m_ChainSuccessors[m_Block];
            successors = {cases[0].second, cases.size() == 1 ? otherwise : std::string()};
        }
        for (size_t i = 0; i < cases.size(); ++i)
        {
            if (!Expect("switch case", value.m_Type, cases[i].first.m_Type))
            {
                return;
            }
            const bool k_Last = i + 1 == cases.size();
            const auto k_Next = k_Last ? otherwise : Label();
            const auto k_Cond = Icmp(Pred::Eq, value, cases[i].first);
            Br(k_Cond, cases[i].second, k_Next);
            if (HasError())
            {
                return;
            }
            if (!k_Last)
            {
                begin(k_Next);
            }
        }
        if (cases.empty())
        {
            Jump(otherwise);
        }
        return;
    }
    std::vector<std::pair<Ref, std::string>> targets;
    targets.reserve(cases.size());
    for (const auto& [k_Match, k_Target] : cases)
    {
        if (!Expect("switch case", value.m_Type, k_Match.m_Type))
        {
            return;
        }
        targets.emplace_back(k_Match.m_Ref, k_Target);
    }
    Emit().Switch(value.m_Type, value.m_Ref, otherwise, targets);
    m_Terminated = true;
}
void FunctionBuilder::Ret()
{
    if (!Expect("ret", m_Result, m_Types.VoidType()))
    {
        return;
    }
    Emit().RetVoid();
    m_Terminated = true;
}
void FunctionBuilder::Ret(const Value& value)
{
    if (!Expect("ret", m_Result, value.m_Type))
    {
        return;
    }
    Emit().Ret(value.m_Type, value.m_Ref);
    m_Terminated = true;
}
void FunctionBuilder::Unreachable()
{
    if (HasError())
    {
        return;
    }
    Emit().Unreachable();
    m_Terminated = true;
}
void FunctionBuilder::Guard(const Value& failure, const Addr& message, const Addr& source, size_t lineNumber,
                            size_t column)
{
    if (HasError())
    {
        return;
    }
    const auto k_Fail = Label();
    const auto k_Ok = Label();
    BrWeighted(failure, k_Fail, k_Ok, 1, 2000);
    if (HasError())
    {
        return;
    }
    begin(k_Fail);
    const auto& panic = m_Module.LookupCallee("agni_panic");
    if (HasError())
    {
        return;
    }
    Call(panic, {Arg(message, m_Types), Arg(source, m_Types), Integer(m_Types.I32(), std::to_string(lineNumber)),
                 Integer(m_Types.I32(), std::to_string(column))});
    Unreachable();
    begin(k_Ok);
}
void FunctionBuilder::CounterLoop(const Value& count, const std::function<void(const Value&)>& loopBody)
{
    if (!Expect("counter_loop", m_Types.I64(), count.m_Type))
    {
        return;
    }
    const auto k_Counter = StackSlot("%counter" + std::to_string(m_CounterId++), m_Types.I64());
    Store(Integer(m_Types.I64(), "0"), k_Counter);
    const auto k_Head = Label();
    const auto k_Step = Label();
    const auto k_End = Label();
    Jump(k_Head);
    begin(k_Head);
    const auto k_Index = Load(k_Counter);
    const auto k_More = Icmp(Pred::Ult, k_Index, count);
    Br(k_More, k_Step, k_End);
    begin(k_Step);
    loopBody(k_Index);
    const auto k_Next = Binary(BinOp::Add, k_Index, Integer(m_Types.I64(), "1"));
    Store(k_Next, k_Counter);
    Jump(k_Head);
    begin(k_End);
}

auto FunctionBuilder::Call(const Callee& callee, const std::vector<Arg>& arguments, const Addr* sret)
    -> std::optional<Value>
{
    return CallThrough(callee, nullptr, arguments, sret);
}
auto FunctionBuilder::CallIndirect(const Callee& signature, const Value& target, const std::vector<Arg>& arguments,
                                   const Addr* sret) -> std::optional<Value>
{
    if (HasError())
    {
        return std::nullopt;
    }
    if (!target.m_Type)
    {
        m_Types.FailNullType();
        return std::nullopt;
    }
    if (target.m_Type != m_Types.Ptr())
    {
        Mismatch("call_indirect target", m_Types.Ptr(), target.m_Type);
        return std::nullopt;
    }
    return CallThrough(signature, &target, arguments, sret);
}
auto FunctionBuilder::CallThrough(const Callee& callee, const Value* target, const std::vector<Arg>& arguments,
                                  const Addr* sret) -> std::optional<Value>
{
    if (HasError())
    {
        return std::nullopt;
    }
    if (arguments.size() != callee.m_Params.size())
    {
        TypeMismatch(m_Types, "call @" + callee.m_Name, std::to_string(callee.m_Params.size()) + " arguments",
                     std::to_string(arguments.size()), m_Name);
        return std::nullopt;
    }
    Ref sretPointer;
    if (callee.m_Sret)
    {
        if (!sret)
        {
            Mismatch("call @" + callee.m_Name + " sret", callee.m_Sret, IrType());
            return std::nullopt;
        }
        if (callee.m_Sret != sret->m_Pointee)
        {
            Mismatch("call @" + callee.m_Name + " sret", callee.m_Sret, sret->m_Pointee);
            return std::nullopt;
        }
        sretPointer = sret->m_Ptr;
    }
    else if (sret)
    {
        Mismatch("call @" + callee.m_Name + " sret", IrType(), sret->m_Pointee);
        return std::nullopt;
    }
    // The checks name the argument only when one fails: building that text per
    // argument was a measurable share of lowering.
    const auto k_ArgumentOp = [&](size_t i)
    {
        return "call @" + callee.m_Name + " argument " + std::to_string(i);
    };
    std::vector<Ref> operands;
    operands.reserve(arguments.size());
    for (size_t i = 0; i < arguments.size(); ++i)
    {
        const auto& arg = arguments[i];
        if (callee.m_Params[i] != arg.m_Value.m_Type)
        {
            Mismatch(k_ArgumentOp(i), callee.m_Params[i], arg.m_Value.m_Type);
            return std::nullopt;
        }
        if (i < callee.m_Pointees.size() && callee.m_Pointees[i] && callee.m_Pointees[i] != arg.m_Pointee)
        {
            Mismatch(k_ArgumentOp(i), callee.m_Pointees[i], arg.m_Pointee);
            return std::nullopt;
        }
        operands.push_back(arg.m_Value.m_Ref);
    }
    const auto k_Ref = target ? Emit().CallIndirect(callee, target->m_Ref, operands, sretPointer)
                              : Emit().Call(callee, operands, sretPointer);
    if (callee.m_Result == m_Types.VoidType())
    {
        return std::nullopt;
    }
    return Value{callee.m_Result, k_Ref};
}
} // namespace Agni::Lowering
