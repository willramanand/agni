#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <unordered_map>
#include <vector>

#include "platform/Files.hpp"

namespace Agni
{
struct FileRequest;
struct SourcePlan;
struct Program;

// One guard per loaded program. Inputs outlive the guard and their paths
// remain fixed while destinations are checked. Delay filesystem probes
// until an output is requested, then share them across all products.
class OutputGuard
{
public:
    OutputGuard(const FileRequest& request, const SourcePlan* plan, const Program& program)
        : m_Request(request), m_Plan(plan), m_Program(program)
    {
    }
    auto Protects(const std::filesystem::path& destination) -> bool;

private:
    struct GuardEntry
    {
        std::filesystem::path m_Path;
        bool m_Probed = false;
        bool m_Exists = false;
        std::optional<FileIdentity> m_Id;
        std::optional<std::filesystem::path> m_Weak;
    };

    struct LoadedInput
    {
        std::size_t m_Unit = 0;
        // No index means the unit source. The root source is already in always_.
        std::optional<std::size_t> m_Embedded;
        bool m_Probed = false;
        std::optional<FileIdentity> m_Id = std::nullopt;
    };

    void IndexRequiredInputs();
    static void Probe(GuardEntry& entry);
    auto MatchesLoadedInput(const std::filesystem::path& destination, const std::optional<FileIdentity>& destId,
                            std::uintmax_t size) -> bool;

    const FileRequest& m_Request;
    const SourcePlan* m_Plan;
    const Program& m_Program;
    bool m_Ready = false;
    bool m_SizesReady = false;
    std::vector<GuardEntry> m_Always;
    std::unordered_map<std::uintmax_t, std::vector<LoadedInput>> m_InputsBySize;
};
} // namespace Agni
