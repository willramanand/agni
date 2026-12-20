#ifndef AGNI_SRC_BORROW_CFG_INTERNAL_H_
#define AGNI_SRC_BORROW_CFG_INTERNAL_H_

#include <cstddef>
#include <vector>

#include "borrow/Cfg.hpp"
#include "model/Ast.hpp"

namespace Agni::BorrowCfg
{

// L5: the loop a `break` / `continue` jumps to: the innermost, or the labeled
// one the checker resolved (`loop_depth` indexes the same per-body loop stack).
template <class Loop>
auto TargetLoop(const std::vector<Loop>& loops, const Stmt& st) -> const Loop&
{
    return st.m_LoopDepth >= 0 ? loops[static_cast<size_t>(st.m_LoopDepth)] : loops.back();
}

// Collects borrow-carrying local referents (`let rr = &r`) into `graph` and
// returns the per-symbol referent lists for backward CFG construction.
auto CollectReferents(Stmt& body, Graph& graph) -> std::vector<std::vector<int>>;

} // namespace Agni::BorrowCfg

#endif // AGNI_SRC_BORROW_CFG_INTERNAL_H_
