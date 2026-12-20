#include <algorithm>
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
#include "diagnostic_related.hpp"
#include "diagnostic_render.hpp"
#include "diagnostic_rules.hpp"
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
} // namespace

void Source::Report(bool json, const std::map<std::string, std::string>& checks, const std::string& command,
                    const std::string& target, std::ostream& out, std::ostream& err, bool denyWarnings,
                    DiagnosticVersion version) const
{
    // The driver clears terminal progress before a final report. Buffered reports
    // must leave progress running.
    // Errors first, then warnings (same shape, severity from the list).
    std::vector<std::pair<const Diagnostic*, const char*>> all;
    all.reserve(m_Diagnostics.size() + m_Warnings.size());
    for (const auto& d : m_Diagnostics)
    {
        all.emplace_back(&d, "error");
    }
    for (const auto& d : m_Warnings)
    {
        all.emplace_back(&d, d.m_LintLevel == LintLevel::Info ? (json ? "note" : "info") : "warning");
    }
    if (!json)
    {
        const bool k_ToCerr = &err == &std::cerr;
        render_diagnostics_human(*this, all, err, k_ToCerr && diagnostic_color(),
                                 k_ToCerr ? diagnostic_style() : DiagnosticStyle::Short, denyWarnings);
        return;
    }
    const bool k_Unsupported = std::any_of(m_Diagnostics.begin(), m_Diagnostics.end(),
                                           [](const auto& d)
                                           {
                                               return d.m_Code == "E0901" || d.m_Code == "E0902";
                                           });
    const bool k_DeniedWarnings = denyWarnings && std::any_of(m_Warnings.begin(), m_Warnings.end(),
                                                              [](const auto& d)
                                                              {
                                                                  return d.m_LintLevel != LintLevel::Info;
                                                              });
    const bool k_Structured = version == DiagnosticVersion::V12;
    out << "{\"schema_version\":\"" << (k_Structured ? "1.2" : "1.1")
        << "\",\"language_version\":\"" CRUX_LANGUAGE_VERSION "\",\"compiler_version\":\"" CRUX_COMPILER_VERSION
           "\",\"command\":"
        << Agni::Support::JsonString(command) << ",\"status\":"
        << Agni::Support::JsonString(m_Diagnostics.empty() && !k_DeniedWarnings ? "success"
                                     : k_Unsupported                            ? "unsupported"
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
        if (file == m_Path || (!m_Path.empty() && SamePath(std::filesystem::path(file), std::filesystem::path(m_Path))))
        {
            auto [it, ok] = fileShaCache.emplace(file, sha256_hex(m_Text));
            (void)ok;
            return &it->second;
        }
        const auto k_Read = ReadBounded(std::filesystem::path(file), SourceSizeLimit());
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            fileShaCache.emplace(file, std::string{});
            return nullptr;
        }
        auto [it, ok] = fileShaCache.emplace(file, sha256_hex(k_Read.m_Text));
        (void)ok;
        return &it->second;
    };
    for (size_t i = 0; i < all.size(); ++i)
    {
        const auto& d = *all[i].first;
        auto location = d.m_Location.value_or(Locate(d.m_Span));
        auto [line, col] = location.m_Start;
        auto [endline, endcol] = location.m_End;
        out << (i ? "," : "") << "{\"code\":" << Agni::Support::JsonString(d.m_Code) << ",\"severity\":\""
            << all[i].second << "\",\"message\":"
            << Agni::Support::JsonString(UserText(diagnostic_rules::display_message(d, k_Structured)))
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
        for_each_related(d, k_Structured, k_WriteRelated);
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
            if (const auto* guide = diagnostic_rules::migration_guide_for(k_Rule, d.m_Code))
            {
                out << ",\"migration_id\":" << Agni::Support::JsonString(guide->id());
            }
        }
        out << '}';
    }
    out << "]}\n";
}

} // namespace Agni
