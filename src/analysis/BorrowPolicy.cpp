#include "analysis/BorrowPolicy.hpp"

#include <optional>
#include <string>

#include "borrow/Check.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "platform/Environment.hpp"

namespace Agni
{
namespace
{
// D424: an individual differential test can explicitly select either engine.
auto DenseOverrideSlot() -> std::optional<bool>&
{
    thread_local std::optional<bool> denseOverride;
    return denseOverride;
}
} // namespace

void SetBorrowEngineForTesting(std::optional<bool> dense)
{
    DenseOverrideSlot() = dense;
}

auto ReadBorrowOptions() -> Agni::Borrow::BorrowOptions
{
    Agni::Borrow::BorrowOptions options;
    const auto k_Override = DenseOverrideSlot();
    options.m_Forced = k_Override.has_value();
    bool dense = false;
    if (k_Override)
    {
        dense = *k_Override;
    }
    else
    {
        const auto k_DenseEnv = TryEnvironmentValue("AGNI_INTERNAL_BORROW_DENSE");
        dense = k_DenseEnv && *k_DenseEnv == "1";
    }
    options.m_Engine = dense ? Agni::Borrow::Engine::Dense : Agni::Borrow::Engine::Sparse;
    const auto k_FaultEnv = TryEnvironmentValue("AGNI_INTERNAL_BORROW_SPARSE_FAULT");
    const std::string k_Fault = (k_FaultEnv && *k_FaultEnv) ? **k_FaultEnv : std::string{};
    options.m_Fault = Agni::Borrow::ParseFault(k_Fault);
    options.m_SkippedSite = Agni::Borrow::ParseSkippedNote(k_Fault);
    const auto k_SmallEnv = TryEnvironmentValue("AGNI_INTERNAL_BORROW_SMALL");
    options.m_SmallBodyBytes =
        Agni::Borrow::ParseSmallBodyBytes((k_SmallEnv && *k_SmallEnv) ? **k_SmallEnv : std::string{});
    const auto k_CrosscheckEnv = TryEnvironmentValue("AGNI_INTERNAL_SPARSE_CROSSCHECK");
    options.m_Crosscheck = k_CrosscheckEnv && *k_CrosscheckEnv == "1";
    const auto k_LivenessEnv = TryEnvironmentValue("AGNI_INTERNAL_LIVENESS_WORK");
    options.m_LivenessReport = k_LivenessEnv && *k_LivenessEnv == "1";
    const auto k_ShareEnv = TryEnvironmentValue("AGNI_INTERNAL_BORROW_SHARE");
    options.m_ShareDisabled = k_ShareEnv && *k_ShareEnv == "0";
    const auto k_CloseEnv = TryEnvironmentValue("AGNI_INTERNAL_CLOSE_CHECK");
    options.m_CloseCheck = k_CloseEnv && *k_CloseEnv == "1";
    const auto k_LogEnv = TryEnvironmentValue("AGNI_INTERNAL_BORROW_LOG");
    options.m_LogDirectory = k_LogEnv ? *k_LogEnv : std::nullopt;
    return options;
}

} // namespace Agni
