#ifndef AGNI_SRC_PACKAGE_LOCK_WRITER_H_
#define AGNI_SRC_PACKAGE_LOCK_WRITER_H_

#include <set>
#include <string>

#include "package/package_graph.h"
#include "toml_include.hpp"

namespace crux::project::internal {

toml::table EncodeLock(const Graph& graph);

std::set<std::string> LockPackageIds(const toml::table& data);

toml::table WithCImportRows(toml::table fresh, const toml::table& old);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_LOCK_WRITER_H_
