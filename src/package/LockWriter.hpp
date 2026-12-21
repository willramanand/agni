#pragma once

#include <expected>
#include <set>
#include <string>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

auto EncodeLock(const Graph& graph) -> std::expected<toml::table, Error>;

auto LockPackageIds(const toml::table& data) -> std::set<std::string>;

auto WithCImportRows(toml::table fresh, const toml::table& old) -> toml::table;

} // namespace Agni::Project::Internal
