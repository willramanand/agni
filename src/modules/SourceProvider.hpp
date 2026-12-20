#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace Agni
{

// Editor analysis support. Open documents shadow disk files during module
// loading.
struct SourceProvider
{
    SourceProvider() = default;
    SourceProvider(const SourceProvider&) = delete;
    auto operator=(const SourceProvider&) -> SourceProvider& = delete;
    virtual ~SourceProvider() = default;
    // Returns the overlay text for a path, or null when the path is read from
    // disk.
    [[nodiscard]]
    virtual auto Text(const std::filesystem::path& path) const -> const std::string* = 0;
};

} // namespace Agni
