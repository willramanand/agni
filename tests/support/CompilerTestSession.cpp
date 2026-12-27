#include "CompilerTestSession.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/Cancellation.hpp"
#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "LintPolicy.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "Target.hpp"

namespace Agni
{
namespace
{

auto CopyDiagnostics(const Source& source, std::vector<OwnedDiagnostic>& out) -> bool
{
    bool hasError = false;
    for (const auto& diag : source.m_Diagnostics)
    {
        hasError = true;
        const Location k_Loc = diag.m_Location.value_or(source.Locate(diag.m_Span));
        out.push_back(OwnedDiagnostic{
            diag.m_Code,
            diag.m_Message,
            "error",
            diag.m_Facts ? diag.m_Facts->m_Rule : std::string{},
            source.m_Path,
            static_cast<uint64_t>(diag.m_Span.m_Start),
            static_cast<uint64_t>(diag.m_Span.m_End),
            static_cast<uint32_t>(k_Loc.m_Start.first),
            static_cast<uint32_t>(k_Loc.m_Start.second),
            static_cast<uint32_t>(diag.m_Sequence),
        });
    }
    for (const auto& warn : source.m_Warnings)
    {
        const Location k_Loc = warn.m_Location.value_or(source.Locate(warn.m_Span));
        out.push_back(OwnedDiagnostic{
            warn.m_Code,
            warn.m_Message,
            "warning",
            warn.m_Facts ? warn.m_Facts->m_Rule : std::string{},
            source.m_Path,
            static_cast<uint64_t>(warn.m_Span.m_Start),
            static_cast<uint64_t>(warn.m_Span.m_End),
            static_cast<uint32_t>(k_Loc.m_Start.first),
            static_cast<uint32_t>(k_Loc.m_Start.second),
            static_cast<uint32_t>(warn.m_Sequence),
        });
    }
    return hasError;
}

class SessionResetGuard
{
public:
    SessionResetGuard() = default;
    ~SessionResetGuard()
    {
        ClearThreadBail();
        SetBorrowEngineForTesting(std::nullopt);
    }
    SessionResetGuard(const SessionResetGuard&) = delete;
    auto operator=(const SessionResetGuard&) -> SessionResetGuard& = delete;
};

} // namespace

auto CompilerTestSession::Run(const TestRequest& request) -> CaseObservation
{
    const auto k_Start = std::chrono::steady_clock::now();
    ++m_Epoch;

    CaseObservation obs;
    obs.m_CaseId = request.m_CaseId;
    obs.m_Epoch = m_Epoch;

    const TargetDescription* target = &HostTarget();
    if (!request.m_Fixture.m_TargetName.empty())
    {
        target = FindTarget(request.m_Fixture.m_TargetName);
        if (target == nullptr)
        {
            obs.m_Outcome = "unknown_target";
            obs.m_Succeeded = false;
            obs.m_Diagnostics.push_back(OwnedDiagnostic{
                "E9001",
                "unknown target: " + request.m_Fixture.m_TargetName,
                "error",
                "",
                request.m_Fixture.m_Path,
                0,
                0,
                1,
                1,
                0,
            });
            obs.m_Audit = ResetAndAudit();
            const auto k_End = std::chrono::steady_clock::now();
            obs.m_ElapsedMicros =
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(k_End - k_Start).count());
            return obs;
        }
    }
    obs.m_TargetResolved = target->m_Name != nullptr ? target->m_Name : "";

