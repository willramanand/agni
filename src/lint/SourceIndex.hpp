#pragma once

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Source;

struct SourceIndex
{
    SourceIndex() = default;
    SourceIndex(const SourceIndex&) = delete;
    auto operator=(const SourceIndex&) -> SourceIndex& = delete;
    SourceIndex(SourceIndex&&) = delete;
    auto operator=(SourceIndex&&) -> SourceIndex& = delete;
    ~SourceIndex() = default;

    bool m_Structured = false;
    std::vector<Span> m_Comments;
    std::unordered_map<std::string_view, std::vector<Span>> m_CodeWords;
};

enum class CommentScope
{
    Full,
    Arm,
    Outer
};

auto WordByte(char c) -> bool;
auto LowerAscii(char c) -> char;
auto ToLowerAscii(std::string_view text) -> std::string;
auto TextOf(const Source& source, Span span) -> std::string_view;

void ScanSource(Source& source, SourceIndex& index);

auto LineStartOf(std::string_view text, size_t offset) -> size_t;
auto LineEndOf(std::string_view text, size_t offset) -> size_t;
auto LineIsBlank(std::string_view line) -> bool;
auto StripSpace(std::string_view text) -> std::string_view;

void CollectCommentsOverlapping(const SourceIndex& index, Span range, std::vector<Span>& out);
auto IsLintDirective(std::string_view comment) -> bool;
auto CommentAllows(std::string_view rawComment, std::string_view lowerCode, std::string_view ruleName,
                   std::initializer_list<std::string_view> extraKeywords) -> bool;
auto HasIntentionalComment(const Source& source, const SourceIndex& index, Span target, std::string_view code,
                           std::string_view ruleName, std::initializer_list<std::string_view> extraKeywords,
                           Span docSpan = {}, CommentScope scope = CommentScope::Full) -> bool;

auto FindIdentSpan(const Source& source, Span range, std::string_view name) -> Span;
auto FindDeclNameSpan(const Source& source, Span range, std::string_view declName, std::string_view kw) -> Span;
auto ContainsAsKeyword(std::string_view text) -> bool;

} // namespace Agni
