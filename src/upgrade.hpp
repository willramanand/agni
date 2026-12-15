#pragma once

#include <string>

namespace crux::project {

struct UpgradeOptions {
    bool check_only = false;
    bool force = false;
    bool quiet = false;
    bool verbose = false;
    bool json = false;
    std::string version; // optional target version (e.g. "0.5.0" or "v0.5.0")
    std::string repo;    // default "willramanand/agni"
    std::string api_url; // optional override (--api-url or AGNI_UPGRADE_API_URL)
};

struct UpgradeResult {
    std::string current_version;
    std::string target_version;
    std::string tag_name;
    std::string repo;
    std::string asset_name;
    std::string install_root;
    bool check_only = false;
    bool update_available = false;
    bool upgraded = false;
    bool forced = false;
};

// Best-effort cleanup of stale *.old files left beside the running executable after self-upgrade.
void cleanup_stale_upgrade_files() noexcept;

// Executes `agni upgrade` / `agni self-update`. Throws cp::Error on invalid input or failure.
UpgradeResult run_upgrade(const UpgradeOptions& options);

} // namespace crux::project
