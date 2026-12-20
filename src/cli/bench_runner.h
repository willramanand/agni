#ifndef AGNI_SRC_CLI_BENCH_RUNNER_H_
#define AGNI_SRC_CLI_BENCH_RUNNER_H_

#include <string>

#include "package/features.h"

namespace crux::cli {
struct ProjectBuild;
struct ProjectReport;

int RunBenchmarks(ProjectReport& report, const ProjectBuild& build,
                  const project::FeatureSets& features,
                  const std::string& filter);
}  // namespace crux::cli

#endif  // AGNI_SRC_CLI_BENCH_RUNNER_H_
