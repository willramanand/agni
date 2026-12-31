#include "backend/llvm/SinkCoverage.hpp"

#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Types.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "backend/llvm/LlvmApi.hpp"
#include "target/ObjectFormat.hpp"

namespace Agni
{
namespace
{
namespace Fs = std::filesystem;

constexpr uint32_t k_CovMapVersion = 6u;
constexpr uint32_t k_CounterKindRef = 1u;
constexpr uint32_t k_BranchRegionPseudoTag = 4u << 3u;
constexpr uint32_t k_LineEndColumn = 10000u;

struct SectionNames
{
    const char* m_CovMap;
    const char* m_CovFun;
    bool m_UseComdat;
};

auto SectionsForFormat(ObjectFormat format) noexcept -> SectionNames
{
    switch (format)
    {
    case ObjectFormat::Coff:
        return {".lcovmap$M", ".lcovfun$M", true};
    case ObjectFormat::Elf:
        return {"__llvm_covmap", "__llvm_covfun", true};
    case ObjectFormat::MachO:
        return {"__LLVM_COV,__llvm_covmap", "__LLVM_COV,__llvm_covfun", false};
    }
    return {"__llvm_covmap", "__llvm_covfun", true};
}

void AppendUleb128(std::vector<uint8_t>& out, uint64_t value)
{
    do
    {
        uint8_t byte = static_cast<uint8_t>(value & 0x7fu);
        value >>= 7u;
        if (value != 0u)
        {
            byte |= 0x80u;
        }
        out.push_back(byte);
    } while (value != 0u);
}

auto BytesToString(const std::vector<uint8_t>& bytes) -> std::string
{
    std::string out(bytes.size(), '\0');
    if (!bytes.empty())
    {
        std::memcpy(out.data(), bytes.data(), bytes.size());
    }
    return out;
}

auto Md5Le64(std::string_view text) noexcept -> uint64_t
{
    static constexpr std::array<uint32_t, 64> k_S = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                                     5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                                     4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                                     6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    static constexpr std::array<uint32_t, 64> k_T = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};

    uint32_t h0 = 0x67452301u;
    uint32_t h1 = 0xefcdab89u;
    uint32_t h2 = 0x98badcfeu;
    uint32_t h3 = 0x10325476u;

