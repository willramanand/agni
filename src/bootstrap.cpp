// Build-only entry for compiling the in-tree formatter. Never installed.
#include "driver/file_export.h"
#include "integrations/veyl/model_export.h"

int main(int argc, char** argv) {
    return RunCompilerCli(argc, argv, crux::veyl::kModelExporter);
}
