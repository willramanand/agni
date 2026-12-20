#include "borrow/Cfg.hpp"
#include "borrow/CfgInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni::borrow_cfg {

namespace {
// Lowers one body into the forward graph. Scope levels follow the old recursive
// walk: a block statement, an `if let` binding, a `match` arm and a loop (its
// init) each open one level, and every jump out of a level closes it on the way
// (`return` closes nothing: no successor).
class ForwardBuilder {
 public:
  explicit ForwardBuilder(Forward& graph) : graph(graph) {
    graph.blocks.resize(1);
  }
  void body(const Stmt& st) {
    open();
    for (const auto& inner : st.statements) {
      statement(*inner);
    }
    if (has_active_defers()) {
      close_to(-1);
    }
    emit({Step::End});
    finalize();
  }

 private:
  struct Loop {
    uint32_t exit, next;
    int level;
  };
  struct StagedEdge {
    uint32_t from, to, index;
  };
  struct DeferItem {
    bool is_defer = false;
    uint32_t scope_seg = 0;
    const Stmt* defer_st = nullptr;
  };
  Forward& graph;
  uint32_t current = 0;
  int level = -1;
  std::vector<std::vector<DeferItem>>
      scope_items;  // interleaved scope segments & defers per level
  std::vector<uint32_t> scope_counts;
  std::vector<std::pair<uint32_t, int>> staged_scopes;
  std::vector<std::pair<uint32_t, Step>> staged_steps;
  std::vector<StagedEdge> staged_edges;
  std::vector<Loop> loops;
  std::vector<const Stmt*> active_defers;

  uint32_t new_scope() {
    scope_counts.push_back(0);
    return static_cast<uint32_t>(scope_counts.size() - 1);
  }
  bool has_active_defers() const {
    for (int i = 0; i <= level; ++i) {
      for (const auto& item : scope_items[static_cast<size_t>(i)]) {
        if (item.is_defer &&
            std::find(active_defers.begin(), active_defers.end(),
                      item.defer_st) == active_defers.end()) {
          return true;
        }
      }
    }
    return false;
  }

