#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend/llvm/LlvmSink.hpp"
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "lowering/api/Options.hpp"
#include "support/ToolName.hpp"

namespace Agni
{

using Lowering::Ref;

void LlvmSink::EnableDebug(LoweringOptions::Debug level)
{
    if (level == LoweringOptions::Debug::None)
    {
        return;
    }
    // Lines and full share line tables until H1.2 adds types + variables (full =
    // Full kind).
    m_DiKind = level == LoweringOptions::Debug::Full ? LLVMDWARFEmissionFull : LLVMDWARFEmissionLineTablesOnly;
    m_Resources.m_Di = m_Api.m_LlvmCreateDiBuilder(m_Resources.m_Module);
    auto* i32 = m_Api.m_LlvmIntTypeInContext(m_Context, 32);
    const auto k_Flag = [&](const char* key, unsigned long long value)
    {
        m_Api.m_LlvmAddModuleFlag(m_Resources.m_Module, LLVMModuleFlagBehaviorWarning, key, std::strlen(key),
                                  m_Api.m_LlvmValueAsMetadata(m_Api.m_LlvmConstInt(i32, value, 0)));
    };
    // D287: clang's flags, all Warning (the C enum has no Max; Agni never
    // IR-links).
    if (m_Codeview)
    {
        k_Flag("CodeView", 1);
        k_Flag("CodeViewGHash", 1);
    }
    else
    {
        k_Flag("Dwarf Version", 5);
    }
    k_Flag("Debug Info Version", m_Api.m_LlvmDebugMetadataVersion());
}
void LlvmSink::DebugFile(const std::string& directory, const std::string& file)
{
    if (!m_Resources.m_Di)
    {
        return;
    }
    auto& found = m_DiFiles[{directory, file}];
    if (!found)
    {
        found = m_Api.m_LlvmdiBuilderCreateFile(m_Resources.m_Di, file.data(), file.size(), directory.data(),
                                                directory.size());
    }
    m_DiFile = found;
    if (!m_DiUnit)
    {
        // One compile unit per module (CGU), named after its first file.
        static constexpr std::string_view k_Producer = k_ToolName;
        m_DiUnit = m_Api.m_LlvmdiBuilderCreateCompileUnit(m_Resources.m_Di, LLVMDWARFSourceLanguageC11, m_DiFile,
                                                          k_Producer.data(), k_Producer.size(), 0, "", 0, 0, "", 0,
                                                          m_DiKind, 0, 0, 0, "", 0, "", 0);
        m_DiSubroutine =
            m_Api.m_LlvmdiBuilderCreateSubroutineType(m_Resources.m_Di, m_DiFile, nullptr, 0, LLVMDIFlagZero);
    }
}
void LlvmSink::DebugFunction(const std::string& name, const std::string& linkName, size_t line,
                             const Lowering::DebugSignature& signature)
{
    if (!m_Resources.m_Di || !m_DiFile || !m_Current)
    {
        return;
    }
    // H1.2c (D293): return type (null = void) then the parameters; empty (lines)
    // = `void ()`.
    auto* subroutine = m_DiSubroutine;
    if (!signature.empty())
    {
        std::vector<LLVMMetadataRef> described;
        described.reserve(signature.size());
        for (const auto& type : signature)
        {
            described.push_back(type ? BuildDebugType(*type) : nullptr);
        }
        subroutine = m_Api.m_LlvmdiBuilderCreateSubroutineType(m_Resources.m_Di, m_DiFile, described.data(),
                                                               static_cast<unsigned>(described.size()), LLVMDIFlagZero);
    }
    const auto k_At = static_cast<unsigned>(line);
    auto* subprogram = m_Api.m_LlvmdiBuilderCreateFunction(m_Resources.m_Di, m_DiFile, name.data(), name.size(),
                                                           linkName.data(), linkName.size(), m_DiFile, k_At, subroutine,
                                                           0, 1, k_At, LLVMDIFlagPrototyped, 0);
    m_Api.m_LlvmSetSubprogram(m_Current, subprogram);
    m_DiScopes.assign(1, subprogram);
    m_FrameLocation = m_Api.m_LlvmdiBuilderCreateDebugLocation(m_Context, k_At, 0, subprogram, nullptr);
    m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_FrameBuilder, m_FrameLocation);
    Location(line, 1);
}
void LlvmSink::ArtificialSubprogram(LLVMValueRef function, const std::string& linkName)
{
    if (!m_Resources.m_Di || !m_DiFile)
    {
        return;
    }
    auto* subprogram =
        m_Api.m_LlvmdiBuilderCreateFunction(m_Resources.m_Di, m_DiFile, linkName.data(), linkName.size(),
                                            linkName.data(), linkName.size(), m_DiFile, 0, m_DiSubroutine, 0, 1, 0,
                                            static_cast<LLVMDIFlags>(static_cast<unsigned>(LLVMDIFlagArtificial) |
                                                                     static_cast<unsigned>(LLVMDIFlagPrototyped)),
                                            0);
    m_Api.m_LlvmSetSubprogram(function, subprogram);
    m_DiScopes.assign(1, subprogram);
    m_DiLine = m_DiColumn = 0;
    m_FrameLocation = m_Api.m_LlvmdiBuilderCreateDebugLocation(m_Context, 0, 0, subprogram, nullptr);
    m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_FrameBuilder, m_FrameLocation);
    m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_Builder, m_FrameLocation);
}
void LlvmSink::DebugArtificial(const std::string& linkName)
{
    if (m_Current)
    {
        ArtificialSubprogram(m_Current, linkName);
    }
}
auto LlvmSink::BuildDebugType(const Lowering::DebugType& type) -> LLVMMetadataRef
{
    using Lowering::DebugType;
    if (const auto k_Found = m_DiTypes.find(type.m_Key); k_Found != m_DiTypes.end())
    {
        return k_Found->second;
    }
    LLVMMetadataRef made = nullptr;
    // DWARF base type encodings (DW_ATE_*); u8 stays unsigned so it prints as a
    // number.
    const auto k_Basic = [&](unsigned encoding)
    {
        return m_Api.m_LlvmdiBuilderCreateBasicType(m_Resources.m_Di, type.m_Name.data(), type.m_Name.size(),
                                                    type.m_SizeBits, encoding, LLVMDIFlagZero);
    };
    switch (type.m_Kind)
    {
    case DebugType::Kind::Signed:
        made = k_Basic(0x05);
        break;
    case DebugType::Kind::Unsigned:
        made = k_Basic(0x07);
        break;
    case DebugType::Kind::Boolean:
        made = k_Basic(0x02);
        break;
    case DebugType::Kind::Float:
        made = k_Basic(0x04);
        break;
    case DebugType::Kind::Character:
        made = k_Basic(0x10); // DW_ATE_UTF: a Unicode scalar value
        break;
    case DebugType::Kind::Reference:
        if (m_Codeview)
        {
            // The C API's reference type carries no size, and CodeView reads size
            // != 64 as a 32-bit near pointer (VS / cdb / WinDbg would read 4
            // bytes): a sized pointer named
            // `&T` / `&mut T`, as rustc does.
            made = m_Api.m_LlvmdiBuilderCreatePointerType(m_Resources.m_Di, BuildDebugType(*type.m_Target),
                                                          type.m_SizeBits, type.m_AlignBits, 0, type.m_Name.data(),
                                                          type.m_Name.size());
        }
        else
        {
            // DW_TAG_reference_type for `&T` and `&mut T` (both non-null,
            // auto-dereferenced).
            made = m_Api.m_LlvmdiBuilderCreateReferenceType(m_Resources.m_Di, 0x10, BuildDebugType(*type.m_Target));
        }
        break;
    case DebugType::Kind::Typedef:
        made = m_Api.m_LlvmdiBuilderCreateTypedef(m_Resources.m_Di, BuildDebugType(*type.m_Target), type.m_Name.data(),
                                                  type.m_Name.size(), m_DiFile, 0, m_DiFile, 0);
        break;
    case DebugType::Kind::Pointer:
        made = m_Api.m_LlvmdiBuilderCreatePointerType(m_Resources.m_Di, BuildDebugType(*type.m_Target), type.m_SizeBits,
                                                      type.m_AlignBits, 0, type.m_Name.data(), type.m_Name.size());
        break;
    case DebugType::Kind::Enumeration:
    {
        std::vector<LLVMMetadataRef> enumerators;
        enumerators.reserve(type.m_Enumerators.size());
        const LLVMBool k_IsUnsigned = type.m_EnumSigned ? 0 : 1;
        for (const auto& [k_Name, k_Number] : type.m_Enumerators)
        {
            enumerators.push_back(m_Api.m_LlvmdiBuilderCreateEnumerator(m_Resources.m_Di, k_Name.data(), k_Name.size(),
                                                                        k_Number, k_IsUnsigned));
        }
        const std::string k_Underlying = std::string(type.m_EnumSigned ? "i" : "u") + std::to_string(type.m_SizeBits);
        made = m_Api.m_LlvmdiBuilderCreateEnumerationType(
            m_Resources.m_Di, m_DiFile, type.m_Name.data(), type.m_Name.size(), m_DiFile, 0, type.m_SizeBits,
            type.m_AlignBits, enumerators.data(), static_cast<unsigned>(enumerators.size()),
            m_Api.m_LlvmdiBuilderCreateBasicType(m_Resources.m_Di, k_Underlying.data(), k_Underlying.size(),
                                                 type.m_SizeBits, type.m_EnumSigned ? 0x05 : 0x07, LLVMDIFlagZero));
        break;
    }
    case DebugType::Kind::Array:
    {
        auto* subrange =
            m_Api.m_LlvmdiBuilderGetOrCreateSubrange(m_Resources.m_Di, 0, static_cast<int64_t>(type.m_Count));
        made = m_Api.m_LlvmdiBuilderCreateArrayType(m_Resources.m_Di, type.m_SizeBits, type.m_AlignBits,
                                                    BuildDebugType(*type.m_Target), &subrange, 1);
        break;
    }
    case DebugType::Kind::Forward:
    {
        if (m_DiOpen.count(type.m_Key) == 0)
        {
            // Not inside its definition (a cached `own T` reused later): describe
            // it in full.
            return BuildDebugType(*type.m_Definition);
        }
        if (const auto k_Found = m_DiForwards.find(type.m_Key); k_Found != m_DiForwards.end())
        {
            return k_Found->second;
        }
        // DW_TAG_structure_type forward declaration, replaced once the composite
        // is built.
        auto* forward = m_Api.m_LlvmdiBuilderCreateReplaceableCompositeType(
            m_Resources.m_Di, 0x13, type.m_Name.data(), type.m_Name.size(), m_DiFile, m_DiFile, 0, 0, type.m_SizeBits,
            type.m_AlignBits, LLVMDIFlagZero, type.m_Key.data(), type.m_Key.size());
        m_DiForwards.emplace(type.m_Key, forward);
        return forward;
    }
    case DebugType::Kind::Struct:
    case DebugType::Kind::Opaque:
    {
        m_DiOpen.insert(type.m_Key);
        std::vector<LLVMMetadataRef> members;
        members.reserve(type.m_Members.size());
        for (const auto& member : type.m_Members)
        {
            if (member.m_BitSize != 0)
            {
                // H3.3a: DW_TAG_member with DW_AT_bit_size / CodeView LF_BITFIELD.
                members.push_back(m_Api.m_LlvmdiBuilderCreateBitFieldMemberType(
                    m_Resources.m_Di, m_DiFile, member.m_Name.data(), member.m_Name.size(), m_DiFile, 0,
                    member.m_BitSize, member.m_OffsetBits, member.m_StorageOffsetBits, LLVMDIFlagZero,
                    BuildDebugType(*member.m_Type)));
                continue;
            }
            members.push_back(m_Api.m_LlvmdiBuilderCreateMemberType(
                m_Resources.m_Di, m_DiFile, member.m_Name.data(), member.m_Name.size(), m_DiFile, 0,
                member.m_Type->m_SizeBits, member.m_Type->m_AlignBits, member.m_OffsetBits, LLVMDIFlagZero,
                BuildDebugType(*member.m_Type)));
        }
        made = m_Api.m_LlvmdiBuilderCreateStructType(m_Resources.m_Di, m_DiFile, type.m_Name.data(), type.m_Name.size(),
                                                     m_DiFile, 0, type.m_SizeBits, type.m_AlignBits, LLVMDIFlagZero,
                                                     nullptr, members.data(), static_cast<unsigned>(members.size()), 0,
                                                     nullptr, type.m_Key.data(), type.m_Key.size());
        m_DiOpen.erase(type.m_Key);
        if (const auto k_Forward = m_DiForwards.find(type.m_Key); k_Forward != m_DiForwards.end())
        {
            m_Api.m_LlvmMetadataReplaceAllUsesWith(k_Forward->second, made);
            m_DiForwards.erase(k_Forward);
        }
        break;
    }
    }
    m_DiTypes.emplace(type.m_Key, made);
    return made;
}
void LlvmSink::DebugVariable(const std::string& name, size_t line, size_t column, const Lowering::DebugType& type,
                             Lowering::Ref storage, unsigned argument, std::optional<uint64_t> derefOffset)
{
    if (!m_Resources.m_Di || m_DiScopes.empty() || m_DiKind != LLVMDWARFEmissionFull)
    {
        return;
    }
    auto* block = m_Api.m_LlvmGetInsertBlock(m_Resources.m_Builder);
    if (!block)
    {
        return;
    }
    const auto k_At = static_cast<unsigned>(line);
    auto* scope = argument ? m_DiScopes.front() : m_DiScopes.back();
    auto* described = BuildDebugType(type);
    // CodeView: an aggregate parameter not 1, 2, 4 or 8 bytes is by reference in
    // the MSVC ABI, so cdb reads a param S_LOCAL of that type as the hidden
    // pointer and dereferences our copy's bytes. Agni spills the value into a
    // frame slot: describe it as a local there.
    const bool k_Aggregate =
        type.m_Kind == Lowering::DebugType::Kind::Struct || type.m_Kind == Lowering::DebugType::Kind::Array ||
        type.m_Kind == Lowering::DebugType::Kind::Typedef || type.m_Kind == Lowering::DebugType::Kind::Forward;
    const auto k_Bits = type.m_SizeBits;
    if (m_Codeview && k_Aggregate && k_Bits != 8 && k_Bits != 16 && k_Bits != 32 && k_Bits != 64)
    {
        argument = 0;
    }
    auto* variable =
        argument ? m_Api.m_LlvmdiBuilderCreateParameterVariable(m_Resources.m_Di, scope, name.data(), name.size(),
                                                                argument, m_DiFile, k_At, described, 1, LLVMDIFlagZero)
                 : m_Api.m_LlvmdiBuilderCreateAutoVariable(m_Resources.m_Di, scope, name.data(), name.size(), m_DiFile,
                                                           k_At, described, 1, LLVMDIFlagZero, 0);
    auto* location =
        m_Api.m_LlvmdiBuilderCreateDebugLocation(m_Context, k_At, static_cast<unsigned>(column), scope, nullptr);
    LLVMMetadataRef expr = nullptr;
    if (derefOffset)
    {
        constexpr uint64_t k_DwOpDeref = 0x06;
        constexpr uint64_t k_DwOpPlusUconst = 0x23;
        if (*derefOffset == 0)
        {
            uint64_t ops[1] = {k_DwOpDeref};
            expr = m_Api.m_LlvmdiBuilderCreateExpression(m_Resources.m_Di, ops, 1);
        }
        else
        {
            uint64_t ops[3] = {k_DwOpDeref, k_DwOpPlusUconst, *derefOffset};
            expr = m_Api.m_LlvmdiBuilderCreateExpression(m_Resources.m_Di, ops, 3);
        }
    }
    else
    {
        expr = m_Api.m_LlvmdiBuilderCreateExpression(m_Resources.m_Di, nullptr, 0);
    }
    m_Api.m_LlvmdiBuilderInsertDeclareRecordAtEnd(m_Resources.m_Di, ValueOf(storage), variable, expr, location, block);
}
void LlvmSink::ApplyLocation()
{
    if (m_DiScopes.empty() || m_DiLine == 0)
    {
        return;
    }
    m_Api.m_LlvmSetCurrentDebugLocation2(
        m_Resources.m_Builder,
        m_Api.m_LlvmdiBuilderCreateDebugLocation(m_Context, m_DiLine, m_DiColumn, m_DiScopes.back(), nullptr));
}
void LlvmSink::Location(size_t line, size_t column)
{
    m_DiLine = static_cast<unsigned>(line);
    // CodeView: no columns on instruction locations (clang-cl's -gno-column-info
    // default). A column change starts a new line record, and cdb reads two
    // records of one line as an ambiguous `bp file:line` (e.g. a check's branch
    // and the `ret` both on line 4).
    m_DiColumn = m_Codeview ? 0 : static_cast<unsigned>(column);
    ApplyLocation();
}
void LlvmSink::ScopeOpen(size_t line, size_t column)
{
    if (m_DiScopes.empty())
    {
        return;
    }
    m_DiScopes.push_back(m_Api.m_LlvmdiBuilderCreateLexicalBlock(
        m_Resources.m_Di, m_DiScopes.back(), m_DiFile, static_cast<unsigned>(line), static_cast<unsigned>(column)));
    ApplyLocation();
}
void LlvmSink::ScopeClose()
{
    if (m_DiScopes.size() > 1)
    {
        m_DiScopes.pop_back();
        ApplyLocation();
    }
}

} // namespace Agni
