#include "analysis/borrow_policy.h"

#include <optional>
#include <string>

#include "borrow/check.h"
#include "borrow/options/BorrowOptions.hpp"
#include "platform/environment.h"

namespace crux {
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
  const bool dense =
      options.m_Forced ? *dense_override
                       : EnvironmentValue("AGNI_INTERNAL_BORROW_DENSE") == "1";
  options.m_Engine =
      dense ? Agni::Borrow::Engine::Dense : Agni::Borrow::Engine::Sparse;
  const auto fault =
      EnvironmentValue("AGNI_INTERNAL_BORROW_SPARSE_FAULT").value_or("");
  options.m_Fault = Agni::Borrow::ParseFault(fault);
  options.m_SkippedSite = Agni::Borrow::ParseSkippedNote(fault);
  options.m_SmallBodyBytes = Agni::Borrow::ParseSmallBodyBytes(
      EnvironmentValue("AGNI_INTERNAL_BORROW_SMALL").value_or(""));
  options.m_Crosscheck =
      EnvironmentValue("AGNI_INTERNAL_SPARSE_CROSSCHECK") == "1";
  options.m_LivenessReport =
      EnvironmentValue("AGNI_INTERNAL_LIVENESS_WORK") == "1";
  options.m_ShareDisabled =
      EnvironmentValue("AGNI_INTERNAL_BORROW_SHARE") == "0";
  options.m_CloseCheck = EnvironmentValue("AGNI_INTERNAL_CLOSE_CHECK") == "1";
  options.m_LogDirectory = EnvironmentValue("AGNI_INTERNAL_BORROW_LOG");
  return options;
}

}  // namespace crux
