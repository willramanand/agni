#include "driver/LinkInputs.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cache/StdlibEligibility.hpp"
#include "driver/CacheState.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/LinkRuntime.hpp"
#include "driver/LinkStaging.hpp"
#include "driver/SharedDependencies.hpp"
#include "link/StdBundle.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "StageTimer.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
auto OrderLinkInputs(const SharedDependencyPlan& plan, const SharedDependencies& shared, bool coffIndexedBundle,
                     bool usePersistentLinkCache) -> std::vector<std::string>
{
    const size_t k_CguCount = plan.m_Cgus.m_Cgus.size();
    std::vector<std::string> linkInputs;
    linkInputs.reserve(k_CguCount + 4);
    // Phase 4B: at O0 executable links with >= 4 `shipped_std` CGUs (not already
    // in `dev-deps`), collapse those stdlib objects into a single verified
    // deterministic static archive (cached under `<cache_root>/bundles/` in
    // incremental mode, staged under `--no-incremental` so `--verify-incremental`
    // stays byte-identical).
    std::optional<Fs::path> stdBundlePath;
    std::vector<bool> bundledCgu(k_CguCount, false);
    if (!plan.m_FilePlan.m_Optimize && plan.m_FileRequest.m_LibraryKind.empty() &&
        plan.m_FileRequest.m_Sanitize.empty())
    {
        std::vector<StdBundleMember> stdMembers;
        for (size_t i = 0; i < k_CguCount; ++i)
        {
            if (IsStdCacheEligible(plan.m_Program, plan.m_Cgus, i) && !shared.m_Units[i])
            {
                stdMembers.push_back(StdBundleMember{plan.m_Artifacts.m_Keys[i], plan.m_Artifacts.m_Digests[i],
                                                     plan.m_Artifacts.m_Objects[i]});
            }
        }
        if (stdMembers.size() >= k_StdBundleMinObjects)
        {
            const StageScope k_BundleStage("std_bundle");
            stdBundlePath = PrepareStdBundle(
                plan.m_CacheState.k_Secret, plan.m_FilePlan.m_Triple, plan.m_FilePlan.m_Selected->m_Arch,
                std::move(stdMembers), usePersistentLinkCache ? plan.m_FileRequest.m_CacheRoot : Fs::path{},
                plan.m_Staging.m_Path / (coffIndexedBundle ? "std-bundle.lib" : "std-bundle.a"),
                usePersistentLinkCache ? &plan.m_CacheState.m_StatIndex : nullptr, coffIndexedBundle);
            if (stdBundlePath)
            {
                for (size_t i = 0; i < k_CguCount; ++i)
                {
                    if (IsStdCacheEligible(plan.m_Program, plan.m_Cgus, i) && !shared.m_Units[i])
                    {
                        bundledCgu[i] = true;
                    }
                }
            }
        }
    }
    bool bundleInserted = false;
    for (size_t i = 0; i < k_CguCount; ++i)
    {
        if (shared.m_Units[i])
        {
            continue;
        }
        if (bundledCgu[i] && stdBundlePath)
        {
            if (!bundleInserted)
            {
                if (coffIndexedBundle)
                {
                    linkInputs.push_back(stdBundlePath->string());
                }
                else
                {
                    linkInputs.emplace_back("--whole-archive");
                    linkInputs.push_back(stdBundlePath->string());
                    linkInputs.emplace_back("--no-whole-archive");
                }
                bundleInserted = true;
            }
            continue;
        }
        linkInputs.push_back(plan.m_Artifacts.m_Objects[i].string());
    }
    if (!shared.m_Result || !shared.m_Result->m_IncludesRuntime)
    {
        // On ELF executables without sanitizers or shared dev-deps, wrap the runtime object in
        // --start-lib/--end-lib so programs that never call panic/runtime helpers do not eagerly
        // pull libgcc outline-atomics constructors (e.g. aarch64 init_have_lse_atomics) or dead
        // mapping symbols into the output image.
        const bool k_LazyElfRuntime = std::string_view(plan.m_FilePlan.m_Selected->m_Os) != "windows" &&
                                      !coffIndexedBundle && plan.m_FileRequest.m_Sanitize.empty() &&
                                      plan.m_FileRequest.m_LibraryKind.empty() && !shared.m_Result;
        if (k_LazyElfRuntime)
        {
            linkInputs.emplace_back("--start-lib");
            linkInputs.push_back(plan.m_Runtime.m_LinkedRuntime.string());
            linkInputs.emplace_back("--end-lib");
        }
        else
        {
            linkInputs.push_back(plan.m_Runtime.m_LinkedRuntime.string());
        }
    }
    for (size_t v = 0; v < plan.m_Runtime.m_Vendored.m_Archives.size(); ++v)
    {
        if (!shared.m_Archives[v])
        {
            linkInputs.push_back(plan.m_Runtime.m_Vendored.m_Archives[v].string());
        }
    }
    // VG G3a (PK.2): compiled host C / C++ archives from [c-source.*].
    for (const auto& archive : plan.m_FileRequest.m_LinkArchives)
    {
        linkInputs.push_back(archive);
    }
    if (shared.m_Result)
    {
        linkInputs.push_back(shared.m_Result->m_LinkInput.string());
        for (const auto& extra : shared.m_Result->m_ExtraShards)
        {
            linkInputs.push_back(extra.m_LinkInput.string());
        }
    }
    linkInputs.push_back(plan.m_Runtime.m_LinkedInt128.string());
    for (const size_t k_Size : plan.m_Artifacts.m_Sizes)
    {
        plan.m_Timings.m_Counters.m_LinkInputBytes += k_Size;
    }
    plan.m_Timings.m_Counters.m_LinkInputBytes +=
        plan.m_FilePlan.m_RuntimeBytes.size() + plan.m_FilePlan.m_Int128Bytes.size();

    return linkInputs;
}
} // namespace Agni
