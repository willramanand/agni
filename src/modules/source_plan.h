#ifndef AGNI_SRC_MODULES_SOURCE_PLAN_H_
#define AGNI_SRC_MODULES_SOURCE_PLAN_H_

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace crux {

struct Source;
struct CompilerPackage {
  std::filesystem::path root, source_root, entry;
  // name/version: optional plan fields; label: the runtime panic path prefix
  // (source_plan.cpp).
  std::string name, version, label;
  std::map<std::string, std::string> dependencies;
  // H5.3a slice 2 (plan schema 2): sorted enabled / declared feature names of
  // this package.
  std::vector<std::string> features, declared_features;
  // Tree moves allocate under the Windows debug STL. Keep these small input
  // records copyable.
  CompilerPackage() = default;
  CompilerPackage(const CompilerPackage&) = default;
  CompilerPackage& operator=(const CompilerPackage&) = default;
};
struct SourcePlan {
  std::string entry_package, identity;
  // H5.3a slice 2: the active profile chain (`bench`, `release`); empty = by
  // --release.
  std::vector<std::string> profiles;
  std::map<std::string, CompilerPackage> packages;
  SourcePlan() = default;
  SourcePlan(const SourcePlan&) = delete;
  SourcePlan& operator=(const SourcePlan&) = delete;
};
// Reads and resolves the plan at `path`; with `text`, parses those bytes as
// that file's (Agni's in-process no-op check, D70: the plan it would write,
// before writing it).
std::unique_ptr<SourcePlan> read_source_plan(Source& diagnostics,
                                             const std::filesystem::path& path,
                                             const std::string* text = nullptr);
// Clears a name / version outside the label form and sets each package's
// runtime path label: the name, `name@version` when names repeat, else the
// identity (read_source_plan, the editor).
void assign_package_labels(SourcePlan& plan);

}  // namespace crux

#endif  // AGNI_SRC_MODULES_SOURCE_PLAN_H_