  uint32_t block() {
    graph.blocks.emplace_back();
    return static_cast<uint32_t>(graph.blocks.size() - 1);
  }
  void edge(uint32_t from, uint32_t to) {
    const uint32_t index = graph.blocks[from].succ_count++;
    graph.blocks[to].pred_count++;
    staged_edges.push_back({from, to, index});
  }
  void emit(Step step) {
    step.level = level;
    graph.blocks[current].step_count++;
    staged_steps.emplace_back(current, step);
  }
  void open() {
    ++level;
    scope_items.push_back({DeferItem{false, new_scope(), nullptr}});
  }
  void declare(int symbol) {
    if (symbol >= 0) {
      if (scope_items.back().back().is_defer) {
        scope_items.back().push_back(DeferItem{false, new_scope(), nullptr});
      }
      const uint32_t scope = scope_items.back().back().scope_seg;
      scope_counts[scope]++;
      staged_scopes.emplace_back(scope, symbol);
    }
  }
  // The call temporaries `e` materializes (Expr::Temporary) live in the scope
  // that holds the statement, as a binding does, so its Close step drops them
  // (D105). Arms of a `match` expression are walked too: their payload bindings
  // close with the arm, their temporaries with this scope.
  void temporaries(const Expr& e) {
    if (e.kind == Expr::Integer) {
      return;
    }
    for (const auto& arg : e.args) {
      temporaries(*arg);
    }
    for (const auto& arm : e.arms) {
      if (arm->guard) {
        temporaries(*arm->guard);
      }
      // RF2.d.2 (D1068): a leaving block arm of a value match (straight-line
      // statements ending in `return` / panic): its bindings and temporaries
      // join this scope. D1107: an `if` arm's statements run before its value.
      if (arm->body) {
        for (const auto& st : arm->body->statements) {
          if (!st) {
            continue;
          }
          temporaries(st->place);
          temporaries(st->expr);
          if (st->kind == Stmt::Binding) {
            declare(st->symbol);
          }
        }
      }
      if (arm->expr) {
        temporaries(*arm->expr);
      }
    }
    if (e.kind == Expr::Temporary) {
      declare(e.symbol);
    }
  }
  void temporaries(const E& e) {
    if (e) {
      temporaries(*e);
    }
  }
  void close_to(int target) {  // closes levels (target, level], innermost first
    for (int at = level; at > target; --at) {
      const size_t n_items = scope_items[static_cast<size_t>(at)].size();
      for (size_t idx = n_items; idx-- > 0;) {
        const DeferItem item = scope_items[static_cast<size_t>(at)][idx];
        if (!item.is_defer) {
          if (scope_counts[item.scope_seg] > 0) {
            Step step{Step::Close};
            step.scope = item.scope_seg;
            step.count = scope_counts[item.scope_seg];
            step.level = at;
            graph.blocks[current].step_count++;
            staged_steps.emplace_back(current, step);
          }
        } else if (item.defer_st && item.defer_st->body &&
                   std::find(active_defers.begin(), active_defers.end(),
                             item.defer_st) == active_defers.end()) {
          active_defers.push_back(item.defer_st);
          emit({Step::ClearHeld});
          if (item.defer_st->body->kind == Stmt::Block) {
            statement(*item.defer_st->body);
          } else {
            open();
            statement(*item.defer_st->body);
            close();
          }
          emit({Step::ClearHeld});
          active_defers.pop_back();
        }
      }
    }
  }
  void finalize() {
    const size_t n_blocks = graph.blocks.size();
    uint32_t step_total = 0;
    uint32_t succ_total = 0;
    uint32_t pred_total = 0;
    for (size_t b = 0; b < n_blocks; ++b) {
      auto& blk = graph.blocks[b];
      blk.step_begin = step_total;
      step_total += blk.step_count;
      blk.succ_begin = succ_total;
      succ_total += blk.succ_count;
      blk.pred_begin = pred_total;
      pred_total += blk.pred_count;
    }
    graph.steps.resize(step_total);
    graph.successors.resize(succ_total);
    graph.predecessors.resize(pred_total);
    std::vector<uint32_t> step_cursor(n_blocks);
    std::vector<uint32_t> succ_cursor(n_blocks);
    std::vector<uint32_t> pred_cursor(n_blocks);
    for (size_t b = 0; b < n_blocks; ++b) {
      step_cursor[b] = graph.blocks[b].step_begin;
      succ_cursor[b] = graph.blocks[b].succ_begin;
      pred_cursor[b] = graph.blocks[b].pred_begin;
    }
    for (const auto& [b, step] : staged_steps) {
      graph.steps[step_cursor[b]++] = step;
    }
    for (const auto& e : staged_edges) {
      graph.successors[succ_cursor[e.from]++] = e.to;
      graph.predecessors[pred_cursor[e.to]++] = {e.from, e.index};
    }
    const size_t n_scopes = scope_counts.size();
    graph.scope_offsets.resize(n_scopes);
    graph.scope_counts = std::move(scope_counts);
    uint32_t scope_total = 0;
    for (size_t s = 0; s < n_scopes; ++s) {
      graph.scope_offsets[s] = scope_total;
      scope_total += graph.scope_counts[s];
    }
    graph.scope_data.resize(scope_total);
    std::vector<uint32_t> scope_cursor = graph.scope_offsets;
    for (const auto& [sc, sym] : staged_scopes) {
      graph.scope_data[scope_cursor[sc]++] = sym;
    }
  }
  void close() {
    close_to(level - 1);
    scope_items.pop_back();
    --level;
  }
  void branch(ForwardBlock::Branch kind, const Stmt& st) {
    graph.blocks[current].branch = kind;
    graph.blocks[current].stmt = &st;
    graph.blocks[current].level = level;
  }
  void jump(uint32_t target, int target_level) {
    emit({Step::ClearHeld});
    close_to(target_level);
    edge(current, target);
    current = block();
  }
  void statements(const Stmt& block_statement) {
    for (const auto& inner : block_statement.statements) {
      statement(*inner);
    }
  }