    {
        const SessionResetGuard k_ResetGuard;
        ClearThreadBail();
        SetBorrowEngineForTesting(std::nullopt);

        std::optional<CancellationScope> cancelScope;
        if (request.m_CancelFlag != nullptr)
        {
            cancelScope.emplace(request.m_CancelFlag);
        }

        auto unit = std::make_unique<Unit>();
        unit->m_Storage = std::make_unique<Source>();
        unit->m_Source = unit->m_Storage.get();
        unit->m_Source->m_Path = request.m_Fixture.m_Path;
        unit->m_Source->m_Text = request.m_Fixture.m_Source;

        bool hasError = false;
        bool cancelled = PollCancellationNonThrowing();

        if (!cancelled)
        {
            if (!unit->m_Source->TryValidate())
            {
                hasError = true;
            }
        }

        if (!cancelled && !hasError)
        {
            obs.m_StageReached = TestStage::Lex;
            const auto k_Tokens = Lex(*unit->m_Source);
            hasError = !unit->m_Source->m_Diagnostics.empty();
            cancelled = cancelled || PollCancellationNonThrowing() || CurrentThreadBail() == ThreadBailKind::Cancelled;

            if (!cancelled && !hasError && request.m_Stage != TestStage::Lex)
            {
                obs.m_StageReached = TestStage::Parse;
                ParseOptions parseOpts;
                parseOpts.m_LanguageMode = request.m_LanguageMode;
                unit->m_Module = Parse(*unit->m_Source, k_Tokens, parseOpts);
                hasError = !unit->m_Source->m_Diagnostics.empty();
                if (!cancelled && !hasError && request.m_Stage != TestStage::Parse)
                {
                    std::vector<Span> inactiveSpans;
                    if (!TrySelectTarget(*unit->m_Source, unit->m_Module, *target, inactiveSpans) ||
                        !unit->m_Source->m_Diagnostics.empty())
                    {
                        hasError = true;
                    }
                }
                cancelled =
                    cancelled || PollCancellationNonThrowing() || CurrentThreadBail() == ThreadBailKind::Cancelled;
            }

            if (!cancelled && !hasError &&
                (request.m_Stage == TestStage::Check || request.m_Stage == TestStage::Borrow ||
                 request.m_Stage == TestStage::Lint))
            {
                Program program;
                program.m_Target = target;
                program.m_Build.m_Target = target;
                program.m_Units.push_back(std::move(unit));
                program.m_Order.push_back(0);

                obs.m_StageReached = TestStage::Check;
                ClearThreadBail();
                Check(program, request.m_Fixture.m_IsExecutable);
                Source& rootSrc = *program.m_Units[0]->m_Source;
                hasError = !rootSrc.m_Diagnostics.empty();
                cancelled =
                    cancelled || PollCancellationNonThrowing() || CurrentThreadBail() == ThreadBailKind::Cancelled;

                if (!cancelled && !hasError &&
                    (request.m_Stage == TestStage::Borrow || request.m_Stage == TestStage::Lint) &&
                    request.m_RunBorrowCheck)
                {
                    obs.m_StageReached = TestStage::Borrow;
                    ClearThreadBail();
                    uint64_t borrowWork = 0;
                    const bool k_BorrowOk = TryCheckBorrows(program, borrowWork);
                    obs.m_BorrowWork = borrowWork;
                    hasError = !k_BorrowOk || !rootSrc.m_Diagnostics.empty();
                    cancelled =
                        cancelled || PollCancellationNonThrowing() || CurrentThreadBail() == ThreadBailKind::Cancelled;
                }

                if (!cancelled && !hasError && request.m_Stage == TestStage::Lint)
                {
                    obs.m_StageReached = TestStage::Lint;
                    ClearThreadBail();
                    if (auto lintDiags = TryLintWithPolicy(program, nullptr, request.m_StrictBuild, nullptr, {});
                        !lintDiags)
                    {
                        rootSrc.m_Diagnostics.push_back(Diagnostic{"E0005", "invalid lint policy: " + lintDiags.error(),
                                                                   Span{0, 0}, rootSrc.Locate({0, 0})});
                        hasError = true;
                    }
                    else
                    {
                        for (auto& d : *lintDiags)
                        {
                            (d.m_LintLevel >= LintLevel::Error ? rootSrc.m_Diagnostics : rootSrc.m_Warnings)
                                .push_back(std::move(d));
                        }
                        hasError = !rootSrc.m_Diagnostics.empty();
                    }
                    cancelled =
                        cancelled || PollCancellationNonThrowing() || CurrentThreadBail() == ThreadBailKind::Cancelled;
                }

                hasError = CopyDiagnostics(rootSrc, obs.m_Diagnostics) || hasError;
                if (request.m_DenyWarnings && !rootSrc.m_Warnings.empty())
                {
                    hasError = true;
                }
            }
            else if (unit)
            {
                hasError = CopyDiagnostics(*unit->m_Source, obs.m_Diagnostics) || hasError;
            }
        }
        else if (unit)
        {
            hasError = CopyDiagnostics(*unit->m_Source, obs.m_Diagnostics) || hasError;
        }

        obs.m_Cancelled = cancelled;
        if (cancelled)
        {
            obs.m_Outcome = "cancelled";
            obs.m_Succeeded = false;
        }
        else if (hasError)
        {
            obs.m_Outcome = "diagnostic_error";
            obs.m_Succeeded = false;
        }
        else
        {
            obs.m_Outcome = "ok";
            obs.m_Succeeded = true;
        }
    }

    obs.m_Audit = ResetAndAudit();
    const auto k_End = std::chrono::steady_clock::now();
    obs.m_ElapsedMicros =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(k_End - k_Start).count());
    return obs;
}

auto CompilerTestSession::ResetAndAudit() -> SessionAudit
{
    ClearThreadBail();
    SetBorrowEngineForTesting(std::nullopt);
    SessionAudit audit;
    audit.m_Epoch = m_Epoch;
    audit.m_ThreadBailClean = (CurrentThreadBail() == ThreadBailKind::None);
    audit.m_CancellationUnbound = !CancellationBound();
    audit.m_BorrowEngineReset = true;
    return audit;
}

} // namespace Agni
