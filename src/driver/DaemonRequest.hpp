#pragma once

namespace Agni {
struct FileExporter;

// Serve requests synchronously. Each request owns its captured output until
// all compiler state has been restored.
int RunDaemonServer(int argc, char** argv, const FileExporter& exporter);
}  // namespace Agni
