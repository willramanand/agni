#include "lsp/CompletionInternal.hpp"

#include "analysis/Resolution.hpp"
#include "lsp/Docs.hpp"
#include "lsp/Documents.hpp"
#include "lsp/TextScan.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/NameLookup.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Annotations.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::lsp {
namespace {

// The interface `path` names from `unit` (bare = this module's; `a.b.I` through
// exact_unit).
const Interface* InterfaceFrom(const Program& program, const Unit& unit,
                               const std::string& path) {
  const Unit* home = &unit;
  auto name = path;
  if (const auto dot = path.rfind('.'); dot != std::string::npos) {
    name = path.substr(dot + 1);
    home = ExactUnit(program, unit, path.substr(0, dot));
  }
  if (!home) {
    return nullptr;
  }
  for (const auto& interface : home->m_Module.m_Interfaces) {
    if (interface.m_Name == name) {
      return &interface;
    }
  }
  return nullptr;
}

// UA.7: annotation completion after `@m::` / `@m::Prefix` filtered by site
// target.
enum AnnTarget : uint8_t {
  kAnnStruct = 1U << 0,
  kAnnEnum = 1U << 1,
  kAnnField = 1U << 2,
  kAnnVariant = 1U << 3,
  kAnnFn = 1U << 4,
  kAnnAsync = 1U << 5,
};

char EnclosingDeclKeyword(const std::string& text, const TextScan& scan,
                          int32_t frame) {
  if (frame < 0) {
    return '\0';
  }
  const auto& cur = scan.frames[static_cast<size_t>(frame)];
  const size_t limit =
      cur.parent >= 0 ? scan.frames[static_cast<size_t>(cur.parent)].start + 1
                      : 0;
  size_t p = cur.start;
  size_t parens = 0, brackets = 0, angles = 0;
  while (p > limit) {
    const char c = text[p - 1];
    if (c == ')') {
      ++parens;
      --p;
    } else if (c == '(') {
      if (parens == 0) {
        break;
      }
      --parens;
      --p;
    } else if (c == ']') {
      ++brackets;
      --p;
    } else if (c == '[') {
      if (brackets == 0) {
        break;
      }
      --brackets;
      --p;
    } else if (c == '>') {
      ++angles;
      --p;
    } else if (c == '<') {
      if (angles == 0) {
        break;
      }
      --angles;
      --p;
    } else if (parens == 0 && brackets == 0 && angles == 0) {
      if (c == ';' || c == '{' || c == '}' || c == '@') {
        break;
      }
      if (IdentifierChar(c)) {
        const size_t wstart = WordBack(text, p);
        const std::string_view w(text.data() + wstart, p - wstart);
        if (w == "struct" || w == "union") {
          return 's';
        }
        if (w == "enum") {
          return 'e';
        }
        if (w == "fn") {
          return 'f';
        }
        p = wstart;
        continue;
      }
      --p;
    } else {
      --p;
    }
  }
  return '\0';
}

uint8_t AnnotationTargetMask(const std::string& text, size_t start, size_t end,
                             const Lexical& lexical) {
  if (!lexical.open.empty()) {
    const auto ts = ScanText(text, {start});
    int32_t frame = ts.innermost[0];
    while (frame >= 0 && ts.frames[static_cast<size_t>(frame)].open != '{') {
      frame = ts.frames[static_cast<size_t>(frame)].parent;
    }
    if (frame < 0) {
      return 0x1FU;
    }
    const char kind = EnclosingDeclKeyword(text, ts, frame);
    if (kind == 's') {
      return kAnnField;
    }
    if (kind == 'e') {
      return kAnnVariant;
    }
    int32_t parent = ts.frames[static_cast<size_t>(frame)].parent;
    while (parent >= 0 && ts.frames[static_cast<size_t>(parent)].open != '{') {
      parent = ts.frames[static_cast<size_t>(parent)].parent;
    }
    if (parent >= 0 && EnclosingDeclKeyword(text, ts, parent) == 'e') {
      return kAnnField;
    }
    return 0x1FU;
  }
  const auto skip_ws_comments = [&](size_t& p) {
    while (p < text.size()) {
      if (text[p] == ' ' || text[p] == '\t' || text[p] == '\r' ||
          text[p] == '\n') {
        ++p;
      } else if (text.compare(p, 2, "//") == 0) {
        const auto nl = text.find('\n', p);
        p = nl == std::string::npos ? text.size() : nl + 1;
      } else if (text.compare(p, 2, "/*") == 0) {
        const auto close = text.find("*/", p + 2);
        p = close == std::string::npos ? text.size() : close + 2;
      } else {
        break;
      }
    }
  };
  const auto skip_balanced = [&](size_t& p, char open, char close) {
    if (p >= text.size() || text[p] != open) {
      return;
    }
    int depth = 1;
    ++p;
    while (p < text.size() && depth > 0) {
      if (text.compare(p, 2, "//") == 0) {
        const auto nl = text.find('\n', p);
        p = nl == std::string::npos ? text.size() : nl + 1;
      } else if (text.compare(p, 2, "/*") == 0) {
        const auto c = text.find("*/", p + 2);
        p = c == std::string::npos ? text.size() : c + 2;
      } else if (text[p] == '"') {
        ++p;
        while (p < text.size() && text[p] != '"' && text[p] != '\n') {
          p += text[p] == '\\' ? 2 : 1;
        }
        if (p < text.size()) {
          ++p;
        }
      } else {
        if (text[p] == open) {
          ++depth;
        } else if (text[p] == close) {
          --depth;
        }
        ++p;
      }
    }
  };
  size_t p = end;
  bool async = false;
  while (p < text.size()) {
    skip_ws_comments(p);
    if (p >= text.size()) {
      break;
    }
    if (text[p] == '@') {
      ++p;
      skip_ws_comments(p);
      while (p < text.size()) {
        if (IdentifierChar(text[p])) {
          ++p;
        } else if (text.compare(p, 2, "::") == 0) {
          p += 2;
        } else {
          break;
        }
      }
      skip_ws_comments(p);
      if (p < text.size() && text[p] == '(') {
        skip_balanced(p, '(', ')');
      } else if (p < text.size() && text[p] == '{') {
        skip_balanced(p, '{', '}');
      }
      continue;
    }
    if (IdentifierChar(text[p])) {
      const size_t wstart = p;
      while (p < text.size() && IdentifierChar(text[p])) {
        ++p;
      }
      const std::string_view word(text.data() + wstart, p - wstart);
      if (word == "struct" || word == "union") {
        return kAnnStruct;
      }
      if (word == "enum") {
        return kAnnEnum;
      }
      if (word == "fn") {
        return async ? kAnnFn | kAnnAsync : kAnnFn;
      }
      async = async || word == "async";
      if (word == "pub" || word == "c" || word == "ref" || word == "reflect" ||
          word == "linear" || word == "unsafe" || word == "const" ||
          word == "async" || word == "inline" || word == "noinline" ||
          word == "extern" || word == "export" || word == "C") {
        continue;
      }
      break;
    }
    break;
  }
  return kAnnStruct | kAnnEnum | kAnnFn | kAnnAsync;
}

}  // namespace

