#pragma once

#include <cstdint>
#include <memory>
#include <optional>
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
    [[nodiscard]]
    auto EditRange(Span primary) const -> Span
    {
        return m_FixRange.m_Start < m_FixRange.m_End ? m_FixRange : primary;
    }
};

} // namespace Agni
