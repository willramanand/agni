#pragma once

namespace Agni
{
struct FileExporter;

// A direct invocation may forward to a resident worker or fall back locally.
auto RunCompilerCli(int argc, char** argv, const FileExporter& exporter) -> int;
} // namespace Agni
