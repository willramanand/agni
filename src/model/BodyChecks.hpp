#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Expr;
struct Function;
// Phase 4A / Phase 8A: non-root / hydrated stdlib units' deferred body checks
// (`const for`, generic call edges, deferred `static_assert`s), shared between
// `checker.cpp` and `std_snapshot`.
struct ProgramConstForReq
{
    const Function* m_Fn = nullptr;
    Type m_Target;
    GenericParam m_Bound;
    Span m_LoopSpan;
    std::string m_SiteModule;
    bool m_IsEnum = false;
};
struct ProgramStaticAssertReq
{
    const Function* m_Fn = nullptr;
    const Expr* m_Condition = nullptr;
    std::string m_Message;
    std::string m_SiteModule;
    std::shared_ptr<Expr> m_OwnedCondition = {}; // populated when hydrated from `std.agnimod`
};
struct ProgramGenericCallEdge
{
    const Function* m_Caller = nullptr;
    const Function* m_Callee = nullptr;
    std::vector<Type> m_Args;
};
struct ProgramBodyChecks
{
    std::vector<ProgramConstForReq> m_ConstForReqs;
    std::vector<ProgramGenericCallEdge> m_GenericEdges;
    std::vector<ProgramStaticAssertReq> m_StaticAssertReqs;
};

} // namespace Agni
