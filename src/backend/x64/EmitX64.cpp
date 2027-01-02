#include "backend/x64/EmitX64.hpp"

#include <chrono>
#include <cstddef>
#include <ratio>
#include <string_view>
#include <utility>

#include "backend/x64/Sink.hpp"
#include "ir/Builder.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"
#include "model/Program.hpp"
#include "partition/Partition.hpp"
#include "Target.hpp"

namespace Agni
{

auto FastX64Eligible(const TargetDescription& target, int optLevel, const LoweringOptions& options, const Cgu& cgu,
                     bool emitLlvm, bool thinLto, bool checkSinks) -> bool
{
    if (optLevel != 0 || emitLlvm || thinLto || checkSinks)
    {
        return false;
    }
    if (std::string_view(target.m_Arch) != "x86_64")
    {
        return false;
    }
    const std::string_view k_Os(target.m_Os);
    if (k_Os != "windows" && k_Os != "linux")
    {
        return false;
    }
    if (options.m_Debug == LoweringOptions::Debug::Full || options.m_AddressSanitizer || options.m_ThreadSanitizer ||
        !options.m_FuzzTarget.empty() || options.m_DllExport || options.m_TypeFault || options.m_WidthFault ||
        options.m_VerifyFault || options.m_FatalFault || !options.m_AbiSymbol.empty() || Lowering::ErrorTracesEnabled())
    {
        return false;
    }
    if (cgu.m_WholeProgram)
    {
        return false;
    }
    return true;
}

auto EmitCguFastX64(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options)
    -> FastX64Result
{
    FastX64Result out;
    const bool k_IsWindows = std::string_view(program.m_Target->m_Os) == "windows";
    const bool k_IsWindowsGnu = k_IsWindows && std::string_view(program.m_Target->m_Abi) == "gnu";
    const bool k_DebugLines = options.m_Debug == LoweringOptions::Debug::Lines;
    Lowering::IrTypes types;
    X64::FastX64Sink sink(types, k_IsWindows, k_DebugLines, k_IsWindowsGnu);
    const auto k_T0 = std::chrono::steady_clock::now();
    auto lowered = Lowering::Lower(program, partition, cgu, options, types, sink);
    const auto k_T1 = std::chrono::steady_clock::now();
    if (sink.HasError() && lowered.m_Failure != Lowering::LowerFailureKind::Diagnostic &&
        lowered.m_Failure != Lowering::LowerFailureKind::SummaryStale)
    {
        out.m_Supported = false;
        out.m_FallbackReason = sink.UnsupportedReason();
        return out;
    }
    if (!lowered.Ok())
    {
        out.m_Supported = false;
        out.m_Failure = lowered.m_Failure;
        out.m_FallbackReason = std::move(lowered.m_Message);
        out.m_Diagnostic = std::move(lowered.m_Diagnostic);
        return out;
    }
    out.m_Counts = std::move(lowered.m_Counts);
    out.m_Object = sink.EmitObjectBytes();
    const auto k_T2 = std::chrono::steady_clock::now();
    if (sink.HasError())
    {
        out.m_Supported = false;
        out.m_FallbackReason = sink.UnsupportedReason();
        out.m_Object.clear();
        return out;
    }
    out.m_LoweringMs = std::chrono::duration<double, std::milli>(k_T1 - k_T0).count();
    out.m_EmitMs = std::chrono::duration<double, std::milli>(k_T2 - k_T1).count();
    out.m_Supported = true;
    return out;
}

} // namespace Agni
