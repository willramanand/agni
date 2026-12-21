#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{
struct CompletionProbe;
struct Program;
struct Unit;
} // namespace Agni

namespace Agni::Lsp
{

struct Analysis;

// LSP CompletionItemKind values used here.
enum class ItemKind : int
{
    MethodItem = 2,
    FunctionItem = 3,
    FieldItem = 5,
    VariableItem = 6,
    InterfaceItem = 8,
    ModuleItem = 9,
    EnumItem = 13,
    KeywordItem = 14,
    SnippetItem = 15,
    EnumMemberItem = 20,
    ConstantItem = 21,
    StructItem = 22,
    TypeItem = 25,
};

// Sort groups: locals, then items, then modules, then keywords and builtin
// types. Auto-import items sort last.
enum class Group : char
{
    Locals = '0',
    Items = '1',
    Modules = '2',
    Keywords = '3',
    AutoImports = '4'
};

struct Candidate
{
    std::string m_Label;
    int m_Kind = 0;
    Group m_Group = Group::Items;
    std::string m_Detail;
    std::string m_Documentation;
    std::string m_Snippet;    // non-empty: a call snippet (insertTextFormat 2)
    std::string m_ImportLine; // non-empty: auto-import, inserted at import_at (D254)
    size_t m_ImportAt = 0;
    std::string m_Insert; // non-empty: plain insertText (module already
                          // imported: `m::x`)
};

// What the lexer sees at `end`: inside a comment / text literal, and the
// brackets still open (comments and literals hide brackets).
struct Lexical
{
    bool m_Hidden = false;
    std::vector<char> m_Open;
};

constexpr std::string_view k_SlotAlias = "__agni_probe_slot";

auto IdentifierChar(char c) -> bool;
auto SkipBlankBack(const std::string& text, size_t at) -> size_t;
auto WordBack(const std::string& text, size_t at) -> size_t;
auto WordBefore(const std::string& text, size_t end) -> std::pair<std::string_view, size_t>;
auto ShortDetail(std::string detail) -> std::string;
auto StartsWithFolded(const std::string& label, const std::string& prefix) -> bool;

auto Scan(const std::string& text, size_t end) -> Lexical;
auto ModuleNameSlot(const std::string& text, size_t start) -> bool;
auto ProbeTexts(const std::string& text, size_t start, size_t end, const Lexical& lexical) -> std::vector<std::string>;
auto TypeSlot(const std::string& text, size_t start) -> std::optional<std::string>;
auto SlotProbeText(const std::string& text, size_t start, const std::string& qualifier)
    -> std::optional<std::pair<std::string, size_t>>;

enum class ConformanceSlot
{
    None,
    Interface,
    Method
};
auto FindConformanceSlot(const std::string& text, size_t start, std::string* owner) -> ConformanceSlot;
auto ConformanceCandidates(const Analysis& analysis, ConformanceSlot slot, const std::string& owner)
    -> std::vector<Candidate>;

auto AnnotationSlot(const std::string& text, size_t start, size_t end, const Lexical& lexical)
    -> std::optional<std::pair<std::string, uint8_t>>;
auto AnnotationCandidates(const Program& program, const Unit& root, const std::string& qualifier, uint8_t mask)
    -> std::vector<Candidate>;

auto CollectCandidates(const Program& program, const CompletionProbe& probe, bool snippetSupport, bool callSnippets,
                       bool topLevel) -> std::vector<Candidate>;

} // namespace Agni::Lsp
