#pragma once

// Agni language server (stdio LSP). Shares the compiler frontend for analysis
// and the formatter; never generates code, links, fetches dependencies or runs
// recipes.
namespace Agni::Lsp
{
auto RunLanguageServer(int argc, const char* const* argv) -> int;
} // namespace Agni::Lsp
