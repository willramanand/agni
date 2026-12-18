// Build-only entry for compiling the in-tree formatter. Never installed.
int run_compiler_cli(int argc, char** argv);
int main(int argc, char** argv) {
    return run_compiler_cli(argc, argv);
}
