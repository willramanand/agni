#include "sema/passes/Deprecation.hpp"

#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/References.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"

namespace Agni {

std::optional<Annotations::DeprecationInfo> FindDeprecation(
    const std::vector<BuiltinAnnotation>& annotations) {
  for (const auto& a : annotations) {
    if (a.m_Space == "lint" && a.m_Name == "deprecated") {
      Annotations::DeprecationInfo info;
      if (!a.m_MoreTexts.empty()) {
        info.m_Since = a.m_MoreTexts.front();
      }
      if (a.m_Text) {
        info.m_Note = *a.m_Text;
      }
      return info;
    }
  }
  return std::nullopt;
}

namespace {
bool CommentAllowsW0937(std::string_view raw) {
  std::string lower;
  lower.reserve(raw.size());
  for (char raw_ch : raw) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(raw_ch))));
  }
  auto contains_word = [&](std::string_view needle) {
    auto is_word = [](char c) {
      const auto u = static_cast<unsigned char>(c);
      return std::isalnum(u) != 0 || c == '_';
    };
    size_t p = 0;
    while ((p = lower.find(needle, p)) != std::string_view::npos) {
      const bool left_ok = p == 0 || !is_word(lower[p - 1]);
      const bool right_ok = p + needle.size() >= lower.size() ||
                            !is_word(lower[p + needle.size()]);
      if (left_ok && right_ok) {
        return true;
      }
      ++p;
    }
    return false;
  };
  if (contains_word("nolint") ||
      lower.find("lint:ignore") != std::string::npos) {
    return true;
  }
  for (std::string_view prefix : {"agni:allow", "crux:allow", "allow"}) {
    size_t pos = 0;
    while ((pos = lower.find(prefix, pos)) != std::string::npos) {
      const size_t after = pos + prefix.size();
      if (prefix != "allow" && (after >= lower.size() || lower[after] != '(')) {
        return true;
      }
      if (after < lower.size() && lower[after] == '(') {
        const size_t close = lower.find(')', after + 1);
        const std::string_view inside =
            close == std::string::npos
                ? std::string_view(lower).substr(after + 1)
                : std::string_view(lower).substr(after + 1,
                                                 close - (after + 1));
        if (inside.find("w0937") != std::string::npos ||
            inside.find("deprecated.use") != std::string::npos ||
            inside.find("all") != std::string::npos) {
          return true;
        }
      }
      pos = after;
    }
  }
  return false;
}

bool IsW0937Suppressed(const Source& source, Span span) {
  const std::string_view text = source.m_Text;
  if (span.m_Start >= span.m_End || span.m_End > text.size()) {
    return false;
  }
  auto line_start_of = [&](size_t at) {
    while (at > 0 && text[at - 1] != '\n') {
      --at;
    }
    return at;
  };
  auto line_end_of = [&](size_t at) {
    while (at < text.size() && text[at] != '\n') {
      ++at;
    }
    return at;
  };
  auto check_range_comments = [&](size_t from, size_t to,
                                  bool require_pure_comment) {
    size_t i = from;
    while (i < to) {
      if (text[i] == '"' || text[i] == '\'') {
        if (require_pure_comment) {
          return false;
        }
        const char q = text[i++];
        while (i < to && text[i] != q) {
          if (text[i] == '\\' && i + 1 < to) {
            i += 2;
          } else {
            ++i;
          }
        }
        if (i < to) {
          ++i;
        }
        continue;
      }
      if (text[i] == '/' && i + 1 < to && text[i + 1] == '/') {
        const size_t start = i;
        i += 2;
        while (i < to && text[i] != '\n') {
          ++i;
        }
        if (CommentAllowsW0937(text.substr(start, i - start))) {
          return true;
        }
        continue;
      }
      if (text[i] == '/' && i + 1 < to && text[i + 1] == '*') {
        const size_t start = i;
        i += 2;
        while (i + 1 < to && !(text[i] == '*' && text[i + 1] == '/')) {
          ++i;
        }
        i = (i + 1 < to) ? i + 2 : to;
        if (CommentAllowsW0937(text.substr(start, i - start))) {
          return true;
        }
        continue;
      }
      if (require_pure_comment && text[i] != ' ' && text[i] != '\t' &&
          text[i] != '\r') {
        return false;
      }
      ++i;
    }
    return false;
  };

  const size_t ls = line_start_of(span.m_Start);
  const size_t end_le = line_end_of(span.m_End);
  if (check_range_comments(ls, end_le, false)) {
    return true;
  }

  size_t cursor = ls;
  while (cursor > 0) {
    const size_t prev_end = cursor - 1;
    const size_t prev_start = line_start_of(prev_end);
    const std::string_view line =
        text.substr(prev_start, prev_end - prev_start);
    bool blank = true;
    size_t non_ws = 0;
    for (size_t k = 0; k < line.size(); ++k) {
      if (line[k] != ' ' && line[k] != '\t' && line[k] != '\r') {
        blank = false;
        non_ws = k;
        break;
      }
    }
    if (blank) {
      break;
    }
    if (line[non_ws] == '@') {
      cursor = prev_start;
      continue;
    }
    if (check_range_comments(prev_start, prev_end, true)) {
      return true;
    }
    if (!(non_ws + 1 < line.size() && line[non_ws] == '/' &&
          (line[non_ws + 1] == '/' || line[non_ws + 1] == '*'))) {
      break;
    }
    cursor = prev_start;
  }
  return false;
}

}  // namespace

