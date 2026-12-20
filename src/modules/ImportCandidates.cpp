#include "modules/ImportCandidates.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "modules/Candidate.hpp"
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
        const auto& owner = sourcePlan->m_Packages.at(packageId);
        k_AppendRelative(owner.m_SourceRoot, logicalName, packageId);
        const auto k_Separator = logicalName.find('.');
        if (const auto k_Dependency = owner.m_Dependencies.find(logicalName.substr(0, k_Separator));
            k_Dependency != owner.m_Dependencies.end())
        {
            const auto& target = sourcePlan->m_Packages.at(k_Dependency->second);
            if (k_Separator == std::string::npos)
            {
                if (!target.m_Entry.empty())
                {
                    candidates.push_back({target.m_Entry, k_Dependency->second});
                }
            }
            else
            {
                k_AppendRelative(target.m_SourceRoot, logicalName.substr(k_Separator + 1), k_Dependency->second);
            }
        }
    }
    if ((logicalName == "std" || logicalName.starts_with("std.")) && !standardRoot.empty())
    {
        k_AppendRelative(standardRoot, logicalName, packageId, true);
    }
}
} // namespace Agni
