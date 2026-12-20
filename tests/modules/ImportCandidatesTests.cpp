#include "modules/ImportCandidates.hpp"

#include <filesystem>
#include <string>
#include <vector>
#include "modules/Candidate.hpp"
#include "source/PackagePlan.hpp"

namespace
{
[[nodiscard]]
auto CheckCandidates() -> bool
{
    Agni::SourcePlan plan;
    auto& owner = plan.m_Packages["owner"];
    owner.m_SourceRoot = "local";
    owner.m_Dependencies["tools"] = "tools-id";
    auto& dependency = plan.m_Packages["tools-id"];
    dependency.m_SourceRoot = "external";
    dependency.m_Entry = "external/main.agni";
    std::vector<Agni::ModuleCandidate> paths;
    Agni::AppendImportCandidates("root", "shipped", &plan, "owner", "tools", paths);
    if (paths.size() != 2 || paths[0].path != "local/tools.agni" || paths[0].package != "owner" ||
        paths[1].path != dependency.m_Entry || paths[1].package != "tools-id")
    {
        return false;
    }
    Agni::AppendImportCandidates("root", "shipped", &plan, "owner", "tools.net.api", paths);
    if (paths.size() != 4 || paths[2].path != "local/tools/net/api.agni" || paths[3].path != "external/net/api.agni" ||
        paths[3].package != "tools-id")
    {
        return false;
    }
    paths.clear();
    dependency.m_Entry.clear();
    Agni::AppendImportCandidates("root", "shipped", &plan, "owner", "tools", paths);
    if (paths.size() != 1 || paths.front().path != "local/tools.agni")
    {
        return false;
    }
    paths.clear();
    Agni::AppendImportCandidates("root", "shipped", nullptr, "owner", "std.io", paths);
    if (paths.size() != 2 || paths[0].path != "root/std/io.agni" || paths[0].is_std ||
        paths[1].path != "shipped/std/io.agni" || !paths[1].is_std)
    {
        return false;
    }
    paths.clear();
    Agni::AppendImportCandidates("root", "shipped", nullptr, "owner", "std_extra", paths);
    Agni::AppendImportCandidates("root", {}, nullptr, "owner", "std", paths);
    return paths.size() == 2 && !paths[0].is_std && !paths[1].is_std;
}
} // namespace

auto main() -> int
{
    return CheckCandidates() ? 0 : 1;
}
