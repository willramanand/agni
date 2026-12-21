#ifndef AGNI_SRC_LSP_NAVIGATION_OWNERSHIP_H_
#define AGNI_SRC_LSP_NAVIGATION_OWNERSHIP_H_

#include <string>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/Documents.hpp"

namespace Agni::lsp {

std::string OwnershipHoverNotes(const Analysis& analysis,
                                const SymbolReference& found,
                                const std::string& systems);

}  // namespace Agni::lsp

#endif  // AGNI_SRC_LSP_NAVIGATION_OWNERSHIP_H_
