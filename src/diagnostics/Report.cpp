#include <algorithm>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "config.hpp"
#include "DiagnosticRelated.hpp"
#include "DiagnosticRender.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "platform/Files.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto ParseDiagnosticVersion(std::string_view value) -> std::optional<DiagnosticVersion>
{
    if (value == "1.1")
    {
        return DiagnosticVersion::V11;
    }
    if (value == "1.2")
    {
        return DiagnosticVersion::V12;
    }
    return std::nullopt;
}

namespace
{
auto DiagnosticFixesHookSlot() -> std::atomic<DiagnosticFixesHook>&
{
    static std::atomic<DiagnosticFixesHook> hook{nullptr};
    return hook;
}

auto IncludeFixesEnabledSlot() -> bool&
{
    thread_local bool enabled = false;
    return enabled;
}

void WriteSpan(std::ostream& out, const Location& at)
{
    out << "{\"file\":" << Agni::Support::JsonString(at.m_File) << ",\"start_byte\":" << at.m_Bytes.m_Start
        << ",\"end_byte\":" << at.m_Bytes.m_End << ",\"start_line\":" << at.m_Start.first
        << ",\"start_column\":" << at.m_Start.second << ",\"end_line\":" << at.m_End.first
        << ",\"end_column\":" << at.m_End.second << '}';
}

void WriteFacts(std::ostream& out, const DiagnosticFacts& facts)
{
    out << ",\"kind\":" << Agni::Support::JsonString(facts.m_Kind)
        << ",\"rule\":" << Agni::Support::JsonString(facts.m_Rule)
        << ",\"attempted\":{\"operation\":" << Agni::Support::JsonString(facts.m_Operation);
    if (!facts.m_Place.empty())
    {
        out << ",\"place\":" << Agni::Support::JsonString(UserText(facts.m_Place));
    }
    out << "},\"origin\":[";
    for (size_t i = 0; i < facts.m_Origin.size(); ++i)
    {
        const auto& origin = facts.m_Origin[i];
        out << (i ? "," : "") << "{\"role\":" << Agni::Support::JsonString(origin.m_Role)
            << ",\"message\":" << Agni::Support::JsonString(UserText(origin.m_Message)) << ",\"span\":";
        WriteSpan(out, origin.m_Location);
        out << '}';
    }
    out << ']';
}

auto ValidEditBounds(const Source& source, const MachineFixEdit& edit) -> bool
{
    if (edit.m_StartByte > edit.m_EndByte)
    {
        return false;
    }
    if (!edit.m_File.empty() &&
        (edit.m_File == source.m_Path || (!source.m_Path.empty() && SamePath(std::filesystem::path(edit.m_File),
                                                                             std::filesystem::path(source.m_Path)))))
    {
        return edit.m_EndByte <= source.m_Text.size();
    }
    return true;
}

void WriteMachineEdits(std::ostream& out, const Source& source, const Diagnostic& d, const Location& location,
                       const std::vector<MachineFixEdit>* hookedEdits)
{
    std::vector<MachineFixEdit> edits;
    if (!d.m_MachineEdits.empty())
    {
        edits = d.m_MachineEdits;
    }
    else if (hookedEdits && !hookedEdits->empty())
    {
        edits = *hookedEdits;
    }
    else if (d.m_Fix)
    {
        const Span k_FixSpan = d.m_FixRange.m_End > d.m_FixRange.m_Start
                                   ? d.m_FixRange
                                   : (location.m_Bytes.m_End > location.m_Bytes.m_Start ? location.m_Bytes : d.m_Span);
        edits.push_back({location.m_File, k_FixSpan.m_Start, k_FixSpan.m_End, *d.m_Fix, "machine-applicable"});
    }
    else if (d.m_Facts && !d.m_Facts->m_Reviews.empty())
    {
        const auto& review = d.m_Facts->m_Reviews.front();
        const std::string k_App =
            (d.m_Code == "E0205" && d.m_Facts->m_Reviews.size() == 1) ? "machine-applicable" : "maybe-incorrect";
        for (const auto& [k_Bytes, k_Replacement] : review.m_Edits)
        {
            edits.push_back({review.m_File.empty() ? location.m_File : review.m_File, k_Bytes.m_Start, k_Bytes.m_End,
                             k_Replacement, k_App});
        }
    }
    out << ",\"edits\":[";
    size_t written = 0;
    for (const auto& edit : edits)
    {
        if (!ValidEditBounds(source, edit))
        {
            continue;
        }
        const std::string_view k_Applicability =
            edit.m_Applicability == "machine-applicable" ? "machine-applicable" : "maybe-incorrect";
        out << (written++ ? "," : "") << "{\"file\":" << Agni::Support::JsonString(edit.m_File)
            << ",\"start_byte\":" << edit.m_StartByte << ",\"end_byte\":" << edit.m_EndByte
            << ",\"replacement\":" << Agni::Support::JsonString(edit.m_Replacement)
            << ",\"applicability\":" << Agni::Support::JsonString(k_Applicability) << '}';
    }
    out << ']';
}
} // namespace

