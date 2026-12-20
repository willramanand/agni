#pragma once

#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "analysis/ResolutionIndex.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Unit;
struct Source;
struct Type;
struct Constant;
struct GlobalDeclaration;
class BindingScopes;

// One table belongs to one checker and source buffer. Entering a closure
// changes the active scopes without resetting IDs or declaration links.
class BodySymbols
{
public:
    BodySymbols(Program& program, Unit& unit, Source& source, BindingScopes& scopes)
        : m_Program(program), m_Unit(unit), m_Source(source), m_Scopes(scopes)
    {
    }
    BodySymbols(const BodySymbols&) = delete;
    auto operator=(const BodySymbols&) -> BodySymbols& = delete;

    // Copy only the module maps and cursor. The worker does not inherit
    // references recorded for the parent checker.
    void InitializeWorkerFrom(const BodySymbols& parent);
    auto FreshId(Span span) -> int;
    [[nodiscard]]
    auto NextId() const noexcept -> int
    {
        return m_NextId;
    }
    // Used only while restoring unchanged constants or committing a body draft.
    auto SerialCursor() noexcept -> int&
    {
        return m_NextId;
    }
    auto Bind(const std::string& name, const Type& type, bool mut, Span span, WideConstant constant = {},
              std::optional<double> floatingConstant = {}) -> int;
    void BindForeign(const GlobalDeclaration& global);
    void BindStatic(const GlobalDeclaration& global, const std::string& name, Span span);
    void RecordConstant(const Constant& constant);
    [[nodiscard]]
    auto IsForeign(int id) const -> bool
    {
        return m_ForeignSymbols.contains(id);
    }
    [[nodiscard]]
    auto GlobalFor(int id) const -> const GlobalDeclaration*;
    [[nodiscard]]
    auto ConstantFor(int id) const -> const Constant*;
    [[nodiscard]]
    auto DeclarationFor(int id) const -> const SymbolReference*;

private:
    void IndexBinding(const std::string& name, const Type& type, bool mut, Span span, int id);
    Program& m_Program;
    Unit& m_Unit;
    Source& m_Source;
    BindingScopes& m_Scopes;
    int m_NextId = 0;
    std::unordered_set<int> m_ForeignSymbols;
    std::unordered_set<int> m_StaticSymbols;
    std::unordered_map<int, const GlobalDeclaration*> m_GlobalDeclsBySymbol;
    std::unordered_map<int, const Constant*> m_ConstantDeclsBySymbol;
    std::map<int, SymbolReference> m_BindingDeclarations;
};

} // namespace Agni
