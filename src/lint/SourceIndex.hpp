#pragma once

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

struct Source;

struct SourceIndex {
  SourceIndex() = default;
  SourceIndex(const SourceIndex&) = delete;
  SourceIndex& operator=(const SourceIndex&) = delete;
  SourceIndex(SourceIndex&&) = delete;
  SourceIndex& operator=(SourceIndex&&) = delete;
  ~SourceIndex() = default;

  bool structured = false;
  std::vector<Span> comments;
  std::unordered_map<std::string_view, std::vector<Span>> code_words;
};

enum class CommentScope { Full, Arm, Outer };

bool word_byte(char c);
char lower_ascii(char c);
std::string to_lower_ascii(std::string_view text);
std::string_view text_of(const Source& source, Span span);

void scan_source(Source& source, SourceIndex& index);

size_t line_start_of(std::string_view text, size_t offset);
size_t line_end_of(std::string_view text, size_t offset);
bool line_is_blank(std::string_view line);
std::string_view strip_space(std::string_view text);

void collect_comments_overlapping(const SourceIndex& index, Span range,
                                  std::vector<Span>& out);
bool is_lint_directive(std::string_view comment);
bool comment_allows(std::string_view raw_comment, std::string_view lower_code,
                    std::string_view rule_name,
                    std::initializer_list<std::string_view> extra_keywords);
bool has_intentional_comment(
    const Source& source, const SourceIndex& index, Span target,
    std::string_view code, std::string_view rule_name,
    std::initializer_list<std::string_view> extra_keywords, Span doc_span = {},
    CommentScope scope = CommentScope::Full);

Span find_ident_span(const Source& source, Span range, std::string_view name);
Span find_decl_name_span(const Source& source, Span range,
                         std::string_view decl_name, std::string_view kw);
bool contains_as_keyword(std::string_view text);

}  // namespace Agni
