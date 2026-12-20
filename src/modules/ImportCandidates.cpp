#include "modules/ImportCandidates.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "modules/candidate.h"
#include "source/PackagePlan.hpp"

namespace Agni
{
void AppendImportCandidates(const std::filesystem::path& moduleRoot, const std::filesystem::path& standardRoot,
                            const SourcePlan* sourcePlan, const std::string& packageId, const std::string& logicalName,
                            std::vector<ModuleCandidate>& candidates)
{
    const auto k_AppendRelative = [&](const std::filesystem::path& base, std::string relativeName,
                                      const std::string& ownerId, bool isStandard = false)
    {
        std::replace(relativeName.begin(), relativeName.end(), '.', '/');
        candidates.push_back({base / (relativeName + ".agni"), ownerId, isStandard});
    };
    if (!sourcePlan)
    {
        k_AppendRelative(moduleRoot, logicalName, packageId);
    }
    else
    {
        const auto& owner = sourcePlan->packages.at(packageId);
        k_AppendRelative(owner.source_root, logicalName, packageId);
        const auto k_Separator = logicalName.find('.');
        if (auto dependency = owner.dependencies.find(logicalName.substr(0, k_Separator));
            dependency != owner.dependencies.end())
        {
            const auto& target = sourcePlan->packages.at(dependency->second);
            if (k_Separator == std::string::npos)
            {
                if (!target.entry.empty())
                {
                    candidates.push_back({target.entry, dependency->second});
                }
            }
            else
            {
                k_AppendRelative(target.source_root, logicalName.substr(k_Separator + 1), dependency->second);
            }
        }
    }
    if ((logicalName == "std" || logicalName.starts_with("std.")) && !standardRoot.empty())
    {
        k_AppendRelative(standardRoot, logicalName, packageId, true);
    }
}
} // namespace Agni
