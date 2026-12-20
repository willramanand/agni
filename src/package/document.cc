#include "package/document.h"

#include "platform/files.h"
#include "support/tool_name.h"
#include "toml_include.hpp"
#include <cstddef>
#include <fstream>
#include <tuple>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "package/diagnostic.h"
#include "source/source_limits.h"
#include <exception>
#include <filesystem>
#include <ios>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace crux::project::internal {

std::string NormalizeLf(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\r') {
            if (i + 1 < value.size() && value[i + 1] == '\n') {
                continue;
            }
            out.push_back('\n');
        } else {
            out.push_back(value[i]);
        }
    }
    return out;
}


std::string FormatDocument(const toml::table& table) {
    std::ostringstream out;
    out << table;
    std::string rendered = NormalizeLf(out.str());
    if (rendered.empty() || rendered.back() != '\n') {
        rendered.push_back('\n');
    }
    return rendered;
}


toml::table ReadDocument(const fs::path& path) {
    if (!fs::is_regular_file(path)) {
        FailPackage("PKG0002", "missing input: " + path.string() +
                            "; prepare declared dependencies with " + std::string(tool_name) +
                            " fetch");
    }
    // The limit is enforced on the bytes read, not the stat size, which can understate a
    // growing file or a /proc-style file that reports 0.
    auto input = ReadBounded(path, metadata_size_limit());
    if (input.status == BoundedRead::kTooLarge) {
        FailPackage("PKG0001",
             "manifest/lock input exceeds " + metadata_size_limit_text() + ": " + path.string());
    }
    if (input.status != BoundedRead::kOk) {
        FailPackage("PKG0002", "cannot read input: " + path.string());
    }
    try {
        return toml::parse(input.text, path.string());
    } catch (const toml::parse_error& error) {
        FailPackage("PKG0001",
             "invalid TOML in " + path.string() + ": " + std::string(error.description()));
    }
}


std::string RequireString(const toml::table& table, const std::string& key) {
    auto value = table[key].value<std::string>();
    if (!value || value->empty()) {
        FailPackage("PKG0001", "required nonempty string: " + key);
    }
    return *value;
}


void WritableMetadata(const fs::path& path) {
    if (fs::is_symlink(path) || (fs::is_regular_file(path) && fs::hard_link_count(path) > 1)) {
        FailPackage("PKG0003",
             "linked project metadata requires an explicit manual update: " + path.string());
    }
    if (fs::exists(path) && !fs::is_regular_file(path)) {
        FailPackage("PKG0003", "project metadata path is not a regular file: " + path.string());
    }
}


// Each changed file is written to `<name>.staged` beside its target and renamed over it, so an
// I/O failure never leaves a truncated file. Every file is staged before any is published: a
// failed write leaves all targets untouched and removes the staged copies. Files publish in the
// order given (callers put the lock before the manifest), each by an atomic rename.
void WriteIfChanged(const std::vector<std::pair<fs::path, std::string>>& files) {
    // Only staging files this call created are listed, so cleanup never removes a foreign entry.
    std::vector<std::pair<fs::path, fs::path>> staged;
    auto discard = [&](size_t from) {
        for (size_t i = from; i < staged.size(); ++i) {
            std::error_code ignored;
            fs::remove(staged[i].first, ignored);
        }
    };
    try {
        for (const auto& [path, value] : files) {
            WritableMetadata(path);
            // Reading one byte past the expected size is enough to tell whether the file differs.
            const auto current = ReadBounded(path, value.size());
            if (current.status == BoundedRead::kOk && current.text == value) {
                continue;
            }
            // A rename would replace a read-only file the in-place writer refused; keep refusing.
            if (fs::exists(path) && !std::ofstream(path, std::ios::binary | std::ios::app)) {
                throw std::runtime_error("cannot write " + path.string());
            }
            auto temporary = path;
            temporary += ".staged";
            StageFile(temporary, value, path);
            staged.emplace_back(temporary, path);
        }
    } catch (...) {
        discard(0);
        throw;
    }
    for (size_t i = 0; i < staged.size(); ++i) {
        try {
            PublishFile(staged[i].first, staged[i].second);
        } catch (const std::exception& error) {
            discard(i + 1);
            if (i == 0) {
                throw;
            }
            // Earlier files are already replaced; say which, so the pair can be repaired.
            std::string replaced;
            for (size_t j = 0; j < i; ++j) {
                replaced += (j ? ", " : "") + staged[j].second.string();
            }
            throw std::runtime_error(std::string(error.what()) + "; already replaced: " + replaced +
                                     " (run `" + std::string(tool_name) +
                                     " fetch` to re-resolve the lock)");
        }
    }
}


void WriteIfChanged(const fs::path& path, const std::string& value) {
    WriteIfChanged({{path, value}});
}


// Current manifest / lock: refuse to write what the next read would refuse.
void CheckMetadataSize(const fs::path& path, const std::string& value) {
    if (value.size() > metadata_size_limit()) {
        FailPackage("PKG0001", "generated metadata (" + std::to_string(value.size()) + " bytes) exceeds " +
                            metadata_size_limit_text() + "; nothing was written: " + path.string());
    }
}


void WriteMetadata(const fs::path& path, const std::string& value) {
    CheckMetadataSize(path, value);
    WriteIfChanged(path, value);
}


} // namespace crux::project::internal
