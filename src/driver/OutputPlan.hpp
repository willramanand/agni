#pragma once

#include <string_view>

namespace Agni
{
struct Function;
struct BuildIdentity;
struct FilePlan;
struct FileSession;
class OutputGuard;
struct Program;

// Both validation and lowering use the root package spelling and signature.
auto FuzzTargetFunction(const Program& program, std::string_view name) -> const Function*;

// Resolve default names and path collisions before reporting a missing
// toolchain. Existing frontend diagnostics take precedence over both.
auto PrepareBuildOutput(FileSession& session, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                        const Program& program, OutputGuard& outputGuard) -> bool;
} // namespace Agni
