#pragma once

#include <expected>
#include <set>
#include <string>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {

std::expected<toml::table, Error> EncodeLock(const Graph& graph);

std::set<std::string> LockPackageIds(const toml::table& data);

toml::table WithCImportRows(toml::table fresh, const toml::table& old);

}  // namespace Agni::project::internal
