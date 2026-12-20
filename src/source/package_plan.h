#ifndef AGNI_SRC_SOURCE_PACKAGE_PLAN_H_
#define AGNI_SRC_SOURCE_PACKAGE_PLAN_H_

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace crux {

// Resolved source identities used by the loader, editor and cache key.
struct CompilerPackage {
  std::filesystem::path root, source_root, entry;
  // name/version: optional plan fields; label: the runtime panic path prefix
  // (modules/SourcePlan.cpp).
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

}  // namespace crux

#endif  // AGNI_SRC_SOURCE_PACKAGE_PLAN_H_
