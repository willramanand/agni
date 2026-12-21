#pragma once

// Agni language server (stdio LSP). Shares the compiler frontend for analysis
// and the formatter; never generates code, links, fetches dependencies or runs
// recipes.
namespace Agni::lsp {
int RunLanguageServer(int argc, char** argv);
}  // namespace Agni::lsp
