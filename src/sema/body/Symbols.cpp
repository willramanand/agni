#include "sema/body/Symbols.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/References.hpp"
#include "sema/body/Result.hpp"
#include "sema/body/WorkerContext.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni
{

// Local symbol ids are per module (one Checker per unit) and stored as int:
// checked, so a module can never wrap them (a module of at most
// source_size_limit() bytes stays far below).
auto BodySymbols::FreshId(Span span) -> int
{
    if (const auto* ctx = g_ActiveBodyCtx; ctx && ctx->m_Result)
    {
        const int32_t k_Id = ctx->m_Result->AllocSymbol();
        if (k_Id < 0 || ctx->m_Result->m_SymbolBudgetExhausted)
        {
            DeferNonInstanceTask();
            return -1;
        }
        return k_Id;
    }
    if (m_NextId == INT32_MAX)
    {
        RecordThreadStop(m_Source, "E0002", "module has more than 2^31 - 1 local bindings and temporaries", span);
        return -1;
    }
    return m_NextId++;
}
// R6a.7 slice 4: an `extern C let / var` binds at module scope beside the
// constants; a Name naming it carries the C symbol as link_name (lowering: an
// external global).
void BodySymbols::BindForeign(const GlobalDeclaration& g)
{
    auto& scope = m_Scopes.ModuleScope();
    if (scope.contains(g.m_Name))
    {
        RecordThreadStop(m_Source, "E0101", "duplicate module item '" + g.m_Name + "'", g.m_Span);
        return;
    }
    const int k_Id = FreshId(g.m_Span);
    if (HasThreadBail() || k_Id < 0)
    {
        return;
    }
    scope[g.m_Name] = {g.m_Type, k_Id, g.m_MutableBinding, {}, {}, g.m_LinkName, false, true};
    m_ForeignSymbols.insert(k_Id);
    m_GlobalDeclsBySymbol[k_Id] = &g;
}
// H4.3: a `static` binds at module scope, never assignable; a Name naming it
// carries its global as link_name (lowering: the defining CGU's global, else a
// hidden declaration). `name` = the local spelling: the declaration's own, or
// an `import m::NAME` (HX1.4).
void BodySymbols::BindStatic(const GlobalDeclaration& g, const std::string& name, Span span)
{
    auto& scope = m_Scopes.ModuleScope();
    if (scope.contains(name))
    {
        RecordThreadStop(m_Source, "E0101", "duplicate module item '" + name + "'", span);
        return;
    }
    const int k_Id = FreshId(span);
    if (HasThreadBail() || k_Id < 0)
    {
        return;
    }
    scope[name] = {g.m_Type, k_Id, false, {}, {}, g.m_LinkName};
    m_StaticSymbols.insert(k_Id);
    m_GlobalDeclsBySymbol[k_Id] = &g;
}

auto BodySymbols::Bind(const std::string& name, const Type& type, bool mut, Span span, WideConstant constant,
                       std::optional<double> floatingConstant) -> int
{
    if (type.m_Name == "void")
    {
        RecordThreadStop(m_Source, "E0102", "void cannot be used as a value type", span);
        return -1;
    }
    if (m_Scopes.Current().contains(name))
    {
        RecordThreadStop(m_Source, DiagnosticRules::with_subject(m_Source, "E0101",
                                                                 "duplicate name in the same block: '" + name + "'",
                                                                 span, DuplicateBinding{name}));
        return -1;
    }
    const int k_Id = FreshId(span);
    if (HasThreadBail() || k_Id < 0)
    {
        return -1;
    }
    m_Scopes.Current()[name] = {type, k_Id, mut, std::move(constant), floatingConstant, {}};
    IndexBinding(name, type, mut, span, k_Id);
    return k_Id;
}
void BodySymbols::IndexBinding(const std::string& name, const Type& type, bool mut, Span span, int id)
{
    if (!m_Program.m_Resolutions)
    {
        return;
    }
    if (m_Scopes.Size() == 1)
    {
        for (const auto& constant : m_Unit.m_Module.m_Constants)
        {
            if (constant.m_Name == name)
            {
                m_BindingDeclarations[id] = Describe(m_Unit, constant);
            }
        }
        return;
    }
    const auto k_At = IdentifierSpan(m_Source.m_Text, span, name);
    if (k_At.m_End <= k_At.m_Start)
    {
        return;
    }
    SymbolReference declaration;
    declaration.m_Kind = SymbolReference::Kind::Local;
    declaration.m_Target = m_Source.m_Path;
    declaration.m_Declaration = k_At;
    declaration.m_Detail = std::string(mut ? "var " : "let ") + name + ": " + DisplayDiagnosticType(m_Program, type);
    IndexLink(m_Program, m_Source, k_At, declaration);
    m_BindingDeclarations[id] = std::move(declaration);
}

void BodySymbols::InitializeWorkerFrom(const BodySymbols& parent)
{
    m_ForeignSymbols = parent.m_ForeignSymbols;
    m_StaticSymbols = parent.m_StaticSymbols;
    m_GlobalDeclsBySymbol = parent.m_GlobalDeclsBySymbol;
    m_ConstantDeclsBySymbol = parent.m_ConstantDeclsBySymbol;
    m_NextId = parent.m_NextId;
}
void BodySymbols::RecordConstant(const Constant& constant)
{
    m_ConstantDeclsBySymbol[constant.m_Symbol] = &constant;
}
auto BodySymbols::ConstantFor(int id) const -> const Constant*
{
    const auto k_Found = m_ConstantDeclsBySymbol.find(id);
    return k_Found == m_ConstantDeclsBySymbol.end() ? nullptr : k_Found->second;
}
auto BodySymbols::GlobalFor(int id) const -> const GlobalDeclaration*
{
    const auto k_Found = m_GlobalDeclsBySymbol.find(id);
    return k_Found == m_GlobalDeclsBySymbol.end() ? nullptr : k_Found->second;
}
auto BodySymbols::DeclarationFor(int id) const -> const SymbolReference*
{
    const auto k_Found = m_BindingDeclarations.find(id);
    return k_Found == m_BindingDeclarations.end() ? nullptr : &k_Found->second;
}

} // namespace Agni
