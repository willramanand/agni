#include "diagnostics/diagnostic.h"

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
#include "hash.hpp"
#include "platform/files.h"
#include "protocol/json_string.h"
#include "source/package_spelling.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"

namespace crux {

std::optional<DiagnosticVersion> diagnostic_version(std::string_view value) {
    if (value == "1.1") {
        return DiagnosticVersion::v11;
    }
    if (value == "1.2") {
        return DiagnosticVersion::v12;
    }
    return std::nullopt;
}

namespace {
void write_span(std::ostream& out, const Location& at) {
    out << "{\"file\":" << json_string(at.file) << ",\"start_byte\":" << at.bytes.start
        << ",\"end_byte\":" << at.bytes.end << ",\"start_line\":" << at.start.first
        << ",\"start_column\":" << at.start.second << ",\"end_line\":" << at.end.first
        << ",\"end_column\":" << at.end.second << '}';
}

void write_facts(std::ostream& out, const DiagnosticFacts& facts) {
    out << ",\"kind\":" << json_string(facts.kind) << ",\"rule\":" << json_string(facts.rule)
        << ",\"attempted\":{\"operation\":" << json_string(facts.operation);
    if (!facts.place.empty()) {
        out << ",\"place\":" << json_string(user_text(facts.place));
    }
    out << "},\"origin\":[";
    for (size_t i = 0; i < facts.origin.size(); ++i) {
        const auto& origin = facts.origin[i];
        out << (i ? "," : "") << "{\"role\":" << json_string(origin.role)
            << ",\"message\":" << json_string(user_text(origin.message)) << ",\"span\":";
        write_span(out, origin.location);
        out << '}';
    }
    out << ']';
}
} // namespace

void Source::report(bool json, const std::map<std::string, std::string>& checks,
                    const std::string& command, const std::string& target, std::ostream& out,
                    std::ostream& err, bool deny_warnings, DiagnosticVersion version) const {
    // The driver clears terminal progress before a final report. Buffered reports
    // must leave progress running.
    // Errors first, then warnings (same shape, severity from the list).
    std::vector<std::pair<const Diagnostic*, const char*>> all;
    all.reserve(diagnostics.size() + warnings.size());
    for (const auto& d : diagnostics) {
        all.emplace_back(&d, "error");
    }
    for (const auto& d : warnings) {
        all.emplace_back(&d,
                         d.lint_level == LintLevel::Info ? (json ? "note" : "info") : "warning");
    }
    if (!json) {
        const bool to_cerr = &err == &std::cerr;
        render_diagnostics_human(*this, all, err, to_cerr && diagnostic_color(),
                                 to_cerr ? diagnostic_style() : DiagnosticStyle::Short,
                                 deny_warnings);
        return;
    }
    bool unsupported = std::any_of(diagnostics.begin(), diagnostics.end(), [](const auto& d) {
        return d.code == "E0901" || d.code == "E0902";
    });
    const bool denied_warnings =
        deny_warnings && std::any_of(warnings.begin(), warnings.end(),
                                     [](const auto& d) { return d.lint_level != LintLevel::Info; });
    const bool structured = version == DiagnosticVersion::v12;
    out << "{\"schema_version\":\"" << (structured ? "1.2" : "1.1")
        << "\",\"language_version\":\"" CRUX_LANGUAGE_VERSION
           "\",\"compiler_version\":\"" CRUX_COMPILER_VERSION "\",\"command\":"
        << json_string(command) << ",\"status\":"
        << json_string(diagnostics.empty() && !denied_warnings ? "success"
                       : unsupported                           ? "unsupported"
                                                               : "error")
        << ",\"target\":" << json_string(target) << ",\"checks\":{";
    size_t count = 0;
    for (const auto& [name, status] : checks) {
        out << (count++ ? "," : "") << json_string(name) << ':' << json_string(status);
    }
    out << "},\"diagnostics\":[";
    std::unordered_map<std::string, std::string> file_sha_cache;
    const auto file_sha256 = [&](const std::string& file) -> const std::string* {
        if (file.empty()) {
            return nullptr;
        }
        if (const auto it = file_sha_cache.find(file); it != file_sha_cache.end()) {
            return it->second.empty() ? nullptr : &it->second;
        }
        if (file == path ||
            (!path.empty() && SamePath(std::filesystem::path(file), std::filesystem::path(path)))) {
            auto [it, ok] = file_sha_cache.emplace(file, sha256_hex(text));
            (void)ok;
            return &it->second;
        }
        const auto read = ReadBounded(std::filesystem::path(file), source_size_limit());
        if (read.status != BoundedRead::kOk) {
            file_sha_cache.emplace(file, std::string{});
            return nullptr;
        }
        auto [it, ok] = file_sha_cache.emplace(file, sha256_hex(read.text));
        (void)ok;
        return &it->second;
    };
    for (size_t i = 0; i < all.size(); ++i) {
        const auto& d = *all[i].first;
        auto location = d.location.value_or(locate(d.span));
        auto [line, col] = location.start;
        auto [endline, endcol] = location.end;
        out << (i ? "," : "") << "{\"code\":" << json_string(d.code) << ",\"severity\":\""
            << all[i].second << "\",\"message\":"
            << json_string(user_text(diagnostic_rules::display_message(d, structured)))
            << ",\"primary_span\":{\"file\":" << json_string(location.file)
            << ",\"start_byte\":" << d.span.start << ",\"end_byte\":" << d.span.end
            << ",\"start_line\":" << line << ",\"start_column\":" << col
            << ",\"end_line\":" << endline << ",\"end_column\":" << endcol << "},\"related\":[";
        size_t related_count = 0;
        const auto write_related = [&](const Location& at, const std::string& message) {
            out << (related_count++ ? "," : "")
                << "{\"message\":" << json_string(user_text(message)) << ",\"span\":";
            write_span(out, at);
            out << '}';
        };
        for_each_related(d, structured, write_related);
        const auto* facts = structured && d.facts ? &*d.facts : nullptr;
        out << "],\"notes\":[";
        if (facts) {
            for (size_t j = 0; j < facts->notes.size(); ++j) {
                out << (j ? "," : "") << json_string(user_text(facts->notes[j]));
            }
        }
        out << "],\"fixes\":[";
        if (facts && !facts->reviews.empty()) {
            size_t alternatives = 0;
            for (const auto& fix : facts->reviews) {
                out << (alternatives++ ? "," : "") << "{\"title\":" << json_string(fix.title)
                    << ",\"applicability\":\"requires_review\",\"edits\":[";
                size_t edits = 0;
                for (const auto& [bytes, replacement] : fix.edits) {
                    out << (edits++ ? "," : "") << "{\"file\":" << json_string(fix.file)
                        << ",\"original_sha256\":" << json_string(fix.original_sha256)
                        << ",\"start_byte\":" << bytes.start << ",\"end_byte\":" << bytes.end
                        << ",\"replacement\":" << json_string(replacement) << '}';
                }
                out << "]}";
            }
        } else if (d.fix) {
            if (const auto* sha = file_sha256(location.file)) {
                const Span fix_span = d.edit_range(
                    (location.bytes.start != 0 || location.bytes.end != 0) ? location.bytes
                                                                           : d.span);
                out << "{\"title\":" << json_string(user_text(d.message))
                    << ",\"applicability\":\"machine_applicable\",\"edits\":[{\"file\":"
                    << json_string(location.file) << ",\"original_sha256\":" << json_string(*sha)
                    << ",\"start_byte\":" << fix_span.start << ",\"end_byte\":" << fix_span.end
                    << ",\"replacement\":" << json_string(*d.fix) << "}]}";
            }
        }
        out << ']';
        if (facts) {
            write_facts(out, *facts);
        }
        if (structured) {
            const std::string_view rule =
                facts ? std::string_view(facts->rule) : std::string_view{};
            if (const auto* guide = diagnostic_rules::migration_guide_for(rule, d.code)) {
                out << ",\"migration_id\":" << json_string(guide->id());
            }
        }
        out << '}';
    }
    out << "]}\n";
}

} // namespace crux
