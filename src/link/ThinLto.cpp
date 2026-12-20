#include "link/ThinLto.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "native_tools.hpp"

namespace Agni {

namespace fs = std::filesystem;
namespace {
bool ThinLtoLinkerSupported() {
  const std::string name = native_tools::linker().filename().string();
  return name.find("lld") != std::string::npos;
}
}  // namespace
std::vector<std::string> ThinLtoLinkArguments(std::string_view os,
                                              const fs::path& cache_dir,
                                              int opt_level, std::size_t jobs) {
  if (!ThinLtoLinkerSupported()) {
    return {};
  }
  const int clamped = std::clamp(opt_level, 0, 3);
  if (os == "windows") {
    std::vector<std::string> args{"/lldltocache:" + cache_dir.string(),
                                  "/opt:lldlto=" + std::to_string(clamped)};
    if (jobs != 0) {
      args.push_back("/opt:lldltojobs=" + std::to_string(jobs));
    }
    return args;
  }
  if (os == "linux") {
    const std::size_t effective_jobs =
        jobs > 0 ? jobs
                 : DefaultCodegenWorkers(
                       std::numeric_limits<std::size_t>::max(), clamped);
    // Note: LLVM-C's LLVMWriteBitcodeToMemoryBuffer writes bitcode without a
    // ModuleSummaryIndex; ld.lld links bitcode without --lto=thin (which
    // requires UnifiedLTO flags) while accepting
    // --thinlto-cache-dir, --thinlto-jobs, and --lto-O<n>.
    return {"--thinlto-cache-dir=" + cache_dir.string(),
            "--lto-O" + std::to_string(clamped),
            "--thinlto-jobs=" + std::to_string(effective_jobs)};
  }
  return {};
}

}  // namespace Agni
