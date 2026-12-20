#include "sema/body/closure_scan.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"

namespace Agni {

namespace {
class ClosureScanner {
 public:
  ClosureScanner(Function& function, std::vector<std::string>& rebound,
                 const NestedClosureLookup& nested)
      : function_(function), rebound_(rebound), nested_(nested) {}
  void Scan() {
    if (!function_.closure || !function_.body) {
      return;
    }
    // d4 (D751): every `[move x]` entry is a capture, used in the body or not
    // (the env owns and drops it).
    for (const auto& name : function_.closure_moves) {
      if (auto* c = Capture(name)) {
        c->moved = true;
      }
    }
    Statement(function_.body.get());
    // A callee the closure itself binds (a fn-typed parameter, capture or local
    // spelled like a module fn) is not that module fn: `$param.f` / `$outer.f`
    // resolve by the binding's `fn(..)` type in `passes_mutably`, a body local
    // is unknown (empty).
    for (auto& c : function_.closure_captures) {
      for (auto& slot : c.passed) {
        auto& callee = slot.first;
        if (std::ranges::find(rebound_, callee) != rebound_.end()) {
          callee.clear();
        } else if (std::ranges::any_of(
                       function_.parameters,
                       [&](const auto& p) { return p.name == callee; })) {
          callee.insert(0, "$param.");
        } else if (std::ranges::find(function_.closure_outer, callee) !=
                   function_.closure_outer.end()) {
          callee.insert(0, "$outer.");
        }
      }
    }
    std::erase_if(function_.closure_captures, [&](const Function::Capture& c) {
      return std::ranges::find(merged_only_, c.name) != merged_only_.end() &&
             std::ranges::find(rebound_, c.name) != rebound_.end();
    });
  }

 private:
  Function::Capture* Capture(std::string_view text, bool via_merge = false) {
    const auto root = text.substr(0, text.find('.'));
    if (std::ranges::find(function_.closure_outer, root) ==
        function_.closure_outer.end()) {
      return nullptr;
    }
    for (const auto& p : function_.parameters) {
      if (p.name == root) {
        return nullptr;
      }
    }
    for (auto& c : function_.closure_captures) {
      if (c.name == root) {
        if (!via_merge) {
          std::erase(merged_only_, root);
        }
        return &c;
      }
    }
    if (via_merge) {
      merged_only_.emplace_back(root);
    }
    Function::Capture made;
    made.name = root;
    function_.closure_captures.push_back(std::move(made));
    return &function_.closure_captures.back();
  }
  void PlaceRoot(const Expr* place) {
    bool deref = false, nested = false;
    while (place &&
           (place->kind == Expr::Member || place->kind == Expr::Index ||
            place->kind == Expr::Dereference) &&
           !place->args.empty()) {
      deref = deref || place->kind == Expr::Dereference;
      nested = true;
      place = place->args[0].get();
    }
    if (place && place->kind == Expr::Name) {
      if (auto* c = Capture(place->text)) {
        // d3 slice 4: `*x = v` / `x.f = v` write through x (a `&mut T` capture
        // reborrows exclusively); only `x = v` / `x.f` assign the binding
        // itself.
        nested = nested || place->text.find('.') != std::string::npos;
        c->written_through = c->written_through || nested;
        c->assigned = c->assigned || !deref;
      }
    }
  }
  void Expression(const Expr* e) {
    if (!e) {
      return;
    }
    if (e->kind == Expr::Name && e->text.starts_with("$closure")) {
      if (const auto* g = nested_(e->text); g && g != &function_) {
        for (const auto& gc : g->closure_captures) {
          if (auto* c = Capture(gc.name, true)) {
            c->assigned = c->assigned || gc.assigned;
            c->receiver = c->receiver || gc.receiver;
            c->called = c->called || gc.called;
            c->written_through = c->written_through || gc.written_through;
            // d4 slice 3 (D753): an inner `[move x]` moves x out of this env.
            c->consumed = c->consumed || gc.moved;
            c->methods.insert(c->methods.end(), gc.methods.begin(),
                              gc.methods.end());
            c->passed.insert(c->passed.end(), gc.passed.begin(),
                             gc.passed.end());
          }
        }
      }
    } else if (e->kind == Expr::Name) {
      Capture(e->text);
    } else if (e->kind == Expr::Call && !e->text.empty()) {
      if (auto* c = Capture(e->text)) {
        const auto dot = e->text.find('.');
        if (dot == std::string::npos) {
          c->called = true;
        } else if (e->text.find('.', dot + 1) == std::string::npos) {
          c->methods.push_back(e->text.substr(dot + 1));
        } else {
          c->receiver = true;
        }
      }
      if (e->text.find('.') == std::string::npos) {
        for (size_t i = 0; i < e->args.size(); ++i) {
          const Expr* arg = e->args[i].get();
          if (arg && arg->kind == Expr::Name) {
            if (auto* c = Capture(arg->text)) {
              c->passed.emplace_back(e->text, i);
            }
          }
        }
      }
    } else if (e->kind == Expr::Borrow && e->text == "&mut" &&
               !e->args.empty()) {
      PlaceRoot(e->args[0].get());
    } else if (e->kind == Expr::Move && !e->args.empty() && e->args[0] &&
               e->args[0]->kind == Expr::Name) {
      // d4 (D751): `move x` / `move x.f` on a capture consumes it (FnOnce when
      // moved).
      if (auto* c = Capture(e->args[0]->text)) {
        c->consumed = true;
      }
    }
    for (const auto& a : e->args) {
      Expression(a.get());
    }
    for (const auto& arm : e->arms) {
      Expression(arm->guard.get());
      Expression(arm->expr.get());
      for (const auto& b : arm->bindings) {
        rebound_.push_back(b);
      }
      Statement(arm->body.get());
    }
  }
  void Statement(const Stmt* st) {
    if (!st) {
      return;
    }
    if (st->kind == Stmt::Assign) {
      PlaceRoot(st->place.get());
    }
    if (st->kind == Stmt::Binding || st->kind == Stmt::For ||
        st->kind == Stmt::ConstFor || st->kind == Stmt::IfLet) {
      rebound_.push_back(st->name);
    }
    Expression(st->expr.get());
    Expression(st->condition.get());
    Expression(st->place.get());
    for (const auto& child : st->statements) {
      Statement(child.get());
    }
    Statement(st->body.get());
    Statement(st->otherwise.get());
    Statement(st->init.get());
    Statement(st->increment.get());
  }
  Function& function_;
  std::vector<std::string>& rebound_;
  const NestedClosureLookup& nested_;
  // Captures that come only from a nested literal's merge: when this body
  // rebinds the name, the inner use may be this closure's own local, so the
  // capture is dropped after the scan (closure_value::source_of then finds the
  // local, or refuses a real outer use).

  std::vector<std::string> merged_only_;
};
}  // namespace

void ScanClosure(Function& function, std::vector<std::string>& rebound,
                 const NestedClosureLookup& nested) {
  ClosureScanner(function, rebound, nested).Scan();
}

}  // namespace Agni
