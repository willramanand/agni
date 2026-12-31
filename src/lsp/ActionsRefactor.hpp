#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{

struct Analysis;
struct Document;

struct FileEditBatch
{
    std::string m_Path;
    const std::string* m_Text = nullptr;
    std::vector<std::pair<Span, std::string>> m_Edits;
};

struct RefactorResult
{
    bool m_Ok = false;
    std::string m_Title;
    std::string m_Kind;
    std::string m_Error;
    Agni::Protocol::Json m_Edit;
    Agni::Protocol::Json m_Metadata;
};

auto CodeActionKindAllowed(const std::vector<std::string>& onlyKinds, std::string_view kind) -> bool;

auto ComputeExtractFunction(const Analysis& analysis, const Document& document, size_t from, size_t to,
                            const std::optional<std::string>& requestedName, bool documentChanges, bool utf8,
                            const std::function<bool(const std::string&)>& isEditable = {}) -> RefactorResult;

auto ComputeInlineVariable(const Analysis& analysis, const Document& document, size_t offset, bool documentChanges,
                           bool utf8, const std::function<bool(const std::string&)>& isEditable = {}) -> RefactorResult;

} // namespace Agni::Lsp
