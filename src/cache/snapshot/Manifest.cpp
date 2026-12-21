#include "cache/snapshot/Manifest.hpp"

#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "source/ExportRoute.hpp"

namespace Agni::snapshot_internal {

namespace {

constexpr std::string_view kSnapshotMacDomain = "crux-std-cxmod-mac-1\n";
constexpr std::string_view kSnapshotManifestDomain =
    "crux-std-cxmod-manifest-1\n";

}  // namespace

Digest ComputeSnapshotMac(const Digest& secret, std::string_view header16,
                          std::string_view payload) {
  Hasher h(secret);
  h.Update(kSnapshotMacDomain).Update(header16).Update(payload);
  return h.GetDigest();
}

Digest ComputeManifestDigest(const std::vector<StdSnapshotUnitIndex>& units,
                             const std::vector<ModuleExportRoute>& routes) {
  Hasher h;
  h.Update(kSnapshotManifestDomain);
  for (const auto& u : units) {
    h.Update(std::to_string(u.rel_path.size()))
        .Update(":")
        .Update(u.rel_path)
        .Update(":");
    h.Update(u.source_blake3.data(), u.source_blake3.size()).Update("\n");
  }
  h.Update("routes:").Update(std::to_string(routes.size())).Update("\n");
  for (const auto& route : routes) {
    h.Update(std::to_string(route.m_FromModule.size()))
        .Update(":")
        .Update(route.m_FromModule)
        .Update(":")
        .Update(std::to_string(route.m_SymbolName.size()))
        .Update(":")
        .Update(route.m_SymbolName)
        .Update("->")
        .Update(route.m_TargetModule)
        .Update(":")
        .Update(route.m_TargetSymbol)
        .Update(":")
        .Update(std::to_string(route.m_Hops.size()))
        .Update("\n");
    for (const auto& hop : route.m_Hops) {
      h.Update(hop.m_RelPath).Update(":");
      h.Update(hop.m_SourceBlake3.data(), hop.m_SourceBlake3.size()).Update("\n");
    }
  }
  return h.GetDigest();
}

}  // namespace Agni::snapshot_internal
