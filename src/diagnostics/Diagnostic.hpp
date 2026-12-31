#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

enum class DiagnosticVersion
{
    V11,
    V12
};
auto ParseDiagnosticVersion(std::string_view value) -> std::optional<DiagnosticVersion>;

// These facts survive merging diagnostics from other source files and threads.
struct DiagnosticOrigin
{
    std::string m_Role;
    Location m_Location;
    std::string m_Message;
};

// The edits in one alternative belong to one analyzed snapshot, which may
// be an unsaved buffer or a unit already merged into another. Apply together.
struct ReviewedFix
{
    std::string m_Title, m_File, m_OriginalSha256;
    std::vector<std::pair<Span, std::string>> m_Edits;
};
struct DiagnosticFacts
{
    std::string m_Kind, m_Rule, m_Operation;
    std::string m_Place = {};
    std::vector<DiagnosticOrigin> m_Origin = {};
    std::vector<std::string> m_Notes = {};
    std::vector<ReviewedFix> m_Reviews = {};
};

// Workspace actions use the actual subject of the failed check. These
// identities belong to one analysis, so they do not appear in portable
// diagnostic reports.
struct DuplicateBinding
{
    std::string m_Name;
};
struct MissingModule
{
    std::string m_Path;
};
struct PrivateDeclaration
{
    std::string m_Module, m_Name;
    Span m_Span;
};
struct MissingRequirement
{
    enum class Kind
    {
        Method,
        AssocType,
        AssocConst
    };
    Kind m_Kind;
    std::string m_Module, m_InterfaceName, m_Owner, m_Member;
};
using DiagnosticSubject = std::variant<DuplicateBinding, MissingModule, PrivateDeclaration, MissingRequirement>;
enum class LintLevel
{
    Off,
    Info,
    Warn,
    Error,
    Forbid
};
struct MachineFixEdit
{
    std::string m_File;
    std::size_t m_StartByte = 0;
    std::size_t m_EndByte = 0;
    std::string m_Replacement;
    std::string m_Applicability; // "machine-applicable" or "maybe-incorrect"
};
struct Diagnostic
{
    std::string m_Code, m_Message;
    Span m_Span;
    std::optional<Location> m_Location;
    std::vector<std::pair<Location, std::string>> m_Related = {};
    // Report order on this thread (RecordFailure numbers each error); merges
    // across units keep it, so the first diagnostic is the first one reported
    // (D202).
    std::uint64_t m_Sequence = 0;
    // A machine-applicable rewrite (lint quick fixes, D-C219).
    std::optional<std::string> m_Fix = {};
    std::optional<DiagnosticFacts> m_Facts = {};
    std::shared_ptr<const DiagnosticSubject> m_Subject = {};
    // Some fixes also remove punctuation outside the primary diagnostic.
    Span m_FixRange = {};
    LintLevel m_LintLevel = LintLevel::Warn;
    std::vector<MachineFixEdit> m_MachineEdits = {};
    [[nodiscard]]
    auto EditRange(Span primary) const -> Span
    {
        return m_FixRange.m_Start < m_FixRange.m_End ? m_FixRange : primary;
    }
};

struct Source;

using DiagnosticFixesHook = void (*)(const Source& source, std::vector<std::vector<MachineFixEdit>>& diagEdits,
                                     std::vector<std::vector<MachineFixEdit>>& warnEdits);

void SetDiagnosticFixesHook(DiagnosticFixesHook hook);
void SetIncludeFixesEnabled(bool enabled);
[[nodiscard]]
auto IncludeFixesEnabled() -> bool;

// Renders a JSON diagnostic report. When `includeFixes` is true, each diagnostic
// object gains an `"edits":[...]` array containing byte-accurate edits.
void FormatJsonReport(const Source& source, const std::map<std::string, std::string>& checks,
                      const std::string& command, const std::string& target, std::ostream& out,
                      bool denyWarnings = false, DiagnosticVersion version = DiagnosticVersion::V11,
                      bool includeFixes = false);

void PrintJsonReport(const Source& source, const std::map<std::string, std::string>& checks, const std::string& command,
                     const std::string& target, std::ostream& out, bool denyWarnings = false,
                     DiagnosticVersion version = DiagnosticVersion::V11, bool includeFixes = false);

} // namespace Agni
