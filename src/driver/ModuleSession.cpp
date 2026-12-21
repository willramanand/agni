#include "driver/ModuleSession.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "daemon/ModuleCache.hpp"
#include "driver/ModuleSnapshots.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "modules/Discovery.hpp"
#include "modules/Load.hpp"
#include "modules/LoadObserver.hpp"
#include "progress.hpp"
#include "source/BodySkips.hpp"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "stage_timer.hpp"
#include "support/StageTimer.hpp"
#include "target.hpp"

namespace Agni {

namespace fs = std::filesystem;
namespace {
bool SameSkipSpans(const std::vector<Span>& a,
                   const std::vector<Span>& b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].m_Start != b[i].m_Start || a[i].m_End != b[i].m_End) {
      return false;
    }
  }
  return true;
}
bool TryReuseModuleAst(const BodySkips* body_skips,
                       const fs::path& canonical_path,
                       const ModuleAstLookup& cached, const Source& source,
                       Module& module) {
  if (!cached.m_SourceHit || !cached.m_AstHit || !cached.m_AstBytes) {
    return false;
  }
  const std::vector<Span> wanted_skips =
      body_skips ? body_skips->SkippedBodies(source) : std::vector<Span>{};
  if (!SameSkipSpans(cached.m_SkipSpans, wanted_skips)) {
    DaemonNoteAstSkipMismatch(canonical_path);
    return false;
  }
  return DaemonDecodeModuleAst(canonical_path, *cached.m_AstBytes,
                               source.m_Text.size(), module);
}

void StoreModuleAst(const fs::path& path, const FileStatMeta& stat,
                    const Source& source, const std::vector<Span>& used_skips,
                    const Module& module) {
  if (!DaemonAstFaultInjectionActive()) {
    DaemonStoreModuleAst(path, stat, source, used_skips, module);
  }
}

class SessionObserver final : public LoadObserver {
 public:
  void Begin(size_t loaded) override {
    scope_.emplace(progress::Stage::load, 0);
    progress::reset_counts(0, loaded);
  }
  void Advance(const std::string& path) override { progress::advance(&path); }
  void End() noexcept override { scope_.reset(); }
  StageMap* Timings() const noexcept override { return active_stages; }

 private:
  std::optional<progress::Scope> scope_;
};

constexpr ModuleReuse kReuse{DaemonLookupModuleAst, TryReuseModuleAst,
                             StoreModuleAst};

}  // namespace
Program LoadProgram(Source& entry, Module module, const fs::path& root,
                    const SourcePlan* source_plan,
                    const TargetDescription& target) {
  return LoadProgram(entry, std::move(module), root, source_plan,
                     BuildConfig{&target});
}
Program LoadProgram(Source& entry, Module module, const fs::path& root,
                    const SourcePlan* source_plan, const BuildConfig& build) {
  SessionObserver observer;
  SessionSnapshots snapshots(nullptr, nullptr, nullptr);
  return DiscoverModules(entry, std::move(module), root, source_plan, build,
                         kReuse, observer, snapshots, {});
}
Program LoadProgram(Source& entry, Module module, const fs::path& root,
                    const SourcePlan* source_plan, const BuildConfig& build,
                    const BodySkips* skips, const StdSnapshot* std_snapshot,
                    bool decl_only_std) {
  SessionObserver observer;
  SessionSnapshots snapshots(std_snapshot, nullptr, nullptr);
  return DiscoverModules(entry, std::move(module), root, source_plan, build,
                         kReuse, observer, snapshots,
                         {.m_Skips = skips, .m_DeclOnlyStd = decl_only_std});
}
Program LoadProgramWithPkgSnapshots(
    Source& entry, Module module, const fs::path& root,
    const SourcePlan* source_plan, const BuildConfig& build,
    const BodySkips* skips, const StdSnapshot* std_snapshot,
    const std::unordered_map<std::string, const PackageSnapshot*>*
        pkg_snapshots,
    const std::unordered_map<std::string, fs::path>* pkg_roots,
    bool decl_only_std, std::string_view root_pkg_label_override) {
  SessionObserver observer;
  SessionSnapshots snapshots(std_snapshot, pkg_snapshots, pkg_roots);
  return DiscoverModules(entry, std::move(module), root, source_plan, build,
                         kReuse, observer, snapshots,
                         {.m_Skips = skips,
                          .m_DeclOnlyStd = decl_only_std,
                          .m_LabelOverride = root_pkg_label_override});
}
Program LoadProgramDeclOnlyStd(Source& entry, Module module,
                               const fs::path& root,
                               const SourcePlan* source_plan,
                               const BuildConfig& build, const BodySkips* skips,
                               const StdSnapshot* std_snapshot) {
  return LoadProgram(entry, std::move(module), root, source_plan, build, skips,
                     std_snapshot, true);
}
Program LoadProgram(Source& entry, Module module, const fs::path& root,
                    const SourcePlan* source_plan,
                    const TargetDescription& target,
                    const SourceProvider& sources) {
  return LoadProgram(entry, std::move(module), root, source_plan,
                     BuildConfig{&target}, sources);
}
Program LoadProgram(Source& entry, Module module, const fs::path& root,
                    const SourcePlan* source_plan, const BuildConfig& build,
                    const SourceProvider& sources) {
  SessionObserver observer;
  SessionSnapshots snapshots(nullptr, nullptr, nullptr);
  return DiscoverModules(entry, std::move(module), root, source_plan, build,
                         kReuse, observer, snapshots, {.m_Sources = &sources});
}
Program LoadProgramPartial(Source& entry, Module module, const fs::path& root,
                           const SourcePlan* source_plan,
                           const TargetDescription& target,
                           const SourceProvider& sources) {
  return LoadProgramPartial(entry, std::move(module), root, source_plan,
                            BuildConfig{&target}, sources);
}
Program LoadProgramPartial(Source& entry, Module module, const fs::path& root,
                           const SourcePlan* source_plan,
                           const BuildConfig& build,
                           const SourceProvider& sources) {
  SessionObserver observer;
  SessionSnapshots snapshots(nullptr, nullptr, nullptr);
  return DiscoverModules(entry, std::move(module), root, source_plan, build,
                         kReuse, observer, snapshots,
                         {.m_Sources = &sources, .m_KeepPartial = true});
}

}  // namespace Agni
