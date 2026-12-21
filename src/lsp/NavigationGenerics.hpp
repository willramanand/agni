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

namespace Agni::Lsp
{

struct InstanceHover
{
    std::string m_Text, m_Facts;
};

struct GenericHit
{
    GenericSite m_Site;
    const Unit* m_Unit; // declares site.param
    Span m_At;
    std::optional<Span> m_Projection;
};

struct BoundHit
{
    const Interface* m_Interface = nullptr;
    const AssociatedType* m_Type = nullptr;
    std::string m_File;
};

auto DescribeInstance(const Analysis& analysis, size_t offset, const SymbolReference& found)
    -> std::optional<InstanceHover>;

auto GenericAt(const Analysis& analysis, size_t offset) -> std::optional<GenericHit>;

auto BoundDeclaring(const Program& program, const Unit& declaring, const GenericParam& param, std::string_view name)
    -> BoundHit;

auto MethodInstanceNote(const Analysis& analysis, const SymbolReference& found,
                        const std::function<std::optional<SymbolReference>(size_t)>& resolve)
    -> std::optional<std::string>;

} // namespace Agni::Lsp

#endif // AGNI_SRC_LSP_NAVIGATION_GENERICS_H_