void SetDiagnosticFixesHook(DiagnosticFixesHook hook)
{
    DiagnosticFixesHookSlot().store(hook, std::memory_order_release);
}

void SetIncludeFixesEnabled(bool enabled)
{
    IncludeFixesEnabledSlot() = enabled;
}

auto IncludeFixesEnabled() -> bool
{
    return IncludeFixesEnabledSlot();
}

void FormatJsonReport(const Source& source, const std::map<std::string, std::string>& checks,
                      const std::string& command, const std::string& target, std::ostream& out, bool denyWarnings,
                      DiagnosticVersion version, bool includeFixes)
{
    std::vector<std::vector<MachineFixEdit>> hookedDiagEdits;
    std::vector<std::vector<MachineFixEdit>> hookedWarnEdits;
    if (includeFixes)
    {
        if (const auto k_Hook = DiagnosticFixesHookSlot().load(std::memory_order_acquire))
        {
            k_Hook(source, hookedDiagEdits, hookedWarnEdits);
        }
    }
    // Errors first, then warnings (same shape, severity from the list).
    struct ReportEntry
    {
        const Diagnostic* m_Diag;
        const char* m_Severity;
        const std::vector<MachineFixEdit>* m_HookedEdits;
    };
    std::vector<ReportEntry> all;
    all.reserve(source.m_Diagnostics.size() + source.m_Warnings.size());
    for (size_t i = 0; i < source.m_Diagnostics.size(); ++i)
    {
        const auto* hooked = i < hookedDiagEdits.size() ? &hookedDiagEdits[i] : nullptr;
        all.push_back({&source.m_Diagnostics[i], "error", hooked});
    }
    for (size_t i = 0; i < source.m_Warnings.size(); ++i)
    {
        const auto& d = source.m_Warnings[i];
        const auto* hooked = i < hookedWarnEdits.size() ? &hookedWarnEdits[i] : nullptr;
        all.push_back({&d, d.m_LintLevel == LintLevel::Info ? "note" : "warning", hooked});
    }
    const bool k_Unsupported = std::any_of(source.m_Diagnostics.begin(), source.m_Diagnostics.end(),
                                           [](const auto& d)
                                           {
                                               return d.m_Code == "E0901" || d.m_Code == "E0902";
                                           });
    const bool k_DeniedWarnings = denyWarnings && std::any_of(source.m_Warnings.begin(), source.m_Warnings.end(),
                                                              [](const auto& d)
                                                              {
                                                                  return d.m_LintLevel != LintLevel::Info;
                                                              });
    const bool k_Structured = version == DiagnosticVersion::V12;
    out << "{\"schema_version\":\"" << (k_Structured ? "1.2" : "1.1")
        << "\",\"language_version\":\"" AGNI_LANGUAGE_VERSION "\",\"compiler_version\":\"" AGNI_COMPILER_VERSION
           "\",\"command\":"
        << Agni::Support::JsonString(command) << ",\"status\":"
        << Agni::Support::JsonString(source.m_Diagnostics.empty() && !k_DeniedWarnings ? "success"
                                     : k_Unsupported                                   ? "unsupported"
                                                                                       : "error")
        << ",\"target\":" << Agni::Support::JsonString(target) << ",\"checks\":{";
    size_t count = 0;
    for (const auto& [k_Name, k_Status] : checks)
    {
        out << (count++ ? "," : "") << Agni::Support::JsonString(k_Name) << ':' << Agni::Support::JsonString(k_Status);
    }
    out << "},\"diagnostics\":[";
    std::unordered_map<std::string, std::string> fileShaCache;
    const auto k_FileSha256 = [&](const std::string& file) -> const std::string*
    {
        if (file.empty())
        {
            return nullptr;
        }
        if (const auto k_It = fileShaCache.find(file); k_It != fileShaCache.end())
        {
            return k_It->second.empty() ? nullptr : &k_It->second;
        }
        if (file == source.m_Path ||
            (!source.m_Path.empty() && SamePath(std::filesystem::path(file), std::filesystem::path(source.m_Path))))
        {
            auto [it, ok] = fileShaCache.emplace(file, Sha256Hex(source.m_Text));
            (void)ok;
            return &it->second;
        }
        const auto k_Read = ReadBounded(std::filesystem::path(file), SourceSizeLimit());
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            fileShaCache.emplace(file, std::string{});
            return nullptr;
        }
        auto [it, ok] = fileShaCache.emplace(file, Sha256Hex(k_Read.m_Text));
        (void)ok;
        return &it->second;
    };
    for (size_t i = 0; i < all.size(); ++i)
    {
        const auto& d = *all[i].m_Diag;
        auto location = d.m_Location.value_or(source.Locate(d.m_Span));
        auto [line, col] = location.m_Start;
        auto [endline, endcol] = location.m_End;
        out << (i ? "," : "") << "{\"code\":" << Agni::Support::JsonString(d.m_Code) << ",\"severity\":\""
            << all[i].m_Severity << "\",\"message\":"
            << Agni::Support::JsonString(UserText(DiagnosticRules::DisplayMessage(d, k_Structured)))
            << ",\"primary_span\":{\"file\":" << Agni::Support::JsonString(location.m_File)
            << ",\"start_byte\":" << d.m_Span.m_Start << ",\"end_byte\":" << d.m_Span.m_End
            << ",\"start_line\":" << line << ",\"start_column\":" << col << ",\"end_line\":" << endline
            << ",\"end_column\":" << endcol << "},\"related\":[";
        size_t relatedCount = 0;
        const auto k_WriteRelated = [&](const Location& at, const std::string& message)
        {
            out << (relatedCount++ ? "," : "") << "{\"message\":" << Agni::Support::JsonString(UserText(message))
                << ",\"span\":";
            WriteSpan(out, at);
            out << '}';
        };
        ForEachRelated(d, k_Structured, k_WriteRelated);
        const auto* facts = k_Structured && d.m_Facts ? &*d.m_Facts : nullptr;
        out << "],\"notes\":[";
        if (facts)
        {
            for (size_t j = 0; j < facts->m_Notes.size(); ++j)
            {
                out << (j ? "," : "") << Agni::Support::JsonString(UserText(facts->m_Notes[j]));
            }
        }
        out << "],\"fixes\":[";
        if (facts && !facts->m_Reviews.empty())
        {
            size_t alternatives = 0;
            for (const auto& fix : facts->m_Reviews)
            {
                out << (alternatives++ ? "," : "") << "{\"title\":" << Agni::Support::JsonString(fix.m_Title)
                    << ",\"applicability\":\"requires_review\",\"edits\":[";
                size_t edits = 0;
                for (const auto& [k_Bytes, k_Replacement] : fix.m_Edits)
                {
                    out << (edits++ ? "," : "") << "{\"file\":" << Agni::Support::JsonString(fix.m_File)
                        << ",\"original_sha256\":" << Agni::Support::JsonString(fix.m_OriginalSha256)
                        << ",\"start_byte\":" << k_Bytes.m_Start << ",\"end_byte\":" << k_Bytes.m_End
                        << ",\"replacement\":" << Agni::Support::JsonString(k_Replacement) << '}';
                }
                out << "]}";
            }
        }
        else if (d.m_Fix)
        {
            if (const auto* sha = k_FileSha256(location.m_File))
            {
                const Span k_FixSpan = d.EditRange(
                    (location.m_Bytes.m_Start != 0 || location.m_Bytes.m_End != 0) ? location.m_Bytes : d.m_Span);
                out << "{\"title\":" << Agni::Support::JsonString(UserText(d.m_Message))
                    << ",\"applicability\":\"machine_applicable\",\"edits\":[{\"file\":"
                    << Agni::Support::JsonString(location.m_File)
                    << ",\"original_sha256\":" << Agni::Support::JsonString(*sha)
                    << ",\"start_byte\":" << k_FixSpan.m_Start << ",\"end_byte\":" << k_FixSpan.m_End
                    << ",\"replacement\":" << Agni::Support::JsonString(*d.m_Fix) << "}]}";
            }
        }
        out << ']';
        if (facts)
        {
            WriteFacts(out, *facts);
        }
        if (k_Structured)
        {
            const std::string_view k_Rule = facts ? std::string_view(facts->m_Rule) : std::string_view{};
            if (const auto* guide = DiagnosticRules::MigrationGuideFor(k_Rule, d.m_Code))
            {
                out << ",\"migration_id\":" << Agni::Support::JsonString(guide->Id());
            }
        }
        if (includeFixes)
        {
            WriteMachineEdits(out, source, d, location, all[i].m_HookedEdits);
        }
        out << '}';
    }
    out << "]}\n";
}

