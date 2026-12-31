#pragma once

#include "source/Span.hpp"

namespace Agni
{
struct Enumeration;
struct Interface;
struct Structure;
struct Unit;
} // namespace Agni

namespace Agni::Lsp
{
void InitTypeHierarchyHook();
auto InterfaceSelectionSpan(const Unit& unit, const Interface& interface) -> Span;
auto StructureSelectionSpan(const Unit& unit, const Structure& structure) -> Span;
auto EnumerationSelectionSpan(const Unit& unit, const Enumeration& enumeration) -> Span;
} // namespace Agni::Lsp