// IS1 C3: item-level slots the probe analysis does not model. `struct S impl
// |`, `u32 impl |`, `.. impl A, |` (an interface of a conformance list /
// statement) and `fn S.|` (a method of a local type: its unmet requirements
// first, then its methods).
ConformanceSlot FindConformanceSlot(const std::string& text, size_t start,
                                    std::string* owner) {
  const auto [word, at] = WordBefore(text, start);
  if (word == "impl") {
    return ConformanceSlot::kInterface;
  }
  if (word == "unsafe" && WordBefore(text, at).first == "impl") {
    return ConformanceSlot::kInterface;
  }
  auto before = SkipBlankBack(text, start);
  if (word.empty() && before > 0 && text[before - 1] == ',') {
    // `.. impl A, B<u8>, |`: back over the list on its line to its `impl`.
    const auto line = text.rfind('\n', before - 1);
    const auto from = line == std::string::npos ? 0 : line + 1;
    const auto head = std::string_view(text).substr(from, before - from);
    const auto impl = head.rfind(" impl ");
    // A `<` still open (`impl Into<u8, |`) = a type argument, not a list item
    // (is1-c3 review).
    int angles = 0;
    if (impl != std::string_view::npos) {
      for (const char c : head.substr(impl)) {
        angles += c == '<' ? 1 : c == '>' && angles > 0 ? -1 : 0;
      }
    }
    if (impl != std::string_view::npos && angles == 0 &&
        head.find_first_of("{}();=", impl) == std::string_view::npos) {
      return ConformanceSlot::kInterface;
    }
    return ConformanceSlot::kNone;
  }
  if (word.empty() && before == start && before > 0 &&
      text[before - 1] == '.') {
    const auto end = before - 1;
    const auto receiver_start = WordBack(text, end);
    if (receiver_start < end &&
        WordBefore(text, receiver_start).first == "fn") {
      *owner = text.substr(receiver_start, end - receiver_start);
      return ConformanceSlot::kMethod;
    }
  }
  return ConformanceSlot::kNone;
}

