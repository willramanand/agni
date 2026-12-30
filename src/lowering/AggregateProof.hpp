#pragma once

#include <string>

#include "model/Ast.hpp"
#include "model/Function.hpp"

namespace Agni::Lowering
{

struct NrvoCandidate
{
    int m_Symbol = -1;
    std::string m_Reason;
};

[[nodiscard]]
auto FindNrvoCandidate(const Function& fn, bool resultIndirect) -> NrvoCandidate;

[[nodiscard]]
auto CanAssignDirectlyInPlace(const Stmt& assignStmt, const Function& fn) -> bool;

[[nodiscard]]
auto IsNonEscapingRefParam(const Function& fn, int symbol) -> bool;

} // namespace Agni::Lowering
