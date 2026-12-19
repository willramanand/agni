#ifndef AGNI_SRC_DRIVER_FILE_INVOCATION_H_
#define AGNI_SRC_DRIVER_FILE_INVOCATION_H_

namespace crux {
struct FileExporter;
enum class FileAttempt;

// A direct invocation may forward to a resident worker or fall back locally.
int RunCompilerCli(int argc, char** argv, const FileExporter& exporter);

// Executes once on the frontend stack. Preserve child process exit codes.
// SummaryStale unwinds this attempt and is handled at the invocation boundary.
int RunFileAttempt(int argc, char** argv, const FileExporter& exporter,
                   FileAttempt attempt);
}  // namespace crux

#endif  // AGNI_SRC_DRIVER_FILE_INVOCATION_H_
