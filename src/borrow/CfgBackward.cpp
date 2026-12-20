#include "borrow/Cfg.hpp"
#include "borrow/CfgInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni::borrow_cfg {
namespace {
constexpr uint32_t entry_block = 0;
constexpr uint32_t exit_block = 1;


// Lowers one body into blocks. Evaluation order is the old recursive liveness
// walk's, run forwards: arguments left to right, then the expression itself;
// statements record their Before point first and their After point last.
class Builder {
 public:
  explicit Builder(Graph& graph) : graph(graph) { graph.blocks.resize(2); }
  void body(Stmt& st) {
    referents = collect_referents(st, graph);
    statement(st);
    edge(current, exit_block);
    finalize();
    auto& a = graph.addressed;
    std::sort(a.begin(), a.end());
    a.erase(std::unique(a.begin(), a.end()), a.end());
  }

 private:
  struct Loop {
    uint32_t exit, next;
  };
  Graph& graph;
  uint32_t current = entry_block;
  std::vector<Loop> loops;
  std::vector<std::pair<uint32_t, Instruction>> staged_instrs;
  std::vector<std::pair<uint32_t, uint32_t>> staged_edges;
  // DF.3b K20 (D763): per open level (block, `if let` binding, `match` arm,
  // loop), the bindings and call temporaries whose destructor may read their
  // loans. Levels mirror ForwardBuilder's scopes, so each use sits where the
  // value is dropped.
  std::vector<std::vector<int>> drops;
  std::vector<std::vector<Stmt*>> defers;
  size_t defer_eval_depth = 0;
  size_t defer_drops_floor = 0;
  std::vector<const Stmt*> active_defers;
  // The level a call temporary (Expr::Temporary) of the current statement drops
  // with: the statement's own level, or a `match` statement arm's (D764).
  size_t temp_level = 0;
  // D765: the root local of the current assignment's place (written, not read,
  // under `&`).
  const Expr* assign_root = nullptr;
  // DF.3b slice 7 (D769): per borrow-carrying local, the borrow-carrying locals
  // it may refer to
  // (`let rr = &r`, also through copies `let r2 = rr`): each use of it also
  // uses them, so the loans r holds stay live while rr can reach them.
  // Collected before the walk (loops).
  std::vector<std::vector<int>> referents;

  // Opens a drop level holding `symbols` (those whose drop reads loans), runs
  // `code`, then uses them at the level's end.
  template <class Code>
  void drop_level(const std::vector<int>& symbols,
                  const std::vector<Type>& types, Code&& code) {
    drops.emplace_back();
    defers.emplace_back();
    for (size_t i = 0; i < symbols.size() && i < types.size(); ++i) {
      if (symbols[i] >= 0 && drop_reads_loans(types[i])) {
        drops.back().push_back(symbols[i]);
      }
    }
    code();
    drop_uses(drops.size() - 1);
    drops.pop_back();
    defers.pop_back();
  }

  // DF.3b K20 (D763): a value that holds loans and whose drop may read them (an
  // own destructor, or a field with one, see `Type::drop_reads_loans`) stays
  // live to its scope end (no early end of its loans). An owned field without a
  // destructor cannot reach the loans.
  static bool drop_reads_loans(const Type& t) { return t.drop_reads_loans(); }
  // The drops a jump out of `from` levels runs: one use per binding, innermost
  // first.
  void drop_uses(size_t from) {
    for (size_t level = drops.size(); level-- > from;) {
      for (auto it = drops[level].rbegin(); it != drops[level].rend(); ++it) {
        emit({Instruction::Evaluate, *it});
      }
      if (level < defers.size()) {
        for (auto it = defers[level].rbegin(); it != defers[level].rend();
             ++it) {
          const Stmt* defer_st = *it;
          if (defer_st->body &&
              std::find(active_defers.begin(), active_defers.end(), defer_st) ==
                  active_defers.end()) {
            active_defers.push_back(defer_st);
            ++defer_eval_depth;
            const size_t saved_floor = defer_drops_floor;
            defer_drops_floor = drops.size();
            if (defer_st->body->kind != Stmt::Block) {
              drop_level({}, {}, [&] {
                temp_level = drops.size() - 1;
                statement(*defer_st->body);
              });
            } else {
              statement(*defer_st->body);
            }
            defer_drops_floor = saved_floor;
            --defer_eval_depth;
            active_defers.pop_back();
          }
        }
      }
    }
  }

