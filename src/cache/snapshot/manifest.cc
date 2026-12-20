#include "cache/snapshot/manifest.h"

#include <string>
#include <string_view>
#include <vector>

#include "base/digest.h"
#include "cache/snapshot/snapshot_store.h"
#include "hash.hpp"

namespace crux::snapshot_internal {

namespace {

constexpr std::string_view snapshot_mac_domain = "crux-std-cxmod-mac-1\n";
constexpr std::string_view snapshot_manifest_domain =
    "crux-std-cxmod-manifest-1\n";

}  // namespace

Digest compute_snapshot_mac(const Digest& secret, std::string_view header16,
                            std::string_view payload) {
  Hasher h(secret);
  h.update(snapshot_mac_domain).update(header16).update(payload);
  return h.digest();
}

Digest compute_manifest_digest(
    const std::vector<StdSnapshotUnitIndex>& units,
    const std::vector<StdSnapshotExportRoute>& routes) {
  Hasher h;
  h.update(snapshot_manifest_domain);
  for (const auto& u : units) {
    h.update(std::to_string(u.rel_path.size()))
        .update(":")
        .update(u.rel_path)
        .update(":");
    h.update(u.source_blake3.data(), u.source_blake3.size()).update("\n");
  }
  h.update("routes:").update(std::to_string(routes.size())).update("\n");
  for (const auto& route : routes) {
    h.update(std::to_string(route.from_module.size()))
        .update(":")
        .update(route.from_module)
        .update(":")
        .update(std::to_string(route.symbol_name.size()))
        .update(":")
        .update(route.symbol_name)
        .update("->")
        .update(route.target_module)
        .update(":")
        .update(route.target_symbol)
        .update(":")
        .update(std::to_string(route.hops.size()))
        .update("\n");
    for (const auto& hop : route.hops) {
      h.update(hop.rel_path).update(":");
      h.update(hop.source_blake3.data(), hop.source_blake3.size()).update("\n");
    }
  }
  return h.digest();
}

}  // namespace crux::snapshot_internal
