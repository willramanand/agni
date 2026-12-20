#include "analysis/BorrowPolicy.hpp"

#include <optional>
#include <string>

#include "borrow/Check.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "platform/Environment.hpp"

namespace Agni {
namespace {
// D424: an individual differential test can explicitly select either engine.
thread_local std::optional<bool> dense_override;
}  // namespace

void set_borrow_engine_for_testing(std::optional<bool> dense) {
  dense_override = dense;
}

Agni::Borrow::BorrowOptions ReadBorrowOptions() {
  Agni::Borrow::BorrowOptions options;
  options.m_Forced = dense_override.has_value();
  bool dense = false;
  if (options.m_Forced) {
    dense = *dense_override;
  } else {
    const auto dense_env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_DENSE");
    dense = dense_env && *dense_env == "1";
  }
  options.m_Engine =
      dense ? Agni::Borrow::Engine::Dense : Agni::Borrow::Engine::Sparse;
  const auto fault_env =
      TryEnvironmentValue("AGNI_INTERNAL_BORROW_SPARSE_FAULT");
  const std::string fault =
      (fault_env && *fault_env) ? **fault_env : std::string{};
  options.m_Fault = Agni::Borrow::ParseFault(fault);
  options.m_SkippedSite = Agni::Borrow::ParseSkippedNote(fault);
  const auto small_env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_SMALL");
  options.m_SmallBodyBytes = Agni::Borrow::ParseSmallBodyBytes(
      (small_env && *small_env) ? **small_env : std::string{});
  const auto crosscheck_env =
      TryEnvironmentValue("AGNI_INTERNAL_SPARSE_CROSSCHECK");
  options.m_Crosscheck = crosscheck_env && *crosscheck_env == "1";
  const auto liveness_env = TryEnvironmentValue("AGNI_INTERNAL_LIVENESS_WORK");
  options.m_LivenessReport = liveness_env && *liveness_env == "1";
  const auto share_env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_SHARE");
  options.m_ShareDisabled = share_env && *share_env == "0";
  const auto close_env = TryEnvironmentValue("AGNI_INTERNAL_CLOSE_CHECK");
  options.m_CloseCheck = close_env && *close_env == "1";
  const auto log_env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_LOG");
  options.m_LogDirectory = log_env ? *log_env : std::nullopt;
  return options;
}

}  // namespace Agni
