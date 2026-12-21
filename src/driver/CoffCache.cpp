#include "driver/CoffCache.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

#include "daemon/DaemonCache.hpp"
#include "link/CoffInspection.hpp"
#include "platform/Files.hpp"

namespace Agni {
namespace {
struct CoffSummaryCache {
  std::mutex mu;
  std::unordered_map<std::string, CoffSymbolSummary> entries;
  static constexpr std::size_t kMaxEntries = 512;

  std::optional<CoffSymbolSummary> Get(const std::string& key) {
    const std::lock_guard<std::mutex> lock(mu);
    const auto it = entries.find(key);
    if (it == entries.end()) {
      return std::nullopt;
    }
    return it->second;
  }
  void Put(const std::string& key, const CoffSymbolSummary& summary) {
    const std::lock_guard<std::mutex> lock(mu);
    if (entries.size() >= kMaxEntries) {
      entries.clear();
    }
    entries.emplace(key, summary);
  }
  void Evict() {
    const std::lock_guard<std::mutex> lock(mu);
    entries.clear();
  }
};

CoffSummaryCache& SummaryCache() {
  static CoffSummaryCache cache;
  static std::once_flag once;
  std::call_once(once, [] {
    DaemonRegisterExtraEvictHook([] { SummaryCache().Evict(); });
  });
  return cache;
}

}  // namespace

bool InspectCachedCoff(const std::string& cache_key,
                       const std::filesystem::path& path,
                       std::uint64_t max_bytes, bool is_archive,
                       CoffSymbolSummary& out) {
  if (!cache_key.empty()) {
    if (auto hit = SummaryCache().Get(cache_key)) {
      out = std::move(*hit);
      return true;
    }
  }
  const auto read = ReadBounded(path, static_cast<std::size_t>(max_bytes));
  if (read.m_Status != BoundedRead::Status::Ok) {
    return false;
  }
  const bool ok = is_archive ? InspectCoffArchive(read.m_Text, out)
                             : InspectCoffObject(read.m_Text, out);
  if (ok && !cache_key.empty()) {
    SummaryCache().Put(cache_key, out);
  }
  return ok;
}

}  // namespace Agni
