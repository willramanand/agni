#include "partition/InstanceRecheck.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

#include "base/OriginWork.hpp"
#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/InstanceWalk.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{

enum class BodyKind
{
    Instance,
    Expansion
};

struct ResidueCheck
{
    const Program& m_Program;
    Source& m_Source;
    const Function& m_Function;
    BodyKind m_Kind = BodyKind::Instance;
    bool* m_Failed = nullptr;

    void CheckType(const Type& type, Span span) const
    {
        if (m_Failed && *m_Failed)
        {
            return;
        }
        if (TypeMentionsAnyParameter(type))
        {
            const char* prefix = m_Kind == BodyKind::Instance ? "internal compiler error: instance '"
                                                              : "internal compiler error: expanded fn '";
            std::string message = prefix + m_Function.m_LinkName + "' keeps a type parameter in " +
                                  DisplayDiagnosticType(m_Program, type) + " after substitution; please report";
            RecordFailure(m_Source, Diagnostic{"E9000", std::move(message), span, m_Source.Locate(span)});
            if (m_Failed)
            {
                *m_Failed = true;
            }
        }
    }

    void operator()(const Expr& expr) const
    {
        if (m_Failed && *m_Failed)
        {
            return;
        }
        CheckType(expr.m_Type, expr.m_Span);
        if (m_Kind == BodyKind::Instance && expr.m_Kind == Expr::Kind::Cast)
        {
            CheckType(expr.m_CastType, expr.m_Span);
        }
    }

    void operator()(const Stmt& stmt) const
    {
        if (m_Failed && *m_Failed)
        {
            return;
        }
        if (stmt.m_Kind == Stmt::Kind::ConstFor && stmt.m_Body)
        {
            std::string message = m_Kind == BodyKind::Instance ? "internal compiler error: unexpanded `const for` "
                                                                 "survived instantiation"
                                                               : "internal compiler error: unexpanded `const for` "
                                                                 "survived concrete expansion";
            RecordFailure(m_Source, Diagnostic{"E9000", std::move(message), stmt.m_Span, m_Source.Locate(stmt.m_Span)});
            if (m_Failed)
            {
                *m_Failed = true;
            }
            return;
        }
        CheckType(stmt.m_Type, stmt.m_Span);
        if (m_Kind == BodyKind::Instance && stmt.m_Annotation)
        {
            CheckType(*stmt.m_Annotation, stmt.m_Span);
        }
    }
};

} // namespace

void RecheckInstances(Program& program, const Partition& result, std::span<const uint8_t> needRecheck,
                      uint64_t* borrowWork, OriginCounters counters)
{
    if (RecheckDisabled())
    {
        return;
    }
    const auto k_RecheckBorrows = InstanceBorrowChecker(program, borrowWork, counters);
    bool failed = false;
    const auto k_Check = [&](Function& function, size_t unit, BodyKind kind)
    {
        const ResidueCheck k_Visit{program, *program.m_Units[unit]->m_Source, function, kind, &failed};
        if (kind == BodyKind::Instance)
        {
            k_Visit.CheckType(function.m_Result, function.m_Span);
            for (const auto& parameter : function.m_Parameters)
            {
                k_Visit.CheckType(parameter.m_Type, function.m_Span);
            }
        }
        if (!failed && function.m_Body)
        {
            WalkStmt(*function.m_Body, k_Visit);
        }
        if (failed)
        {
            return;
        }
        // The async transform rewrites the body after checking. Only the original
        // body shape can be checked again for borrows.
        if (!function.m_AsyncOp)
        {
            k_RecheckBorrows(unit, function);
        }
    };
    for (size_t i = 0; i < result.m_Instances.size(); ++i)
    {
        if (i < needRecheck.size() && !needRecheck[i])
        {
            continue;
        }
        auto& function = *result.m_Instances[i];
        if (!function.m_AsyncBody)
        {
            k_Check(function, result.m_InstanceUnits[i], BodyKind::Instance);
            if (failed)
            {
                return;
            }
        }
    }
    for (size_t i = 0; i < result.m_ExpandedFunctions.size(); ++i)
    {
        auto& function = *result.m_ExpandedFunctions[i];
        if (!function.m_AsyncBody)
        {
            k_Check(function, result.m_ExpandedUnits[i], BodyKind::Expansion);
            if (failed)
            {
                return;
            }
        }
    }
}

} // namespace Agni
