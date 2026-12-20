#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"

namespace Agni::modules_internal
{
// Preserve every observation, including failed lookups, in replay order.
inline void RecordProbe(std::vector<InputProbe>& inputLog, InputProbe::Kind kind, const std::filesystem::path& path,
                        std::string result, const std::filesystem::path& other = {})
{
    inputLog.push_back(
        {kind, ProbePathBytes(path), other.empty() ? std::string() : ProbePathBytes(other), std::move(result)});
}

inline void RecordProbe(std::vector<InputProbe>& inputLog, InputProbe::Kind kind, const std::filesystem::path& path,
                        bool result, const std::filesystem::path& other = {})
{
    RecordProbe(inputLog, kind, path, std::string(result ? "1" : "0"), other);
}
} // namespace Agni::modules_internal
