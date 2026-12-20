#include "borrow/options/BorrowOptions.hpp"

#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include "analysis/borrow_policy.h"
#include "borrow/check.h"
#include "platform/environment.h"

namespace {
using crux::ReadBorrowOptions;
using crux::set_borrow_engine_for_testing;
using crux::borrow_internal::Engine;
using crux::borrow_internal::Fault;
using crux::borrow_internal::NoteSite;

void Require(bool pass, const char* message) {
  if (!pass) throw std::runtime_error(message);
}

void Set(const char* name, const std::string& value) {
  Require(crux::ProcessVariable(name, value).Apply(), name);
}

void CheckRequests() {
  Set("AGNI_INTERNAL_BORROW_DENSE", "1");
  Set("AGNI_INTERNAL_BORROW_SMALL", "19");
  Set("AGNI_INTERNAL_SPARSE_CROSSCHECK", "1");
  Set("AGNI_INTERNAL_BORROW_SHARE", "0");
  Set("AGNI_INTERNAL_CLOSE_CHECK", "1");
  Set("AGNI_INTERNAL_LIVENESS_WORK", "1");
  Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "replay_stop");
  Set("AGNI_INTERNAL_BORROW_LOG", "first");
  const auto first = ReadBorrowOptions();
  Set("AGNI_INTERNAL_BORROW_DENSE", "0");
  Set("AGNI_INTERNAL_BORROW_SMALL", "20");
  Set("AGNI_INTERNAL_SPARSE_CROSSCHECK", "0");
  Set("AGNI_INTERNAL_BORROW_SHARE", "1");
  Set("AGNI_INTERNAL_CLOSE_CHECK", "0");
  Set("AGNI_INTERNAL_LIVENESS_WORK", "0");
  Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "note_store");
  Set("AGNI_INTERNAL_BORROW_LOG", "second");
  const auto second = ReadBorrowOptions();
  Require(second.engine == Engine::sparse,
          "second request still selected dense");
  Require(first.engine == Engine::dense && first.crosscheck &&
              first.share_disabled && first.close_check &&
              first.liveness_report && first.fault == Fault::replay_stop &&
              first.skipped_site == NoteSite::none &&
              first.small_body_bytes == 19 && first.log_directory == "first",
          "first request changed");
  Require(!second.crosscheck && !second.share_disabled && !second.close_check &&
              !second.liveness_report && second.fault == Fault::off &&
              second.skipped_site == NoteSite::store &&
              second.log_directory == "second",
          "switch leakage");
  Require(second.UseDenseForSmallBody(20) && !second.UseDenseForSmallBody(21),
          "body cutoff");
}

void CheckOverride() {
  set_borrow_engine_for_testing(true);
  auto forced = ReadBorrowOptions();
  Require(forced.forced && forced.engine == Engine::dense, "dense override");
  auto worker = forced;
  std::thread thread([&worker] { worker = ReadBorrowOptions(); });
  thread.join();
  Require(!worker.forced && worker.engine == Engine::sparse,
          "override crossed threads");
  set_borrow_engine_for_testing(false);
  forced = ReadBorrowOptions();
  Require(forced.engine == Engine::sparse && !forced.UseDenseForSmallBody(1),
          "sparse override");
  set_borrow_engine_for_testing(std::nullopt);
  Require(ReadBorrowOptions().UseDenseForSmallBody(1), "override restoration");
}

void CheckCutoff() {
  using crux::borrow_internal::ParseSmallBodyBytes;
  for (const auto* invalid : {"", " 7", "-1", "7!", "18446744073709551616"}) {
    Require(ParseSmallBodyBytes(invalid) == 2048, "cutoff fallback");
  }
  Require(ParseSmallBodyBytes("001") == 1, "cutoff leading zero");
  Set("AGNI_INTERNAL_BORROW_SMALL", "0");
  Require(!ReadBorrowOptions().UseDenseForSmallBody(0), "disabled cutoff");
  Set("AGNI_INTERNAL_BORROW_SMALL", "32");
  Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "replay");
  Require(!ReadBorrowOptions().UseDenseForSmallBody(1),
          "fault requires sparse");
  Set("AGNI_INTERNAL_BORROW_SPARSE_FAULT", "off");
  Set("AGNI_INTERNAL_SPARSE_CROSSCHECK", "1");
  Require(!ReadBorrowOptions().UseDenseForSmallBody(1),
          "crosscheck requires sparse");
}
}  // namespace

int main() {
  CheckRequests();
  CheckOverride();
  CheckCutoff();
}
