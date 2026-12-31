#pragma once

#include "lsp/Workspace.hpp"

namespace Agni::Lsp
{
// Short-lived, used only during validation of one candidate index.
struct WorkspaceEdit
{
    const Analysis* m_Live = nullptr;
    std::string m_Key;
    BodyLayout m_Old, m_New;
    [[nodiscard]]
    auto Apply(WorkspaceIndex& index) const -> bool;

private:
    [[nodiscard]]
    auto Translate(size_t& offset) const -> bool;
};
} // namespace Agni::Lsp