std::vector<Candidate> ConformanceCandidates(const Analysis& analysis,
                                             ConformanceSlot slot,
                                             const std::string& owner) {
  std::vector<Candidate> out;
  const auto& program = *analysis.program;
  const auto& root = *program.m_Units.front();
  if (slot == ConformanceSlot::kInterface) {
    for (const auto& interface : root.m_Module.m_Interfaces) {
      out.push_back({interface.m_Name,
                     kInterfaceItem,
                     kItems,
                     "interface " + interface.m_Name,
                     {},
                     {}});
    }
    // Whole-module imports: `alias::I` for each pub interface (spelled like a
    // bound).
    for (const auto& [path, where] : analysis.imports) {
      auto binding = path.substr(
          path.rfind("::") == std::string::npos ? 0 : path.rfind("::") + 2);
      if (where.m_End <= analysis.source->m_Text.size()) {
        const auto line =
            analysis.source->m_Text.substr(where.m_Start, where.m_End - where.m_Start);
        if (const auto as = line.rfind(" as "); as != std::string::npos) {
          auto alias = line.substr(as + 4);
          while (!alias.empty() && !IdentifierChar(alias.back())) {
            alias.pop_back();
          }
          binding = alias;
        }
      }
      const auto* home = ExactUnit(program, root, binding);
      if (!home || home == &root) {
        continue;
      }
      for (const auto& interface : home->m_Module.m_Interfaces) {
        if (interface.m_PublicSymbol) {
          out.push_back({binding + "::" + interface.m_Name,
                         kInterfaceItem,
                         kItems,
                         "interface " + interface.m_Name,
                         {},
                         {}});
        }
      }
    }
    out.push_back({"unsafe",
                   kKeywordItem,
                   kKeywords,
                   "unsafe conformance marker (Share / Transfer)",
                   {},
                   {}});
    return out;
  }
  // Method slot: requirements of the owner's conformances with no `fn owner.m`
  // yet (group Locals sorts them first), then the owner's existing methods.
  std::set<std::string> have;
  for (const auto& function : root.m_Module.m_Functions) {
    if (function.m_Name.size() > owner.size() + 1 &&
        function.m_Name.starts_with(owner) &&
        function.m_Name[owner.size()] == '.') {
      have.insert(function.m_Name.substr(owner.size() + 1));
    }
  }
  std::set<std::string> offered;
  for (const auto& c : root.m_Module.m_Conformances) {
    if (std::string(c.m_Target.m_Name) != owner) {
      continue;
    }
    const auto* interface = InterfaceFrom(program, root, c.m_InterfaceType.m_Name);
    if (!interface) {
      continue;
    }
    for (const auto& requirement : interface->m_Requirements) {
      if (!have.contains(requirement.m_Name) &&
          offered.insert(requirement.m_Name).second) {
        out.push_back({requirement.m_Name,
                       kMethodItem,
                       kLocals,
                       "unmet requirement of " + interface->m_Name,
                       {},
                       {}});
      }
    }
  }
  for (const auto& name : have) {
    auto detail = "fn " + owner;
    detail += '.';
    detail += name;
    out.push_back({name, kMethodItem, kItems, std::move(detail), {}, {}});
  }
  return out;
}

std::optional<std::pair<std::string, uint8_t>> AnnotationSlot(
    const std::string& text, size_t start, size_t end, const Lexical& lexical) {
  std::vector<std::string> segments;
  size_t at = start;
  for (;;) {
    const auto colons = SkipBlankBack(text, at);
    if (colons < 2 || text[colons - 1] != ':' || text[colons - 2] != ':') {
      break;
    }
    const auto [seg, seg_start] = WordBefore(text, colons - 2);
    if (seg.empty()) {
      return std::nullopt;
    }
    segments.emplace_back(seg);
    at = seg_start;
  }
  if (segments.empty()) {
    return std::nullopt;
  }
  const auto at_sign = SkipBlankBack(text, at);
  if (at_sign == 0 || text[at_sign - 1] != '@') {
    return std::nullopt;
  }
  std::reverse(segments.begin(), segments.end());
  std::string qualifier;
  for (size_t i = 0; i < segments.size(); ++i) {
    if (i > 0) {
      qualifier += '.';
    }
    qualifier += segments[i];
  }
  return std::pair{std::move(qualifier),
                   AnnotationTargetMask(text, start, end, lexical)};
}

