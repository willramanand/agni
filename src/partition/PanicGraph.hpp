#pragma once

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Agni
{

// Parses only the text IR produced by the compiler. Multiple definitions of
// the same symbol (linkonce instances) contribute a union of their edges.
class PanicGraph
{
public:
    static constexpr std::string_view k_AllocationSymbol = "crux_allocate";
    void AddModule(std::string_view text);

    // Breadth-first search in first-call order. Display names are also the
    // allowlist keys. Calls through pointers are conservatively considered sinks.
    [[nodiscard]]
    auto ShortestPath(const std::string& entry, const std::unordered_map<std::string, std::string>& display,
                      const std::set<std::string>& allowed) const -> std::optional<std::string>;

private:
    std::unordered_map<std::string, std::vector<std::string>> m_Calls;
    std::unordered_map<std::string, std::string> m_PanicCodes;
};

} // namespace Agni