    const auto k_ProcessBlock = [&](const uint8_t* block) noexcept
    {
        std::array<uint32_t, 16> m{};
        for (size_t i = 0; i < 16; ++i)
        {
            const size_t k_Off = i * 4u;
            m[i] = static_cast<uint32_t>(block[k_Off]) | (static_cast<uint32_t>(block[k_Off + 1u]) << 8u) |
                   (static_cast<uint32_t>(block[k_Off + 2u]) << 16u) |
                   (static_cast<uint32_t>(block[k_Off + 3u]) << 24u);
        }
        uint32_t a = h0;
        uint32_t b = h1;
        uint32_t c = h2;
        uint32_t d = h3;
        for (uint32_t i = 0; i < 64u; ++i)
        {
            uint32_t f = 0u;
            uint32_t g = 0u;
            if (i < 16u)
            {
                f = (b & c) | ((~b) & d);
                g = i;
            }
            else if (i < 32u)
            {
                f = (d & b) | ((~d) & c);
                g = (5u * i + 1u) % 16u;
            }
            else if (i < 48u)
            {
                f = b ^ c ^ d;
                g = (3u * i + 5u) % 16u;
            }
            else
            {
                f = c ^ (b | (~d));
                g = (7u * i) % 16u;
            }
            const uint32_t k_Temp = d;
            d = c;
            c = b;
            const uint32_t k_Sum = a + f + k_T[i] + m[g];
            const uint32_t k_Shift = k_S[i];
            b = b + ((k_Sum << k_Shift) | (k_Sum >> (32u - k_Shift)));
            a = k_Temp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
    };

    size_t offset = 0;
    std::array<uint8_t, 64> chunk{};
    while (offset + 64u <= text.size())
    {
        std::memcpy(chunk.data(), text.substr(offset, 64u).data(), 64u);
        k_ProcessBlock(chunk.data());
        offset += 64u;
    }

    std::array<uint8_t, 128> tail{};
    const size_t k_Rem = text.size() - offset;
    if (k_Rem > 0u)
    {
        std::memcpy(tail.data(), text.substr(offset, k_Rem).data(), k_Rem);
    }
    tail[k_Rem] = 0x80u;
    const size_t k_PaddedLen = k_Rem < 56u ? 64u : 128u;
    const uint64_t k_BitLen = static_cast<uint64_t>(text.size()) * 8u;
    for (size_t i = 0; i < 8u; ++i)
    {
        tail[k_PaddedLen - 8u + i] = static_cast<uint8_t>((k_BitLen >> (i * 8u)) & 0xffu);
    }
    k_ProcessBlock(tail.data());
    if (k_PaddedLen == 128u)
    {
        k_ProcessBlock(tail.data() + 64u);
    }
    return static_cast<uint64_t>(h0) | (static_cast<uint64_t>(h1) << 32u);
}

auto FormatHex64Upper(uint64_t value) -> std::string
{
    static constexpr char k_Digits[] = "0123456789ABCDEF";
    std::string out(16u, '0');
    for (size_t i = 0; i < 16u; ++i)
    {
        const unsigned k_Shift = static_cast<unsigned>((15u - i) * 4u);
        out[i] = k_Digits[(value >> k_Shift) & 0xfu];
    }
    return out;
}

auto Fnv1aMix(uint64_t h, uint64_t v) noexcept -> uint64_t
{
    constexpr uint64_t k_Prime = 1099511628211ull;
    for (size_t i = 0; i < 8u; ++i)
    {
        h ^= (v >> (i * 8u)) & 0xffull;
        h *= k_Prime;
    }
    return h;
}

auto IsSkippedFunctionName(std::string_view name) noexcept -> bool
{
    if (name.empty())
    {
        return true;
    }
    return name.starts_with("llvm.") || name.starts_with("__profn_") || name.starts_with("__profc_") ||
           name.starts_with("__profd_") || name.starts_with("__covrec_") || name.starts_with("__llvm_") ||
           name.starts_with("__asan_") || name.starts_with("__tsan_") || name.starts_with("__sanitizer_") ||
           name.starts_with("__agni_rt_");
}

struct SourceLoc
{
    std::string m_Path;
    uint32_t m_Line = 0u;
    uint32_t m_Column = 0u;
};

auto ExtractSourceLoc(const LlvmApi& api, LLVMValueRef inst) -> SourceLoc
{
    LLVMMetadataRef loc = api.m_LlvmInstructionGetDebugLoc(inst);
    if (loc == nullptr)
    {
        return {};
    }
    const unsigned k_Line = api.m_LlvmdiLocationGetLine(loc);
    if (k_Line == 0u)
    {
        return {};
    }
    LLVMMetadataRef scope = api.m_LlvmdiLocationGetScope(loc);
    if (scope == nullptr)
    {
        return {};
    }
    LLVMMetadataRef file = api.m_LlvmdiScopeGetFile(scope);
    if (file == nullptr)
    {
        return {};
    }
    unsigned fnLen = 0u;
    const char* fnPtr = api.m_LlvmdiFileGetFilename(file, &fnLen);
    if (fnPtr == nullptr || fnLen == 0u)
    {
        return {};
    }
    unsigned dirLen = 0u;
    const char* dirPtr = api.m_LlvmdiFileGetDirectory(file, &dirLen);
    const std::string_view k_File(fnPtr, fnLen);
    const std::string_view k_Dir(dirPtr != nullptr ? dirPtr : "", dirLen);
    Fs::path full(k_File);
    if (!full.is_absolute() && !k_Dir.empty())
    {
        full = Fs::path(k_Dir) / full;
    }
    const unsigned k_Col = api.m_LlvmdiLocationGetColumn(loc);
    return {full.lexically_normal().string(), static_cast<uint32_t>(k_Line),
            static_cast<uint32_t>(k_Col > 0u ? k_Col : 1u)};
}

struct RegionRecord
{
    uint32_t m_FileId = 0u;
    uint32_t m_LineStart = 0u;
    uint32_t m_ColStart = 1u;
    uint32_t m_LineEnd = 0u;
    uint32_t m_ColEnd = 2u;
    uint32_t m_Counter = 0u;
    uint32_t m_FalseCounter = 0u;
    bool m_IsBranch = false;
};

struct PendingCovFun
{
    uint64_t m_NameRef = 0u;
    uint64_t m_FuncHash = 0u;
    std::vector<uint8_t> m_EncodedData;
};

struct PendingEdgeSplit
{
    LLVMBasicBlockRef m_SrcBlock = nullptr;
    LLVMValueRef m_Terminator = nullptr;
    unsigned m_SuccIndex = 0u;
    LLVMBasicBlockRef m_SuccBlock = nullptr;
    uint32_t m_CounterIndex = 0u;
};

void EmitIncrement(const LlvmApi& api, LLVMBuilderRef builder, LLVMValueRef intrinFn, LLVMTypeRef intrinTy,
                   LLVMValueRef profnGlobal, LLVMTypeRef i64Ty, LLVMTypeRef i32Ty, uint64_t funcHash,
                   uint32_t numCounters, uint32_t counterIndex)
{
    LLVMValueRef args[4] = {
        profnGlobal,
        api.m_LlvmConstInt(i64Ty, funcHash, 0),
        api.m_LlvmConstInt(i32Ty, numCounters, 0),
        api.m_LlvmConstInt(i32Ty, counterIndex, 0),
    };
    api.m_LlvmBuildCall2(builder, intrinTy, intrinFn, args, 4u, "");
}

void AppendToLlvmUsed(const LlvmApi& api, LLVMModuleRef module, LLVMContextRef ctx,
                      const std::vector<LLVMValueRef>& additions)
{
    if (additions.empty())
    {
        return;
    }
    LLVMTypeRef ptrTy = api.m_LlvmPointerTypeInContext(ctx, 0u);
    std::vector<LLVMValueRef> elems;
    if (LLVMValueRef existing = api.m_LlvmGetNamedGlobal(module, "llvm.used"); existing != nullptr)
    {
        if (LLVMValueRef init = api.m_LlvmGetInitializer(existing); init != nullptr)
        {
            const int k_RawCount = api.m_LlvmGetNumOperands(init);
            if (k_RawCount > 0)
            {
                const unsigned k_Count = static_cast<unsigned>(k_RawCount);
                elems.reserve(static_cast<size_t>(k_Count) + additions.size());
                for (unsigned i = 0u; i < k_Count; ++i)
                {
                    elems.push_back(api.m_LlvmGetOperand(init, i));
                }
            }
        }
        api.m_LlvmDeleteGlobal(existing);
    }
    for (LLVMValueRef g : additions)
    {
        elems.push_back(g);
    }
    LLVMTypeRef arrTy = api.m_LlvmArrayType2(ptrTy, static_cast<uint64_t>(elems.size()));
    LLVMValueRef usedGlobal = api.m_LlvmAddGlobal(module, arrTy, "llvm.used");
    api.m_LlvmSetInitializer(usedGlobal,
                             api.m_LlvmConstArray2(ptrTy, elems.data(), static_cast<uint64_t>(elems.size())));
    api.m_LlvmSetLinkage(usedGlobal, LLVMAppendingLinkage);
    api.m_LlvmSetSection(usedGlobal, "llvm.metadata");
}

} // namespace

auto EmitSourceCoverageMapping(const LlvmApi& api, LLVMModuleRef module, ObjectFormat format) -> std::string
{
    if (module == nullptr)
    {
        return {};
    }
    constexpr std::string_view k_IntrinName = "llvm.instrprof.increment";
    const unsigned k_IntrinId = api.m_LlvmLookupIntrinsicId(k_IntrinName.data(), k_IntrinName.size());
    if (k_IntrinId == 0u)
    {
        return "missing llvm.instrprof.increment intrinsic";
    }
    LLVMValueRef intrinFn = api.m_LlvmGetIntrinsicDeclaration(module, k_IntrinId, nullptr, 0u);
    if (intrinFn == nullptr)
    {
        return "failed to declare llvm.instrprof.increment intrinsic";
    }
    LLVMTypeRef intrinTy = api.m_LlvmGlobalGetValueType(intrinFn);
    LLVMContextRef ctx = api.m_LlvmGetModuleContext(module);
    LLVMTypeRef i8Ty = api.m_LlvmIntTypeInContext(ctx, 8u);
    LLVMTypeRef i32Ty = api.m_LlvmInt32TypeInContext(ctx);
    LLVMTypeRef i64Ty = api.m_LlvmIntTypeInContext(ctx, 64u);
    LLVMBuilderRef builder = api.m_LlvmCreateBuilderInContext(ctx);
    if (builder == nullptr)
    {
        return "failed to create LLVM builder for coverage mapping";
    }

    size_t modIdLen = 0u;
    const char* modIdPtr = api.m_LlvmGetModuleIdentifier(module, &modIdLen);
    const std::string k_ModuleId(modIdPtr != nullptr ? modIdPtr : "", modIdLen);

    // Module-level filenames table. Slot 0 is empty base dir so full paths in slots 1..N stay verbatim.
    std::vector<std::string> filenames;
    filenames.emplace_back("");
    std::unordered_map<std::string, uint32_t> fileToId;
    const auto k_InternFile = [&](const std::string& path) -> uint32_t
    {
        const auto k_It = fileToId.find(path);
        if (k_It != fileToId.end())
        {
            return k_It->second;
        }
        const uint32_t k_Id = static_cast<uint32_t>(filenames.size());
        filenames.push_back(path);
        fileToId.emplace(path, k_Id);
        return k_Id;
    };

    std::unordered_set<uint64_t> emittedNameRefs;
    std::vector<PendingCovFun> pendingCovFuns;
    std::vector<LLVMValueRef> usedGlobals;

    for (LLVMValueRef fn = api.m_LlvmGetFirstFunction(module); fn != nullptr; fn = api.m_LlvmGetNextFunction(fn))
    {
        if (api.m_LlvmIsDeclaration(fn) != 0)
        {
            continue;
        }
        if (api.m_LlvmGetSubprogram(fn) == nullptr)
        {
            continue;
        }
        size_t fnNameLen = 0u;
        const char* fnNamePtr = api.m_LlvmGetValueName2(fn, &fnNameLen);
        const std::string_view k_FnName(fnNamePtr != nullptr ? fnNamePtr : "", fnNameLen);
        if (IsSkippedFunctionName(k_FnName))
        {
            continue;
        }
        const LLVMLinkage k_Linkage = api.m_LlvmGetLinkage(fn);
        const bool k_IsLocal = (k_Linkage == LLVMInternalLinkage || k_Linkage == LLVMPrivateLinkage);
        const std::string k_ProfName = k_IsLocal ? (k_ModuleId + ":" + std::string(k_FnName)) : std::string(k_FnName);
        const uint64_t k_NameRef = Md5Le64(k_ProfName);
        if (!emittedNameRefs.insert(k_NameRef).second)
        {
            continue;
        }

        std::vector<LLVMBasicBlockRef> blocks;
        for (LLVMBasicBlockRef bb = api.m_LlvmGetFirstBasicBlock(fn); bb != nullptr;
             bb = api.m_LlvmGetNextBasicBlock(bb))
        {
            blocks.push_back(bb);
        }
        if (blocks.empty())
        {
            continue;
        }
        LLVMBasicBlockRef entryBB = api.m_LlvmGetEntryBasicBlock(fn);

        // Compute predecessor edge count for every basic block in this function.
        std::unordered_map<LLVMBasicBlockRef, uint32_t> edgeCountTo;
        for (LLVMBasicBlockRef bb : blocks)
        {
            LLVMValueRef term = api.m_LlvmGetBasicBlockTerminator(bb);
            if (term == nullptr)
            {
                continue;
            }
            const unsigned k_NumSucc = api.m_LlvmGetNumSuccessors(term);
            for (unsigned s = 0u; s < k_NumSucc; ++s)
            {
                LLVMBasicBlockRef succ = api.m_LlvmGetSuccessor(term, s);
                if (succ != nullptr)
                {
                    ++edgeCountTo[succ];
                }
            }
        }

        // Collect per-block executable source lines and assign block counters.
        std::unordered_map<LLVMBasicBlockRef, uint32_t> blockCounter;
        std::vector<RegionRecord> regions;
        uint32_t nextCounter = 0u;
        const auto k_GetOrAssignBlockCounter = [&](LLVMBasicBlockRef bb) -> uint32_t
        {
            const auto k_It = blockCounter.find(bb);
            if (k_It != blockCounter.end())
            {
                return k_It->second;
            }
            const uint32_t k_Idx = nextCounter++;
            blockCounter.emplace(bb, k_Idx);
            return k_Idx;
        };

        struct BlockLineSpan
        {
            uint32_t m_MinCol = 0u;
            uint32_t m_MaxCol = 0u;
        };
        bool hasAnyCodeRegion = false;
        for (LLVMBasicBlockRef bb : blocks)
        {
            std::map<std::pair<uint32_t, uint32_t>, BlockLineSpan> linesInBlock;
            std::map<std::pair<uint32_t, uint32_t>, BlockLineSpan> fallbackLines;
            for (LLVMValueRef inst = api.m_LlvmGetFirstInstruction(bb); inst != nullptr;
                 inst = api.m_LlvmGetNextInstruction(inst))
            {
                const SourceLoc k_Loc = ExtractSourceLoc(api, inst);
                if (k_Loc.m_Line == 0u || k_Loc.m_Path.empty())
                {
                    continue;
                }
                const uint32_t k_Fid = k_InternFile(k_Loc.m_Path);
                const auto k_Key = std::make_pair(k_Fid, k_Loc.m_Line);
                const LLVMOpcode k_Op = api.m_LlvmGetInstructionOpcode(inst);
                auto& fb = fallbackLines[k_Key];
                if (fb.m_MinCol == 0u || k_Loc.m_Column < fb.m_MinCol)
                {
                    fb.m_MinCol = k_Loc.m_Column;
                }
                fb.m_MaxCol = std::max(fb.m_MaxCol, k_Loc.m_Column);
                if (k_Op != LLVMPHI && k_Op != LLVMAlloca)
                {
                    auto& span = linesInBlock[k_Key];
                    if (span.m_MinCol == 0u || k_Loc.m_Column < span.m_MinCol)
                    {
                        span.m_MinCol = k_Loc.m_Column;
                    }
                    span.m_MaxCol = std::max(span.m_MaxCol, k_Loc.m_Column);
                }
            }
            const auto& chosen = linesInBlock.empty() ? fallbackLines : linesInBlock;
            if (!chosen.empty())
            {
                const uint32_t k_Ctr = k_GetOrAssignBlockCounter(bb);
                for (const auto& [k_FileLine, k_Span] : chosen)
                {
                    RegionRecord reg;
                    reg.m_FileId = k_FileLine.first;
                    reg.m_LineStart = k_FileLine.second;
                    reg.m_LineEnd = k_FileLine.second;
                    reg.m_ColStart = 1u;
                    reg.m_ColEnd = std::max(k_LineEndColumn, k_Span.m_MaxCol + 1u);
                    reg.m_Counter = k_Ctr;
                    reg.m_IsBranch = false;
                    regions.push_back(reg);
                    hasAnyCodeRegion = true;
                }
            }
        }
        if (!hasAnyCodeRegion)
        {
            continue;
        }

        // Collect conditional branch regions and queue critical-edge splits.
        std::vector<PendingEdgeSplit> edgeSplits;
        for (LLVMBasicBlockRef bb : blocks)
        {
            LLVMValueRef term = api.m_LlvmGetBasicBlockTerminator(bb);
            if (term == nullptr)
            {
                continue;
            }
            const LLVMOpcode k_TermOp = api.m_LlvmGetInstructionOpcode(term);
            if (k_TermOp != LLVMCondBr || api.m_LlvmIsConditional(term) == 0)
            {
                continue;
            }
            const SourceLoc k_TermLoc = ExtractSourceLoc(api, term);
            if (k_TermLoc.m_Line == 0u || k_TermLoc.m_Path.empty())
            {
                continue;
            }
            const uint32_t k_Fid = k_InternFile(k_TermLoc.m_Path);
            LLVMBasicBlockRef trueBB = api.m_LlvmGetSuccessor(term, 0u);
            LLVMBasicBlockRef falseBB = api.m_LlvmGetSuccessor(term, 1u);
            if (trueBB == nullptr || falseBB == nullptr)
            {
                continue;
            }
            const bool k_SameSucc = (trueBB == falseBB);
            const auto k_CounterForEdge = [&](unsigned succIdx, LLVMBasicBlockRef succBB) -> uint32_t
            {
                const auto k_EdgeIt = edgeCountTo.find(succBB);
                const uint32_t k_Preds = k_EdgeIt != edgeCountTo.end() ? k_EdgeIt->second : 0u;
                if ((k_Preds <= 1u && !k_SameSucc) || succBB == entryBB)
                {
                    return k_GetOrAssignBlockCounter(succBB);
                }
                const uint32_t k_EdgeCtr = nextCounter++;
                edgeSplits.push_back({bb, term, succIdx, succBB, k_EdgeCtr});
                return k_EdgeCtr;
            };
            const uint32_t k_TrueCtr = k_CounterForEdge(0u, trueBB);
            const uint32_t k_FalseCtr = k_CounterForEdge(1u, falseBB);
            RegionRecord brReg;
            brReg.m_FileId = k_Fid;
            brReg.m_LineStart = k_TermLoc.m_Line;
            brReg.m_LineEnd = k_TermLoc.m_Line;
            brReg.m_ColStart = std::max(1u, k_TermLoc.m_Column);
            brReg.m_ColEnd = brReg.m_ColStart + 1u;
            brReg.m_Counter = k_TrueCtr;
            brReg.m_FalseCounter = k_FalseCtr;
            brReg.m_IsBranch = true;
            regions.push_back(brReg);
        }

        if (nextCounter == 0u)
        {
            continue;
        }

        // Compute deterministic function hash matching the instrumented layout.
        uint64_t funcHash = 14695981039346656037ull;
        funcHash = Fnv1aMix(funcHash, k_NameRef);
        funcHash = Fnv1aMix(funcHash, nextCounter);
        for (const auto& reg : regions)
        {
            funcHash = Fnv1aMix(funcHash, reg.m_FileId);
            funcHash = Fnv1aMix(funcHash, reg.m_LineStart);
            funcHash = Fnv1aMix(funcHash, reg.m_Counter);
            funcHash = Fnv1aMix(funcHash, reg.m_IsBranch ? 1u : 0u);
        }
        if (funcHash == 0u)
        {
            funcHash = 1u;
        }

        // Create @__profn_<profName> global (instrprof lowers it into __llvm_prf_names).
        LLVMTypeRef nameArrTy = api.m_LlvmArrayType2(i8Ty, static_cast<uint64_t>(k_ProfName.size()));
        const std::string k_ProfnSymbol = "__profn_" + k_ProfName;
        LLVMValueRef profnGlobal = api.m_LlvmAddGlobal(module, nameArrTy, k_ProfnSymbol.c_str());
        api.m_LlvmSetInitializer(profnGlobal,
                                 api.m_LlvmConstStringInContext2(ctx, k_ProfName.data(), k_ProfName.size(), 1));
        api.m_LlvmSetGlobalConstant(profnGlobal, 1);
        api.m_LlvmSetLinkage(profnGlobal, LLVMPrivateLinkage);

        // Execute critical-edge splits and rewrite PHIs in affected successors.
        if (!edgeSplits.empty())
        {
            std::map<std::pair<LLVMBasicBlockRef, LLVMBasicBlockRef>, std::vector<LLVMBasicBlockRef>> splitMap;
            std::set<LLVMBasicBlockRef> touchedSuccs;
            for (const auto& sp : edgeSplits)
            {
                LLVMBasicBlockRef edgeBB = api.m_LlvmInsertBasicBlockInContext(ctx, sp.m_SuccBlock, "cov.edge");
                api.m_LlvmPositionBuilderAtEnd(builder, edgeBB);
                EmitIncrement(api, builder, intrinFn, intrinTy, profnGlobal, i64Ty, i32Ty, funcHash, nextCounter,
                              sp.m_CounterIndex);
                api.m_LlvmBuildBr(builder, sp.m_SuccBlock);
                api.m_LlvmSetSuccessor(sp.m_Terminator, sp.m_SuccIndex, edgeBB);
                splitMap[{sp.m_SuccBlock, sp.m_SrcBlock}].push_back(edgeBB);
                touchedSuccs.insert(sp.m_SuccBlock);
            }
            for (LLVMBasicBlockRef succBB : touchedSuccs)
            {
                std::vector<LLVMValueRef> phis;
                for (LLVMValueRef inst = api.m_LlvmGetFirstInstruction(succBB); inst != nullptr;
                     inst = api.m_LlvmGetNextInstruction(inst))
                {
                    if (api.m_LlvmGetInstructionOpcode(inst) != LLVMPHI)
                    {
                        break;
                    }
                    phis.push_back(inst);
                }
                for (LLVMValueRef phi : phis)
                {
                    const unsigned k_IncomingCount = api.m_LlvmCountIncoming(phi);
                    std::vector<LLVMValueRef> newVals;
                    std::vector<LLVMBasicBlockRef> newBBs;
                    newVals.reserve(k_IncomingCount);
                    newBBs.reserve(k_IncomingCount);
                    std::map<LLVMBasicBlockRef, size_t> nextEdgeIndex;
                    for (unsigned i = 0u; i < k_IncomingCount; ++i)
                    {
                        LLVMValueRef inVal = api.m_LlvmGetIncomingValue(phi, i);
                        LLVMBasicBlockRef inBB = api.m_LlvmGetIncomingBlock(phi, i);
                        const auto k_It = splitMap.find({succBB, inBB});
                        if (k_It != splitMap.end())
                        {
                            size_t& edgeIdx = nextEdgeIndex[inBB];
                            if (edgeIdx < k_It->second.size())
                            {
                                newVals.push_back(inVal);
                                newBBs.push_back(k_It->second[edgeIdx++]);
                                continue;
                            }
                        }
                        newVals.push_back(inVal);
                        newBBs.push_back(inBB);
                    }
                    api.m_LlvmPositionBuilderBefore(builder, phi);
                    LLVMValueRef newPhi = api.m_LlvmBuildPhi(builder, api.m_LlvmTypeOf(phi), "");
                    api.m_LlvmAddIncoming(newPhi, newVals.data(), newBBs.data(), static_cast<unsigned>(newVals.size()));
                    api.m_LlvmReplaceAllUsesWith(phi, newPhi);
                    api.m_LlvmInstructionEraseFromParent(phi);
                }
            }
        }

        // Insert block-entry counter increments after leading PHIs (and allocas in entry).
        for (LLVMBasicBlockRef bb : blocks)
        {
            const auto k_It = blockCounter.find(bb);
            if (k_It == blockCounter.end())
            {
                continue;
            }
            const bool k_IsEntry = (bb == entryBB);
            LLVMValueRef insertBefore = api.m_LlvmGetFirstInstruction(bb);
            while (insertBefore != nullptr)
            {
                const LLVMOpcode k_Op = api.m_LlvmGetInstructionOpcode(insertBefore);
                if (k_Op == LLVMPHI || (k_IsEntry && k_Op == LLVMAlloca))
                {
                    insertBefore = api.m_LlvmGetNextInstruction(insertBefore);
                    continue;
                }
                break;
            }
            if (insertBefore != nullptr)
            {
                api.m_LlvmPositionBuilderBefore(builder, insertBefore);
            }
            else
            {
                api.m_LlvmPositionBuilderAtEnd(builder, bb);
            }
            EmitIncrement(api, builder, intrinFn, intrinTy, profnGlobal, i64Ty, i32Ty, funcHash, nextCounter,
                          k_It->second);
        }

        // Group regions by virtual file ID (preserving order) and encode CovMap v6 payload.
        std::vector<uint32_t> fileIds;
        std::unordered_map<uint32_t, std::vector<RegionRecord>> byFile;
        for (const auto& reg : regions)
        {
            if (!byFile.contains(reg.m_FileId))
            {
                fileIds.push_back(reg.m_FileId);
            }
            byFile[reg.m_FileId].push_back(reg);
        }

        std::vector<uint8_t> encoded;
        AppendUleb128(encoded, fileIds.size());
        for (const uint32_t k_Fid : fileIds)
        {
            AppendUleb128(encoded, k_Fid);
        }
        AppendUleb128(encoded, 0u); // zero counter expressions
        for (const uint32_t k_Fid : fileIds)
        {
            auto& list = byFile[k_Fid];
            std::sort(list.begin(), list.end(),
                      [](const RegionRecord& a, const RegionRecord& b)
                      {
                          if (a.m_LineStart != b.m_LineStart)
                          {
                              return a.m_LineStart < b.m_LineStart;
                          }
                          if (a.m_ColStart != b.m_ColStart)
                          {
                              return a.m_ColStart < b.m_ColStart;
                          }
                          if (a.m_LineEnd != b.m_LineEnd)
                          {
                              return a.m_LineEnd < b.m_LineEnd;
                          }
                          if (a.m_ColEnd != b.m_ColEnd)
                          {
                              return a.m_ColEnd < b.m_ColEnd;
                          }
                          return static_cast<int>(a.m_IsBranch) < static_cast<int>(b.m_IsBranch);
                      });
            AppendUleb128(encoded, list.size());
            uint32_t prevLine = 0u;
            for (const auto& reg : list)
            {
                if (reg.m_IsBranch)
                {
                    AppendUleb128(encoded, k_BranchRegionPseudoTag);
                    AppendUleb128(encoded, (static_cast<uint64_t>(reg.m_Counter) << 2u) | k_CounterKindRef);
                    AppendUleb128(encoded, (static_cast<uint64_t>(reg.m_FalseCounter) << 2u) | k_CounterKindRef);
                }
                else
                {
                    AppendUleb128(encoded, (static_cast<uint64_t>(reg.m_Counter) << 2u) | k_CounterKindRef);
                }
                const uint32_t k_LineDelta = reg.m_LineStart - prevLine;
                prevLine = reg.m_LineStart;
                AppendUleb128(encoded, k_LineDelta);
                AppendUleb128(encoded, reg.m_ColStart);
                AppendUleb128(encoded, reg.m_LineEnd - reg.m_LineStart);
                AppendUleb128(encoded, reg.m_ColEnd);
            }
        }

        pendingCovFuns.push_back({k_NameRef, funcHash, std::move(encoded)});
    }

    api.m_LlvmDisposeBuilder(builder);

    if (pendingCovFuns.empty())
    {
        return {};
    }

    const SectionNames k_Sections = SectionsForFormat(format);

    // Encode uncompressed CovMap v6 filenames payload:
    //   ULEB128(NumFilenames), ULEB128(UncompressedLen), ULEB128(0 = uncompressed), RawBytes
    std::vector<uint8_t> rawNames;
    for (const auto& name : filenames)
    {
        AppendUleb128(rawNames, name.size());
        rawNames.insert(rawNames.end(), name.begin(), name.end());
    }
    std::vector<uint8_t> filenamesPayload;
    AppendUleb128(filenamesPayload, filenames.size());
    AppendUleb128(filenamesPayload, rawNames.size());
    AppendUleb128(filenamesPayload, 0u);
    filenamesPayload.insert(filenamesPayload.end(), rawNames.begin(), rawNames.end());

    const std::string k_FilenamesBytes = BytesToString(filenamesPayload);
    const uint64_t k_FilenamesRef = Md5Le64(k_FilenamesBytes);

    // Emit @__covrec_<HEX16>u globals in __llvm_covfun / .lcovfun$M.
    for (const auto& cf : pendingCovFuns)
    {
        LLVMTypeRef dataArrTy = api.m_LlvmArrayType2(i8Ty, static_cast<uint64_t>(cf.m_EncodedData.size()));
        LLVMTypeRef fieldTys[5] = {i64Ty, i32Ty, i64Ty, i64Ty, dataArrTy};
        LLVMTypeRef recTy = api.m_LlvmStructTypeInContext(ctx, fieldTys, 5u, 1);

        const std::string k_EncodedBytes = BytesToString(cf.m_EncodedData);
        LLVMValueRef fields[5] = {
            api.m_LlvmConstInt(i64Ty, cf.m_NameRef, 0),
            api.m_LlvmConstInt(i32Ty, static_cast<uint64_t>(cf.m_EncodedData.size()), 0),
            api.m_LlvmConstInt(i64Ty, cf.m_FuncHash, 0),
            api.m_LlvmConstInt(i64Ty, k_FilenamesRef, 0),
            api.m_LlvmConstStringInContext2(ctx, k_EncodedBytes.data(), k_EncodedBytes.size(), 1),
        };
        const std::string k_SymName = "__covrec_" + FormatHex64Upper(cf.m_NameRef) + "u";
        LLVMValueRef covFun = api.m_LlvmAddGlobal(module, recTy, k_SymName.c_str());
        api.m_LlvmSetInitializer(covFun, api.m_LlvmConstStructInContext(ctx, fields, 5u, 1));
        api.m_LlvmSetGlobalConstant(covFun, 1);
        api.m_LlvmSetSection(covFun, k_Sections.m_CovFun);
        api.m_LlvmSetAlignment(covFun, 8u);
        if (k_Sections.m_UseComdat)
        {
            api.m_LlvmSetLinkage(covFun, LLVMLinkOnceODRLinkage);
            api.m_LlvmSetVisibility(covFun, LLVMHiddenVisibility);
            LLVMComdatRef comdat = api.m_LlvmGetOrInsertComdat(module, k_SymName.c_str());
            api.m_LlvmSetComdatSelectionKind(comdat, LLVMAnyComdatSelectionKind);
            api.m_LlvmSetComdat(covFun, comdat);
        }
        else
        {
            api.m_LlvmSetLinkage(covFun, LLVMPrivateLinkage);
        }
        usedGlobals.push_back(covFun);
    }

    // Emit @__llvm_coverage_mapping header + filenames payload in __llvm_covmap / .lcovmap$M.
    LLVMTypeRef hdrFields[4] = {i32Ty, i32Ty, i32Ty, i32Ty};
    LLVMTypeRef hdrTy = api.m_LlvmStructTypeInContext(ctx, hdrFields, 4u, 0);
    LLVMTypeRef payloadArrTy = api.m_LlvmArrayType2(i8Ty, static_cast<uint64_t>(filenamesPayload.size()));
    LLVMTypeRef mapFields[2] = {hdrTy, payloadArrTy};
    LLVMTypeRef mapTy = api.m_LlvmStructTypeInContext(ctx, mapFields, 2u, 0);

    LLVMValueRef hdrVals[4] = {
        api.m_LlvmConstInt(i32Ty, 0u, 0),
        api.m_LlvmConstInt(i32Ty, static_cast<uint64_t>(filenamesPayload.size()), 0),
        api.m_LlvmConstInt(i32Ty, 0u, 0),
        api.m_LlvmConstInt(i32Ty, k_CovMapVersion, 0),
    };
    LLVMValueRef mapVals[2] = {
        api.m_LlvmConstStructInContext(ctx, hdrVals, 4u, 0),
        api.m_LlvmConstStringInContext2(ctx, k_FilenamesBytes.data(), k_FilenamesBytes.size(), 1),
    };
    LLVMValueRef covMap = api.m_LlvmAddGlobal(module, mapTy, "__llvm_coverage_mapping");
    api.m_LlvmSetInitializer(covMap, api.m_LlvmConstStructInContext(ctx, mapVals, 2u, 0));
    api.m_LlvmSetGlobalConstant(covMap, 1);
    api.m_LlvmSetLinkage(covMap, LLVMPrivateLinkage);
    api.m_LlvmSetSection(covMap, k_Sections.m_CovMap);
    api.m_LlvmSetAlignment(covMap, 8u);
    usedGlobals.push_back(covMap);

    AppendToLlvmUsed(api, module, ctx, usedGlobals);
    return {};
}
} // namespace Agni
