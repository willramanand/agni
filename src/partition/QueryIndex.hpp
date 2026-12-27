#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Agni
{

struct Function;
struct Partition;

enum class QueryIndexMode : uint8_t
{
    Off,
    Verify,
    Use
};

auto ParseQueryIndexMode() -> QueryIndexMode;
auto QueryIndexModeName(QueryIndexMode mode) -> std::string_view;

struct QueryIndexSnapshot
{
    std::string m_Mode = "use";
    uint64_t m_Functions = 0;
    uint64_t m_Edges = 0;
    uint64_t m_InlineCallerQueries = 0;
    uint64_t m_ClosureSpecQueries = 0;
    uint64_t m_InlineAstWalksAvoided = 0;
    uint64_t m_ClosureAstWalksAvoided = 0;
    uint64_t m_FallbackQueries = 0;
    double m_BuildMs = 0.0;
};

struct PartitionQueryIndex
{
    QueryIndexMode m_Mode = QueryIndexMode::Use;
    uint64_t m_FunctionCount = 0;
    uint64_t m_EdgeCount = 0;
    double m_BuildMs = 0.0;

    std::vector<uint32_t> m_Edges;
    std::vector<uint32_t> m_EdgeOffsets;
    std::vector<uint8_t> m_IsClosure;
    std::vector<uint8_t> m_IsInstance;
    std::vector<uint8_t> m_ClosureSpecialized;
    std::vector<const Function*> m_FunctionPtrs;
    std::unordered_map<std::string_view, uint32_t> m_LinkToId;
    std::unordered_set<std::string_view> m_InlineCalledLinks;
    bool m_CollectStats = true;

    mutable std::atomic<uint64_t> m_InlineCallerQueries{0};
    mutable std::atomic<uint64_t> m_ClosureSpecQueries{0};
    mutable std::atomic<uint64_t> m_InlineAstWalksAvoided{0};
    mutable std::atomic<uint64_t> m_ClosureAstWalksAvoided{0};
    mutable std::atomic<uint64_t> m_FallbackQueries{0};

    static auto Build(const Partition& partition, QueryIndexMode mode, bool collectStats = true)
        -> std::shared_ptr<PartitionQueryIndex>;

    [[nodiscard]]
    auto IsCalledByInline(std::string_view linkName) const -> bool;
    [[nodiscard]]
    auto LookupClosureSpecialized(std::string_view linkName) const -> std::optional<bool>;
    [[nodiscard]]
    auto LookupClosureSpecializedFor(const Function& fn) const -> std::optional<bool>;
    [[nodiscard]]
    auto EdgeSlice(uint32_t fnId) const -> std::span<const uint32_t>;
    [[nodiscard]]
    auto Snapshot() const -> QueryIndexSnapshot;
};

} // namespace Agni
