#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "backend/llvm/OptReport.hpp"
#include "base/Digest.hpp"
#include "ir/Builder.hpp"
#include "lowering/api/Lower.hpp"
#include "model/SummaryStale.hpp"

namespace Agni
{
struct FileRequest;
struct FilePlan;
struct FileSession;
class IrFaultPlan;
struct Program;
struct Partition;
struct LoweringOptions;

// One worker writes each outcome. Diagnostics, stage timings and reusable
// products are consumed in scheduled order only after all workers join.
struct CguOutcome
{
    bool m_Ran = false;
    bool m_FastUsed = false;
    bool m_SummaryStale = false;
    std::string m_FastFallbackReason;
    Lowering::IrCounts m_Counts;
    std::string m_ParseError, m_VerifyError, m_FaultedText, m_SinkMismatch, m_EmitError;
    std::optional<Lowering::LowerDiagnostic> m_Diagnostic;
    std::optional<std::string> m_InternalError;
    double m_LlvmIrMs = 0, m_SinkCheckMs = 0, m_ObjectGenerationMs = 0, m_LlvmPassesMs = 0, m_LlvmMcEmitMs = 0,
           m_FastX64Ms = 0;
    Digest m_Digest{};
    std::uint64_t m_Size = 0;
    std::vector<LlvmOptRemark> m_OptRemarks;
    bool m_RemarksAvailable = false;
    std::string m_Assembly;
    std::string m_OptIr;
    std::string m_Object;
};

struct UnitEmission
{
    const FileRequest& m_FileRequest;
    const FilePlan& m_FilePlan;
    const IrFaultPlan& m_FaultPlan;
    const Program& m_Program;
    const Partition& m_Cgus;
    const std::filesystem::path& m_Staging;
    const std::filesystem::path& m_StagedIr;
    const std::filesystem::path& m_StagedIrs;
    const Digest& m_Secret;
    bool m_CheckSinksEnabled = false;
    std::size_t m_CrashCgu = 0;
    bool m_CaptureOptIr = false;
    bool m_CaptureObject = false;

    auto EmitLlvm(std::size_t cgu, const LoweringOptions& options, bool runSlowSpin, CguOutcome& outcome) const -> bool;
};
inline auto ElapsedMs(std::chrono::steady_clock::time_point since) -> double
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
}
void RunSlowIrHook();
auto ObjectName(std::size_t index) -> std::string;
auto IrName(std::size_t index) -> std::string;

auto CollectHotReloadExports(const Program& program) -> std::vector<std::string>;
auto WriteHotReloadSidecar(const FileRequest& fileRequest, const FilePlan& filePlan, const Program& program)
    -> std::expected<void, std::string>;
[[nodiscard]]
auto PublishRequestedEmitArtifacts(FileSession& session, const FilePlan& filePlan, const Program& program,
                                   const Partition& cgus, const LoweringOptions& loweringOptions,
                                   const std::vector<CguOutcome>& outcomes) -> std::expected<bool, SummaryStale>;
[[nodiscard]]
auto EmitCheckArtifacts(FileSession& session, const FilePlan& filePlan, Program& program)
    -> std::expected<int, SummaryStale>;
} // namespace Agni
