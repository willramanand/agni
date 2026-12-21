// Build-only entry for compiling the in-tree formatter. Never installed.
#include "driver/file_invocation.h"
#include "integrations/veyl/ModelExport.hpp"

int main(int argc, char** argv) {
  return Agni::RunCompilerCli(argc, argv, Agni::Veyl::k_ModelExporter);
}
