#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace Agni::Borrow
{

enum class NoteSite
{
    None,
    JoinDeferred,
    JoinLocal,
    Reinstate,
    Retain,
    Store,
    Defer,
    Field
};

enum class Engine : std::uint8_t
{
    Dense,
    Sparse
};

enum class Fault
{
    Off,
    On,
    Replay,
    ReplayStop,
    Addressed,
    Close,
    Edges,
    StaticM,
    PermitFold,
    Oracle,
    Lost
};

// One policy is shared by every worker, including dense retries, in a pass.
struct BorrowOptions
{
    Engine m_Engine = Engine::Sparse;
    Fault m_Fault = Fault::Off;
    NoteSite m_SkippedSite = NoteSite::None;
    std::uint64_t m_SmallBodyBytes = 2048;
    bool m_Forced = false;
    bool m_Crosscheck = false;
    bool m_LivenessReport = false;
    bool m_ShareDisabled = false;
    bool m_CloseCheck = false;
    std::optional<std::string> m_LogDirectory;

    [[nodiscard]]
    auto UseDenseForSmallBody(std::uint64_t bytes) const noexcept -> bool;
};

[[nodiscard]]
auto ParseSkippedNote(std::string_view value) noexcept -> NoteSite;

[[nodiscard]]
auto ParseFault(std::string_view value) noexcept -> Fault;

[[nodiscard]]
auto FaultName(Fault fault) noexcept -> const char*;

[[nodiscard]]
auto ParseSmallBodyBytes(std::string_view value) noexcept -> std::uint64_t;

} // namespace Agni::Borrow
