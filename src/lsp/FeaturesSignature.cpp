// textDocument/signatureHelp (history.md#editor-tooling-r3 R3b.7, D234): a
// lexical scan finds the call that holds the cursor and the argument it is in;
// the callee is resolved by the checker, from the document's own analysis, else
// from one probe analysis of the text with the call's arguments cut away (the
// call is closed there, so mid-edit text still resolves).
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "doc/Editor.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Docs.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
namespace {
bool IdentifierChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}
bool Space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
// Words that precede a parenthesis without calling anything.
constexpr std::array<std::string_view, 18> kNotCallees = {
    "if",      "while", "match", "return",   "else", "let",
    "var",     "as",    "try",   "move",     "new",  "defer",
    "discard", "drop",  "break", "continue", "true", "false"};
// The identifier a `(` at `open` applies to, unless it is a keyword's or a
// declaration's parameter list (`fn name(`).
std::optional<Span> CalleeBefore(const std::string& text, size_t open) {
  size_t end = open;
  while (end > 0 && Space(text[end - 1])) {
    --end;
  }
  size_t start = end;
  while (start > 0 && IdentifierChar(text[start - 1])) {
    --start;
  }
  if (start == end || (text[start] >= '0' && text[start] <= '9')) {
    return {};
  }
  const std::string_view word(text.data() + start, end - start);
  if (std::find(kNotCallees.begin(), kNotCallees.end(), word) !=
      kNotCallees.end()) {
    return {};
  }
  size_t before = start;
  while (before > 0 && Space(text[before - 1])) {
    --before;
  }
  if (before >= 2 && text.compare(before - 2, 2, "fn") == 0 &&
      (before == 2 || !IdentifierChar(text[before - 3]))) {
    return {};
  }
  return Span{start, end};
}
// The text with the call at `frame` closed and its arguments dropped. An
// unterminated call also closes the brackets above it and ends the statement;
// the rest of the cursor's line goes with the arguments. Empty when an
// unterminated call has no enclosing body.
std::string ClosedCall(const std::string& text, const TextScan& scan,
                       int32_t frame, size_t offset) {
  const auto& call = scan.frames[static_cast<size_t>(frame)];
  auto head = text.substr(0, call.start + 1);
  if (call.end != TextScan::kUnclosed) {
    return head + text.substr(call.end);
  }
  std::string closers;
  bool in_body = false;
  for (auto at = frame; at >= 0;
       at = scan.frames[static_cast<size_t>(at)].parent) {
    const auto open = scan.frames[static_cast<size_t>(at)].open;
    if (open == '{') {
      in_body = true;
      break;
    }
    closers += open == '(' ? ')' : ']';
  }
  if (!in_body) {
    return {};
  }
  // An open block above the call (`unsafe { poke(p, |` mid-edit: the file's
  // last `}` closes the block, so the fn body stays open) gets its `}` at the
  // text end (c-debt-batch2).
  std::string tail;
  for (auto at = frame; at >= 0;
       at = scan.frames[static_cast<size_t>(at)].parent) {
    const auto& above = scan.frames[static_cast<size_t>(at)];
    if (above.open == '{' && above.end == TextScan::kUnclosed) {
      tail += "\n}";
    }
  }
  const auto line = text.find('\n', offset);
  return head + closers + ";" +
         (line == std::string::npos ? std::string{} : text.substr(line)) + tail;
}
// UTF-16 code units of the UTF-8 text between two byte offsets, advanced
// incrementally (label ranges come in order).
struct Utf16Cursor {
  const std::string& text;
  size_t byte = 0, units = 0;
  size_t Advance(size_t to) {
    for (; byte < to && byte < text.size(); ++byte) {
      const auto c = static_cast<unsigned char>(text[byte]);
      if ((c & 0xc0) != 0x80) {
        units += c >= 0xf0 ? 2 : 1;
      }
    }
    return units;
  }
};
}  // namespace

std::optional<CalleeTarget> FunctionAt(const Program& program,
                                       const SymbolReference& reference) {
  if (reference.m_Kind != SymbolReference::Kind::Function &&
      reference.m_Kind != SymbolReference::Kind::Method) {
    return {};
  }
  for (const auto& unit : program.m_Units) {
    if (unit->m_Source->m_Path != reference.m_Target) {
      continue;
    }
    for (const auto& item : unit->m_Module.m_Functions) {
      if (item.m_Span.m_Start <= reference.m_Declaration.m_Start &&
          reference.m_Declaration.m_End <= item.m_Span.m_End &&
          item.m_DestructorTarget.empty() && !item.m_Placeholder) {
        return CalleeTarget{unit.get(), &item, reference.m_Declaration};
      }
    }
  }
  return {};
}

