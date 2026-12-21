#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Expr;
struct MatchArm;
struct Source;
struct Stmt;

struct LocalUse
{
    size_t m_Last = 0;
    bool m_NeedsMutability = false;
};

struct LocalUses
{
    std::unordered_map<int, LocalUse> m_Symbols;
    bool m_TrackMutations = false;

    [[nodiscard]]
    auto Contains(int symbol) const -> bool
    {
        return m_Symbols.contains(symbol);
    }
    [[nodiscard]]
    auto Lookup(int symbol) const -> const LocalUse*
    {
        const auto k_It = m_Symbols.find(symbol);
        return k_It == m_Symbols.end() ? nullptr : &k_It->second;
    }
};

void CollectUsedSymbolsExpr(const Expr* e, LocalUses& used);
void CollectUsedSymbolsStmt(const Stmt* st, LocalUses& used);

// A block under `@target::..` / `@build::..` conditions: the parser starts its
// span at the `@`. Target selection keeps an active one as a plain Block, so
// the source is the only mark.
auto ConditionGatedBlock(const Source& source, const Stmt& st) -> bool;

// Whether `st` diverges on every target: a gated block's `return` holds on this
// target only, so the code after it still runs on the others (no W0926 there).
auto StmtTerminates(const Source& source, const Stmt& st) -> bool;

void AddPatternBindingSpans(const Source& source, const MatchArm& arm, std::string_view name, Span& outSpan);

auto LiteralBound(const Expr& e) -> bool;
auto RootName(const Expr* e) -> const Expr*;
auto BoundRoot(const Expr& e) -> const Expr*;
auto SimpleBound(const Expr& e) -> std::optional<std::string>;

// Locals the body may change: assigned places, `&mut` borrows, method
// receivers.
struct Touched
{
    std::vector<std::string> m_Names;
    bool m_Calls = false; // any call: an aliased bound (`&mut`, pointer) may
                          // change through it

    void Add(const Expr* place);
    [[nodiscard]]
    auto Has(std::string_view name) const -> bool;
    void Expr(const Expr* e);
    void Stmt(const Stmt* st);
};

auto MergeInactiveSpans(const std::vector<Span>& spans) -> std::vector<Span>;

} // namespace Agni
