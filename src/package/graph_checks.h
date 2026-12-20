#ifndef AGNI_SRC_PACKAGE_GRAPH_CHECKS_H_
#define AGNI_SRC_PACKAGE_GRAPH_CHECKS_H_

#include <string>
#include <vector>

#include "package/package_graph.h"
#include "toml_include.hpp"

namespace crux::project::internal {

void ValidateCycle(const Graph& graph);

std::vector<std::string> ReadLockGitRefs(const toml::table& row,
                                         const char* single_key,
                                         const char* multi_key,
                                         const char* fail_message);

void PopulateGitPackageSelectors(Graph& graph);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_GRAPH_CHECKS_H_
