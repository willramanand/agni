#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Enumeration;
struct Expr;
struct Field;
struct Function;
struct Interface;
struct Program;
struct Source;
struct Unit;
class BindingScopes;
class BodySymbols;

// Per-checker use-site links to declarations. The maps also track synthesized
// calls so editor navigation sees the original method or bound requirement.
class EditorLinks
{
public:
    EditorLinks(Program& program, Unit& unit, const Source& source, const BindingScopes& scopes,
                const BodySymbols& symbols)
        : m_Program(program), m_Unit(unit), m_Source(source), m_Scopes(scopes), m_Symbols(symbols)
    {
    }
    EditorLinks(const EditorLinks&) = delete;
    auto operator=(const EditorLinks&) -> EditorLinks& = delete;
    void RecordRequirement(const Function* method, const Unit* owner, const Function* requirement);
    void RecordSyntheticCall(const Expr* call);
    void RecordDeref(const Expr& deref, const Expr* callPtr, const Type& base);
    void RefreshDerefNotes(const Expr* call);
    void IndexName(const Expr& e);
    void IndexMember(const Expr& e, const Field& f);
    void IndexCall(const Expr& e, const Function& f, bool instance);
    void IndexInitializer(const Expr& e);
    void IndexVariant(const std::string& text, Span span, const Enumeration& enumeration, size_t variant);
    [[nodiscard]]
    auto OnTypeMember(Span span, const std::string& name) const -> Span;

private:
    Program& m_Program;
    Unit& m_Unit;
    const Source& m_Source;
    const BindingScopes& m_Scopes;
    const BodySymbols& m_Symbols;
    // Each synthesized bound method's interface requirement + its unit, for the
    // editor index (c-static-assert-ed4: `x.m()` on a `T: I` goes to I's `fn m`).
    std::map<const Function*, std::pair<const Unit*, const Function*>> m_BoundRequirements;
    std::unordered_set<uint64_t> m_SyntheticDerefCalls;
    struct DerefHop
    {
        const Expr* m_Call = nullptr;
        uint64_t m_CallId = 0;
        const Interface* m_ReadIface = nullptr;
        const Interface* m_WriteIface = nullptr;
        Type m_From;
        Type m_To;
    };
    struct DerefRefTrace
    {
        size_t m_RefIndex = 0;
        std::vector<DerefHop> m_Hops;
    };
    std::unordered_map<uint64_t, DerefHop> m_DerefHopsByNode;
    std::unordered_map<uint64_t, std::vector<DerefRefTrace>> m_DerefTracesByCall;

    auto IndexNominal(const std::string& name) -> std::optional<SymbolReference>;
    auto IndexQualifiers(const std::string& name, Span span) -> std::vector<Span>;
    void IndexGenericTypePath(const Expr& e);
    [[nodiscard]]
    auto FormatDerefNote(const std::vector<DerefHop>& hops) const -> std::string;
    void AttachDerefTrace(std::optional<size_t> refIndex, const Expr* receiverExpr);
};

} // namespace Agni