std::vector<Candidate> AnnotationCandidates(const Program& program,
                                            const Unit& root,
                                            const std::string& qualifier,
                                            uint8_t mask) {
  std::vector<Candidate> out;
  std::set<std::string> seen;
  Docs docs;
  const bool reserved = Annotations::ReservedNamespace(qualifier);
  if (reserved || (qualifier == "task" && (mask & kAnnAsync))) {
    unsigned builtin_mask = 0;
    if (mask & kAnnStruct) {
      builtin_mask |= Annotations::Target::k_Struct | Annotations::Target::k_CStruct |
                      Annotations::Target::k_CUnion | Annotations::Target::k_Declaration;
    }
    if (mask & kAnnEnum) {
      builtin_mask |= Annotations::Target::k_Enum | Annotations::Target::k_Declaration;
    }
    if (mask & kAnnField) {
      builtin_mask |=
          Annotations::Target::k_Field | Annotations::Target::k_GpuField | Annotations::Target::k_CField;
    }
    if (mask & kAnnVariant) {
      builtin_mask |= Annotations::Target::k_Variant;
    }
    if (mask & kAnnFn) {
      builtin_mask |= Annotations::Target::k_Function | Annotations::Target::k_CFunction |
                      Annotations::Target::k_Declaration;
    }
    for (const auto& entry : Annotations::Entries()) {
      if (entry.m_Space == qualifier && (entry.m_Targets & builtin_mask) != 0 &&
          seen.insert(std::string(entry.m_Name)).second) {
        out.push_back(
            {std::string(entry.m_Name),
             kStructItem,
             kItems,
             "@" + std::string(entry.m_Space) + "::" + std::string(entry.m_Name),
             std::string(entry.m_Attaches),
             {}});
      }
    }
    if (reserved) {
      return out;
    }
  }
  const Unit* target_unit = ExactUnit(program, root, qualifier);
  if (!target_unit) {
    return out;
  }
  const auto consider_struct = [&](const std::string& label, const Unit& owner,
                                   const Structure& st, bool is_public) {
    // The parser reserves these exact paths even on non-async declarations.
    if (qualifier == "task" && Annotations::Find(qualifier, label)) {
      return;
    }
    const bool is_visible = is_public || owner.m_Module.m_Name == root.m_Module.m_Name;
    if (!is_visible || st.m_MetaAnnotationTargets == 0 ||
        (st.m_MetaAnnotationTargets & mask) == 0 ||
        !seen.insert(label).second) {
      return;
    }
    auto described = Describe(owner, st);
    std::string doc =
        described.m_Declaration.m_End > described.m_Declaration.m_Start && owner.m_Source
            ? docs(owner.m_Source->m_Text, described.m_Declaration)
            : std::string{};
    out.push_back({label,
                   kStructItem,
                   kItems,
                   ShortDetail(std::move(described.m_Detail)),
                   std::move(doc),
                   {}});
  };
  for (const auto& st : target_unit->m_Module.m_Structures) {
    consider_struct(st.m_Name, *target_unit, st, st.m_PublicSymbol);
  }
  if (target_unit != &root && program.m_Structures) {
    for (const auto& [name, imported] : target_unit->m_ImportedSymbols) {
      if (!imported.m_Reexported ||
          imported.m_Kind != Unit::ImportedSymbol::Kind::Structure ||
          imported.m_Unit >= program.m_Units.size()) {
        continue;
      }
      const auto& owner = *program.m_Units[imported.m_Unit];
      const auto key = owner.m_Module.m_Name + '.' + imported.m_Name;
      if (const auto found = program.m_Structures->find(key);
          found != program.m_Structures->end()) {
        consider_struct(name, owner, *found->second, true);
      }
    }
  }
  return out;
}

}  // namespace Agni::lsp
