#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/SinkSupport.hpp"
#include "ir/Builder.hpp"

namespace Agni
{

auto LlvmSink::AttributeKind(const char* name) -> unsigned
{
    const std::string_view k_Sv(name);
    auto found = m_AttributeKinds.find(k_Sv);
    if (found == m_AttributeKinds.end())
    {
        const unsigned k_Kind = m_Api.m_LlvmGetEnumAttributeKindForName(name, k_Sv.size());
        // 0 = no such attribute in this LLVM: record the error instead of dropping
        // it silently.
        if (k_Kind == 0)
        {
            RecordError(std::string("LLVM has no attribute ") + name);
            return 0;
        }
        found = m_AttributeKinds.emplace(std::string(k_Sv), k_Kind).first;
    }
    return found->second;
}
auto LlvmSink::NamedAttribute(const char* name) -> LLVMAttributeRef
{
    const unsigned k_Kind = AttributeKind(name);
    return k_Kind == 0 ? nullptr : m_Api.m_LlvmCreateEnumAttribute(m_Context, k_Kind, 0);
}
auto LlvmSink::EnumAttribute(Lowering::Attribute attribute) -> LLVMAttributeRef
{
    const auto k_Idx = static_cast<size_t>(attribute);
    if (k_Idx < m_EnumAttrCache.size() && m_EnumAttrCache[k_Idx])
    {
        return m_EnumAttrCache[k_Idx];
    }
    // captures(none) is the integer attribute `captures` with CaptureInfo::none()
    // = 0.
    LLVMAttributeRef attr = nullptr;
    if (attribute == Lowering::Attribute::CapturesNone)
    {
        const unsigned k_Kind = AttributeKind("captures");
        attr = k_Kind == 0 ? nullptr : m_Api.m_LlvmCreateEnumAttribute(m_Context, k_Kind, 0);
    }
    else
    {
        attr = NamedAttribute(Lowering::Text(attribute));
    }
    if (attr && k_Idx < m_EnumAttrCache.size())
    {
        m_EnumAttrCache[k_Idx] = attr;
    }
    return attr;
}
void LlvmSink::AddAttributes(LLVMValueRef functionValue, LLVMValueRef callValue, unsigned index,
                             const Lowering::Attributes& attributes)
{
    if (attributes.Empty())
    {
        return;
    }
    const auto k_Add = [&](LLVMAttributeRef attribute)
    {
        if (!attribute)
        {
            return;
        }
        if (callValue)
        {
            m_Api.m_LlvmAddCallSiteAttribute(callValue, index, attribute);
        }
        else
        {
            m_Api.m_LlvmAddAttributeAtIndex(functionValue, index, attribute);
        }
    };
    for (const auto k_Kind : attributes.m_Kinds)
    {
        k_Add(EnumAttribute(k_Kind));
    }
    for (const auto& [k_Key, k_Text] : attributes.m_Strings)
    {
        k_Add(m_Api.m_LlvmCreateStringAttribute(m_Context, k_Key.data(), static_cast<unsigned>(k_Key.size()),
                                                k_Text.data(), static_cast<unsigned>(k_Text.size())));
    }
    if (attributes.m_Byval)
    {
        if (m_AttrByval == 0)
        {
            m_AttrByval = AttributeKind("byval");
        }
        if (m_AttrAlign == 0)
        {
            m_AttrAlign = AttributeKind("align");
        }
        k_Add(m_Api.m_LlvmCreateTypeAttribute(m_Context, m_AttrByval, LlvmType(attributes.m_Byval)));
        k_Add(m_Api.m_LlvmCreateEnumAttribute(m_Context, m_AttrAlign, attributes.m_ByvalAlign));
    }
    if (attributes.m_StackAlign != 0)
    {
        if (m_AttrAlignstack == 0)
        {
            m_AttrAlignstack = AttributeKind("alignstack");
        }
        k_Add(m_Api.m_LlvmCreateEnumAttribute(m_Context, m_AttrAlignstack, attributes.m_StackAlign));
    }
    if (attributes.m_Align != 0)
    {
        if (m_AttrAlign == 0)
        {
            m_AttrAlign = AttributeKind("align");
        }
        k_Add(m_Api.m_LlvmCreateEnumAttribute(m_Context, m_AttrAlign, attributes.m_Align));
    }
    if (attributes.m_Dereferenceable != 0)
    {
        if (m_AttrDeref == 0)
        {
            m_AttrDeref = AttributeKind("dereferenceable");
        }
        k_Add(m_Api.m_LlvmCreateEnumAttribute(m_Context, m_AttrDeref, attributes.m_Dereferenceable));
    }
}
void LlvmSink::AddSignatureAttributes(LLVMValueRef functionValue, LLVMValueRef callValue,
                                      const Lowering::Callee& callee)
{
    AddAttributes(functionValue, callValue, LLVMAttributeReturnIndex, callee.m_ResultAttributes);
    if (callee.m_CallConv != 0)
    {
        // H6.1: a foreign convention other than the target's C (abi_call_conv), on
        // the definition / declaration and on every call, as TextSink prints it.
        if (callValue)
        {
            m_Api.m_LlvmSetInstructionCallConv(callValue, callee.m_CallConv);
        }
        else
        {
            m_Api.m_LlvmSetFunctionCallConv(functionValue, callee.m_CallConv);
        }
    }
    const unsigned k_First = callee.m_Sret ? 2 : 1;
    if (callee.m_Sret)
    {
        if (m_AttrSret == 0)
        {
            m_AttrSret = AttributeKind("sret");
        }
        auto* noalias = EnumAttribute(Lowering::Attribute::NoAlias);
        auto* sret = m_Api.m_LlvmCreateTypeAttribute(m_Context, m_AttrSret, LlvmType(callee.m_Sret));
        if (callValue)
        {
            m_Api.m_LlvmAddCallSiteAttribute(callValue, 1, noalias);
            m_Api.m_LlvmAddCallSiteAttribute(callValue, 1, sret);
        }
        else
        {
            m_Api.m_LlvmAddAttributeAtIndex(functionValue, 1, noalias);
            m_Api.m_LlvmAddAttributeAtIndex(functionValue, 1, sret);
        }
        if (!callee.m_SretAttributes.Empty())
        {
            AddAttributes(functionValue, callValue, 1, callee.m_SretAttributes);
        }
    }
    for (size_t i = 0; i < callee.m_ParamAttributes.size(); ++i)
    {
        if (!callee.m_ParamAttributes[i].Empty())
        {
            AddAttributes(functionValue, callValue, k_First + static_cast<unsigned>(i), callee.m_ParamAttributes[i]);
        }
    }
}
auto LlvmSink::FunctionFor(const Lowering::Callee& callee) -> LLVMValueRef
{
    const std::string& sym = Lowering::SymbolOf(callee);
    if (const auto k_It = m_FunctionsByName.find(sym); k_It != m_FunctionsByName.end())
    {
        return k_It->second;
    }
    if (auto* found = m_Api.m_LlvmGetNamedFunction(m_Resources.m_Module, sym.c_str()))
    {
        m_FunctionsByName.emplace(sym, found);
        return found;
    }
    LLVMTypeRef smallParams[16];
    std::vector<LLVMTypeRef> heapParams;
    const size_t k_Count = callee.m_Variadic ? callee.m_Fixed : callee.m_Params.size();
    const size_t k_Total = k_Count + (callee.m_Sret ? 1 : 0);
    LLVMTypeRef* paramData = smallParams;
    if (k_Total > std::size(smallParams))
    {
        heapParams.resize(k_Total);
        paramData = heapParams.data();
    }
    size_t idx = 0;
    if (callee.m_Sret)
    {
        paramData[idx++] = m_Api.m_LlvmPointerTypeInContext(m_Context, 0);
    }
    // H9.1a: a variadic declares only its fixed params (`i32 (ptr, ...)`).
    for (size_t i = 0; i < k_Count; ++i)
    {
        paramData[idx++] = LlvmType(callee.m_Params[i]);
    }
    auto* signature = m_Api.m_LlvmFunctionType(LlvmType(callee.m_Result), paramData, static_cast<unsigned>(k_Total),
                                               callee.m_Variadic ? 1 : 0);
    auto* created = m_Api.m_LlvmAddFunction(m_Resources.m_Module, sym.c_str(), signature);
    AddSignatureAttributes(created, nullptr, callee);
    m_FunctionsByName.emplace(sym, created);
    return created;
}
void LlvmSink::Declare(const Lowering::Callee& callee)
{
    FunctionFor(callee);
}
void LlvmSink::DeclareExternal(const Lowering::Callee& callee)
{
    // Hidden implies dso_local (GlobalValue::isImplicitDSOLocal): a direct call,
    // never the GOT. R6a.1: a foreign (`extern C`) symbol may live in a shared
    // library: default visibility.
    auto* declared = FunctionFor(callee);
    if (!callee.m_Foreign)
    {
        m_Api.m_LlvmSetVisibility(declared, LLVMHiddenVisibility);
    }
}

} // namespace Agni
