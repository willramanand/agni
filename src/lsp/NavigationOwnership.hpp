#pragma once

#include <string>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/Documents.hpp"

namespace Agni::Lsp
{

auto OwnershipHoverNotes(const Analysis& analysis, const SymbolReference& found, const std::string& systems)
    -> std::string;

} // namespace Agni::Lsp
