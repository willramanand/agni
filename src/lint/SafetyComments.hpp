#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

struct Diagnostic;
struct Source;
struct SourceIndex;

bool is_valid_safety_class(std::string_view tag);

enum class SafetyParse { Missing, Valid, InvalidClass, NonDocComment };

struct SafetyVerdict {
  SafetyParse kind = SafetyParse::Missing;
  std::string bad_tag;
  Span span{};
};

void collect_preceding_comments(const Source& source, const SourceIndex& index,
                                Span target, Span trailing_window,
                                std::vector<Span>& out);
SafetyVerdict inspect_safety_comment(std::string_view text, Span cspan);
void check_safety_target(const Source& source, const SourceIndex& index,
                         Span target, Span trailing_window, Span extra_doc,
                         std::string op, std::string missing_msg,
                         std::vector<Diagnostic>& out);

}  // namespace Agni
