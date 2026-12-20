#include "partition/CrossUnit.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_set>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "partition/Partition.hpp"

namespace Agni {

namespace {
// P2 a3 (D-P2.30): a body another CGU can lower as its own `internal` copy
// (ImportBody).
bool IsCopyable(const Function& f) {
  return f.m_Body && !f.m_Builtin && !f.m_Test && !f.m_Bench &&
         f.m_CAbi == Function::CAbi::None && !f.m_AsyncOp && !f.m_AsyncBody &&
         !f.m_AsyncPoll;
}
// Worth copying for inlining: `inline` (up to explicit_inline_max_bytes), (not
// `noinline`) at most the source byte threshold of its origin class
// (CrossUnitInlineBudget, G0.3 A3), or a depth-0 loop-hot callee up to
// loop_hot_max_bytes (G0.3 A4).
bool IsSmall(const Partition& partition, const Function& f, CopyOrigin origin,
             bool loop_hot = false, size_t depth = 1) {
  const auto& budget = partition.cross_unit_budget;
  const size_t bytes = FunctionSourceBytes(f);
  if (f.m_InlineHint == "inline") {
    return bytes <= budget.explicit_inline_max_bytes;
  }
  if (f.m_InlineHint == "noinline") {
    return false;
  }
  if (bytes <= budget.CalleeMaxBytes(origin)) {
    return true;
  }
  return loop_hot && depth == 0 && bytes <= budget.loop_hot_max_bytes;
}

void WalkStmtLoopCalls(const Stmt& st, bool in_loop,
                       std::unordered_set<std::string>& out);

void WalkExprLoopCalls(const Expr& e, bool in_loop,
                       std::unordered_set<std::string>& out) {
  if (in_loop && e.m_Kind == Expr::Kind::Call && !e.m_LinkName.Empty()) {
    out.insert(e.m_LinkName.Str());
  }
  for (const auto& arg : e.m_Args) {
    if (arg) {
      WalkExprLoopCalls(*arg, in_loop, out);
    }
  }
  for (const auto& arm : e.m_Arms) {
    if (!arm) {
      continue;
    }
    if (arm->m_Guard) {
      WalkExprLoopCalls(*arm->m_Guard, in_loop, out);
    }
    if (arm->m_Expr) {
      WalkExprLoopCalls(*arm->m_Expr, in_loop, out);
    }
    if (arm->m_Body) {
      WalkStmtLoopCalls(*arm->m_Body, in_loop, out);
    }
  }
}

void WalkStmtLoopCalls(const Stmt& st, bool in_loop,
                       std::unordered_set<std::string>& out) {
  const bool body_loop =
      in_loop || st.m_Kind == Stmt::Kind::While || st.m_Kind == Stmt::Kind::For;
  if (st.m_Init) {
    WalkStmtLoopCalls(*st.m_Init, in_loop, out);
  }
  if (st.m_Condition) {
    WalkExprLoopCalls(*st.m_Condition, body_loop, out);
  }
  if (st.m_Place) {
    WalkExprLoopCalls(*st.m_Place, in_loop, out);
  }
  if (st.m_Expr) {
    WalkExprLoopCalls(*st.m_Expr, in_loop, out);
  }
  if (st.m_Increment) {
    WalkStmtLoopCalls(*st.m_Increment, body_loop, out);
  }
  for (const auto& child : st.m_Statements) {
    if (child) {
      WalkStmtLoopCalls(*child, in_loop, out);
    }
  }
  if (st.m_Body) {
    WalkStmtLoopCalls(*st.m_Body, body_loop, out);
  }
  if (st.m_Otherwise) {
    WalkStmtLoopCalls(*st.m_Otherwise, in_loop, out);
  }
}
}  // namespace

std::unordered_set<std::string> CollectLoopCalled(const Cgu& cgu) {
  std::unordered_set<std::string> out;
  for (const auto& entry : cgu.fns) {
    if (entry.function && entry.function->m_Body) {
      WalkStmtLoopCalls(*entry.function->m_Body, false, out);
    }
  }
  return out;
}
size_t FunctionSourceBytes(const Function& f) {
  return f.m_Span.m_End > f.m_Span.m_Start ? f.m_Span.m_End - f.m_Span.m_Start : 0;
}
// A bucketed unit's functions call across its own buckets (D36); a unit
// declaring generics has its functions called by instances other CGUs place
// (D116); L3: the entry CGU's test table names every test of the package. P2
// a3: a private function no copy can stand in for.
bool CguVisible(const Partition& partition, const Function& f, size_t buckets) {
  // P2 b7 (D-P2.50): with owned instances, a closure or async poll (reached
  // through a type argument: an `Fn` / operation bound) is called from its
  // instance's CGU, so it is `hidden` too (a rule of the function alone, so a
  // cached object never depends on which instances exist). Never with
  // cross_unit_inline (O2 keeps instance copies).
  const bool type_argument_callee =
      partition.instances_owned && (f.m_Closure || f.m_AsyncBody != nullptr);
  return buckets > 1 || f.m_PublicSymbol || f.m_Test || f.m_Bench || f.m_PanicHook ||
         type_argument_callee || !f.m_DestructorTarget.empty() ||
         partition.exported.contains(&f) ||
         (partition.cross_unit_inline && !IsCopyable(f));
}
std::optional<size_t> CopiedFrom(const Partition& partition,
                                 const Function& f) {
  return CopiedFrom(partition, f, false, 1);
}
std::optional<size_t> CopiedFrom(const Partition& partition, const Function& f,
                                 bool loop_hot, size_t depth) {
  if (!partition.cross_unit_inline) {
    return std::nullopt;
  }
  const auto unit = partition.function_units.find(&f);
  if (unit == partition.function_units.end()) {
    return std::nullopt;
  }
  // Owned generic instances are already defined (`hidden`) in their owner
  // shard, so only small ones are copied for inlining; unowned instances
  // (`AGNI_INTERNAL_INSTANCES=copies`) must still be copied on demand. An
  // `internal` function of another unit (reached from a copy) is copied
  // whatever its size so private functions keep internal linkage. A visible
  // function is copied only when small or loop-hot at depth 0.
  const bool must_copy_instance = f.m_Instance && !partition.instances_owned;
  const bool must_copy_internal =
      !f.m_Instance &&
      !CguVisible(partition, f, partition.unit_buckets[unit->second]);
  const CopyOrigin origin = unit->second < partition.unit_origins.size()
                                ? partition.unit_origins[unit->second]
                                : CopyOrigin::kRoot;
  if (!must_copy_instance && !must_copy_internal &&
      !(IsCopyable(f) && IsSmall(partition, f, origin, loop_hot, depth))) {
    return std::nullopt;
  }
  return unit->second;
}

}  // namespace Agni
