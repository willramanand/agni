#ifndef AGNI_SRC_DRIVER_FILE_PLAN_H_
#define AGNI_SRC_DRIVER_FILE_PLAN_H_

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "source/PackagePlan.hpp"
#include "target.hpp"

namespace Agni {
struct FileRequest;
struct Source;

// Validated configuration and object identity inputs for one invocation.
// The target and embedded byte views have static storage. The plan owns the
// package graph used by cache probes and all frontend phases.
struct FilePlan {
  // Normalize defaults in the request before any fast path. Native CPU
  // detection stays after the no-op probe so a hit never loads LLVM.
  FilePlan(FileRequest& request, Source& source);
  void ResolveNativeCpu();

  bool library;
  bool ok = true;
  bool optimize = false;
  bool thin_lto = false;
  bool dev_shared_deps_active = false;
  bool fuzzer = false;
  bool address_sanitizer = false;
  bool thread_sanitizer = false;
  bool unsafe_checks = false;
  const TargetDescription* selected;
  std::string lto_key;
  BuildConfig build;
  std::string sanitize_key;
  std::vector<std::string> test_modules;
  std::string unsafe_checks_key;
  std::string_view runtime_bytes;
  std::string_view int128_bytes;
  const char* triple = nullptr;
  std::unique_ptr<SourcePlan> source_plan;
  std::string option;
  std::string debug_name;
  std::string backend_key;
  std::string remap_text;

 private:
  BuildConfig ConfigureTarget(FileRequest& request, Source& source);
  bool CheckSanitizers(const FileRequest& request, Source& source);
  bool ResolveObjectKeys(const FileRequest& request, Source& source);
  bool SelectRuntime(const FileRequest& request, Source& source);
  bool ReadSourcePlan(FileRequest& request, Source& source);
};

}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_FILE_PLAN_H_
