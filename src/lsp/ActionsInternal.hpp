#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{
struct Diagnostic;
struct DiagnosticFacts;
struct Expr;
struct Function;
struct ConformanceDecl;
struct Interface;
struct Module;
struct Program;
struct ReviewedFix;
struct Stmt;
struct SymbolReference;
struct Token;
struct Type;
struct Unit;
} // namespace Agni

namespace Agni::Lsp
{

struct Analysis;
struct Document;
struct TextScan;
struct WorkspaceIndex;

constexpr size_t k_MaxImportCandidates = 20; // actions per unknown name (D253)

struct EnclosingStmt
{
    const Function* m_Function = nullptr;
    const Stmt* m_Stmt = nullptr;
    bool m_InUnsafe = false;
    size_t m_ScopeEnd = 0;
};

struct ActionSink
{
    std::function<void(std::string title, const std::string& path, const std::string& fileText,
                       std::vector<std::pair<Span, std::string>> edits, bool preferred)>
        m_Emit;
    std::function<void(std::string title, std::string command)> m_EmitCommand;
    std::function<std::shared_ptr<const WorkspaceIndex>()> m_Workspace;
    std::function<bool(const std::string& key, const std::string& unitText)> m_CanMakePublic;
    std::function<std::optional<SymbolReference>(size_t offset)> m_ResolveAt;
};

auto ImportCandidate(const DiagnosticFacts& facts, int kind) -> bool;
auto ActionIdentifierChar(char c) -> bool;
auto PlainIdentifier(const std::string& name) -> bool;

auto CallerName(const Program& program, const Unit& root, const Unit& home, const std::string& name) -> std::string;
auto RequirementName(const Program& program, const Unit& root, const Unit& home, const std::string& name)
    -> std::string;
auto RequirementSignature(const Program& program, const Unit& root, const Unit& home, const Interface& interface,
                          const ConformanceDecl& conformance, const Function& requirement, const std::string& owner)
    -> std::optional<std::string>;

auto MatchAt(const Stmt* s, Span span) -> const Expr*;
auto MatchAt(const Expr* e, Span span) -> const Expr*;

auto LineIndent(const std::string& text, size_t at) -> std::string;
auto Trimmed(std::string_view text) -> std::string;
auto KeywordBefore(const std::string& text, size_t at, std::string_view keyword) -> bool;

auto FindStmtInModule(const Module& module, Span target, const std::string& text) -> std::optional<EnclosingStmt>;

auto AssocConstZero(const Type& t) -> std::string;
auto OptionalConstant(const Type& type, size_t depth) -> std::optional<std::string>;
auto AssocConstStub(const Program& program, const Unit& root, const Unit& home, const Type& type)
    -> std::optional<std::string>;

auto UnsafeWrapHidesBinding(const EnclosingStmt& found, const std::vector<Token>& tokens) -> bool;
auto UnsafeWrapEdits(const std::string& text, Span stmtSpan) -> std::vector<std::pair<Span, std::string>>;

void EmitDiagnosticQuickFix(const ActionSink& sink, const Analysis& analysis, const Document& document,
                            const Unit* root, const Diagnostic& diagnostic, const ReviewedFix* facade,
                            std::optional<TextScan>& scan);

void EmitWarningActions(const ActionSink& sink, const Analysis& analysis, size_t from, size_t to);

void EmitReceiverViewActions(const ActionSink& sink, const Analysis& analysis, const Unit& root, size_t from,
                             size_t to);

} // namespace Agni::Lsp