void PrintJsonReport(const Source& source, const std::map<std::string, std::string>& checks, const std::string& command,
                     const std::string& target, std::ostream& out, bool denyWarnings, DiagnosticVersion version,
                     bool includeFixes)
{
    FormatJsonReport(source, checks, command, target, out, denyWarnings, version, includeFixes);
}

void Source::Report(bool json, const std::map<std::string, std::string>& checks, const std::string& command,
                    const std::string& target, std::ostream& out, std::ostream& err, bool denyWarnings,
                    DiagnosticVersion version) const
{
    // The driver clears terminal progress before a final report. Buffered reports
    // must leave progress running.
    if (!json)
    {
        std::vector<std::pair<const Diagnostic*, const char*>> all;
        all.reserve(m_Diagnostics.size() + m_Warnings.size());
        for (const auto& d : m_Diagnostics)
        {
            all.emplace_back(&d, "error");
        }
        for (const auto& d : m_Warnings)
        {
            all.emplace_back(&d, d.m_LintLevel == LintLevel::Info ? "info" : "warning");
        }
        const bool k_ToCerr = &err == &std::cerr;
        RenderDiagnosticsHuman(*this, all, err, k_ToCerr && DiagnosticColor(),
                               k_ToCerr ? CurrentDiagnosticStyle() : DiagnosticStyle::Short, denyWarnings);
        return;
    }
    FormatJsonReport(*this, checks, command, target, out, denyWarnings, version, IncludeFixesEnabled());
}

} // namespace Agni
