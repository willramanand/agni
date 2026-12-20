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

namespace Agni {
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
}  // namespace Agni

namespace Agni::lsp {

struct Analysis;
struct Document;
struct TextScan;
struct WorkspaceIndex;

constexpr size_t kMaxImportCandidates = 20;  // actions per unknown name (D253)

struct EnclosingStmt {
  const Function* function = nullptr;
  const Stmt* stmt = nullptr;
  bool in_unsafe = false;
  size_t scope_end = 0;
};

struct ActionSink {
  std::function<void(std::string title, const std::string& path,
                     const std::string& file_text,
                     std::vector<std::pair<Span, std::string>> edits,
                     bool preferred)>
      emit;
  std::function<void(std::string title, std::string command)> emit_command;
  std::function<std::shared_ptr<const WorkspaceIndex>()> workspace;
  std::function<bool(const std::string& key, const std::string& unit_text)>
      can_make_public;
  std::function<std::optional<SymbolReference>(size_t offset)> resolve_at;
};

bool ImportCandidate(const DiagnosticFacts& facts, int kind);
bool ActionIdentifierChar(char c);
bool PlainIdentifier(const std::string& name);

std::string CallerName(const Program& program, const Unit& root,
                       const Unit& home, const std::string& name);
std::string RequirementName(const Program& program, const Unit& root,
                            const Unit& home, const std::string& name);
std::optional<std::string> RequirementSignature(
    const Program& program, const Unit& root, const Unit& home,
    const Interface& interface, const ConformanceDecl& conformance,
    const Function& requirement, const std::string& owner);

const Expr* MatchAt(const Stmt* s, Span span);
const Expr* MatchAt(const Expr* e, Span span);

std::string LineIndent(const std::string& text, size_t at);
std::string Trimmed(std::string_view text);
bool KeywordBefore(const std::string& text, size_t at,
                   std::string_view keyword);

std::optional<EnclosingStmt> FindStmtInModule(const Module& module, Span target,
                                              const std::string& text);

std::string AssocConstZero(const Type& t);
std::optional<std::string> OptionalConstant(const Type& type, size_t depth);
std::optional<std::string> AssocConstStub(const Program& program,
                                          const Unit& root, const Unit& home,
                                          const Type& type);

bool UnsafeWrapHidesBinding(const EnclosingStmt& found,
                            const std::vector<Token>& tokens);
std::vector<std::pair<Span, std::string>> UnsafeWrapEdits(
    const std::string& text, Span stmt_span);

void EmitDiagnosticQuickFix(const ActionSink& sink, const Analysis& analysis,
                            const Document& document, const Unit* root,
                            const Diagnostic& diagnostic,
                            const ReviewedFix* facade,
                            std::optional<TextScan>& scan);

void EmitWarningActions(const ActionSink& sink, const Analysis& analysis,
                        size_t from, size_t to);

void EmitReceiverViewActions(const ActionSink& sink, const Analysis& analysis,
                             const Unit& root, size_t from, size_t to);

}  // namespace Agni::lsp