void EmitDeprecationWarning(const Program& program, const Unit& unit,
                            Source& src, Span span, std::string_view item_name,
                            const Annotations::DeprecationInfo& info,
                            const void* decl_ptr) {
  if (DeprecatedSuppressGuard::Suppressed() || program.m_Navigating ||
      unit.m_ShippedStd || unit.m_SnapshotHydrated) {
    return;
  }
  if (decl_ptr && decl_ptr == DeprecatedOwnerGuard::Owner()) {
    return;
  }
  if (span.m_Start >= span.m_End || span.m_End > src.m_Text.size()) {
    return;
  }
  if (IsW0937Suppressed(src, span)) {
    return;
  }
  std::string msg = Annotations::FormatDeprecationMessage(item_name, info);
  for (const auto& w : src.m_Warnings) {
    if (w.m_Code == diagnostic_rules::deprecated_use.code &&
        w.m_Span.m_Start == span.m_Start && w.m_Span.m_End == span.m_End &&
        w.m_Message == msg) {
      return;
    }
  }
  Diagnostic d;
  d.m_Code = diagnostic_rules::deprecated_use.code;
  d.m_Message = std::move(msg);
  d.m_Span = span;
  d.m_Location = src.Locate(span);
  auto& facts = d.m_Facts.emplace();
  facts.m_Kind = diagnostic_rules::deprecated_use.kind;
  facts.m_Rule = diagnostic_rules::deprecated_use.name;
  facts.m_Operation = "use-deprecated";
  facts.m_Place = std::string(item_name);
  if (!info.m_Note.empty()) {
    facts.m_Notes.push_back(info.m_Note);
  }
  src.m_Warnings.push_back(std::move(d));
}
void WarnVariantDeprecated(const Program& program, const Unit& unit, Source& s,
                           const Enumeration& enumeration, size_t variant_idx,
                           Span span) {
  const Enumeration& base =
      enumeration.m_InstanceOf ? *enumeration.m_InstanceOf : enumeration;
  if (variant_idx >= base.m_Variants.size()) {
    return;
  }
  const auto* owner = FindUnitByModule(program, base.m_ModuleName);
  if (!owner || !owner->m_Source) {
    return;
  }
  const auto& v = base.m_Variants[variant_idx];
  Annotations::DeprecationInfo info;
  if (Annotations::ParseLeadingDeprecation(owner->m_Source->m_Text, v.m_Span.m_Start,
                                           v.m_Span.m_End, info)) {
    EmitDeprecationWarning(program, unit, s, span, base.m_Name + "." + v.m_Name,
                           info, &v);
  }
}
void WarnConstantDeprecated(const Program& program, const Unit& unit, Source& s,
                            const Unit* owner, const Constant& c, Span span) {
  if (!owner || !owner->m_Source) {
    return;
  }
  Annotations::DeprecationInfo info;
  if (Annotations::ParseLeadingDeprecation(owner->m_Source->m_Text, c.m_Span.m_Start,
                                           c.m_Span.m_End, info)) {
    EmitDeprecationWarning(program, unit, s, span, c.m_Name, info, &c);
  }
}
void WarnGlobalDeprecated(const Program& program, const Unit& unit, Source& s,
                          const GlobalDeclaration& g, Span span) {
  if (const auto info = FindDeprecation(g.m_Annotations)) {
    EmitDeprecationWarning(program, unit, s, span, g.m_Name, *info, &g);
  }
}
void WarnFieldDeprecated(const Program& program, const Unit& unit, Source& s,
                         const Structure& structure, size_t field_idx,
                         Span span) {
  const Structure& base =
      structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
  if (field_idx >= base.m_Fields.size()) {
    return;
  }
  const auto& fld = base.m_Fields[field_idx];
  if (const auto info = FindDeprecation(fld.m_Annotations)) {
    EmitDeprecationWarning(program, unit, s, span, base.m_Name + "." + fld.m_Name,
                           *info, &fld);
  }
}

}  // namespace Agni
