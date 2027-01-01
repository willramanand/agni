#include "ir/Builder.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
auto Text(Attribute attribute) -> const char*
{
    switch (attribute)
    {
    case Attribute::NoAlias:
        return "noalias";
    case Attribute::ReadOnly:
        return "readonly";
    case Attribute::CapturesNone:
        return "captures(none)";
    case Attribute::NonNull:
        return "nonnull";
    case Attribute::NoUndef:
        return "noundef";
    case Attribute::ZeroExt:
        return "zeroext";
    case Attribute::SignExt:
        return "signext";
    case Attribute::InlineHint:
        return "inlinehint";
    case Attribute::NoInline:
        return "noinline";
    case Attribute::AlwaysInline:
        return "alwaysinline";
    case Attribute::NoReturn:
        return "noreturn";
    case Attribute::Cold:
        return "cold";
    case Attribute::NoUnwind:
        return "nounwind";
    case Attribute::SanitizeAddress:
        return "sanitize_address";
    case Attribute::SanitizeThread:
        return "sanitize_thread";
    case Attribute::InReg:
        return "inreg";
    }
    return "";
}
auto AttributesText(const Attributes& attributes) -> std::string
{
    std::string out;
    for (const auto k_Kind : attributes.m_Kinds)
    {
        out.append(out.empty() ? "" : " ").append(Text(k_Kind));
    }
    for (const auto& [k_Key, k_Value] : attributes.m_Strings)
    {
        out.append(out.empty() ? "\"" : " \"").append(k_Key).append("\"=\"").append(k_Value).append("\"");
    }
    if (attributes.m_Byval)
    {
        out.append(out.empty() ? "" : " ")
            .append("byval(")
            .append(attributes.m_Byval.Text())
            .append(") align ")
            .append(std::to_string(attributes.m_ByvalAlign));
    }
    if (attributes.m_StackAlign != 0)
    {
        out.append(out.empty() ? "" : " ")
            .append("alignstack(")
            .append(std::to_string(attributes.m_StackAlign))
            .append(")");
    }
    if (attributes.m_Align != 0)
    {
        out.append(out.empty() ? "" : " ").append("align ").append(std::to_string(attributes.m_Align));
    }
    if (attributes.m_Dereferenceable != 0)
    {
        out.append(out.empty() ? "" : " ")
            .append("dereferenceable(")
            .append(std::to_string(attributes.m_Dereferenceable))
            .append(")");
    }
    return out;
}
auto Join(const std::vector<IrType>& types) -> std::string
{
    std::string out;
    for (size_t i = 0; i < types.size(); ++i)
    {
        out += (i ? ", " : "") + types[i].Text();
    }
    return out;
}
auto IntrinsicSuffix(IrType type) -> std::string
{
    switch (type->m_Kind)
    {
    case IrTypeNode::Kind::Int:
        return "i" + std::to_string(type->m_Bits);
    case IrTypeNode::Kind::Float:
        return "f32";
    case IrTypeNode::Kind::Double:
        return "f64";
    case IrTypeNode::Kind::Half:
        return "f16";
    case IrTypeNode::Kind::BFloat:
        return "bf16";
    case IrTypeNode::Kind::Vector:
        return "v" + std::to_string(type->m_Length) + IntrinsicSuffix(type->m_Element);
    case IrTypeNode::Kind::Void:
    case IrTypeNode::Kind::Ptr:
    case IrTypeNode::Kind::Struct:
    case IrTypeNode::Kind::Array:
        return type.Text();
    }
}
auto Text(AtomicOrder order) -> const char*
{
    switch (order)
    {
    case AtomicOrder::Monotonic:
        return "monotonic";
    case AtomicOrder::Acquire:
        return "acquire";
    case AtomicOrder::Release:
        return "release";
    case AtomicOrder::AcqRel:
        return "acq_rel";
    case AtomicOrder::SeqCst:
        return "seq_cst";
    }
    return "?";
}
auto Text(AtomicRmw op) -> const char*
{
    switch (op)
    {
    case AtomicRmw::Xchg:
        return "xchg";
    case AtomicRmw::Add:
        return "add";
    case AtomicRmw::Sub:
        return "sub";
    case AtomicRmw::And:
        return "and";
    case AtomicRmw::Nand:
        return "nand";
    case AtomicRmw::Or:
        return "or";
    case AtomicRmw::Xor:
        return "xor";
    case AtomicRmw::Max:
        return "max";
    case AtomicRmw::Min:
        return "min";
    case AtomicRmw::UMax:
        return "umax";
    case AtomicRmw::UMin:
        return "umin";
    }
    return "?";
}
auto Text(Pred pred) -> const char*
{
    switch (pred)
    {
    case Pred::Eq:
        return "eq";
    case Pred::Ne:
        return "ne";
    case Pred::Slt:
        return "slt";
    case Pred::Sle:
        return "sle";
    case Pred::Sgt:
        return "sgt";
    case Pred::Sge:
        return "sge";
    case Pred::Ult:
        return "ult";
    case Pred::Ule:
        return "ule";
    case Pred::Ugt:
        return "ugt";
    case Pred::Uge:
        return "uge";
    }
    return "";
}
auto Text(FPred pred) -> const char*
{
    switch (pred)
    {
    case FPred::Oeq:
        return "oeq";
    case FPred::Une:
        return "une";
    case FPred::Olt:
        return "olt";
    case FPred::Ole:
        return "ole";
    case FPred::Ogt:
        return "ogt";
    case FPred::Oge:
        return "oge";
    case FPred::Uno:
        return "uno";
    }
    return "";
}
auto Text(BinOp op) -> const char*
{
    switch (op)
    {
    case BinOp::Add:
        return "add";
    case BinOp::Sub:
        return "sub";
    case BinOp::Mul:
        return "mul";
    case BinOp::SDiv:
        return "sdiv";
    case BinOp::UDiv:
        return "udiv";
    case BinOp::SRem:
        return "srem";
    case BinOp::URem:
        return "urem";
    case BinOp::Shl:
        return "shl";
    case BinOp::AShr:
        return "ashr";
    case BinOp::LShr:
        return "lshr";
    case BinOp::And:
        return "and";
    case BinOp::Or:
        return "or";
    case BinOp::Xor:
        return "xor";
    case BinOp::FAdd:
        return "fadd";
    case BinOp::FSub:
        return "fsub";
    case BinOp::FMul:
        return "fmul";
    case BinOp::FDiv:
        return "fdiv";
    case BinOp::ExactSDiv:
        return "sdiv exact";
    }
    return "";
}
auto Text(CastOp op) -> const char*
{
    switch (op)
    {
    case CastOp::Sext:
        return "sext";
    case CastOp::Zext:
        return "zext";
    case CastOp::Trunc:
        return "trunc";
    case CastOp::SIToFP:
        return "sitofp";
    case CastOp::UIToFP:
        return "uitofp";
    case CastOp::FPToSI:
        return "fptosi";
    case CastOp::FPToUI:
        return "fptoui";
    case CastOp::FPTrunc:
        return "fptrunc";
    case CastOp::FPExt:
        return "fpext";
    case CastOp::PtrToInt:
        return "ptrtoint";
    case CastOp::PtrToAddr:
        return "ptrtoaddr";
    case CastOp::IntToPtr:
        return "inttoptr";
    case CastOp::Bitcast:
        return "bitcast";
    }
    return "";
}
auto Text(Overflow op) -> const char*
{
    switch (op)
    {
    case Overflow::SAdd:
        return "sadd";
    case Overflow::UAdd:
        return "uadd";
    case Overflow::SSub:
        return "ssub";
    case Overflow::USub:
        return "usub";
    case Overflow::SMul:
        return "smul";
    case Overflow::UMul:
        return "umul";
    }
    return "";
}

