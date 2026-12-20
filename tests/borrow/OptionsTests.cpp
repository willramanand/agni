#include "borrow/options/BorrowOptions.hpp"

#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include "analysis/BorrowPolicy.hpp"
#include "borrow/Check.hpp"
#include "platform/Environment.hpp"

namespace {
using Agni::Borrow::Engine;
using Agni::Borrow::Fault;
using Agni::Borrow::NoteSite;
using Agni::ReadBorrowOptions;
using Agni::set_borrow_engine_for_testing;

void Require(bool pass, const char* message) {
  if (!pass) throw std::runtime_error(message);
}

void Set(const char* name, const std::string& value) {
  Require(Agni::ProcessVariable(name, value).Apply(), name);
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
  Require(second.m_Engine == Engine::Sparse,
          "second request still selected dense");
  Require(first.m_Engine == Engine::Dense && first.m_Crosscheck &&
              first.m_ShareDisabled && first.m_CloseCheck &&
              first.m_LivenessReport && first.m_Fault == Fault::ReplayStop &&
              first.m_SkippedSite == NoteSite::None &&
              first.m_SmallBodyBytes == 19 && first.m_LogDirectory == "first",
          "first request changed");
  Require(!second.m_Crosscheck && !second.m_ShareDisabled &&
              !second.m_CloseCheck && !second.m_LivenessReport &&
              second.m_Fault == Fault::Off &&
              second.m_SkippedSite == NoteSite::Store &&
              second.m_LogDirectory == "second",
          "switch leakage");
  Require(second.UseDenseForSmallBody(20) && !second.UseDenseForSmallBody(21),
          "body cutoff");
}

void CheckOverride() {
  set_borrow_engine_for_testing(true);
  auto forced = ReadBorrowOptions();
  Require(forced.m_Forced && forced.m_Engine == Engine::Dense, "dense override");
  auto worker = forced;
  std::thread thread([&worker] { worker = ReadBorrowOptions(); });
  thread.join();
  Require(!worker.m_Forced && worker.m_Engine == Engine::Sparse,
          "override crossed threads");
  set_borrow_engine_for_testing(false);
  forced = ReadBorrowOptions();
  Require(forced.m_Engine == Engine::Sparse && !forced.UseDenseForSmallBody(1),
          "sparse override");
  set_borrow_engine_for_testing(std::nullopt);
  Require(ReadBorrowOptions().UseDenseForSmallBody(1), "override restoration");
}

void CheckCutoff() {
  using Agni::Borrow::ParseSmallBodyBytes;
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
