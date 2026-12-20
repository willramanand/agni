#ifndef AGNI_SRC_DRIVER_FILE_ATTEMPT_H_
#define AGNI_SRC_DRIVER_FILE_ATTEMPT_H_

namespace crux {
struct FileExporter;
enum class FileAttempt;

// Executes once on the frontend stack. Preserve child process exit codes.
// When summary_stale is non-null, sets *summary_stale = true on stale summary
// so the invocation boundary retries without summaries.
int RunFileAttempt(int argc, char** argv, const FileExporter& exporter,
                   FileAttempt attempt, bool* summary_stale = nullptr);
}  // namespace crux

#endif  // AGNI_SRC_DRIVER_FILE_ATTEMPT_H_
