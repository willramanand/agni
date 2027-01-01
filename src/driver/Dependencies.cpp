#include "driver/Dependencies.hpp"

#include <expected>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <string_view>
#include <tuple>
#include <vector>

#include "cache/InputManifest.hpp"
#include "driver/FileExport.hpp"
#include "driver/FileRequest.hpp"
#include "link/VendorNotices.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "platform/Files.hpp"
#include "source/InputProbe.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
auto UniqueInputProbes(const Program& program) -> std::vector<InputProbe>
{
    std::vector<InputProbe> probes;
    std::set<std::tuple<char, std::string_view, std::string_view, std::string_view>> seen;
    for (const auto& probe : program.m_InputsLog)
    {
        if (seen.emplace(static_cast<char>(probe.m_Kind), probe.m_Path, probe.m_Other, probe.m_Result).second)
        {
            probes.push_back(probe);
        }
    }
    return probes;
}

namespace Fs = std::filesystem;

auto CollectDependencies(const FileRequest& fileRequest, const Program& program, bool exporting,
                         const std::vector<InputFile>& extraFiles, const Fs::path& extraRuntime)
    -> std::vector<std::string>
{
    std::vector<std::string> deps;
    deps.reserve(program.m_Units.size() + extraFiles.size() + fileRequest.m_LinkArchives.size() + 5);
    for (const auto& unit : program.m_Units)
    {
        deps.push_back(unit->m_Source->m_Path);
        for (const auto& file : unit->m_Embedded)
        {
            deps.push_back(file.m_Path);
        }
    }
    const auto k_NoticesPath = ThirdPartyNoticesPath(fileRequest.m_Output);
    for (const auto& file : extraFiles)
    {
        if (file.m_Path != k_NoticesPath)
        {
            deps.push_back(file.m_Path);
        }
    }
    if (!extraRuntime.empty())
    {
        deps.push_back(extraRuntime.string());
    }
    const auto k_AbsNorm = [](const Fs::path& p)
    {
        std::error_code ec;
        const auto k_Abs = Fs::absolute(p, ec);
        return (ec ? p : k_Abs).lexically_normal().string();
    };
    if (!fileRequest.m_SourcePlanPath.empty())
    {
        deps.push_back(k_AbsNorm(fileRequest.m_SourcePlanPath));
    }
    if (!fileRequest.m_TestModulesPath.empty())
    {
        deps.push_back(k_AbsNorm(fileRequest.m_TestModulesPath));
    }
    if (!fileRequest.m_PgoUsePath.empty())
    {
        deps.push_back(k_AbsNorm(fileRequest.m_PgoUsePath));
    }
    if (!fileRequest.m_PanicGate.m_AllowlistPath.empty())
    {
        deps.push_back(k_AbsNorm(fileRequest.m_PanicGate.m_AllowlistPath));
    }
    if (exporting)
    {
        deps.push_back(k_AbsNorm(fileRequest.m_FileExport.m_Selector));
    }
    for (const auto& archive : fileRequest.m_LinkArchives)
    {
        deps.push_back(archive);
    }
    return deps;
}

auto WriteDepfile(const FileRequest& fileRequest, std::string_view depTarget, const std::vector<std::string>& deps)
    -> std::expected<void, std::string>
{
    if (fileRequest.m_EmitDepsPath.empty())
    {
        return {};
    }
    if (!fileRequest.m_EmitDepsPath.parent_path().empty())
    {
        std::error_code ec;
        Fs::create_directories(fileRequest.m_EmitDepsPath.parent_path(), ec);
    }
    return TryWriteWholeFile(fileRequest.m_EmitDepsPath, FormatDepfile(depTarget, deps));
}
} // namespace Agni
