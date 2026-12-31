#pragma once

#include <string>

#include "source/Span.hpp"

namespace Agni
{
struct Function;
struct Program;
struct Unit;
} // namespace Agni

namespace Agni::Lsp
{
auto CallHierarchySymbolKind(const Function& function) -> int;
auto CallHierarchySymbolName(const Function& function) -> std::string;
auto CallHierarchySelectionSpan(const Unit& unit, const Function& function) -> Span;
} // namespace Agni::Lsp
