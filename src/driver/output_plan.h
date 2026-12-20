#ifndef AGNI_SRC_DRIVER_OUTPUT_PLAN_H_
#define AGNI_SRC_DRIVER_OUTPUT_PLAN_H_

#include <string_view>

namespace crux {
struct Function;
struct BuildIdentity;
struct FilePlan;
struct FileSession;
class OutputGuard;
struct Program;

// Both validation and lowering use the root package spelling and signature.
const Function* FuzzTargetFunction(const Program& program,
                                   std::string_view name);

// Resolve default names and path collisions before reporting a missing
// toolchain. Existing frontend diagnostics take precedence over both.
bool PrepareBuildOutput(FileSession& session, const FilePlan& file_plan,
                        const BuildIdentity& build_identity,
                        const Program& program, OutputGuard& output_guard);
}  // namespace crux

#endif  // AGNI_SRC_DRIVER_OUTPUT_PLAN_H_
