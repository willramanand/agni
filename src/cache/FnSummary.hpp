#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "model/BodyEffects.hpp"
#include "model/Function.hpp"

namespace Agni
{

enum class FnDepFacet : uint8_t
{
    Declaration = 0,
    LookupSet = 1,
    Ownership = 2,
    Representation = 3,
    CompileTime = 4,
    CodeAvailability = 5,
};

enum class FnReuseStage : uint8_t
{
    LeafA = 0,
    CallsB = 1,
    NonProjectionSingleReturnC = 2,
};

struct FnDependency
{
    FnDepFacet m_Facet = FnDepFacet::Declaration;
    std::string m_TargetId;
    Digest m_Digest{};

    auto operator==(const FnDependency&) const -> bool = default;
};

struct FnBodyRecord
{
    std::string m_StableId;
    Digest m_ContextDigest{};
    Digest m_UnitDeclDigest{};
    Digest m_UpstreamDigest{};
    Digest m_BodyDigest{};
    Digest m_OwnershipKey{};
    FnReuseStage m_Stage = FnReuseStage::LeafA;
    bool m_IsProjection = false;
    std::vector<bool> m_ReplacesParameters;
    ReceiverView m_InferredReceiverView{};
    std::vector<FnDependency> m_Dependencies;
    std::vector<RecordedEffect> m_Effects;

    // Defined explicitly because ReceiverView/Span lack operator== and m_Span is never serialized.
    auto operator==(const FnBodyRecord& other) const -> bool;
};

struct FnSummaryFile
{
    std::vector<FnBodyRecord> m_Records;

    auto operator==(const FnSummaryFile&) const -> bool = default;
};

inline constexpr uint32_t k_FnSummaryVersion = 1;
inline constexpr size_t k_FnSummaryRecordLimit = 100000;
inline constexpr size_t k_FnSummaryDepLimit = 4096;

[[nodiscard]]
auto FnSummarySizeBound() -> size_t;
[[nodiscard]]
auto FnContextDigest(const Digest& secret, const std::vector<std::string>& fields) -> Digest;
[[nodiscard]]
auto FormatFnSummaries(const Digest& secret, const FnSummaryFile& file, size_t maxBytes) -> std::optional<std::string>;
[[nodiscard]]
auto ParseFnSummaries(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<FnSummaryFile>;
[[nodiscard]]
auto ReadFnSummaries(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<FnSummaryFile>;

} // namespace Agni