  // A (D186): the local a loan path can start at, the root of `e` through
  // Member / Index / Subslice / Dereference.
  void address_root(const Expr& e) {
    const Expr* at = &e;
    while ((at->kind == Expr::Member || at->kind == Expr::Index ||
            at->kind == Expr::Subslice || at->kind == Expr::Dereference) &&
           !at->args.empty() && at->args[0]) {
      at = at->args[0].get();
    }
    if ((at->kind == Expr::Name || at->kind == Expr::Temporary) &&
        at->symbol >= 0) {
      graph.addressed.push_back(at->symbol);
    }
  }

  uint32_t block() {
    graph.blocks.emplace_back();
    return static_cast<uint32_t>(graph.blocks.size() - 1);
  }
  void edge(uint32_t from, uint32_t to) {
    graph.blocks[from].succ_count++;
    graph.blocks[to].pred_count++;
    staged_edges.emplace_back(from, to);
  }
  void emit(Instruction instruction) {
    graph.blocks[current].instr_count++;
    staged_instrs.emplace_back(current, instruction);
  }
  void finalize() {
    const size_t n_blocks = graph.blocks.size();
    uint32_t instr_total = 0;
    uint32_t succ_total = 0;
    uint32_t pred_total = 0;
    for (size_t b = 0; b < n_blocks; ++b) {
      auto& blk = graph.blocks[b];
      blk.instr_begin = instr_total;
      instr_total += blk.instr_count;
      blk.succ_begin = succ_total;
      succ_total += blk.succ_count;
      blk.pred_begin = pred_total;
      pred_total += blk.pred_count;
    }
    graph.instructions.resize(instr_total);
    graph.successors.resize(succ_total);
    graph.predecessors.resize(pred_total);
    std::vector<uint32_t> instr_cursor(n_blocks);
    std::vector<uint32_t> succ_cursor(n_blocks);
    std::vector<uint32_t> pred_cursor(n_blocks);
    for (size_t b = 0; b < n_blocks; ++b) {
      instr_cursor[b] = graph.blocks[b].instr_begin;
      succ_cursor[b] = graph.blocks[b].succ_begin;
      pred_cursor[b] = graph.blocks[b].pred_begin;
    }
    for (const auto& [b, ins] : staged_instrs) {
      graph.instructions[instr_cursor[b]++] = ins;
    }
    for (const auto& [from, to] : staged_edges) {
      graph.successors[succ_cursor[from]++] = to;
      graph.predecessors[pred_cursor[to]++] = from;
    }
  }
  // Control leaves for `target`; what follows is unreachable but keeps its
  // syntactic successor.
  void jump(uint32_t target) {
    edge(current, target);
    current = block();
  }
  void value(const E& e, bool address = false) {
    if (e) {
      expression(*e, address);
    }
  }
  // Each arm starts from `from`, records its entry, defines its bindings, then
  // joins. L8 (D649): a guard runs after the bindings; its false edge reaches
  // every later arm. D764 (K20): an arm's drop-reading bindings are used at the
  // arm's end and before a false guard leaves; a statement arm's temporaries
  // drop with the arm, an expression arm's with the enclosing statement.
  template <class Arm>
  void arms(std::vector<AstPtr<MatchArm>>& all, bool statement_arm,
            Arm&& arm_code) {
    const uint32_t from = current, join = block();
    std::vector<uint32_t> entries;
    for (size_t i = 0; i < all.size(); ++i) {
      entries.push_back(block());
      edge(from, entries.back());
    }
    const size_t outer_temp_level = temp_level;
    for (size_t i = 0; i < all.size(); ++i) {
      auto& arm = all[i];
      current = entries[i];
      if (defer_eval_depth == 0) {
        emit({Instruction::Arm, -1, nullptr, nullptr, arm.get()});
      }
      drop_level(arm->symbols, arm->types, [&] {
        if (statement_arm) {
          temp_level = drops.size() - 1;
        }
        if (arm->guard) {
          expression(*arm->guard, false);
          drop_uses(drops.size() - 1);
          const uint32_t guarded = current;
          for (size_t j = i + 1; j < all.size(); ++j) {
            edge(guarded, entries[j]);
          }
          current = block();
          edge(guarded, current);
        }
        arm_code(*arm);
      });
      temp_level = outer_temp_level;
      edge(current, join);
    }
    current = join;
  }

