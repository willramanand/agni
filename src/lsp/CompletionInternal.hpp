#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni {
struct CompletionProbe;
struct Program;
struct Unit;
}  // namespace Agni

namespace Agni::lsp {

struct Analysis;

// LSP CompletionItemKind values used here.
enum ItemKind : int {
  kMethodItem = 2,
  kFunctionItem = 3,
  kFieldItem = 5,
  kVariableItem = 6,
  kInterfaceItem = 8,
  kModuleItem = 9,
  kEnumItem = 13,
  kKeywordItem = 14,
  kSnippetItem = 15,
  kEnumMemberItem = 20,
  kConstantItem = 21,
  kStructItem = 22,
  kTypeItem = 25,
};

// Sort groups: locals, then items, then modules, then keywords and builtin
// types. Auto-import items sort last.
enum Group : char {
  kLocals = '0',
  kItems = '1',
  kModules = '2',
  kKeywords = '3',
  kAutoImports = '4'
};

struct Candidate {
  std::string label;
  int kind = 0;
  Group group = kItems;
  std::string detail;
  std::string documentation;
  std::string snippet;  // non-empty: a call snippet (insertTextFormat 2)
  std::string
      import_line{};  // non-empty: auto-import, inserted at import_at (D254)
  size_t import_at = 0;
  std::string insert{};  // non-empty: plain insertText (module already
                         // imported: `m::x`)
};

// What the lexer sees at `end`: inside a comment / text literal, and the
// brackets still open (comments and literals hide brackets).
struct Lexical {
  bool hidden = false;
  std::vector<char> open;
};

constexpr std::string_view kSlotAlias = "__crux_probe_slot";

bool IdentifierChar(char c);
size_t SkipBlankBack(const std::string& text, size_t at);
size_t WordBack(const std::string& text, size_t at);
std::pair<std::string_view, size_t> WordBefore(const std::string& text,
                                               size_t end);
std::string ShortDetail(std::string detail);
bool StartsWithFolded(const std::string& label, const std::string& prefix);

Lexical Scan(const std::string& text, size_t end);
bool ModuleNameSlot(const std::string& text, size_t start);
std::vector<std::string> ProbeTexts(const std::string& text, size_t start,
                                    size_t end, const Lexical& lexical);
std::optional<std::string> TypeSlot(const std::string& text, size_t start);
std::optional<std::pair<std::string, size_t>> SlotProbeText(
    const std::string& text, size_t start, const std::string& qualifier);

enum class ConformanceSlot { kNone, kInterface, kMethod };
ConformanceSlot FindConformanceSlot(const std::string& text, size_t start,
                                    std::string* owner);
std::vector<Candidate> ConformanceCandidates(const Analysis& analysis,
                                             ConformanceSlot slot,
                                             const std::string& owner);

std::optional<std::pair<std::string, uint8_t>> AnnotationSlot(
    const std::string& text, size_t start, size_t end, const Lexical& lexical);
std::vector<Candidate> AnnotationCandidates(const Program& program,
                                            const Unit& root,
                                            const std::string& qualifier,
                                            uint8_t mask);

std::vector<Candidate> CollectCandidates(const Program& program,
                                         const CompletionProbe& probe,
                                         bool snippet_support,
                                         bool call_snippets, bool top_level);

}  // namespace Agni::lsp
