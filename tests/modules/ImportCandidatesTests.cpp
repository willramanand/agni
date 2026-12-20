#include "modules/ImportCandidates.hpp"

#include <filesystem>
#include <string>
#include <vector>
#include "modules/candidate.h"
#include "source/PackagePlan.hpp"

namespace
{
[[nodiscard]]
auto CheckCandidates() -> bool
{
    Agni::SourcePlan plan;
    auto& owner = plan.packages["owner"];
    owner.source_root = "local";
    owner.dependencies["tools"] = "tools-id";
    auto& dependency = plan.packages["tools-id"];
    dependency.source_root = "external";
    dependency.entry = "external/main.agni";
    std::vector<Agni::ModuleCandidate> paths;
    Agni::AppendImportCandidates("root", "shipped", &plan, "owner", "tools", paths);
    if (paths.size() != 2 || paths[0].path != "local/tools.agni" || paths[0].package != "owner" ||
        paths[1].path != dependency.entry || paths[1].package != "tools-id")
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
    dependency.entry.clear();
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