auto IrType::NullNode() noexcept -> const IrTypeNode*
{
    static const IrTypeNode k_NullNode{};
    return &k_NullNode;
}
auto IrType::Text() const -> const std::string&
{
    return m_Node ? m_Node->m_Spelling : NullNode()->m_Spelling;
}

IrTypes::IrTypes()
{
    m_Nodes.reserve(128);
    m_NamedCache.reserve(64);
    m_Void = Intern({IrTypeNode::Kind::Void, 0, 0, {}, {}, false, false, "void"});
    m_I1 = Integer(1);
    m_I8 = Integer(8);
    m_I32 = Integer(32);
    m_I64 = Integer(64);
    m_Ptr = Intern({IrTypeNode::Kind::Ptr, 0, 0, {}, {}, false, false, "ptr"});
    m_Float = Intern({IrTypeNode::Kind::Float, 0, 0, {}, {}, false, false, "float"});
    m_Double = Intern({IrTypeNode::Kind::Double, 0, 0, {}, {}, false, false, "double"});
    m_Half = Intern({IrTypeNode::Kind::Half, 0, 0, {}, {}, false, false, "half"});
    m_Bfloat = Intern({IrTypeNode::Kind::BFloat, 0, 0, {}, {}, false, false, "bfloat"});
    m_SliceType = Literal({m_Ptr, m_I64}, true);
    m_FatPtrType = Literal({m_Ptr, m_Ptr}, true);
    m_EmptyStruct = Literal({}, false);
}
auto IrTypes::Intern(IrTypeNode node) -> IrType
{
    auto& slot = m_Nodes[node.m_Spelling];
    if (!slot)
    {
        slot = std::make_unique<IrTypeNode>(std::move(node));
    }
    return IrType(slot.get());
}
auto IrTypes::Integer(unsigned bits) -> IrType
{
    // Every scalar type query lands here: the common widths skip the spelling +
    // hash lookup.
    const bool k_Cached = bits < m_SmallIntegers.size();
    if (k_Cached && m_SmallIntegers[bits])
    {
        return m_SmallIntegers[bits];
    }
    auto spelling = "i" + std::to_string(bits);
    const auto k_Found = m_Nodes.find(spelling);
    auto type = k_Found != m_Nodes.end()
                    ? IrType(k_Found->second.get())
                    : Intern({IrTypeNode::Kind::Int, bits, 0, {}, {}, false, false, std::move(spelling)});
    if (k_Cached)
    {
        m_SmallIntegers[bits] = type;
    }
    return type;
}
namespace
{
// H3.1b2: a field-alignment marker before the last member (a trailing one moves
// no field).
auto FieldMarkers(const std::vector<IrType>& fields) -> bool
{
    for (size_t i = 0; i + 1 < fields.size(); ++i)
    {
        if (IrTypes::IsAlignMarker(fields[i]))
        {
            return true;
        }
    }
    return false;
}
} // namespace
auto IrTypes::Literal(const std::vector<IrType>& fields, bool spaced) -> IrType
{
    auto spelling = fields.empty() ? std::string("{}") : spaced ? "{ " + Join(fields) + " }" : "{" + Join(fields) + "}";
    bool hasTagged = false;
    for (const auto k_F : fields)
    {
        if (k_F && k_F->m_HasTaggedChild)
        {
            hasTagged = true;
            break;
        }
    }
    if (!hasTagged)
    {
        const auto k_Found = m_Nodes.find(spelling);
        if (k_Found != m_Nodes.end())
        {
            return IrType(k_Found->second.get());
        }
        return Intern(
            {IrTypeNode::Kind::Struct, 0, 0, {}, fields, false, false, std::move(spelling), FieldMarkers(fields)});
    }
    std::string key = spelling;
    for (const auto k_F : fields)
    {
        key.push_back('\0');
        key += std::to_string(std::bit_cast<uintptr_t>(k_F.Raw()));
    }
    auto& slot = m_Nodes[key];
    if (!slot)
    {
        slot = std::make_unique<IrTypeNode>(IrTypeNode{
            IrTypeNode::Kind::Struct, 0, 0, {}, fields, false, false, std::move(spelling), FieldMarkers(fields)});
        slot->m_HasTaggedChild = true;
    }
    return IrType(slot.get());
}
auto IrTypes::PackedLiteral(const std::vector<IrType>& fields, std::vector<IrTypeNode::PackedMember> packedMembers)
    -> IrType
{
    auto spelling = fields.empty() ? std::string("{}") : "{" + Join(fields) + "}";
    std::string key = spelling;
    key.push_back('\0');
    key += "packed";
    for (const auto k_F : fields)
    {
        key.push_back('\0');
        key += std::to_string(std::bit_cast<uintptr_t>(k_F.Raw()));
    }
    for (const auto& member : packedMembers)
    {
        key.push_back('\0');
        key += std::to_string(std::bit_cast<uintptr_t>(member.m_Shape.Raw()));
        key.push_back(':');
        key += std::to_string(member.m_Align);
    }
    auto& slot = m_Nodes[key];
    if (!slot)
    {
        slot = std::make_unique<IrTypeNode>(IrTypeNode{
            IrTypeNode::Kind::Struct, 0, 0, {}, fields, false, false, std::move(spelling), FieldMarkers(fields)});
        slot->m_HasTaggedChild = true;
        slot->m_PackedMembers = std::move(packedMembers);
    }
    return IrType(slot.get());
}
auto IrTypes::Array(uint64_t length, IrType element) -> IrType
{
    auto spelling = "[" + std::to_string(length) + " x " + element.Text() + "]";
    if (!element || !element->m_HasTaggedChild)
    {
        const auto k_Found = m_Nodes.find(spelling);
        if (k_Found != m_Nodes.end())
        {
            return IrType(k_Found->second.get());
        }
        return Intern({IrTypeNode::Kind::Array, 0, length, element, {}, false, false, std::move(spelling)});
    }
    std::string key = spelling;
    key.push_back('\0');
    key += std::to_string(std::bit_cast<uintptr_t>(element.Raw()));
    auto& slot = m_Nodes[key];
    if (!slot)
    {
        slot = std::make_unique<IrTypeNode>(
            IrTypeNode{IrTypeNode::Kind::Array, 0, length, element, {}, false, false, std::move(spelling)});
        slot->m_HasTaggedChild = true;
    }
    return IrType(slot.get());
}
auto IrTypes::Vector(uint64_t lanes, IrType element) -> IrType
{
    auto spelling = "<" + std::to_string(lanes) + " x " + element.Text() + ">";
    const auto k_Found = m_Nodes.find(spelling);
    return k_Found != m_Nodes.end()
               ? IrType(k_Found->second.get())
               : Intern({IrTypeNode::Kind::Vector, 0, lanes, element, {}, false, false, std::move(spelling)});
}
auto IrTypes::AlignMarker(uint64_t alignment) -> IrType
{
    // `<N x i8>` up to 2^31 lanes; 2^32 (the cap) takes i16 lanes, as a lane
    // count is 32-bit.
    const IrType k_Lane = alignment > (uint64_t{1} << 31U) ? Integer(16) : I8();
    const uint64_t k_LaneSize = AllocSize(k_Lane);
    const uint64_t k_Lanes = k_LaneSize != 0 ? alignment / k_LaneSize : 0;
    auto spelling = "<" + std::to_string(k_Lanes) + " x " + k_Lane.Text() + ">";
    const auto k_Found = m_Nodes.find(spelling);
    const IrType k_Vector =
        k_Found != m_Nodes.end()
            ? IrType(k_Found->second.get())
            : Intern({IrTypeNode::Kind::Vector, 0, k_Lanes, k_Lane, {}, false, false, std::move(spelling)});
    const std::string k_MarkerSpelling = "[0 x " + k_Vector.Text() + "]";
    std::string key = k_MarkerSpelling;
    key.push_back('\0');
    key += "align_marker";
    auto& slot = m_Nodes[key];
    if (!slot)
    {
        slot = std::make_unique<IrTypeNode>(
            IrTypeNode{IrTypeNode::Kind::Array, 0, 0, k_Vector, {}, false, false, k_MarkerSpelling});
        slot->m_HasTaggedChild = true;
        slot->m_IsAlignMarker = true;
    }
    return IrType(slot.get());
}
auto LlvmName(char sigil, const std::string& name) -> std::string
{
    const auto k_Plain = [](unsigned char c)
    {
        return std::isalnum(c) != 0 || c == '-' || c == '$' || c == '.' || c == '_';
    };
    if (!name.empty() && std::isdigit(static_cast<unsigned char>(name[0])) == 0 &&
        std::all_of(name.begin(), name.end(),
                    [&](char c)
                    {
                        return k_Plain(static_cast<unsigned char>(c));
                    }))
    {
        return sigil + name;
    }
    static constexpr char k_Digits[] = "0123456789ABCDEF";
    std::string out{sigil, '"'};
    for (const char k_C : name)
    {
        const auto k_Byte = static_cast<unsigned char>(k_C);
        if (k_Byte < 0x20 || k_Byte >= 0x7F || k_C == '"' || k_C == '\\')
        {
            out += '\\';
            out += k_Digits[static_cast<unsigned>(k_Byte) >> 4U];
            out += k_Digits[static_cast<unsigned>(k_Byte) & 15U];
        }
        else
        {
            out += k_C;
        }
    }
    return out + '"';
}
auto IrTypes::Named(const std::string& name) -> IrType
{
    if (const auto k_Cached = m_NamedCache.find(name); k_Cached != m_NamedCache.end())
    {
        return k_Cached->second;
    }
    // A generic instance (`agni_user_Opt<i32>`) needs the quoted spelling in text
    // IR.
    auto spelling = LlvmName('%', name);
    const auto k_Found = m_Nodes.find(spelling);
    if (k_Found != m_Nodes.end())
    {
        const IrType k_Existing(k_Found->second.get());
        m_NamedCache.emplace(name, k_Existing);
        return k_Existing;
    }
    const auto k_Created = Intern({IrTypeNode::Kind::Struct, 0, 0, {}, {}, true, false, std::move(spelling)});
    m_NamedCache.emplace(name, k_Created);
    if (m_OnNamed && !HasError())
    {
        m_OnNamed(k_Created);
    }
    return k_Created;
}
void IrTypes::SetBody(IrType namedType, const std::vector<IrType>& fields)
{
    if (!namedType)
    {
        FailNullType();
        return;
    }
    const auto k_Found = m_Nodes.find(namedType.Text());
    if (k_Found == m_Nodes.end())
    {
        Fail("internal error: IR type mismatch: body for unknown type " + namedType.Text());
        return;
    }
    auto& node = *k_Found->second;
    if (!node.m_Named)
    {
        Fail("internal error: IR type mismatch: body for literal type " + node.m_Spelling);
        return;
    }
    if (node.m_HasBody && node.m_Fields != fields)
    {
        Fail("internal error: IR type mismatch: second body for " + node.m_Spelling);
        return;
    }
    node.m_Fields = fields;
    node.m_HasBody = true;
    node.m_FieldMarkers = FieldMarkers(fields);
    node.m_CachedSize = std::numeric_limits<uint64_t>::max();
    node.m_CachedAlign = 0;
    node.m_LeavesCached = false;
    node.m_CachedLeaves.clear();
    node.m_CachedFlat = {};
}
void IrTypes::SetUnion(IrType namedType, std::vector<IrType> members)
{
    if (!namedType)
    {
        FailNullType();
        return;
    }
    const auto k_Found = m_Nodes.find(namedType.Text());
    if (k_Found == m_Nodes.end())
    {
        Fail("internal error: IR type mismatch: union members for " + namedType.Text());
        return;
    }
    auto& node = *k_Found->second;
    if (!node.m_Named || !node.m_HasBody)
    {
        Fail("internal error: IR type mismatch: union members for " + node.m_Spelling);
        return;
    }
    node.m_UnionMembers = std::move(members);
}
void IrTypes::SetVariantPayloads(IrType namedType, std::vector<IrType> payloads)
{
    if (!namedType)
    {
        FailNullType();
        return;
    }
    const auto k_Found = m_Nodes.find(namedType.Text());
    if (k_Found == m_Nodes.end())
    {
        Fail("internal error: IR type mismatch: variant payloads for " + namedType.Text());
        return;
    }
    auto& node = *k_Found->second;
    if (!node.m_Named || !node.m_HasBody)
    {
        Fail("internal error: IR type mismatch: variant payloads for " + node.m_Spelling);
        return;
    }
    node.m_VariantPayloads = std::move(payloads);
}
auto IrTypes::TaggedResult(IrType okPayload, IrType errPayload, IrType payloadUnion) -> IrType
{
    const auto k_Key = std::make_pair(okPayload, errPayload);
    if (const auto k_Found = m_ResultCache.find(k_Key); k_Found != m_ResultCache.end())
    {
        return k_Found->second;
    }
    auto node = std::make_unique<IrTypeNode>();
    node->m_Kind = IrTypeNode::Kind::Struct;
    node->m_Fields.push_back(m_I32);
    if (payloadUnion)
    {
        node->m_Fields.push_back(payloadUnion);
        node->m_Spelling = "{ i32, " + payloadUnion.Text() + " }";
    }
    else
    {
        node->m_Spelling = "{ i32 }";
    }
    node->m_VariantPayloads = {okPayload, errPayload};
    node->m_HasTaggedChild = true;
    const IrType k_Result(node.get());
    m_ResultNodes.push_back(std::move(node));
    m_ResultCache.emplace(k_Key, k_Result);
    return k_Result;
}
auto IrTypes::TaggedEnum(IrType payloadUnion, std::vector<IrType> variantPayloads) -> IrType
{
    auto node = std::make_unique<IrTypeNode>();
    node->m_Kind = IrTypeNode::Kind::Struct;
    node->m_Fields.push_back(m_I32);
    if (payloadUnion)
    {
        node->m_Fields.push_back(payloadUnion);
        node->m_Spelling = "{ i32, " + payloadUnion.Text() + " }";
    }
    else
    {
        node->m_Spelling = "{ i32 }";
    }
    node->m_VariantPayloads = std::move(variantPayloads);
    node->m_HasTaggedChild = true;
    const IrType k_Result(node.get());
    m_ResultNodes.push_back(std::move(node));
    return k_Result;
}
void IrTypes::SetPacked(IrType namedType, std::vector<IrTypeNode::PackedMember> members)
{
    if (!namedType)
    {
        FailNullType();
        return;
    }
    const auto k_Found = m_Nodes.find(namedType.Text());
    if (k_Found == m_Nodes.end())
    {
        Fail("internal error: IR type mismatch: packed members for " + namedType.Text());
        return;
    }
    auto& node = *k_Found->second;
    if (!node.m_Named || !node.m_HasBody)
    {
        Fail("internal error: IR type mismatch: packed members for " + node.m_Spelling);
        return;
    }
    node.m_PackedMembers = std::move(members);
}
void IrTypes::SetBits(IrType namedType, std::vector<IrTypeNode::BitMember> members)
{
    if (!namedType)
    {
        FailNullType();
        return;
    }
    const auto k_Found = m_Nodes.find(namedType.Text());
    if (k_Found == m_Nodes.end())
    {
        Fail("internal error: IR type mismatch: bit members for " + namedType.Text());
        return;
    }
    auto& node = *k_Found->second;
    if (!node.m_Named || !node.m_HasBody)
    {
        Fail("internal error: IR type mismatch: bit members for " + node.m_Spelling);
        return;
    }
    node.m_BitMembers = std::move(members);
}
auto IrTypes::FindCheckedShape(const std::string& key) const -> std::optional<IrType>
{
    if (const auto k_Found = m_CheckedShapeCache.find(key); k_Found != m_CheckedShapeCache.end())
    {
        return k_Found->second;
    }
    return std::nullopt;
}
void IrTypes::CacheCheckedShape(const std::string& key, IrType shape)
{
    m_CheckedShapeCache.emplace(key, shape);
}
auto IrTypes::UnionMembers(IrType type) -> const std::vector<IrType>*
{
    return type->m_UnionMembers.empty() ? nullptr : &type->m_UnionMembers;
}
auto IrTypes::Fields(IrType type) const -> const std::vector<IrType>*
{
    if (type->m_Kind != IrTypeNode::Kind::Struct || (type->m_Named && !type->m_HasBody))
    {
        return nullptr;
    }
    return &type->m_Fields;
}
auto IrTypes::IsAlignMarker(IrType type) -> bool
{
    return type && type->m_IsAlignMarker;
}
auto IrTypes::Physical(IrType type, size_t logical) const -> size_t
{
    if (!type->m_FieldMarkers)
    {
        return logical;
    }
    size_t seen = 0;
    for (size_t i = 0; i < type->m_Fields.size(); ++i)
    {
        if (IsAlignMarker(type->m_Fields[i]))
        {
            continue;
        }
        if (seen++ == logical)
        {
            return i;
        }
    }
    return type->m_Fields.size(); // out of range: the caller reports the mismatch
}
auto IrTypes::Alignment(IrType type) const -> uint64_t
{
    if (!type)
    {
        FailNullType();
        return 0;
    }
    if (type->m_CachedAlign != 0)
    {
        return type->m_CachedAlign;
    }
    uint64_t result = 0;
    switch (type->m_Kind)
    {
    case IrTypeNode::Kind::Int:
        if (type->m_Bits <= 8)
        {
            result = 1;
        }
        else if (type->m_Bits == 16 || type->m_Bits == 32 || type->m_Bits == 64 || type->m_Bits == 128)
        {
            result = type->m_Bits / 8;
        }
        break;
    case IrTypeNode::Kind::Half:
    case IrTypeNode::Kind::BFloat:
        result = 2;
        break;
    case IrTypeNode::Kind::Float:
        result = 4;
        break;
    case IrTypeNode::Kind::Double:
    case IrTypeNode::Kind::Ptr:
        result = 8;
        break;
    case IrTypeNode::Kind::Array:
        result = Alignment(type->m_Element);
        if (HasError())
        {
            return 0;
        }
        break;
    case IrTypeNode::Kind::Vector:
    {
        // H7.3 (D-H7.2, D903): `<3 x float>` = 16 / 16, as clang `vector_size`
        // and LLVM x86-64 / riscv64 datalayouts (aarch64 cap 16 waits for H7.0b).
        const uint64_t k_ElemSize = AllocSize(type->m_Element);
        if (HasError())
        {
            return 0;
        }
        result = std::bit_ceil(type->m_Length * k_ElemSize);
        break;
    }
    case IrTypeNode::Kind::Struct:
    {
        const auto* body = Fields(type);
        if (!body)
        {
            break;
        }
        uint64_t align = 1;
        for (const auto k_Field : *body)
        {
            const uint64_t k_FieldAlign = Alignment(k_Field);
            if (HasError() || k_FieldAlign == 0)
            {
                return 0;
            }
            align = std::max(align, k_FieldAlign);
        }
        result = align;
        break;
    }
    case IrTypeNode::Kind::Void:
        break;
    }
    if (HasError())
    {
        return 0;
    }
    if (result == 0)
    {
        Fail("internal error: IR type mismatch: no layout for " + type.Text());
        return 0;
    }
    type->m_CachedAlign = result;
    return result;
}
auto IrTypes::Leaves(IrType type) const -> const std::vector<IrLeaf>&
{
    static const std::vector<IrLeaf> k_EmptyLeaves{};
    if (!type)
    {
        FailNullType();
        return k_EmptyLeaves;
    }
    if (type->m_LeavesCached)
    {
        return type->m_CachedLeaves;
    }
    std::vector<IrLeaf> out;
    std::vector<size_t> path;
    const auto k_Walk = [&](const auto& self, IrType node) -> bool
    {
        const auto* body = Fields(node);
        if (!body)
        {
            Fail("internal error: IR type mismatch: no leaves for " + node.Text());
            return false;
        }
        for (size_t i = 0; i < body->size(); ++i)
        {
            const auto k_Field = (*body)[i];
            path.push_back(i);
            if (k_Field->m_Kind == IrTypeNode::Kind::Struct)
            {
                if (!self(self, k_Field))
                {
                    return false;
                }
            }
            else if (k_Field->m_Kind == IrTypeNode::Kind::Array && k_Field->m_Length == 0)
            {
                // an H3.1b alignment marker: zero bytes, no leaf
            }
            else if (k_Field->m_Kind == IrTypeNode::Kind::Array || k_Field->m_Kind == IrTypeNode::Kind::Void)
            {
                Fail("internal error: IR type mismatch: no leaves for " + k_Field.Text());
                return false;
            }
            else
            {
                out.push_back({k_Field, path});
            }
            path.pop_back();
        }
        return true;
    };
    if (!k_Walk(k_Walk, type))
    {
        return k_EmptyLeaves;
    }
    type->m_CachedLeaves = std::move(out);
    type->m_LeavesCached = true;
    return type->m_CachedLeaves;
}
auto IrTypes::Flat(IrType type) -> IrType
{
    if (!type)
    {
        FailNullType();
        return {};
    }
    if (type->m_CachedFlat)
    {
        return type->m_CachedFlat;
    }
    const auto& all = Leaves(type);
    const auto* body = Fields(type);
    if (HasError() || !body)
    {
        return {};
    }
    std::vector<IrType> scalars;
    scalars.reserve(all.size());
    bool nested = all.size() != body->size();
    for (const auto& leaf : all)
    {
        nested = nested || leaf.m_Path.size() != 1;
        scalars.push_back(leaf.m_Type);
    }
    const IrType k_Result = nested ? Literal(scalars, true) : type;
    type->m_CachedFlat = k_Result;
    return k_Result;
}
auto IrTypes::AllocSize(IrType type) const -> uint64_t
{
    if (!type)
    {
        FailNullType();
        return 0;
    }
    if (type->m_CachedSize != std::numeric_limits<uint64_t>::max())
    {
        return type->m_CachedSize;
    }
    const auto k_RoundUp = [](uint64_t size, uint64_t align)
    {
        return (size + align - 1) / align * align;
    };
    uint64_t result = 0;
    switch (type->m_Kind)
    {
    case IrTypeNode::Kind::Array:
    {
        const uint64_t k_ElemSize = AllocSize(type->m_Element);
        if (HasError())
        {
            return 0;
        }
        result = type->m_Length * k_ElemSize;
        break;
    }
    case IrTypeNode::Kind::Struct:
    {
        const auto* body = Fields(type);
        if (!body)
        {
            Fail("internal error: IR type mismatch: no layout for " + type.Text());
            return 0;
        }
        uint64_t size = 0;
        for (const auto k_Field : *body)
        {
            const uint64_t k_FieldAlign = Alignment(k_Field);
            if (HasError() || k_FieldAlign == 0)
            {
                return 0;
            }
            const uint64_t k_FieldSize = AllocSize(k_Field);
            if (HasError())
            {
                return 0;
            }
            size = k_RoundUp(size, k_FieldAlign) + k_FieldSize;
        }
        const uint64_t k_SelfAlign = Alignment(type);
        if (HasError() || k_SelfAlign == 0)
        {
            return 0;
        }
        result = k_RoundUp(size, k_SelfAlign);
        break;
    }
    case IrTypeNode::Kind::Void:
    case IrTypeNode::Kind::Int:
    case IrTypeNode::Kind::Float:
    case IrTypeNode::Kind::Double:
    case IrTypeNode::Kind::Ptr:
    case IrTypeNode::Kind::Vector:
    case IrTypeNode::Kind::Half:
    case IrTypeNode::Kind::BFloat:
        result = Alignment(type);
        if (HasError())
        {
            return 0;
        }
        break;
    }
    type->m_CachedSize = result;
    return result;
}
} // namespace Agni::Lowering
