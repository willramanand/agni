#ifndef AGNI_SRC_PACKAGE_LOCK_WRITER_H_
#define AGNI_SRC_PACKAGE_LOCK_WRITER_H_

#include <expected>
#include <set>
#include <string>

#include "package/error.h"
#include "package/package_graph.h"
#include "toml_include.hpp"

namespace crux::project::internal {

std::expected<toml::table, Error> EncodeLock(const Graph& graph);

std::set<std::string> LockPackageIds(const toml::table& data);

toml::table WithCImportRows(toml::table fresh, const toml::table& old);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_LOCK_WRITER_H_
