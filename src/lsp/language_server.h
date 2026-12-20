#ifndef AGNI_SRC_LSP_LANGUAGE_SERVER_H_
#define AGNI_SRC_LSP_LANGUAGE_SERVER_H_

// Agni language server (stdio LSP). Shares the compiler frontend for analysis
// and the formatter; never generates code, links, fetches dependencies or runs
// recipes.
namespace crux::lsp {
int run_language_server(int argc, char** argv);
}  // namespace crux::lsp

#endif  // AGNI_SRC_LSP_LANGUAGE_SERVER_H_
