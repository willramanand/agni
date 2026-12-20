#ifndef AGNI_SRC_PACKAGE_DOCUMENT_H_
#define AGNI_SRC_PACKAGE_DOCUMENT_H_

#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "project.hpp"
#include "toml_include.hpp"

namespace crux::project::internal {

std::string NormalizeLf(std::string_view value);


std::string FormatDocument(const toml::table& table);


toml::table ReadDocument(const fs::path& path);


std::string RequireString(const toml::table& table, const std::string& key);


void WritableMetadata(const fs::path& path);


void WriteIfChanged(const std::vector<std::pair<fs::path, std::string>>& files);


void WriteIfChanged(const fs::path& path, const std::string& value);


void CheckMetadataSize(const fs::path& path, const std::string& value);


void WriteMetadata(const fs::path& path, const std::string& value);


} // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_DOCUMENT_H_
