#include "link/ThinLto.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "link/FlagMatch.hpp"
#include "NativeTools.hpp"

namespace Agni
{

namespace Fs = std::filesystem;
namespace
{
auto ThinLtoLinkerSupported() -> bool
{
    const std::string k_Name = NativeTools::Linker().filename().string();
    return LinkInternal::AsciiIContains(k_Name, "lld");
}
} // namespace
auto ThinLtoLinkArguments(std::string_view os, const Fs::path& cacheDir, int optLevel, std::size_t jobs)
    -> std::vector<std::string>
{
    if (!ThinLtoLinkerSupported())
    {
        return {};
    }
    const int k_Clamped = std::clamp(optLevel, 0, 3);
    if (os == "windows")
    {
        std::vector<std::string> args{"/lldltocache:" + cacheDir.string(), "/opt:lldlto=" + std::to_string(k_Clamped)};
        if (jobs != 0)
        {
            args.push_back("/opt:lldltojobs=" + std::to_string(jobs));
        }
        return args;
    }
    if (os == "linux")
    {
        const std::size_t k_EffectiveJobs =
            jobs > 0 ? jobs : DefaultCodegenWorkers(std::numeric_limits<std::size_t>::max(), k_Clamped);
        // Note: LLVM-C's LLVMWriteBitcodeToMemoryBuffer writes bitcode without a
        // ModuleSummaryIndex; ld.lld links bitcode without --lto=thin (which
        // requires UnifiedLTO flags) while accepting
        // --thinlto-cache-dir, --thinlto-jobs, and --lto-O<n>.
        return {"--thinlto-cache-dir=" + cacheDir.string(), "--lto-O" + std::to_string(k_Clamped),
                "--thinlto-jobs=" + std::to_string(k_EffectiveJobs)};
    }
    return {};
}

} // namespace Agni