  static bool has_early_exit(const Stmt& st) {
    if (st.kind == Stmt::Defer) {
      return false;
    }
    if (has_early_exit(st.place) || has_early_exit(st.expr) ||
        has_early_exit(st.condition)) {
      return true;
    }
    for (const auto& inner : st.statements) {
      if (inner && has_early_exit(*inner)) {
        return true;
      }
    }
    for (const auto* child :
         {&st.body, &st.otherwise, &st.init, &st.increment}) {
      if (*child && has_early_exit(**child)) {
        return true;
      }
    }
    return false;
  }
  static bool has_early_exit(const Expr& e) {
    if (e.kind == Expr::Try || e.kind == Expr::Await) {
      return true;
    }
    for (const auto& arg : e.args) {
      if (arg && has_early_exit(*arg)) {
        return true;
      }
    }
    for (const auto& arm : e.arms) {
      if (arm->guard && has_early_exit(*arm->guard)) {
        return true;
      }
      if (arm->body && has_early_exit(*arm->body)) {
        return true;
      }
      if (arm->expr && has_early_exit(*arm->expr)) {
        return true;
      }
    }
    return false;
  }
  static bool has_early_exit(const E& e) { return e && has_early_exit(*e); }
  void try_failure_branch() {
    if (!has_active_defers()) {
      return;
    }
    const uint32_t ok = block();
    const uint32_t err = block();
    edge(current, ok);
    edge(current, err);
    current = err;
    emit({Step::ClearHeld});
    close_to(-1);
    emit({Step::ReturnFinish});
    current = ok;
  }

