#include "daemon/warm_program.h"

#include <iostream>
#include <memory>
#include <string>
#include <utility>

#include "daemon.hpp"
#include "daemon/daemon_cache.h"
#include "diagnostics/diagnostic.h"
#include "model/program.h"

namespace {
std::unique_ptr<crux::WarmProgramEntry> Entry(std::string key,
                                              std::string warning = {}) {
  auto entry = std::make_unique<crux::WarmProgramEntry>();
  entry->context_key = std::move(key);
  entry->program = std::make_unique<crux::Program>();
  entry->unit_warnings.resize(2);
  if (!warning.empty()) {
    crux::Diagnostic first{};
    first.message = warning + " first";
    first.sequence = 8;
    entry->unit_warnings[1].push_back(first);
    first.message = warning + " second";
    first.sequence = 11;
    entry->unit_warnings[1].push_back(first);
    entry->extra_non_root_warnings.push_back(first);
  }
  return entry;
}

bool MatchesWarnings(const crux::WarmProgramEntry& entry,
                     const std::string& name) {
  if (entry.unit_warnings.size() != 2 || !entry.unit_warnings[0].empty())
    return false;
  const auto& warnings = entry.unit_warnings[1];
  return warnings.size() == 2 && warnings[0].message == name + " first" &&
         warnings[0].sequence == 8 && warnings[1].message == name + " second" &&
         warnings[1].sequence == 11 &&
         entry.extra_non_root_warnings.size() == 1 &&
         entry.extra_non_root_warnings[0].message == warnings[1].message;
}

bool CheckRequests() {
  using crux::daemon_cache_total_entries;
  using crux::daemon_consume_cache_hit;
  using crux::daemon_store_warm_program;
  using crux::daemon_take_warm_program;
  daemon_store_warm_program(Entry("disabled"));
  if (daemon_cache_total_entries() != 0 || daemon_consume_cache_hit())
    return false;
  crux::daemon_set_server_process(true);
  daemon_store_warm_program(Entry("first", "a"));
  daemon_store_warm_program(Entry("second", "b"));
  auto program = daemon_take_warm_program("first");
  if (!program || !MatchesWarnings(*program, "a") ||
      daemon_take_warm_program("first") || daemon_cache_total_entries() != 1)
    return false;
  crux::daemon_note_cache_hit();
  crux::daemon_note_cache_hit();
  if (!daemon_consume_cache_hit() || daemon_consume_cache_hit()) return false;
  daemon_store_warm_program(std::move(program));
  daemon_store_warm_program(Entry("first"));
  if (daemon_cache_total_entries() != 2) return false;
  program = daemon_take_warm_program("first");
  if (!program || program->unit_warnings.size() != 2 ||
      !program->unit_warnings[0].empty() ||
      !program->unit_warnings[1].empty() ||
      !program->extra_non_root_warnings.empty() || daemon_consume_cache_hit())
    return false;
  auto other = daemon_take_warm_program("second");
  if (!other || !MatchesWarnings(*other, "b") ||
      daemon_cache_total_entries() != 0)
    return false;
  daemon_store_warm_program(std::move(other));
  crux::daemon_cache_evict_all();
  return daemon_cache_total_entries() == 0 &&
         !daemon_take_warm_program("second");
}
}  // namespace

int main() {
  const bool ok = CheckRequests();
  crux::daemon_cache_evict_all();
  crux::daemon_set_server_process(false);
  if (!ok)
    std::cerr << "warm program ownership, warning order or request hit "
                 "accounting changed\n";
  return ok ? 0 : 1;
}
