#ifndef AGNI_SRC_DRIVER_WARM_RECHECK_H_
#define AGNI_SRC_DRIVER_WARM_RECHECK_H_

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "daemon/WarmProgram.hpp"

namespace Agni {
struct BuildIdentity;
struct FileSession;
struct FilePlan;
struct Module;
struct Unit;
enum class IrFault;

struct RecheckOptions {
  bool executable;
  bool retry;
  bool syntax_failed;
  IrFault fault;
};

// A hit temporarily transfers ownership of the cached program to the driver.
// A refused attempt either restores the checked baseline or discards it.
// The dirty set is retained for code generation and cache publication.
struct WarmRecheck {
  bool eligible = false;
  std::string key;
  std::unique_ptr<WarmProgramEntry> cached;
  bool reused = false;
  bool root_dirty = false;
  std::vector<std::size_t> dirty_units;
};

WarmRecheck TryWarmRecheck(FileSession& session, const FilePlan& file_plan,
                           const BuildIdentity& build_identity, Module& module,
                           RecheckOptions options);

bool UnitHasSkippedBody(const Unit& unit);
}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_WARM_RECHECK_H_
