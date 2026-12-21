#include "daemon/WarmProgram.hpp"

#include <iostream>
#include <memory>
#include <string>
#include <utility>

#include "daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"

namespace {
std::unique_ptr<Agni::WarmProgramEntry> Entry(std::string key,
                                              std::string warning = {}) {
  auto entry = std::make_unique<Agni::WarmProgramEntry>();
  entry->context_key = std::move(key);
  entry->program = std::make_unique<Agni::Program>();
  entry->unit_warnings.resize(2);
  if (!warning.empty()) {
    Agni::Diagnostic first{};
    first.m_Message = warning + " first";
    first.m_Sequence = 8;
    entry->unit_warnings[1].push_back(first);
    first.m_Message = warning + " second";
    first.m_Sequence = 11;
    entry->unit_warnings[1].push_back(first);
    entry->extra_non_root_warnings.push_back(first);
  }
  return entry;
}

bool MatchesWarnings(const Agni::WarmProgramEntry& entry,
                     const std::string& name) {
  if (entry.unit_warnings.size() != 2 || !entry.unit_warnings[0].empty())
    return false;
  const auto& warnings = entry.unit_warnings[1];
  return warnings.size() == 2 && warnings[0].m_Message == name + " first" &&
         warnings[0].m_Sequence == 8 && warnings[1].m_Message == name + " second" &&
         warnings[1].m_Sequence == 11 &&
         entry.extra_non_root_warnings.size() == 1 &&
         entry.extra_non_root_warnings[0].m_Message == warnings[1].m_Message;
}

bool CheckRequests() {
  using Agni::DaemonCacheTotalEntries;
  using Agni::DaemonConsumeCacheHit;
  using Agni::DaemonStoreWarmProgram;
  using Agni::DaemonTakeWarmProgram;
  DaemonStoreWarmProgram(Entry("disabled"));
  if (DaemonCacheTotalEntries() != 0 || DaemonConsumeCacheHit()) return false;
  Agni::daemon_set_server_process(true);
  DaemonStoreWarmProgram(Entry("first", "a"));
  DaemonStoreWarmProgram(Entry("second", "b"));
  auto program = DaemonTakeWarmProgram("first");
  if (!program || !MatchesWarnings(*program, "a") ||
      DaemonTakeWarmProgram("first") || DaemonCacheTotalEntries() != 1)
    return false;
  Agni::DaemonNoteCacheHit();
  Agni::DaemonNoteCacheHit();
  if (!DaemonConsumeCacheHit() || DaemonConsumeCacheHit()) return false;
  DaemonStoreWarmProgram(std::move(program));
  DaemonStoreWarmProgram(Entry("first"));
  if (DaemonCacheTotalEntries() != 2) return false;
  program = DaemonTakeWarmProgram("first");
  if (!program || program->unit_warnings.size() != 2 ||
      !program->unit_warnings[0].empty() ||
      !program->unit_warnings[1].empty() ||
      !program->extra_non_root_warnings.empty() || DaemonConsumeCacheHit())
    return false;
  auto other = DaemonTakeWarmProgram("second");
  if (!other || !MatchesWarnings(*other, "b") || DaemonCacheTotalEntries() != 0)
    return false;
  DaemonStoreWarmProgram(std::move(other));
  Agni::DaemonCacheEvictAll();
  return DaemonCacheTotalEntries() == 0 && !DaemonTakeWarmProgram("second");
}
}  // namespace

int main() {
  const bool ok = CheckRequests();
  Agni::DaemonCacheEvictAll();
  Agni::daemon_set_server_process(false);
  if (!ok)
    std::cerr << "warm program ownership, warning order or request hit "
                 "accounting changed\n";
  return ok ? 0 : 1;
}
