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
    if (paths.size() != 2 || paths[0].m_Path != "local/tools.agni" || paths[0].m_Package != "owner" ||
        paths[1].m_Path != dependency.m_Entry || paths[1].m_Package != "tools-id")
    {
        return false;
    }
    Agni::AppendImportCandidates("root", "shipped", &plan, "owner", "tools.net.api", paths);
    if (paths.size() != 4 || paths[2].m_Path != "local/tools/net/api.agni" ||
        paths[3].m_Path != "external/net/api.agni" || paths[3].m_Package != "tools-id")
    {
        return false;
    }
    paths.clear();
    dependency.m_Entry.clear();
    Agni::AppendImportCandidates("root", "shipped", &plan, "owner", "tools", paths);
    if (paths.size() != 1 || paths.front().m_Path != "local/tools.agni")
    {
        return false;
    }
    paths.clear();
    Agni::AppendImportCandidates("root", "shipped", nullptr, "owner", "std.io", paths);
    if (paths.size() != 2 || paths[0].m_Path != "root/std/io.agni" || paths[0].m_IsStd ||
        paths[1].m_Path != "shipped/std/io.agni" || !paths[1].m_IsStd)
    {
        return false;
    }
    paths.clear();
    Agni::AppendImportCandidates("root", "shipped", nullptr, "owner", "std_extra", paths);
    Agni::AppendImportCandidates("root", {}, nullptr, "owner", "std", paths);
    return paths.size() == 2 && !paths[0].m_IsStd && !paths[1].m_IsStd;
}
} // namespace

auto main() -> int
{
    return CheckCandidates() ? 0 : 1;
}