  void expression(Expr& e, bool address) {
    // `&` operand roots; D401: an `Index` base is held (a shared loan) while
    // the index runs. A subslice also borrows its base, including when written
    // without an explicit &.
    if ((e.kind == Expr::Borrow || e.kind == Expr::Index ||
         e.kind == Expr::Subslice) &&
        !e.args.empty() && e.args[0]) {
      address_root(*e.args[0]);
    } else if (e.kind == Expr::Temporary && e.symbol >= 0) {
      graph.addressed.push_back(e.symbol);
    }
    // D764 (K20): a call temporary whose drop reads its loans is used where it
    // drops.
    const bool temporary_drop = e.kind == Expr::Temporary && e.symbol >= 0 &&
                                temp_level < drops.size() &&
                                drop_reads_loans(e.type);
    if (temporary_drop) {
      drops[temp_level].push_back(e.symbol);
    }
    if (e.kind == Expr::Match) {
      if (e.args[0]->type.reference()) {
        address_root(*e.args[0]);
      }
      expression(*e.args[0], false);
      arms(e.arms, false, [&](MatchArm& arm) {
        if (arm.body && arm.expr) {
          // D1107: an `if` arm's statements, in the arm's drop level, then its
          // value.
          for (auto& inner : arm.body->statements) {
            statement(*inner);
          }
        } else if (arm.body) {  // RF2.d.2 (D1068): a leaving block arm
          statement(*arm.body);
        }
        if (arm.expr) {
          expression(*arm.expr, false);
          if (arm.terminates) {  // D1107: a `never` call value leaves
            jump(exit_block);
          }
        }
      });
      if (defer_eval_depth == 0) {
        emit({Instruction::Evaluate, -1, &e});
      }
      return;
    }
    if (e.kind == Expr::Integer) {
      if (defer_eval_depth == 0) {
        emit({Instruction::Evaluate, -1, &e});
      }
      return;
    }
    // A place under `&` (and the base of a member path under it) is addressed,
    // not read.
    const bool child_address =
        (address && e.kind == Expr::Member) || e.kind == Expr::Borrow;
    // PF1.b (D1036): a borrowed element read takes the array's loans after the
    // index ran, so the base is read (live) until then.
    const bool index_last =
        e.kind == Expr::Index && e.args.size() > 1 && e.type.contains_borrow();
    if ((e.operands_first || index_last) &&
        e.args.size() > 1) {  // c7 slice 4: engine order
      for (size_t i = 1; i < e.args.size(); ++i) {
        expression(*e.args[i], child_address);
      }
      expression(*e.args[0], child_address);
    } else {
      for (auto& arg : e.args) {
        expression(*arg, child_address);
      }
    }
    // R4b b7 (D745) + D765: `&t` of any borrow-carrying value (ref struct,
    // reference, view) reads t's loans (the reference carries them); an
    // assignment's target root does not (it is overwritten), unless it is a ref
    // struct (as before).
    const bool reads = e.kind == Expr::Name && e.link_name.Empty() &&
                       e.type.contains_borrow() &&
                       (!address || e.type.ref_struct() || &e != assign_root);
    // D769: a read of rr, and every level of a place chain rooted at it
    // (`(*rr).a`), reads r's loans; used before the level's record point, where
    // the forward pass touches r, so r is pruned at the chain's outermost level
    // when that was its last use.
    const int root = e.kind == Expr::Name ? (reads ? e.symbol : -1)
                     : e.kind == Expr::Member || e.kind == Expr::Dereference ||
                             e.kind == Expr::Index
                         ? chain_root(e)
                         : -1;
    if (root >= 0 && static_cast<size_t>(root) < referents.size()) {
      for (const int symbol : referents[static_cast<size_t>(root)]) {
        emit({Instruction::Evaluate, symbol});
      }
    }
    if (reads || defer_eval_depth == 0) {
      emit({Instruction::Evaluate, reads ? e.symbol : -1,
            defer_eval_depth > 0 ? nullptr : &e});
    }
    if (e.kind == Expr::Try || e.kind == Expr::Await) {
      // `try` failure and `await` cancellation both exit running active defer
      // uses.
      drop_uses(0);
      const uint32_t next = block();
      edge(current, exit_block);
      edge(current, next);
      current = next;
    }
  }

