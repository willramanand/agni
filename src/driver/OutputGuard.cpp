#include "driver/OutputGuard.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_set>

#include "driver/FileExport.hpp"
#include "driver/FileRequest.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Files.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "stage_timer.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

void OutputGuard::IndexRequiredInputs()
{
    m_Ready = true;
    std::unordered_set<std::string> seen;
    const auto k_AddAlways = [&](const Fs::path& path)
    {
        if (!path.empty() && seen.insert(path.string()).second)
        {
            m_Always.push_back(GuardEntry{path, false, false, std::nullopt, std::nullopt});
        }
    };
    k_AddAlways(m_Request.m_SourcePlanPath);
    k_AddAlways(m_Request.m_FileExport.m_Selector);
    if (m_Plan)
    {
        for (const auto& [k_Id, k_Package] : m_Plan->m_Packages)
        {
            (void)k_Id;
            k_AddAlways(k_Package.m_Entry);
        }
    }
    k_AddAlways(m_Program.m_Units.front()->m_Source->m_Path);
}
void OutputGuard::Probe(GuardEntry& entry)
{
    if (!entry.m_Probed)
    {
        entry.m_Probed = true;
        std::error_code entryEc;
        entry.m_Exists = Fs::exists(entry.m_Path, entryEc) && !entryEc;
        if (entry.m_Exists)
        {
            entry.m_Id = GetFileIdentity(entry.m_Path);
        }
    }
}
auto OutputGuard::Protects(const Fs::path& destination) -> bool
{
    const StageScope k_Guard("output_guard");
    if (!m_Ready)
    {
        IndexRequiredInputs();
    }
    std::error_code destEc;
    const auto k_DestStatus = Fs::status(destination, destEc);
    const bool k_DestExists = !destEc && Fs::exists(k_DestStatus);
    if (!k_DestExists)
    {
        std::optional<Fs::path> destWeak;
        for (auto& entry : m_Always)
        {
            Probe(entry);
            if (entry.m_Exists)
            {
                continue;
            }
            if (!destWeak)
            {
                std::error_code ec;
                const auto k_Weak = Fs::weakly_canonical(destination, ec);
                destWeak = ec ? destination.lexically_normal() : k_Weak;
            }
            if (!entry.m_Weak)
            {
                std::error_code ec;
                const auto k_Weak = Fs::weakly_canonical(entry.m_Path, ec);
                entry.m_Weak = ec ? entry.m_Path.lexically_normal() : k_Weak;
            }
            if (*destWeak == *entry.m_Weak)
            {
                return true;
            }
        }
        return false;
    }
    const auto k_DestId = GetFileIdentity(destination);
    for (auto& entry : m_Always)
    {
        Probe(entry);
        if (!entry.m_Exists)
        {
            continue;
        }
        if (k_DestId && entry.m_Id)
        {
            if (*k_DestId == *entry.m_Id)
            {
                return true;
            }
        }
        else if (SamePath(destination, entry.m_Path))
        {
            return true;
        }
    }
    std::error_code sizeEc;
    const auto k_Size = Fs::is_regular_file(k_DestStatus)
                            ? std::optional<std::uintmax_t>{Fs::file_size(destination, sizeEc)}
                            : std::nullopt;
    if (!k_Size || sizeEc)
    {
        return false;
    }

    return MatchesLoadedInput(destination, k_DestId, *k_Size);
}

auto OutputGuard::MatchesLoadedInput(const Fs::path& destination, const std::optional<FileIdentity>& destId,
                                     std::uintmax_t size) -> bool
{
    if (!m_SizesReady)
    {
        m_SizesReady = true;
        for (std::size_t i = 0; i < m_Program.m_Units.size(); ++i)
        {
            const auto& unit = *m_Program.m_Units[i];
            if (i != 0)
            {
                m_InputsBySize[unit.m_Source->m_Text.size()].push_back({i, std::nullopt});
            }
            for (std::size_t j = 0; j < unit.m_Embedded.size(); ++j)
            {
                m_InputsBySize[unit.m_Embedded[j].m_Bytes.size()].push_back({i, j});
            }
        }
    }
    const auto k_Bucket = m_InputsBySize.find(size);
    if (k_Bucket == m_InputsBySize.end())
    {
        return false;
    }
    for (auto& input : k_Bucket->second)
    {
        const auto& unit = *m_Program.m_Units[input.m_Unit];
        const auto& path = input.m_Embedded ? unit.m_Embedded[*input.m_Embedded].m_Path : unit.m_Source->m_Path;
        if (!input.m_Probed)
        {
            input.m_Probed = true;
            input.m_Id = GetFileIdentity(path);
        }
        if (destId && input.m_Id)
        {
            if (*destId == *input.m_Id)
            {
                return true;
            }
        }
        else if (SamePath(destination, path))
        {
            return true;
        }
    }
    return false;
}
} // namespace Agni