  void statement(const Stmt& st) {
    emit({Step::Enter, 0, &st});
    switch (st.kind) {
      case Stmt::Block: {
        open();
        statements(st);
        const bool had_defer =
            std::any_of(scope_items.back().begin(), scope_items.back().end(),
                        [](const DeferItem& item) { return item.is_defer; });
        close();
        if (had_defer) {
          emit({Step::Prune, 0, &st});
        }
        return;
      }
      case Stmt::Binding:
        emit({Step::Simple, 0, &st});
        temporaries(st.expr);
        if (has_early_exit(st.expr)) {
          try_failure_branch();
        }
        declare(st.symbol);
        return;
      case Stmt::Defer:
        emit({Step::Simple, 0, &st});
        scope_items.back().push_back(DeferItem{true, 0, &st});
        return;
      case Stmt::Assign:
      case Stmt::Expression:
      case Stmt::Discard:
        emit({Step::Simple, 0, &st});
        temporaries(st.place);
        temporaries(st.expr);
        if (has_early_exit(st.place) || has_early_exit(st.expr)) {
          try_failure_branch();
        }
        // H2.1d: a `never` call ends the path; no return-time obligation checks
        // run, the following code starts in a block without predecessors
        // (unreachable).
        if (st.kind == Stmt::Expression && st.expr->kind == Expr::Call &&
            st.expr->terminates) {
          current = block();
        }
        return;
      case Stmt::Return:
        if (has_active_defers()) {
          emit({Step::ReturnEval, 0, &st});
          emit({Step::ClearHeld});
          close_to(-1);
          emit({Step::ReturnFinish, 0, &st});
        } else {
          emit({Step::Return, 0, &st});
        }
        current = block();
        return;
      case Stmt::Break:
        jump(target_loop(loops, st).exit, target_loop(loops, st).level);
        return;
      case Stmt::Continue:
        jump(target_loop(loops, st).next, target_loop(loops, st).level);
        return;
      case Stmt::If:
      case Stmt::IfLet: {
        branch(ForwardBlock::If, st);
        temporaries(st.condition);
        const uint32_t from = current, yes = block(), join = block();
        edge(from, yes);
        current = yes;
        if (has_early_exit(st.condition)) {
          try_failure_branch();
        }
        if (st.kind == Stmt::IfLet) {
          open();
          declare(st.symbol);
          statements(*st.body);
          close();
        } else {
          statement(*st.body);
        }
        edge(current, join);
        if (st.otherwise) {
          current = block();
          edge(from, current);
          statement(*st.otherwise);
          edge(current, join);
        } else {
          edge(from, join);
        }
        current = join;
        emit({Step::Prune, 0, &st});
        return;
      }
      case Stmt::Match: {
        branch(ForwardBlock::Match, st);
        temporaries(*st.expr->args[0]);
        const uint32_t from = current, join = block();
        bool checked_scrutinee_try = false;
        for (const auto& arm : st.expr->arms) {
          current = block();
          edge(from, current);
          if (!checked_scrutinee_try) {
            checked_scrutinee_try = true;
            if (has_early_exit(*st.expr->args[0])) {
              try_failure_branch();
            }
          }
          open();
          for (int symbol : arm->symbols) {
            declare(symbol);
          }
          if (arm->guard) {
            Step guard{Step::ArmGuard};
            guard.arm = arm.get();
            emit(guard);
            temporaries(*arm->guard);
            if (has_early_exit(*arm->guard)) {
              try_failure_branch();
            }
          }
          if (arm->body) {
            statements(*arm->body);
          } else {
            Step step{Step::ArmExpr};
            step.arm = arm.get();
            emit(step);
            temporaries(*arm->expr);
            if (has_early_exit(*arm->expr)) {
              try_failure_branch();
            }
          }
          close();
          edge(current, join);
        }
        current = join;
        emit({Step::Prune, 0, &st});
        return;
      }
      case Stmt::While:
      case Stmt::For: {
        open();
        if (st.init) {
          statement(*st.init);
        }
        const uint32_t head = block();
        edge(current, head);
        current = head;
        graph.blocks[head].loop_head = true;
        branch(ForwardBlock::Loop, st);
        temporaries(st.condition);
        const uint32_t body = block(), exit = block();
        const uint32_t next = st.increment ? block() : head;
        edge(head, body);
        const auto& condition = st.condition;
        if (condition && (!condition->constant || !*condition->constant)) {
          edge(head, exit);
        }
        loops.push_back({exit, next, level});
        current = body;
        if (has_early_exit(st.condition)) {
          try_failure_branch();
        }
        statement(*st.body);
        emit({Step::ClearHeld});
        edge(current, next);
        if (st.increment) {
          current = next;
          statement(*st.increment);
          emit({Step::ClearHeld});
          edge(current, head);
        }
        loops.pop_back();
        current = exit;
        close();
        emit({Step::Prune, 0, &st});
        return;
      }
      case Stmt::ConstFor: {
        if (st.body) {
          open();
          const uint32_t head = block();
          edge(current, head);
          current = head;
          graph.blocks[head].loop_head = true;
          branch(ForwardBlock::Loop, st);
          const uint32_t body = block(), exit = block();
          edge(head, body);
          edge(head, exit);
          loops.push_back({exit, head, level});
          current = body;
          open();
          declare(st.symbol);
          statement(*st.body);
          close();
          emit({Step::ClearHeld});
          edge(current, head);
          loops.pop_back();
          current = exit;
          close();
          emit({Step::Prune, 0, &st});
          return;
        }
        open();
        const uint32_t exit = block();
        for (size_t i = 0; i < st.statements.size(); ++i) {
          const bool last = i + 1 == st.statements.size();
          const uint32_t next = last ? exit : block();
          loops.push_back({exit, next, level});
          statement(*st.statements[i]);
          emit({Step::ClearHeld});
          edge(current, next);
          loops.pop_back();
          if (!last) {
            current = next;
          }
        }
        if (st.statements.empty()) {
          edge(current, exit);
        }
        current = exit;
        close();
        emit({Step::Prune, 0, &st});
        return;
      }
    }
  }
};
}  // namespace

void build_forward_into(const Stmt& body, Forward& out) {
  out.clear();
  ForwardBuilder(out).body(body);
}

Forward build_forward(const Stmt& body) {
  Forward graph;
  build_forward_into(body, graph);
  return graph;
}

}  // namespace Agni::borrow_cfg
