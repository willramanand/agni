#ifndef AGNI_SRC_DRIVER_OBJECT_BUILD_H_
#define AGNI_SRC_DRIVER_OBJECT_BUILD_H_

namespace crux {
struct FileSession;
struct FilePlan;
struct Program;
struct BodySummaries;

// --emit-obj has no link step, store or input manifest. Preserve backend
// eligibility, mandatory LLVM fallback and one output per CGU.
int EmitObjects(FileSession& session, const FilePlan& file_plan,
                const Program& program, const BodySummaries* summaries);
}  // namespace crux

#endif  // AGNI_SRC_DRIVER_OBJECT_BUILD_H_
