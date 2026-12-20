#include "sema/body/closure_rewrite.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
// R4d d3: rewrites each captured `x` in a closure body to `*$env.x` (`x.f` /
// `x.m(..)` to
// `$env.x.f` / `$env.x.m(..)`, which read through the field's reference;
// `x(..)` calls
// `(*$env.x)(..)`).

class ClosureRewriter {
 public:
  ClosureRewriter(Function& function, Structure& env, const Type* output,
                  const ClosureFieldLookup& lookup)
      : function_(function), env_(env), output_(output), lookup_(lookup) {}
  void Rewrite() { Statement(function_.body); }

 private:
  Function::Capture* FindCapture(std::string_view text) const {
    const auto root = text.substr(0, text.find('.'));
    auto& captures = function_.closure_captures;
    const auto found =
        std::ranges::find(captures, root, &Function::Capture::name);
    return found == captures.end() ? nullptr : &*found;
  }

  // The environment parameter must be by value before we check a body that
  // returns an owned capture. Only a noncopyable projection consumes it. A
  // closure returning x.id from an owned x can still be called repeatedly when
  // id is Copy.

  void ReturnedCapture(const Expr& value, Function::Capture* capture) {
    const Expr* root = &value;
    std::vector<std::string> suffix;
    while (root->kind == Expr::Member) {
      suffix.push_back(root->text);
      root = root->args[0].get();
    }
    if (root->kind != Expr::Name) {
      return;
    }
    // Before expand_name, x.a is usually a dotted Name, (x).a a Member.
    auto dot = root->text.find('.');

    if (root != &value) {
      capture = FindCapture(root->text);
    }
    if (!capture || !capture->moved || capture->consumed) {
      return;
    }
    const auto index =
        static_cast<size_t>(capture - function_.closure_captures.data());
    const Type* type = &env_.fields[index].type;
    if (type->copyable()) {
      return;
    }
    const auto project = [&](const std::string& name) {
      if (type->reference() || type->form == Type::Owner) {
        return false;
      }

      type = lookup_(*type, name, value.span);
      return type != nullptr;
    };
    while (dot != std::string::npos) {
      const auto begin = dot + 1;
      dot = root->text.find('.', begin);
      if (!project(root->text.substr(begin, dot - begin))) {
        return;
      }
    }
    for (auto it = suffix.rbegin(); it != suffix.rend(); ++it) {
      if (!project(*it)) {
        return;
      }
    }
    if (!type->copyable()) {
      capture->consumed = true;
      env_.closure_once = true;
    }
  }

