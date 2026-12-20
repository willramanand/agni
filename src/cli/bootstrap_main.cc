// Build-only entry for compiling the in-tree formatter. Never installed.
#include "driver/file_invocation.h"
#include "integrations/veyl/model_export.h"

int main(int argc, char** argv) {
  return Agni::RunCompilerCli(argc, argv, Agni::veyl::kModelExporter);
}