Json Server::SignatureHelp(Document& document, const Json& params) {
  const auto& text = document.text;
  const LineIndex lines(text);
  const auto at = lines.Offset(params.Get("position"), utf8_);
  if (!at) {
    return {};
  }
  const size_t offset = *at;
  const auto scan = ScanText(text, {offset});
  if (scan.TokenAt(offset)) {
    return {};  // inside a comment or a text literal
  }
  // The innermost call: the nearest open `(` that follows an identifier.
  int32_t call = -1;
  Span callee;
  for (auto frame = scan.innermost[0]; frame >= 0;
       frame = scan.frames[static_cast<size_t>(frame)].parent) {
    const auto& candidate = scan.frames[static_cast<size_t>(frame)];
    if (candidate.open != '(') {
      continue;
    }
    if (const auto name = CalleeBefore(text, candidate.start)) {
      call = frame;
      callee = *name;
      break;
    }
  }
  if (call < 0) {
    return {};
  }
  size_t active = 0;
  for (const auto& cut : scan.Cuts(call)) {
    active += cut.comma && cut.end < offset ? 1 : 0;
  }
  // Callee: this document's analysis first (a complete call resolves there),
  // then one probe analysis of the closed call.
  const auto locate = [&](Analysis& analysis) -> std::optional<CalleeTarget> {
    if (!analysis.program || analysis.program->m_Units.empty()) {
      return {};
    }
    const auto found = ResolveAt(analysis, callee.m_Start);
    return found ? FunctionAt(*analysis.program, *found) : std::nullopt;
  };
  std::shared_ptr<Analysis> probed;  // keeps `resolved` alive
  std::optional<CalleeTarget> resolved;
  if (auto* analysis = Current(document)) {
    resolved = locate(*analysis);
  }
  if (interrupted_) {
    return {};
  }
  if (!resolved) {
    auto closed = ClosedCall(text, scan, call, offset);
    if (!closed.empty()) {
      probed = Probe(document, std::move(closed),
                     callee.m_Start);  // on the worker (D212)
      if (probed) {
        resolved = locate(*probed);
      }
      stats_.probe_hits += resolved ? 1 : 0;
    }
  }
  if (!resolved) {
    return {};
  }
  const auto& function = *resolved->function;
  // Label and the byte range of each parameter in it (display_function's
  // layout).
  auto label = DisplayFunction(function);
  std::vector<std::pair<size_t, size_t>> ranges;
  size_t cursor = label.find('(');
  if (cursor != std::string::npos) {
    ++cursor;
    for (size_t i = 0; i < function.m_Parameters.size(); ++i) {
      const auto& parameter = function.m_Parameters[i];
      const auto shown = std::string(parameter.m_Params ? "params " : "") +
                         std::string(parameter.m_MutableBinding ? "var " : "") +
                         parameter.m_Name + ": " + DisplayType(parameter.m_Type);
      cursor += i ? 2 : 0;
      if (label.compare(cursor, shown.size(), shown) != 0) {
        ranges.clear();  // the layout drifted; no parameter highlighting
        break;
      }
      ranges.push_back({cursor, cursor + shown.size()});
      cursor += shown.size();
    }
  }
  if (label.size() > kMaxSignatureLabelBytes) {
    size_t cut = kMaxSignatureLabelBytes;
    while (cut > 0 && (static_cast<unsigned char>(label[cut]) & 0xc0) == 0x80) {
      --cut;
    }
    label.resize(cut);
    label += "...";
    std::erase_if(ranges,
                  [&](const auto& range) { return range.second > cut; });
  }
  // A method's receiver is not an argument of the call.
  size_t first_argument = 0;
  if (function.m_Receiver && !ranges.empty()) {
    ranges.erase(ranges.begin());
    first_argument = 1;
  }
  // R5.8b (D615): a `params` parameter takes every argument from its position
  // on.
  if (!ranges.empty() &&
      ranges.size() + first_argument == function.m_Parameters.size() &&
      function.m_Parameters.back().m_Params) {
    active = std::min(active, ranges.size() - 1);
  }
  Docs docs;
  const auto& text_of_owner = resolved->owner->m_Source->m_Text;
  const auto& comment = docs.Comment(text_of_owner, resolved->declaration);
  auto parameters = Json::Array();
  Utf16Cursor units{label};
  for (size_t i = 0; i < ranges.size(); ++i) {
    const auto [from, to] = ranges[i];
    const auto start = units.Advance(from);
    const auto end = units.Advance(to);
    auto parameter = Json::Object().Set(
        "label", Json::Array()
                     .Push(Json::Number(static_cast<int64_t>(start)))
                     .Push(Json::Number(static_cast<int64_t>(end))));
    // The parameter's `@param` text (D310): the client shows it for the active
    // parameter.
    const auto& name = function.m_Parameters[i + first_argument].m_Name;
    const auto tag = std::find_if(
        comment.m_Tags.begin(), comment.m_Tags.end(),
        [&](const auto& t) { return t.m_Name == "param" && t.m_Argument == name; });
    if (tag != comment.m_Tags.end()) {
      auto value = "`" + name + "`";
      if (auto line = Doc::TagLine(tag->m_Text); !line.empty()) {
        value += " " + line;
      }
      if (value.size() > kMaxCompletionDocBytes) {
        size_t cut = kMaxCompletionDocBytes;
        while (cut > 0 &&
               (static_cast<unsigned char>(value[cut]) & 0xc0) == 0x80) {
          --cut;
        }
        value.resize(cut);
        value += "...";
      }
      parameter.Set("documentation",
                    Json::Object()
                        .Set("kind", Json::String("markdown"))
                        .Set("value", Json::String(std::move(value))));
    }
    parameters.Push(std::move(parameter));
  }
  auto signature = Json::Object()
                       .Set("label", Json::String(label))
                       .Set("parameters", std::move(parameters));
  const auto& documentation = docs(text_of_owner, resolved->declaration);
  if (!documentation.empty()) {
    signature.Set("documentation",
                  Json::Object()
                      .Set("kind", Json::String("markdown"))
                      .Set("value", Json::String(documentation)));
  }
  return Json::Object()
      .Set("signatures", Json::Array().Push(std::move(signature)))
      .Set("activeSignature", Json::Number(0))
      .Set("activeParameter", Json::Number(static_cast<int64_t>(active)));
}
}  // namespace Agni::lsp
