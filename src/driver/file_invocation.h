#ifndef AGNI_SRC_DRIVER_FILE_INVOCATION_H_
#define AGNI_SRC_DRIVER_FILE_INVOCATION_H_

namespace Agni {
struct FileExporter;

// A direct invocation may forward to a resident worker or fall back locally.
int RunCompilerCli(int argc, char** argv, const FileExporter& exporter);
}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_FILE_INVOCATION_H_
