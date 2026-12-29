#pragma once

#include <chrono>
#include <span>
#include <string_view>

namespace Agni::Cli
{

// Borrows the argument strings and array until the frontend thread joins.
// Capture the timing origin before process tuning, including for cache hits.
struct ProjectRequest
{
    std::span<const char* const> m_Arguments;
    std::chrono::steady_clock::time_point m_Started;

    [[nodiscard]]
    auto Command() const -> std::string_view;
    [[nodiscard]]
    auto WantsJson() const -> bool;
};

auto RunProject(const ProjectRequest& invocation) -> int;
} // namespace Agni::Cli
