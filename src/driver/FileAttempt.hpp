#pragma once

namespace Agni
{
struct FileExporter;
enum class FileAttempt;

// Executes once on the frontend stack. Preserve child process exit codes.
// When summary_stale is non-null, sets *summary_stale = true on stale summary
// so the invocation boundary retries without summaries.
auto RunFileAttempt(int argc, char** argv, const FileExporter& exporter, FileAttempt attempt,
                    bool* summaryStale = nullptr) -> int;
} // namespace Agni
