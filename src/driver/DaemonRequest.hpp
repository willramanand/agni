#pragma once

namespace Agni
{
struct FileExporter;

// Serve requests synchronously. Each request owns its captured output until
// all compiler state has been restored.
auto RunDaemonServer(int argc, char* const* argv, const FileExporter& exporter) -> int;
} // namespace Agni