  static E EnvRead(const std::string& name, Span span,
                   const Function::Capture& capture) {
    auto field = make_expr();
    field->kind = Expr::Name;
    field->text = "$env." + name;
    field->span = span;
    if (capture.by_copy) {
      return field;
    }
    auto deref = make_expr();
    deref->kind = Expr::Dereference;
    deref->text = "*";
    deref->span = span;
    deref->args.push_back(std::move(field));
    return deref;
  }
  void Expression(E& e, const Type* returning = nullptr) {
    if (!e) {
      return;
    }

    const Type* payload = nullptr;
    auto* capture =
        (e->kind == Expr::Name || (e->kind == Expr::Call && !e->text.empty()))
            ? FindCapture(e->text)
            : nullptr;
    if (returning && !env_.closure_once) {
      ReturnedCapture(*e, capture);
      // Only result contexts turn an unqualified ok/err into a constructor.
      if (e->kind == Expr::Call && (e->text == "ok" || e->text == "err")) {
        const Type* target = returning;
        while (target->form == Type::Optional) {
          target = target->element.get();
        }
        if (target->form == Type::Result) {
          payload =
              e->text == "ok" ? target->element.get() : target->error.get();
        }
      }
    }
    if (e->kind == Expr::Call) {
      // H4.6: `g(x)` with an exclusive `&mut T` capture x -> `g(&mut *$env.x)`
      // (a reborrow; `$env.x` itself would copy the field's `&mut` out = a
      // move).
      for (auto& a : e->args) {
        if (!a || a->kind != Expr::Name ||
            a->text.find('.') != std::string::npos) {
          continue;
        }
        if (const auto* argument = FindCapture(a->text);
            argument && argument->reborrow == 2) {
          auto place = make_expr();
          place->kind = Expr::Dereference;
          place->text = "*";
          place->span = a->span;
          place->args.push_back(EnvRead(a->text, a->span, *argument));
          auto borrow = make_expr();
          borrow->kind = Expr::Borrow;
          borrow->text = "&mut";
          borrow->span = a->span;
          borrow->args.push_back(std::move(place));
          a = std::move(borrow);
        }
      }
    }
    if (e->kind == Expr::Name && capture) {
      if (e->text.find('.') != std::string::npos) {
        e->text = "$env." + e->text;
      } else {
        e = EnvRead(e->text, e->span, *capture);
        return;
      }
    } else if (e->kind == Expr::Call && !e->text.empty() && capture) {
      const auto dot = e->text.find('.');
      if (dot != std::string::npos &&
          e->text.find('.', dot + 1) == std::string::npos &&
          capture->reborrow == 2) {
        // d3 slice 4: `x.m(..)` on an exclusive `&mut T` capture ->
        // `(*$env.x).m(..)` (the field's `&mut` reborrows; copying it out would
        // move it).
        auto field = make_expr();
        field->kind = Expr::Name;
        field->text = "$env." + e->text.substr(0, dot);
        field->span = e->span;
        auto deref = make_expr();
        deref->kind = Expr::Dereference;
        deref->text = "*";
        deref->span = e->span;
        deref->args.push_back(std::move(field));
        e->args.insert(e->args.begin(), std::move(deref));
        e->text = e->text.substr(dot + 1);
        e->kind = Expr::MethodCall;
        for (size_t i = 1; i < e->args.size(); ++i) {
          Expression(e->args[i]);
        }
        return;
      }
      if (dot != std::string::npos &&
          e->text.find('.', dot + 1) == std::string::npos &&
          !capture->by_copy) {
        // `x.m(..)` -> `(*$env.x).m(..)`: the receiver is the captured place (a
        // reborrow), not a copy of the field's reference.
        e->args.insert(e->args.begin(),
                       EnvRead(e->text.substr(0, dot), e->span, *capture));
        e->text = e->text.substr(dot + 1);
        e->kind = Expr::MethodCall;
        for (size_t i = 1; i < e->args.size(); ++i) {
          Expression(e->args[i]);
        }
        return;
      }
      if (dot != std::string::npos) {
        e->text = "$env." + e->text;
      } else {
        e->args.insert(e->args.begin(), EnvRead(e->text, e->span, *capture));
        e->text.clear();
        for (size_t i = 1; i < e->args.size(); ++i) {
          Expression(e->args[i]);
        }
        return;
      }
    }
    for (auto& a : e->args) {
      Expression(a, payload);
    }
    for (auto& arm : e->arms) {
      Expression(arm->guard);
      Expression(arm->expr, returning);
      Statement(arm->body);
    }
  }
  void Statement(S& st) {
    if (!st) {
      return;
    }
    const bool returned =
        st->kind == Stmt::Return || (function_.infer_closure_result &&
                                     st == function_.body->statements.front());
    Expression(st->expr, returned ? (function_.infer_closure_result && output_
                                         ? output_
                                         : &function_.result)
                                  : nullptr);
    Expression(st->condition);
    Expression(st->place);
    for (auto& child : st->statements) {
      Statement(child);
    }
    Statement(st->body);
    Statement(st->otherwise);
    Statement(st->init);
    Statement(st->increment);
  }
  Function& function_;
  Structure& env_;
  const Type* output_;
  const ClosureFieldLookup& lookup_;
};
}  // namespace
void RewriteClosure(Function& function, Structure& environment,
                    const Type* output, const ClosureFieldLookup& lookup) {
  ClosureRewriter(function, environment, output, lookup).Rewrite();
}

}  // namespace Agni
