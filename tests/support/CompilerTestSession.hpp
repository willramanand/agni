#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "model/LanguageMode.hpp"

namespace Agni
{

enum class TestStage : uint8_t
{
    Lex,
    Parse,
    Check,
    Borrow,
    Lint,
};

struct CompilerFixture
{
    std::string m_Path = "fixture.agni";
    std::string m_Source;
    std::string m_TargetName;
    bool m_IsExecutable = false;
};

struct TestRequest
{
    std::string m_CaseId;
    CompilerFixture m_Fixture;
    const std::atomic<bool>* m_CancelFlag = nullptr;
    TestStage m_Stage = TestStage::Borrow;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    bool m_RunBorrowCheck = true;
    bool m_DenyWarnings = false;
    bool m_StrictBuild = false;
};

struct OwnedDiagnostic
{
    std::string m_Code;
    std::string m_Message;
    std::string m_Severity;
    std::string m_Rule;
    std::string m_File;
    uint64_t m_Start = 0;
    uint64_t m_End = 0;
    uint32_t m_Line = 0;
    uint32_t m_Column = 0;
    uint32_t m_Sequence = 0;

    auto operator==(const OwnedDiagnostic&) const -> bool = default;
};

struct SessionAudit
{
    uint64_t m_Epoch = 0;
    bool m_ThreadBailClean = false;
    bool m_CancellationUnbound = false;
    bool m_BorrowEngineReset = false;

    [[nodiscard]]
    auto IsClean() const noexcept -> bool
    {
        return m_ThreadBailClean && m_CancellationUnbound && m_BorrowEngineReset;
    }
};

struct CaseObservation
{
    std::string m_CaseId;
    std::string m_TargetResolved;
    std::string m_Outcome;
    std::vector<OwnedDiagnostic> m_Diagnostics;
    uint64_t m_BorrowWork = 0;
    uint64_t m_ElapsedMicros = 0;
    uint64_t m_Epoch = 0;
    SessionAudit m_Audit;
    TestStage m_StageReached = TestStage::Lex;
    bool m_Cancelled = false;
    bool m_Succeeded = false;
};

class CompilerTestSession
{
public:
    CompilerTestSession() = default;
    ~CompilerTestSession() = default;
    CompilerTestSession(const CompilerTestSession&) = delete;
    auto operator=(const CompilerTestSession&) -> CompilerTestSession& = delete;

    [[nodiscard]]
    auto Run(const TestRequest& request) -> CaseObservation;

    [[nodiscard]]
    auto ResetAndAudit() -> SessionAudit;

    [[nodiscard]]
    auto Epoch() const noexcept -> uint64_t
    {
        return m_Epoch;
    }

private:
    uint64_t m_Epoch = 0;
};

} // namespace Agni
