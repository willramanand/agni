// Build-only entry for compiling the in-tree formatter. Never installed.
#include "driver/FileInvocation.hpp"
#include "integrations/veyl/ModelExport.hpp"

auto main(int argc, char** argv) -> int
{
    return Agni::RunCompilerCli(argc, argv, Agni::Veyl::k_ModelExporter);
}
