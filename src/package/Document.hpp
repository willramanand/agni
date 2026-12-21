#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "package/Error.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

auto NormalizeLf(std::string_view value) -> std::string;

auto FormatDocument(const toml::table& table) -> std::string;

[[nodiscard]]
auto ReadDocument(const std::filesystem::path& path) -> std::expected<toml::table, Error>;

[[nodiscard]]
auto RequireString(const toml::table& table, const std::string& key) -> std::expected<std::string, Error>;

[[nodiscard]]
auto WritableMetadata(const std::filesystem::path& path) -> std::expected<void, Error>;

[[nodiscard]]
auto WriteIfChanged(const std::vector<std::pair<std::filesystem::path, std::string>>& files)
    -> std::expected<void, Error>;

[[nodiscard]]
auto WriteIfChanged(const std::filesystem::path& path, const std::string& value) -> std::expected<void, Error>;

[[nodiscard]]
auto CheckMetadataSize(const std::filesystem::path& path, const std::string& value) -> std::expected<void, Error>;

[[nodiscard]]
auto WriteMetadata(const std::filesystem::path& path, const std::string& value) -> std::expected<void, Error>;

} // namespace Agni::Project::Internal
