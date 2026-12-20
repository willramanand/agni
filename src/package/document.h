#ifndef AGNI_SRC_PACKAGE_DOCUMENT_H_
#define AGNI_SRC_PACKAGE_DOCUMENT_H_

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "toml_include.hpp"

namespace crux::project::internal {

std::string NormalizeLf(std::string_view value);

std::string FormatDocument(const toml::table& table);

toml::table ReadDocument(const std::filesystem::path& path);

std::string RequireString(const toml::table& table, const std::string& key);

void WritableMetadata(const std::filesystem::path& path);

void WriteIfChanged(
    const std::vector<std::pair<std::filesystem::path, std::string>>& files);

void WriteIfChanged(const std::filesystem::path& path,
                    const std::string& value);

void CheckMetadataSize(const std::filesystem::path& path,
                       const std::string& value);

void WriteMetadata(const std::filesystem::path& path, const std::string& value);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_DOCUMENT_H_
