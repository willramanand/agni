#ifndef AGNI_SRC_PACKAGE_DOCUMENT_H_
#define AGNI_SRC_PACKAGE_DOCUMENT_H_

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "package/error.h"
#include "toml_include.hpp"

namespace Agni::project::internal {

std::string NormalizeLf(std::string_view value);

std::string FormatDocument(const toml::table& table);

[[nodiscard]] std::expected<toml::table, Error> ReadDocument(
    const std::filesystem::path& path);

[[nodiscard]] std::expected<std::string, Error> RequireString(
    const toml::table& table, const std::string& key);

[[nodiscard]] std::expected<void, Error> WritableMetadata(
    const std::filesystem::path& path);

[[nodiscard]] std::expected<void, Error> WriteIfChanged(
    const std::vector<std::pair<std::filesystem::path, std::string>>& files);

[[nodiscard]] std::expected<void, Error> WriteIfChanged(
    const std::filesystem::path& path, const std::string& value);

[[nodiscard]] std::expected<void, Error> CheckMetadataSize(
    const std::filesystem::path& path, const std::string& value);

[[nodiscard]] std::expected<void, Error> WriteMetadata(
    const std::filesystem::path& path, const std::string& value);

}  // namespace Agni::project::internal

#endif  // AGNI_SRC_PACKAGE_DOCUMENT_H_