  // An assignment's place; its member-path root is written, not read (D765).
  void assign_place(Stmt& st) {
    const Expr* root = st.place.get();
    while (root && root->kind == Expr::Member && !root->args.empty()) {
      root = root->args[0].get();
    }
    assign_root = root;
    value(st.place, st.op == "=");
    assign_root = nullptr;
  }
  void statement(Stmt& st) {
    const size_t outer_temp_level = temp_level;
    if (!drops.empty()) {
      temp_level = drops.size() - 1;
    }
    statement_body(st);
    temp_level = outer_temp_level;
  }
  void statement_body(Stmt& st) {
    if (defer_eval_depth == 0) {
      emit({Instruction::Before, -1, nullptr, &st});
    }
    switch (st.kind) {
      case Stmt::Block:
        drops.emplace_back();
        defers.emplace_back();
        for (auto& inner : st.statements) {
          statement(*inner);
        }
        drop_uses(drops.size() - 1);
        drops.pop_back();
        defers.pop_back();
        break;
      case Stmt::Binding:
        value(st.expr);
        emit({Instruction::Kill, st.symbol});
        if (!drops.empty() && st.symbol >= 0 &&
            (st.async_let || drop_reads_loans(st.type))) {
          drops.back().push_back(st.symbol);
        }
        break;
      case Stmt::Assign:
        // D401: a projected target is reserved (a loan on its root).
        if (st.place && st.place->kind != Expr::Name) {
          address_root(*st.place);
        }
        if (st.value_first) {  // c7 slice 4: the right side runs before the
                               // place
          value(st.expr);
          assign_place(st);
        } else {
          assign_place(st);
          value(st.expr);
        }
        if (st.place->kind == Expr::Name && st.op == "=") {
          emit({Instruction::Kill, st.place->symbol});
        }
        break;
      // L7.7: lazy `defer` has no eager argument evaluation; its body runs on
      // exit edges.
      case Stmt::Defer:
        if (!defers.empty()) {
          defers.back().push_back(&st);
        }
        break;
      case Stmt::Expression:
      case Stmt::Discard:
        value(st.expr);
        // H2.1d: a statement call to a `never` fn leaves like `return` (nothing
        // live after).
        if (st.kind == Stmt::Expression && st.expr->kind == Expr::Call &&
            st.expr->terminates) {
          jump(exit_block);
        }
        break;
      case Stmt::Match:
        if (st.expr->args[0]->type.reference()) {  // a borrowed scrutinee
          address_root(*st.expr->args[0]);
        }
        value(st.expr->args[0]);
        // D764: a statement arm's bindings and its guard / expression
        // temporaries drop with the arm (ForwardBuilder opens one scope per
        // arm).
        arms(st.expr->arms, true, [&](MatchArm& arm) {
          if (arm.body) {
            statement(*arm.body);
          } else {
            expression(*arm.expr, false);
          }
        });
        break;
      case Stmt::Return:
        value(st.expr);
        drop_uses(0);
        jump(exit_block);
        break;
      // Conservative (D763): every open level's drops, not only the loop's own
      // levels (an outer binding is used at its scope end anyway, which the
      // loop exit reaches).
      case Stmt::Break:
        drop_uses(defer_eval_depth > 0 ? defer_drops_floor : 0);
        jump(target_loop(loops, st).exit);
        break;
      case Stmt::Continue:
        drop_uses(defer_eval_depth > 0 ? defer_drops_floor : 0);
        jump(target_loop(loops, st).next);
        break;
      case Stmt::If:
      case Stmt::IfLet: {
        if (st.kind == Stmt::IfLet && st.condition &&
            st.condition->type.reference()) {
          address_root(*st.condition);  // a borrowed scrutinee
        }
        value(st.condition);
        const uint32_t from = current, join = block();
        current = block();
        edge(from, current);
        if (st.kind == Stmt::IfLet) {
          emit({Instruction::Kill, st.symbol});
          // D764: the binding drops at the body's end (its own level).
          drop_level({st.symbol}, {st.type}, [&] { statement(*st.body); });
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
        break;
      }
      case Stmt::While:
      case Stmt::For: {
        // D764: the init binding and condition temporaries drop at the loop
        // exit (one level).
        drops.emplace_back();
        defers.emplace_back();
        temp_level = drops.size() - 1;
        if (st.init) {
          statement(*st.init);
        }
        const uint32_t head = block();
        graph.blocks[head].loop_head = true;
        edge(current, head);
        current = head;
        value(st.condition);
        // No condition keeps the exit edge too (the old walk joined the exit
        // set either way).
        const uint32_t body = block(), exit = block();
        edge(current, body);
        edge(current, exit);
        const uint32_t next = st.increment ? block() : head;
        loops.push_back({exit, next});
        current = body;
        statement(*st.body);
        edge(current, next);
        if (st.increment) {
          current = next;
          statement(*st.increment);
          edge(current, head);
        }
        loops.pop_back();
        current = exit;
        drop_uses(drops.size() - 1);
        drops.pop_back();
        defers.pop_back();
        break;
      }
      case Stmt::ConstFor: {
        if (st.body) {
          drops.emplace_back();
          defers.emplace_back();
          temp_level = drops.size() - 1;
          const uint32_t head = block();
          graph.blocks[head].loop_head = true;
          edge(current, head);
          current = head;
          const uint32_t body = block(), exit = block();
          edge(current, body);
          edge(current, exit);
          loops.push_back({exit, head});
          current = body;
          emit({Instruction::Kill, st.symbol});
          drop_level({st.symbol}, {st.type}, [&] { statement(*st.body); });
          edge(current, head);
          loops.pop_back();
          current = exit;
          drop_uses(drops.size() - 1);
          drops.pop_back();
          defers.pop_back();
          break;
        }
        drops.emplace_back();
        defers.emplace_back();
        temp_level = drops.size() - 1;
        const uint32_t exit = block();
        for (size_t i = 0; i < st.statements.size(); ++i) {
          const bool last = i + 1 == st.statements.size();
          const uint32_t next = last ? exit : block();
          loops.push_back({exit, next});
          statement(*st.statements[i]);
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
        drop_uses(drops.size() - 1);
        drops.pop_back();
        defers.pop_back();
        break;
      }
    }
    if (defer_eval_depth == 0) {
      emit({Instruction::After, -1, nullptr, &st});
    }
  }
};

}  // namespace

void build_into(Stmt& body, Graph& out) {
  out.clear();
  Builder(out).body(body);
}

Graph build(Stmt& body) {
  Graph graph;
  build_into(body, graph);
  return graph;
}

}  // namespace Agni::borrow_cfg
