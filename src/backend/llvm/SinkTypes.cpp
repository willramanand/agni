#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/SinkSupport.hpp"
#include "ir/Builder.hpp"

namespace Agni
{

using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::Ref;

auto LlvmSink::LlvmType(IrType ir) -> LLVMTypeRef
{
    const IrTypeNode* node = ir.operator->();
    const auto k_Found = m_Types.find(node);
    if (k_Found != m_Types.end())
    {
        return k_Found->second;
    }
    LLVMTypeRef built = nullptr;
    switch (node->m_Kind)
    {
    case IrTypeNode::Kind::Void:
        built = m_Api.m_LlvmVoidTypeInContext(m_Context);
        break;
    case IrTypeNode::Kind::Int:
        built = m_Api.m_LlvmIntTypeInContext(m_Context, node->m_Bits);
        break;
    case IrTypeNode::Kind::Float:
        built = m_Api.m_LlvmFloatTypeInContext(m_Context);
        break;
    case IrTypeNode::Kind::Double:
        built = m_Api.m_LlvmDoubleTypeInContext(m_Context);
        break;
    case IrTypeNode::Kind::Half:
        built = m_Api.m_LlvmHalfTypeInContext(m_Context);
        break;
    case IrTypeNode::Kind::BFloat:
        built = m_Api.m_LlvmbFloatTypeInContext(m_Context);
        break;
    case IrTypeNode::Kind::Ptr:
        built = m_Api.m_LlvmPointerTypeInContext(m_Context, 0);
        break;
    case IrTypeNode::Kind::Array:
        built = m_Api.m_LlvmArrayType2(LlvmType(node->m_Element), node->m_Length);
        break;
    case IrTypeNode::Kind::Vector:
        built = m_Api.m_LlvmVectorType(LlvmType(node->m_Element), static_cast<unsigned>(node->m_Length));
        break;
    case IrTypeNode::Kind::Struct:
        if (node->m_Named)
        {
            // The body arrives with named_type (a recursive struct may name itself
            // through a pointer only, so the opaque type is enough until then).
            built = m_Api.m_LlvmStructCreateNamed(m_Context, LlvmInternal::Unsigiled(node->m_Spelling).c_str());
        }
        else
        {
            std::vector<LLVMTypeRef> fields;
            fields.reserve(node->m_Fields.size());
            for (const auto k_Field : node->m_Fields)
            {
                fields.push_back(LlvmType(k_Field));
            }
            built = m_Api.m_LlvmStructTypeInContext(m_Context, fields.data(), static_cast<unsigned>(fields.size()), 0);
        }
        break;
    }
    m_Types.emplace(node, built);
    return built;
}
void LlvmSink::NamedType(IrType namedStruct, IrType structBody)
{
    std::vector<LLVMTypeRef> fields;
    fields.reserve(structBody->m_Fields.size());
    for (const auto k_Field : structBody->m_Fields)
    {
        fields.push_back(LlvmType(k_Field));
    }
    m_Api.m_LlvmStructSetBody(LlvmType(namedStruct), fields.data(), static_cast<unsigned>(fields.size()), 0);
}

auto LlvmSink::FloatingValue(IrType ir, const std::string& bits) -> LLVMValueRef
{
    // `0x` + the IEEE double's 16 hex digits (LLVM's spelling for float and
    // double alike; a float constant is a double that converts exactly). Checked
    // digit by digit: stoull would also take a sign, blanks or a second `0x`.
    if (bits.size() != 18 || !bits.starts_with("0x") ||
        !std::all_of(bits.begin() + 2, bits.end(),
                     [](char c)
                     {
                         return std::isxdigit(static_cast<unsigned char>(c)) != 0;
                     }))
    {
        RecordError("floating constant " + bits);
        return m_Api.m_LlvmGetPoison(LlvmType(ir));
    }
    uint64_t pattern = 0;
    std::from_chars(bits.data() + 2, bits.data() + bits.size(), pattern, 16);
    if (ir->m_Kind == IrTypeNode::Kind::Double)
    {
        // The exact bits: a signalling NaN stays signalling (ConstReal goes through
        // a double).
        return m_Api.m_LlvmConstFpFromBits(LlvmType(ir), &pattern);
    }
    // float: the double converts exactly except a signalling NaN, which the
    // conversion quiets (sNaN limit of ConstReal); lowering emits no float sNaN
    // constant.
    return m_Api.m_LlvmConstReal(LlvmType(ir), std::bit_cast<double>(pattern));
}
auto LlvmSink::InitValue(IrType ir, const Lowering::Init& init) -> LLVMValueRef
{
    using Kind = Lowering::Init::Kind;
    switch (init.m_Kind)
    {
    case Kind::Integer:
        return m_Api.m_LlvmConstIntOfString(LlvmType(ir), init.m_Text.c_str(), 10);
    case Kind::Floating:
        return FloatingValue(ir, init.m_Text);
    case Kind::Zero:
        return m_Api.m_LlvmConstNull(LlvmType(ir));
    case Kind::Bytes:
        // DontNullTerminate = 0: `[n+1 x i8]` with the NUL, as init_spelling
        // appends `\00`.
        return m_Api.m_LlvmConstStringInContext2(m_Context, init.m_Text.data(), init.m_Text.size(), 0);
    case Kind::Array:
    {
        std::vector<LLVMValueRef> elements;
        elements.reserve(init.m_Elements.size());
        for (const auto& element : init.m_Elements)
        {
            elements.push_back(InitValue(init.m_Element, element));
        }
        return m_Api.m_LlvmConstArray2(LlvmType(init.m_Element), elements.data(), elements.size());
    }
    case Kind::Address:
    {
        if (auto* g = m_Api.m_LlvmGetNamedGlobal(m_Resources.m_Module, LlvmInternal::Unsigiled(init.m_Text).c_str()))
        {
            return g;
        }
        std::fprintf(stderr, "internal error: unknown global in initializer: %s\n", init.m_Text.c_str());
        std::abort();
    }
    case Kind::Struct:
    {
        std::vector<LLVMValueRef> fields;
        fields.reserve(init.m_Elements.size());
        for (size_t i = 0; i < init.m_Elements.size(); ++i)
        {
            fields.push_back(InitValue(init.m_Element->m_Fields[i], init.m_Elements[i]));
        }
        if (init.m_Element->m_Named)
        {
            return m_Api.m_LlvmConstNamedStruct(LlvmType(init.m_Element), fields.data(),
                                                static_cast<unsigned>(fields.size()));
        }
        return m_Api.m_LlvmConstStructInContext(m_Context, fields.data(), static_cast<unsigned>(fields.size()), 0);
    }
    }
    std::fputs("internal error: unknown initializer kind\n", stderr);
    std::abort();
}
auto LlvmSink::Global(const std::string& name, const std::string& linkage, IrType ir, const Lowering::Init& init) -> Ref
{
    auto* variable = m_Api.m_LlvmAddGlobal(m_Resources.m_Module, LlvmType(ir), LlvmInternal::Unsigiled(name).c_str());
    m_Api.m_LlvmSetInitializer(variable, InitValue(ir, init));
    std::istringstream tokens(linkage);
    std::string token;
    while (tokens >> token)
    {
        if (token == "private")
        {
            m_Api.m_LlvmSetLinkage(variable, LLVMPrivateLinkage);
        }
        else if (token == "internal")
        {
            m_Api.m_LlvmSetLinkage(variable, LLVMInternalLinkage);
        }
        else if (token == "unnamed_addr")
        {
            m_Api.m_LlvmSetUnnamedAddress(variable, LLVMGlobalUnnamedAddr);
        }
        else if (token == "dllexport")
        {
            m_Api.m_LlvmSetDllStorageClass(variable, LLVMDLLExportStorageClass);
        }
        else if (token == "constant")
        {
            m_Api.m_LlvmSetGlobalConstant(variable, 1);
        }
        else if (token == "global")
        {
            m_Api.m_LlvmSetGlobalConstant(variable, 0);
        }
        else
        {
            std::string message = "global " + name;
            message += " linkage token ";
            message += token;
            LlvmInternal::SinkError(message);
        }
    }
    return MakeAddress(variable);
}
auto LlvmSink::ExternalGlobal(const std::string& name, Lowering::IrType ir, bool dllimport) -> Lowering::Ref
{
    auto* variable = m_Api.m_LlvmAddGlobal(m_Resources.m_Module, LlvmType(ir), LlvmInternal::Unsigiled(name).c_str());
    m_Api.m_LlvmSetLinkage(variable, LLVMExternalLinkage);
    if (dllimport)
    {
        m_Api.m_LlvmSetDllStorageClass(variable, LLVMDLLImportStorageClass);
    }
    return MakeAddress(variable);
}

auto LlvmSink::StaticStorage(const std::string& name, Lowering::IrType ir, const Lowering::Init* init, bool writable,
                             uint64_t align, Lowering::ThreadLocal tls) -> Lowering::Ref
{
    auto* variable = m_Api.m_LlvmAddGlobal(m_Resources.m_Module, LlvmType(ir), LlvmInternal::Unsigiled(name).c_str());
    if (init)
    {
        m_Api.m_LlvmSetInitializer(variable, InitValue(ir, *init));
        m_Api.m_LlvmSetGlobalConstant(variable, writable ? 0 : 1);
    }
    m_Api.m_LlvmSetLinkage(variable, LLVMExternalLinkage);
    m_Api.m_LlvmSetVisibility(variable, LLVMHiddenVisibility);
    if (align == 0 || align > std::numeric_limits<unsigned>::max() || !std::has_single_bit(align))
    {
        RecordError("static storage " + name + " alignment " + std::to_string(align) +
                    " is not representable by LLVMSetAlignment");
    }
    else
    {
        m_Api.m_LlvmSetAlignment(variable, static_cast<unsigned>(align));
    }
    if (tls != Lowering::ThreadLocal::None)
    {
        m_Api.m_LlvmSetThreadLocalMode(variable, tls == Lowering::ThreadLocal::LocalExec ? LLVMLocalExecTLSModel
                                                                                         : LLVMGeneralDynamicTLSModel);
    }
    return MakeAddress(variable);
}

} // namespace Agni
