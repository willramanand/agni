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

borrow_internal::BorrowOptions ReadBorrowOptions() {
  borrow_internal::BorrowOptions options;
  options.forced = dense_override.has_value();
  const bool dense =
      options.forced ? *dense_override
                     : EnvironmentValue("AGNI_INTERNAL_BORROW_DENSE") == "1";
  options.engine =
      dense ? borrow_internal::Engine::dense : borrow_internal::Engine::sparse;
  const auto fault =
      EnvironmentValue("AGNI_INTERNAL_BORROW_SPARSE_FAULT").value_or("");
  options.fault = borrow_internal::ParseFault(fault);
  options.skipped_site = borrow_internal::ParseSkippedNote(fault);
  options.small_body_bytes = borrow_internal::ParseSmallBodyBytes(
      EnvironmentValue("AGNI_INTERNAL_BORROW_SMALL").value_or(""));
  options.crosscheck =
      EnvironmentValue("AGNI_INTERNAL_SPARSE_CROSSCHECK") == "1";
  options.liveness_report =
      EnvironmentValue("AGNI_INTERNAL_LIVENESS_WORK") == "1";
  options.share_disabled =
      EnvironmentValue("AGNI_INTERNAL_BORROW_SHARE") == "0";
  options.close_check = EnvironmentValue("AGNI_INTERNAL_CLOSE_CHECK") == "1";
  options.log_directory = EnvironmentValue("AGNI_INTERNAL_BORROW_LOG");
  return options;
}

}  // namespace crux
