#include "backend/llvm/Emit.hpp"

#include <llvm-c/Analysis.h>
#include <llvm-c/Comdat.h>
#include <llvm-c/Core.h>
#include <llvm-c/Error.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Types.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <ratio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/ModuleSections.hpp"
#include "backend/llvm/Optimization.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/SinkCoverage.hpp"
#include "backend/llvm/TargetPool.hpp"
#include "backend/llvm/Targets.hpp"
#include "platform/Crash.hpp"
#include "platform/Environment.hpp"
#include "support/ToolName.hpp"
#include "target/ObjectFormat.hpp"

namespace Agni
{

namespace
{
struct HostCpuInfo
{
    std::string m_Name;
    std::string m_Features;
};
auto GetHostCpuInfo() -> const HostCpuInfo&
{
    static const HostCpuInfo k_Info = []
    {
        HostCpuInfo info;
        ReadLlvmHostCpu(info.m_Name, info.m_Features);
        return info;
    }();
    return k_Info;
}
struct LlvmEmitState
{
    std::mutex m_ClOptionsMutex;
    std::mutex m_PgoProfileMutex;
    std::string m_PgoProfileFile;
    std::string m_PgoProfileArg;
};

auto EmitState() -> LlvmEmitState&
{
    static LlvmEmitState sState;
    return sState;
}

void ParseLlvmClOptionsLocked(const LlvmApi& api, int argc, const char* const* argv)
{
    const std::scoped_lock k_Lock(EmitState().m_ClOptionsMutex);
    api.m_LlvmParseCommandLineOptions(argc, argv, nullptr);
}

auto InitializePgoProfileFile(const LlvmApi& api, const std::string& path) -> std::string
{
    auto& state = EmitState();
    const std::scoped_lock k_Lock(state.m_PgoProfileMutex);
    if (state.m_PgoProfileFile.empty())
    {
        if (path.empty())
        {
            return "PGO use requires a non-empty profile path";
        }
        state.m_PgoProfileArg = "-pgo-test-profile-file=" + path;
        const char* const k_Arguments[] = {k_ToolName.data(), state.m_PgoProfileArg.c_str()};
        ParseLlvmClOptionsLocked(api, static_cast<int>(std::size(k_Arguments)), k_Arguments);
        state.m_PgoProfileFile = path;
        return {};
    }
    if (state.m_PgoProfileFile != path)
    {
        return "conflicting PGO profile paths in one process";
    }
    return {};
}

void AddPgoProfileFilenameGlobal(const LlvmApi& api, LLVMModuleRef module, ObjectFormat format,
                                 const std::string& pgoDir)
{
    if (api.m_LlvmGetNamedGlobal(module, "__llvm_profile_filename"))
    {
        return;
    }
    std::string pattern = pgoDir;
    for (char& ch : pattern)
    {
        if (ch == '\\')
        {
            ch = '/';
        }
    }
    if (!pattern.empty() && pattern.back() != '/')
    {
        pattern.push_back('/');
    }
    pattern += "default_%m_%p.profraw";
    LLVMContextRef context = api.m_LlvmGetModuleContext(module);
    LLVMTypeRef i8 = api.m_LlvmIntTypeInContext(context, 8);
    LLVMTypeRef arrayType = api.m_LlvmArrayType2(i8, pattern.size() + 1);
    LLVMValueRef init = api.m_LlvmConstStringInContext2(context, pattern.data(), pattern.size(), 0);
    LLVMValueRef global = api.m_LlvmAddGlobal(module, arrayType, "__llvm_profile_filename");
    api.m_LlvmSetInitializer(global, init);
    api.m_LlvmSetGlobalConstant(global, 1);
    api.m_LlvmSetLinkage(global, LLVMLinkOnceODRLinkage);
    api.m_LlvmSetVisibility(global, LLVMHiddenVisibility);
    if (format == ObjectFormat::Coff || format == ObjectFormat::Elf)
    {
        LLVMComdatRef comdat = api.m_LlvmGetOrInsertComdat(module, "__llvm_profile_filename");
        api.m_LlvmSetComdatSelectionKind(comdat, LLVMAnyComdatSelectionKind);
        api.m_LlvmSetComdat(global, comdat);
    }
    // Pin in llvm.used so GlobalDCE in default<Ox> and linker GC keep the symbol.
    LLVMTypeRef ptrType = api.m_LlvmPointerTypeInContext(context, 0);
    std::vector<LLVMValueRef> used;
    if (LLVMValueRef old = api.m_LlvmGetNamedGlobal(module, "llvm.used"))
    {
        if (LLVMValueRef oldInit = api.m_LlvmGetInitializer(old))
        {
            const int k_Count = api.m_LlvmGetNumOperands(oldInit);
            for (int i = 0; i < k_Count; ++i)
            {
                used.push_back(api.m_LlvmGetOperand(oldInit, static_cast<unsigned>(i)));
            }
        }
        api.m_LlvmDeleteGlobal(old);
    }
    used.push_back(global);
    LLVMTypeRef usedType = api.m_LlvmArrayType2(ptrType, used.size());
    LLVMValueRef usedGlobal = api.m_LlvmAddGlobal(module, usedType, "llvm.used");
    api.m_LlvmSetInitializer(usedGlobal, api.m_LlvmConstArray2(ptrType, used.data(), used.size()));
    api.m_LlvmSetLinkage(usedGlobal, LLVMAppendingLinkage);
    api.m_LlvmSetSection(usedGlobal, "llvm.metadata");
}

void InitializeLlvmTimePasses(const LlvmApi& api)
{
    const auto k_TimePasses = TryEnvironmentValue("AGNI_INTERNAL_LLVM_TIME_PASSES");
    if (!k_TimePasses || *k_TimePasses != "1")
    {
        return;
    }
    static std::once_flag once;
    std::call_once(once,
                   [&api]
                   {
                       static const char* const k_Arguments[] = {k_ToolName.data(), "-time-passes"};
                       ParseLlvmClOptionsLocked(api, static_cast<int>(std::size(k_Arguments)), k_Arguments);
                   });
}
void InitializeCoffAsanOptions(const LlvmApi& api)
{
    static std::once_flag once;
    std::call_once(once,
                   [&api]
                   {
                       // COFF has no weak non-COMDAT symbols for ASan's `__odr_asan_gen_*`
                       // indicators, so multi-CGU `linkonce_odr` COMDAT vtables (`agni_vt$*`)
                       // would fail linking with duplicate ODR indicator symbols unless ODR
                       // indicators are disabled for COFF ASan builds.
                       static const char* const k_Arguments[] = {k_ToolName.data(), "-asan-use-odr-indicator=0"};
                       ParseLlvmClOptionsLocked(api, static_cast<int>(std::size(k_Arguments)), k_Arguments);
                   });
}
void InitializeLlvmRemarks(const LlvmApi& api)
{
    static std::once_flag once;
    std::call_once(once,
                   [&api]
                   {
                       static const char* const k_Arguments[] = {
                           k_ToolName.data(),
                           "-pass-remarks=inline|loop-vectorize|slp-vectorizer",
                           "-pass-remarks-missed=inline|loop-vectorize|slp-vectorizer",
                           "-pass-remarks-analysis=inline|loop-vectorize|slp-vectorizer",
                       };
                       ParseLlvmClOptionsLocked(api, static_cast<int>(std::size(k_Arguments)), k_Arguments);
                   });
}

auto IsAsciiAlpha(char ch) noexcept -> bool
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

auto IsAsciiAlnum(char ch) noexcept -> bool
{
    return IsAsciiAlpha(ch) || (ch >= '0' && ch <= '9');
}

auto AsciiLower(char ch) noexcept -> unsigned char
{
    auto byte = static_cast<unsigned char>(ch);
    if (byte >= 'A' && byte <= 'Z')
    {
        byte = static_cast<unsigned char>(byte + ('a' - 'A'));
    }
    return byte;
}

auto FindAsciiNoCase(std::string_view haystack, std::string_view needle, std::size_t from = 0) noexcept -> std::size_t
{
    if (needle.empty())
    {
        return from <= haystack.size() ? from : std::string_view::npos;
    }
    if (from > haystack.size() || haystack.size() - from < needle.size())
    {
        return std::string_view::npos;
    }
    const std::size_t k_Limit = haystack.size() - needle.size();
    for (std::size_t i = from; i <= k_Limit; ++i)
    {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j)
        {
            if (AsciiLower(haystack[i + j]) != AsciiLower(needle[j]))
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            return i;
        }
    }
    return std::string_view::npos;
}

auto ContainsAsciiNoCase(std::string_view haystack, std::string_view needle) noexcept -> bool
{
    return FindAsciiNoCase(haystack, needle) != std::string_view::npos;
}

auto EndsWithAsciiNoCase(std::string_view text, std::string_view suffix) noexcept -> bool
{
    return text.size() >= suffix.size() && FindAsciiNoCase(text.substr(text.size() - suffix.size()), suffix) == 0;
}

// Removes quoted symbol names (`'...'`) and unquoted inline callee/caller tokens
// so pass and decision classification inspect remark prose rather than identifiers.
auto SanitizeRemarkText(std::string_view message) -> std::string
{
    constexpr char k_Placeholder = '\x01';
    std::string out;
    out.reserve(message.size());
    for (std::size_t i = 0; i < message.size();)
    {
        const char k_Ch = message[i];
        if (k_Ch == '\'' && (i == 0 || !IsAsciiAlpha(message[i - 1])))
        {
            std::size_t close = std::string_view::npos;
            for (std::size_t j = i + 1; j < message.size(); ++j)
            {
                if (message[j] == '\'' && (j + 1 >= message.size() || !IsAsciiAlnum(message[j + 1])))
                {
                    close = j;
                    break;
                }
            }
            if (close != std::string_view::npos)
            {
                out.push_back(k_Placeholder);
                i = close + 1;
                continue;
            }
        }
        out.push_back(k_Ch);
        ++i;
    }

    const std::size_t k_Inlined = FindAsciiNoCase(out, "inlined into ");
    if (k_Inlined != std::string_view::npos)
    {
        std::size_t callerStart = k_Inlined + std::string_view("inlined into ").size();
        while (callerStart < out.size() && (out[callerStart] == ' ' || out[callerStart] == '\t'))
        {
            ++callerStart;
        }
        if (callerStart < out.size() && out[callerStart] != k_Placeholder)
        {
            std::size_t callerEnd = callerStart;
            while (callerEnd < out.size())
            {
                const char k_C = out[callerEnd];
                if (k_C == ' ' || k_C == '\t' || k_C == '\r' || k_C == '\n' || k_C == ',' || k_C == ';' || k_C == ':' ||
                    k_C == '(' || k_C == ')')
                {
                    break;
                }
                ++callerEnd;
            }
            out.erase(callerStart, callerEnd - callerStart);
        }

        // Walk backward over inline qualifiers right before `inlined into ` to
        // strip an unquoted leading callee symbol name if present.
        std::size_t prefixEnd = k_Inlined;
        const auto k_TrimTrailingSpaces = [&out](std::size_t& end)
        {
            while (end > 0 && (out[end - 1] == ' ' || out[end - 1] == '\t'))
            {
                --end;
            }
        };
        k_TrimTrailingSpaces(prefixEnd);
        for (const std::string_view k_Qual :
             {std::string_view("be"), std::string_view("not"), std::string_view("never"), std::string_view("will"),
              std::string_view("can"), std::string_view("cannot")})
        {
            const std::string_view k_Prefix(out.data(), prefixEnd);
            if (EndsWithAsciiNoCase(k_Prefix, k_Qual) &&
                (prefixEnd == k_Qual.size() || out[prefixEnd - k_Qual.size() - 1] == ' ' ||
                 out[prefixEnd - k_Qual.size() - 1] == '\t'))
            {
                prefixEnd -= k_Qual.size();
                k_TrimTrailingSpaces(prefixEnd);
            }
        }
        if (prefixEnd > 0 && out[prefixEnd - 1] != k_Placeholder)
        {
            std::size_t tokenStart = prefixEnd;
            while (tokenStart > 0 && out[tokenStart - 1] != ' ' && out[tokenStart - 1] != '\t')
            {
                --tokenStart;
            }
            if (tokenStart == 0)
            {
                out.erase(0, prefixEnd);
            }
        }
    }

    std::erase(out, k_Placeholder);
    return out;
}

auto ClassifyRemarkPass(std::string_view decisionText) -> std::string
{
    if (ContainsAsciiNoCase(decisionText, "slp"))
    {
        return "slp-vectorizer";
    }
    if (ContainsAsciiNoCase(decisionText, "loop-vectorize") || ContainsAsciiNoCase(decisionText, "vectorized loop") ||
        ContainsAsciiNoCase(decisionText, "loop not vectorized") ||
        ContainsAsciiNoCase(decisionText, "interleaved loop") || ContainsAsciiNoCase(decisionText, "vectoriz"))
    {
        return "loop-vectorize";
    }
    if (ContainsAsciiNoCase(decisionText, "inlin"))
    {
        return "inline";
    }
    return "other";
}

auto ClassifyRemarkDecision(LLVMDiagnosticSeverity severity, std::string_view decisionText) -> std::string
{
    if (ContainsAsciiNoCase(decisionText, "not inlined") || ContainsAsciiNoCase(decisionText, "will not be inlined") ||
        ContainsAsciiNoCase(decisionText, "not vectorized") || ContainsAsciiNoCase(decisionText, "cannot slp") ||
        ContainsAsciiNoCase(decisionText, "missed") || ContainsAsciiNoCase(decisionText, "failed to") ||
        ContainsAsciiNoCase(decisionText, "failed:"))
    {
        return "missed";
    }
    if (ContainsAsciiNoCase(decisionText, "inlined into") || ContainsAsciiNoCase(decisionText, "vectorized loop") ||
        ContainsAsciiNoCase(decisionText, "slp vectorized") || ContainsAsciiNoCase(decisionText, "interleaved loop") ||
        ContainsAsciiNoCase(decisionText, "unrolled loop"))
    {
        return "applied";
    }
    if (severity == LLVMDSNote || ContainsAsciiNoCase(decisionText, "analysis") ||
        ContainsAsciiNoCase(decisionText, "cost") || ContainsAsciiNoCase(decisionText, "threshold") ||
        ContainsAsciiNoCase(decisionText, "benefit") || ContainsAsciiNoCase(decisionText, "could not") ||
        ContainsAsciiNoCase(decisionText, "unable to") || ContainsAsciiNoCase(decisionText, "unsafe dependent") ||
        ContainsAsciiNoCase(decisionText, "might"))
    {
        return "analysis";
    }
    return "remark";
}

auto ExtractRemarkFunction(std::string_view pass, std::string_view message) -> std::string
{
    if (pass != "inline")
    {
        return {};
    }
    static constexpr std::string_view k_Marker = "inlined into ";
    const std::size_t k_Pos = message.find(k_Marker);
    if (k_Pos == std::string_view::npos)
    {
        return {};
    }
    std::string_view tail = message.substr(k_Pos + k_Marker.size());
    if (!tail.empty() && tail.front() == '\'')
    {
        tail.remove_prefix(1);
    }
    std::size_t end = 0;
    while (end < tail.size())
    {
        const char k_Ch = tail[end];
        if (k_Ch == ' ' || k_Ch == '\t' || k_Ch == '\r' || k_Ch == '\n' || k_Ch == ',' || k_Ch == ';' || k_Ch == ':' ||
            k_Ch == '(' || k_Ch == ')' || k_Ch == '\'')
        {
            break;
        }
        ++end;
    }
    return std::string(tail.substr(0, end));
}

struct ParsedRemark
{
    std::string m_Pass;
    std::string m_Decision;
    std::string m_Function;
};

auto ParseRemark(LLVMDiagnosticSeverity severity, std::string_view message) -> ParsedRemark
{
    const std::string k_DecisionText = SanitizeRemarkText(message);
    ParsedRemark parsed;
    parsed.m_Pass = ClassifyRemarkPass(k_DecisionText);
    parsed.m_Decision = ClassifyRemarkDecision(severity, k_DecisionText);
    parsed.m_Function = ExtractRemarkFunction(parsed.m_Pass, message);
    return parsed;
}

auto ShouldKeepRemark(std::string_view pass, bool explainInlining, bool explainVectorization) noexcept -> bool
{
    if (!explainInlining && !explainVectorization)
    {
        return true;
    }
    if (explainInlining && pass == "inline")
    {
        return true;
    }
    if (explainVectorization && (pass == "loop-vectorize" || pass == "slp-vectorizer"))
    {
        return true;
    }
    return false;
}

struct DiagnosticCaptureState
{
    const LlvmApi& m_Api;
    bool m_Capture = false;
    bool m_ExplainInlining = false;
    bool m_ExplainVectorization = false;
    LLVMDiagnosticHandler m_PrevHandler = nullptr;
    void* m_PrevContext = nullptr;
    std::vector<LlvmOptRemark>& m_Remarks;
    std::string* m_FirstError = nullptr;
};

void HandleLlvmDiagnostic(LLVMDiagnosticInfoRef diagInfo, void* rawContext)
{
    auto* state = static_cast<DiagnosticCaptureState*>(rawContext);
    if (!state)
    {
        return;
    }
    const LLVMDiagnosticSeverity k_Severity = state->m_Api.m_LlvmGetDiagInfoSeverity(diagInfo);
    switch (k_Severity)
    {
    case LLVMDSError:
        if (state->m_FirstError)
        {
            const std::string k_Text =
                TakeLlvmMessage(state->m_Api, state->m_Api.m_LlvmGetDiagInfoDescription(diagInfo), "");
            if (state->m_FirstError->empty())
            {
                *state->m_FirstError = k_Text.empty() ? "LLVM reported a diagnostic error" : k_Text;
            }
            if (state->m_PrevHandler)
            {
                state->m_PrevHandler(diagInfo, state->m_PrevContext);
            }
            return;
        }
        [[fallthrough]];
    case LLVMDSWarning:
        if (state->m_PrevHandler)
        {
            state->m_PrevHandler(diagInfo, state->m_PrevContext);
            return;
        }
        {
            const std::string k_Text =
                TakeLlvmMessage(state->m_Api, state->m_Api.m_LlvmGetDiagInfoDescription(diagInfo), "");
            if (!k_Text.empty())
            {
                std::fputs(k_Severity == LLVMDSError ? "error: " : "warning: ", stderr);
                std::fputs(k_Text.c_str(), stderr);
                std::fputc('\n', stderr);
            }
        }
        return;
    case LLVMDSRemark:
    case LLVMDSNote:
        if (!state->m_Capture)
        {
            return;
        }
        {
            const std::string k_Text =
                TakeLlvmMessage(state->m_Api, state->m_Api.m_LlvmGetDiagInfoDescription(diagInfo), "");
            if (k_Text.empty())
            {
                return;
            }
            ParsedRemark parsed = ParseRemark(k_Severity, k_Text);
            if (k_Severity == LLVMDSNote && !state->m_ExplainInlining && !state->m_ExplainVectorization &&
                parsed.m_Pass == "other")
            {
                return;
            }
            if (!ShouldKeepRemark(parsed.m_Pass, state->m_ExplainInlining, state->m_ExplainVectorization))
            {
                return;
            }
            LlvmOptRemark remark;
            remark.m_Decision = std::move(parsed.m_Decision);
            remark.m_Function = std::move(parsed.m_Function);
            remark.m_Pass = std::move(parsed.m_Pass);
            remark.m_Message = k_Text;
            state->m_Remarks.push_back(std::move(remark));
        }
        return;
    }
}

class LlvmDiagnosticGuard
{
public:
    LlvmDiagnosticGuard(const LlvmApi& api, LLVMContextRef context, DiagnosticCaptureState& state, bool active)
        : m_Api(api), m_Context(context), m_Active(active && context != nullptr)
    {
        if (!m_Active)
        {
            return;
        }
        m_PrevHandler = m_Api.m_LlvmContextGetDiagnosticHandler(m_Context);
        m_PrevContext = m_Api.m_LlvmContextGetDiagnosticContext(m_Context);
        state.m_PrevHandler = m_PrevHandler;
        state.m_PrevContext = m_PrevContext;
        m_Api.m_LlvmContextSetDiagnosticHandler(m_Context, &HandleLlvmDiagnostic, &state);
    }
    ~LlvmDiagnosticGuard()
    {
        if (m_Active)
        {
            m_Api.m_LlvmContextSetDiagnosticHandler(m_Context, m_PrevHandler, m_PrevContext);
        }
    }
    LlvmDiagnosticGuard(const LlvmDiagnosticGuard&) = delete;
    auto operator=(const LlvmDiagnosticGuard&) -> LlvmDiagnosticGuard& = delete;
    LlvmDiagnosticGuard(LlvmDiagnosticGuard&&) = delete;
    auto operator=(LlvmDiagnosticGuard&&) -> LlvmDiagnosticGuard& = delete;

private:
    const LlvmApi& m_Api;
    LLVMContextRef m_Context = nullptr;
    LLVMDiagnosticHandler m_PrevHandler = nullptr;
    void* m_PrevContext = nullptr;
    bool m_Active = false;
};
} // namespace
auto EmitObject(LLVMModuleRef module, const EmitOptions& options, LlvmPoolPolicy pool) -> EmitResult
{
    EmitResult result;
    const auto k_ApiRes = TryGetLlvmApi();
    if (!k_ApiRes)
    {
        result.m_Error = k_ApiRes.error();
        return result;
    }
    const LlvmApi& api = **k_ApiRes;
    if (!InitializeLlvmTarget(options.m_Triple))
    {
        result.m_Error = "no LLVM target for " + options.m_Triple;
        return result;
    }
    LLVMTargetRef target = nullptr;
    char* message = nullptr;
    if (api.m_LlvmGetTargetFromTriple(options.m_Triple.c_str(), &target, &message))
    {
        result.m_Error = TakeLlvmMessage(api, message);
        return result;
    }
    // The cc1 codegen flags of `clang -target <triple> -O0|-O2 -x ir -c`:
    // -target-cpu x86-64, no feature list (H5.2: the configured CPU / features),
    // -mrelocation-model pic (Windows and Linux; Linux links PIE). cc1's
    // -faddrsig has no C API setter: no .llvm_addrsig section (p1b plan Calls
    // D25).
    std::string resolvedCpu;
    std::string resolvedFeatures;
    if (options.m_Cpu == "native")
    {
        if (!IsHostTripleArch(options.m_Triple))
        {
            result.m_Error = "cpu_native_cross: --cpu=native is not valid for cross-target " + options.m_Triple;
            return result;
        }
        const auto& host = GetHostCpuInfo();
        resolvedCpu = host.m_Name;
        resolvedFeatures = host.m_Features;
        if (!options.m_Features.empty())
        {
            if (!resolvedFeatures.empty())
            {
                resolvedFeatures += ',';
            }
            resolvedFeatures += options.m_Features;
        }
    }
    else if (options.m_Cpu.empty())
    {
        resolvedCpu = std::string(DefaultCpuForTriple(options.m_Triple));
        resolvedFeatures = options.m_Features;
    }
    if (options.m_CodeModel != TargetCodeModel::Default)
    {
        result.m_Error = "unsupported code model for current LLVM-C binding on " + options.m_Triple;
        return result;
    }
    const OptRecipe k_Recipe = SelectOptRecipe(options);
    if (k_Recipe.m_Pipeline.empty())
    {
        result.m_Error = "AGNI_INTERNAL_O1_PIPELINE: malformed recipe";
        return result;
    }
    const std::string_view k_CpuEff = (options.m_Cpu == "native" || options.m_Cpu.empty())
                                          ? std::string_view(resolvedCpu)
                                          : std::string_view(options.m_Cpu);
    const std::string_view k_FeatEff =
        options.m_Cpu == "native" ? std::string_view(resolvedFeatures) : std::string_view(options.m_Features);
    const std::string_view k_ExpectedLayout = options.m_ExpectedDataLayout.empty()
                                                  ? ExpectedDataLayoutForTriple(options.m_Triple)
                                                  : std::string_view(options.m_ExpectedDataLayout);
    const auto k_CodeModelName = [](TargetCodeModel cm) noexcept -> std::string_view
    {
        switch (cm)
        {
        case TargetCodeModel::Default:
            return "default";
        case TargetCodeModel::Small:
            return "small";
        case TargetCodeModel::Kernel:
            return "kernel";
        case TargetCodeModel::Medium:
            return "medium";
        case TargetCodeModel::Large:
            return "large";
        }
        return "default";
    };
    const auto k_AppendPart = [](std::string& out, std::string_view tag, std::string_view val)
    {
        out += std::to_string(tag.size());
        out.push_back(':');
        out += tag;
        out.push_back('=');
        out += std::to_string(val.size());
        out.push_back(':');
        out += val;
        out.push_back('\n');
    };
    const std::string k_OptLevelStr = std::to_string(options.m_Optimize ? options.m_OptLevel : 0);
    const std::string k_CodegenStr = std::to_string(static_cast<int>(k_Recipe.m_Codegen));
    std::string tmKey;
    tmKey.reserve(options.m_Triple.size() + k_CpuEff.size() + k_FeatEff.size() + k_ExpectedLayout.size() + 128);
    tmKey += "agni-tm-2\n";
    k_AppendPart(tmKey, "triple", options.m_Triple);
    k_AppendPart(tmKey, "cpu", k_CpuEff);
    k_AppendPart(tmKey, "features", k_FeatEff);
    k_AppendPart(tmKey, "reloc", options.m_Pic ? "pic" : "static");
    k_AppendPart(tmKey, "code_model", k_CodeModelName(options.m_CodeModel));
    k_AppendPart(tmKey, "opt_level", k_OptLevelStr);
    k_AppendPart(tmKey, "codegen_level", k_CodegenStr);
    k_AppendPart(tmKey, "layout", k_ExpectedLayout);
    LlvmInternal::MachineLease machine(api, tmKey, pool);
    if (!machine.m_Pm.m_Tm)
    {
        const OwnedLlvm k_MachineOptions(api.m_LlvmCreateTargetMachineOptions(), api.m_LlvmDisposeTargetMachineOptions);
        api.m_LlvmTargetMachineOptionsSetCpu(k_MachineOptions.m_Handle, std::string(k_CpuEff).c_str());
        api.m_LlvmTargetMachineOptionsSetFeatures(k_MachineOptions.m_Handle, std::string(k_FeatEff).c_str());
        api.m_LlvmTargetMachineOptionsSetCodeGenOptLevel(k_MachineOptions.m_Handle, k_Recipe.m_Codegen);
        api.m_LlvmTargetMachineOptionsSetRelocMode(k_MachineOptions.m_Handle,
                                                   options.m_Pic ? LLVMRelocPIC : LLVMRelocStatic);
        machine.m_Pm.m_Tm =
            api.m_LlvmCreateTargetMachineWithOptions(target, options.m_Triple.c_str(), k_MachineOptions.m_Handle);
        if (!machine.m_Pm.m_Tm)
        {
            result.m_Error = "cannot create an LLVM target machine for " + options.m_Triple;
            return result;
        }
        machine.m_Pm.m_DataLayout = api.m_LlvmCreateTargetDataLayout(machine.m_Pm.m_Tm);
        if (!machine.m_Pm.m_DataLayout)
        {
            result.m_Error = "cannot create LLVM target data layout for " + options.m_Triple;
            return result;
        }
        if (!k_ExpectedLayout.empty())
        {
            // Inspect LLVM's resolved data layout via an empty probe module (zero new llvm_api.inc symbols).
            const OwnedLlvm k_ProbeCtx(api.m_LlvmContextCreate(), api.m_LlvmContextDispose);
            const OwnedLlvm k_ProbeMod(api.m_LlvmModuleCreateWithNameInContext("__agni_dl_probe", k_ProbeCtx.m_Handle),
                                       api.m_LlvmDisposeModule);
            if (!k_ProbeCtx.m_Handle || !k_ProbeMod.m_Handle)
            {
                result.m_Error = "cannot create data-layout verification module for " + options.m_Triple;
                return result;
            }
            api.m_LlvmSetTarget(k_ProbeMod.m_Handle, options.m_Triple.c_str());
            api.m_LlvmSetModuleDataLayout(k_ProbeMod.m_Handle, machine.m_Pm.m_DataLayout);
            const std::string k_Ir = TakeLlvmMessage(api, api.m_LlvmPrintModuleToString(k_ProbeMod.m_Handle), "");
            constexpr std::string_view k_Marker = "target datalayout = \"";
            std::string_view actualLayout;
            if (const size_t k_Pos = k_Ir.find(k_Marker); k_Pos != std::string::npos)
            {
                const size_t k_Start = k_Pos + k_Marker.size();
                if (const size_t k_End = k_Ir.find('"', k_Start); k_End != std::string::npos)
                {
                    actualLayout = std::string_view(k_Ir).substr(k_Start, k_End - k_Start);
                }
            }
            if (const std::string k_Mismatch = VerifyTargetDataLayout(options.m_Triple, actualLayout, k_ExpectedLayout);
                !k_Mismatch.empty())
            {
                result.m_Error = k_Mismatch;
                return result;
            }
        }
    }
    api.m_LlvmSetTarget(module, options.m_Triple.c_str());
    api.m_LlvmSetModuleDataLayout(module, machine.m_Pm.m_DataLayout);
    if (options.m_Triple.starts_with("aarch64") || options.m_Triple.starts_with("arm64"))
    {
        const unsigned k_UwKind = api.m_LlvmGetEnumAttributeKindForName("uwtable", 7);
        if (k_UwKind != 0)
        {
            auto* uwAttr =
                api.m_LlvmCreateEnumAttribute(api.m_LlvmGetModuleContext(module), k_UwKind, 2); // Async unwind tables
            for (LLVMValueRef fn = api.m_LlvmGetFirstFunction(module); fn; fn = api.m_LlvmGetNextFunction(fn))
            {
                if (!api.m_LlvmIsDeclaration(fn))
                {
                    api.m_LlvmAddAttributeAtIndex(fn, static_cast<unsigned>(LLVMAttributeFunctionIndex), uwAttr);
                }
            }
        }
    }
    // PipelineTuningOptions per recipe (clang's O2: loop + SLP vectorization,
    // interleaving, unrolling), pooled per worker across CGUs.
    const LlvmInternal::PassOptionsLease k_PassOptions(api, k_Recipe, pool.m_Resident);
    const ObjectFormat k_ObjectFormat = ObjectFormatForTriple(options.m_Triple);
    // H1.5 (D81): sanitizer passes after default<Ox> (clang's OptimizerLast
    // slot), sancov first.
    std::string pipeline = k_Recipe.m_Pipeline;
    bool instrProfAdded = false;
    if (options.m_Optimize)
    {
        switch (options.m_PgoMode)
        {
        case PgoMode::Off:
            break;
        case PgoMode::Generate:
            AddPgoProfileFilenameGlobal(api, module, k_ObjectFormat, options.m_PgoPath);
            pipeline.insert(0, "pgo-instr-gen,instrprof,");
            instrProfAdded = true;
            break;
        case PgoMode::Use:
            result.m_Error = InitializePgoProfileFile(api, options.m_PgoPath);
            if (!result.m_Error.empty())
            {
                return result;
            }
            pipeline.insert(0, "pgo-instr-use,");
            break;
        }
    }
    if (options.m_Coverage)
    {
        if (std::string covErr = EmitSourceCoverageMapping(api, module, k_ObjectFormat); !covErr.empty())
        {
            result.m_Error = std::move(covErr);
            return result;
        }
        if (!instrProfAdded)
        {
            pipeline.insert(0, "instrprof,");
        }
    }
    if (options.m_FuzzerCoverage)
    {
        pipeline += ",sancov-module";
    }
    if (options.m_AddressSanitizer)
    {
        if (k_ObjectFormat == ObjectFormat::Coff)
        {
            InitializeCoffAsanOptions(api);
        }
        pipeline += ",asan";
    }
    if (options.m_ThreadSanitizer)
    {
        // R8.2: the module pass adds the `tsan.module_ctor`; the function pass
        // instruments accesses + atomics of functions carrying `sanitize_thread`.
        pipeline += ",tsan-module,function(tsan)";
    }
    InitializeLlvmTimePasses(api);
    const bool k_WantRemarks = options.m_CaptureRemarks && options.m_Optimize;
    if (k_WantRemarks)
    {
        InitializeLlvmRemarks(api);
        result.m_RemarksAvailable = true;
    }
    std::string diagError;
    DiagnosticCaptureState diagState{
        .m_Api = api,
        .m_Capture = k_WantRemarks,
        .m_ExplainInlining = options.m_ExplainInlining,
        .m_ExplainVectorization = options.m_ExplainVectorization,
        .m_PrevHandler = nullptr,
        .m_PrevContext = nullptr,
        .m_Remarks = result.m_Remarks,
        .m_FirstError = &diagError,
    };
    const LlvmDiagnosticGuard k_DiagGuard(api, api.m_LlvmGetModuleContext(module), diagState, true);
    const auto k_PassesStart = std::chrono::steady_clock::now();
    if (LLVMErrorRef error = api.m_LlvmRunPasses(module, pipeline.c_str(), machine.m_Pm.m_Tm, k_PassOptions.m_Handle))
    {
        result.m_Error = TakePassError(api, error, "LLVM pass pipeline failed");
        return result;
    }
    if (!diagError.empty())
    {
        result.m_Error = std::move(diagError);
        return result;
    }
    result.m_LlvmPassesMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - k_PassesStart).count();
    if (options.m_CaptureOptIr)
    {
        result.m_OptIr = TakeLlvmMessage(api, api.m_LlvmPrintModuleToString(module), "");
    }
    const bool k_EmitBitcode = options.m_ThinLto && options.m_Optimize;
    if (!k_EmitBitcode)
    {
        if ((options.m_FuzzerCoverage || options.m_AddressSanitizer || options.m_ThreadSanitizer) &&
            options.m_Triple.find("linux") != std::string::npos)
        {
            LlvmInternal::CtorsToInitArray(api, module);
        }
        LlvmInternal::FunctionSections(api, module, k_ObjectFormat);
    }
    if (options.m_VerifyAfterPasses)
    {
        char* verifyMessage = nullptr;
        const bool k_Broken = api.m_LlvmVerifyModule(module, LLVMReturnStatusAction, &verifyMessage);
        const auto k_Text = TakeLlvmMessage(api, verifyMessage);
        if (k_Broken)
        {
            result.m_Error = "LLVM verifier after passes: " + k_Text;
            return result;
        }
    }
    if (options.m_EmitAsm)
    {
        const OwnedLlvm k_AsmModule(api.m_LlvmCloneModule(module), api.m_LlvmDisposeModule);
        if (!k_AsmModule.m_Handle)
        {
            result.m_Error = "LLVMCloneModule failed for assembly emission";
            return result;
        }
        LLVMMemoryBufferRef asmBuf = nullptr;
        char* asmMessage = nullptr;
        if (api.m_LlvmTargetMachineEmitToMemoryBuffer(machine.m_Pm.m_Tm, k_AsmModule.m_Handle, LLVMAssemblyFile,
                                                      &asmMessage, &asmBuf))
        {
            result.m_Error = TakeLlvmMessage(api, asmMessage);
            return result;
        }
        if (!diagError.empty())
        {
            const OwnedLlvm k_UnusedAsm(asmBuf, api.m_LlvmDisposeMemoryBuffer);
            result.m_Error = std::move(diagError);
            return result;
        }
        const OwnedLlvm k_Asm(asmBuf, api.m_LlvmDisposeMemoryBuffer);
        result.m_Assembly.assign(api.m_LlvmGetBufferStart(k_Asm.m_Handle), api.m_LlvmGetBufferSize(k_Asm.m_Handle));
    }
    const auto k_McStart = std::chrono::steady_clock::now();
    LLVMMemoryBufferRef buffer = nullptr;
    if (k_EmitBitcode)
    {
        buffer = api.m_LlvmWriteBitcodeToMemoryBuffer(module);
        if (!buffer)
        {
            result.m_Error = "LLVMWriteBitcodeToMemoryBuffer failed";
            return result;
        }
    }
    else if (api.m_LlvmTargetMachineEmitToMemoryBuffer(machine.m_Pm.m_Tm, module, LLVMObjectFile, &message, &buffer))
    {
        result.m_Error = TakeLlvmMessage(api, message);
        return result;
    }
    if (!diagError.empty())
    {
        const OwnedLlvm k_UnusedObject(buffer, api.m_LlvmDisposeMemoryBuffer);
        result.m_Error = std::move(diagError);
        return result;
    }
    result.m_LlvmMcEmitMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - k_McStart).count();
    const OwnedLlvm k_Object(buffer, api.m_LlvmDisposeMemoryBuffer);
    result.m_Object.assign(api.m_LlvmGetBufferStart(k_Object.m_Handle), api.m_LlvmGetBufferSize(k_Object.m_Handle));
    machine.m_Reusable = true;
    return result;
}
LlvmFatalScope::LlvmFatalScope(const LlvmApi& llvm) : m_Api(llvm)
{
    m_Api.m_LlvmInstallFatalErrorHandler(CrashFatalError);
}
LlvmFatalScope::~LlvmFatalScope()
{
    m_Api.m_LlvmResetFatalErrorHandler();
}

} // namespace Agni
