#ifndef AGNI_SRC_PACKAGE_RESOLVE_H_
#define AGNI_SRC_PACKAGE_RESOLVE_H_

#include <filesystem>

#include "package/package_graph.h"

namespace crux::project {

// `offline` (RF2.c PK.1): a git dependency missing from the cache is an error,
// never fetched.
Graph Resolve(const std::filesystem::path& root, bool locked, bool prepare,
              bool offline = false,
              const std::filesystem::path& logical_root = {});

void CreateProject(const std::filesystem::path& destination, bool library);

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_RESOLVE_H_
