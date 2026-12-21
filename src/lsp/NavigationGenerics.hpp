#ifndef AGNI_SRC_LSP_NAVIGATION_GENERICS_H_
#define AGNI_SRC_LSP_NAVIGATION_GENERICS_H_

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Server.hpp"
#include "model/Declarations.hpp"
#include "source/Span.hpp"

namespace Agni::lsp {

struct InstanceHover {
  std::string text, facts;
};

struct GenericHit {
  GenericSite site;
  const Unit* unit;  // declares site.param
  Span at;
  std::optional<Span> projection;
};

struct BoundHit {
  const Interface* interface = nullptr;
  const AssociatedType* type = nullptr;
  std::string file;
};

std::optional<InstanceHover> DescribeInstance(const Analysis& analysis,
                                              size_t offset,
                                              const SymbolReference& found);

std::optional<GenericHit> GenericAt(const Analysis& analysis, size_t offset);

BoundHit BoundDeclaring(const Program& program, const Unit& declaring,
                        const GenericParam& param, std::string_view name);

std::optional<std::string> MethodInstanceNote(
    const Analysis& analysis, const SymbolReference& found,
    const std::function<std::optional<SymbolReference>(size_t)>& resolve);

}  // namespace Agni::lsp

#endif  // AGNI_SRC_LSP_NAVIGATION_GENERICS_H_
