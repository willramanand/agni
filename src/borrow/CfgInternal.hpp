#ifndef AGNI_SRC_BORROW_CFG_INTERNAL_H_
#define AGNI_SRC_BORROW_CFG_INTERNAL_H_

#include <cstddef>
#include <vector>

#include "borrow/Cfg.hpp"
#include "model/Ast.hpp"

namespace Agni::borrow_cfg {

// L5: the loop a `break` / `continue` jumps to: the innermost, or the labeled
// one the checker resolved (`loop_depth` indexes the same per-body loop stack).
template <class Loop>
const Loop& target_loop(const std::vector<Loop>& loops, const Stmt& st) {
  return st.loop_depth >= 0 ? loops[static_cast<size_t>(st.loop_depth)]
                            : loops.back();
}

// Collects borrow-carrying local referents (`let rr = &r`) into `graph` and
// returns the per-symbol referent lists for backward CFG construction.
std::vector<std::vector<int>> collect_referents(Stmt& body, Graph& graph);

}  // namespace Agni::borrow_cfg

#endif  // AGNI_SRC_BORROW_CFG_INTERNAL_H_
