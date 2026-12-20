#include "lsp/NavigationOwnership.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "doc/model.h"
#include "lsp/documents.h"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Type.hpp"
#include "sema/receiver_view.h"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni::lsp {
namespace {

const Unit* UnitByPath(const Program& program, const std::string& path) {
  for (const auto& u : program.units) {
    if (u->source && u->source->m_Path == path) {
      return u.get();
    }
  }
  return nullptr;
}

struct LocalBindingInfo {
  const Function* fn = nullptr;
  const Type* type = nullptr;
  int symbol = -1;
  const Expr* initializer = nullptr;
  std::string name;
};

std::optional<LocalBindingInfo> FindLocalBinding(const Module& module,
                                                 const std::string& text,
                                                 Span decl) {
  if (decl.m_End <= decl.m_Start || decl.m_End > text.size()) {
    return std::nullopt;
  }
  const std::string name = text.substr(decl.m_Start, decl.m_End - decl.m_Start);
  const Function* enclosing = nullptr;
  for (const auto& f : module.functions) {
    if (f.span.m_Start <= decl.m_Start && decl.m_End <= f.span.m_End) {
      if (!enclosing || (f.span.m_End - f.span.m_Start) <
                            (enclosing->span.m_End - enclosing->span.m_Start)) {
        enclosing = &f;
      }
    }
  }
  if (!enclosing) {
    return std::nullopt;
  }
  const auto same_span = [](Span a, Span b) {
    return a.m_Start == b.m_Start && a.m_End == b.m_End;
  };
  for (const auto& p : enclosing->parameters) {
    if (p.name == name &&
        same_span(IdentifierSpan(text, p.span, p.name), decl)) {
      return LocalBindingInfo{enclosing, &p.type, p.symbol, nullptr, p.name};
    }
  }
  struct Finder {
    const Function* enclosing;
    const std::string& text;
    const std::string& name;
    Span decl;
    std::optional<LocalBindingInfo> found;
    void VisitExpr(const Expr& e) {
      if (found) {
        return;
      }
      for (const auto& a : e.args) {
        if (a) {
          VisitExpr(*a);
        }
      }
      for (const auto& arm : e.arms) {
        if (!arm || found) {
          continue;
        }
        if (arm->span.m_Start <= decl.m_Start && decl.m_End <= arm->span.m_End) {
          if (arm->guard) {
            VisitExpr(*arm->guard);
          }
          if (arm->expr) {
            VisitExpr(*arm->expr);
          }
          if (arm->body) {
            VisitStmt(*arm->body);
          }
          if (found) {
            return;
          }
          const size_t n = std::min(
              {arm->bindings.size(), arm->symbols.size(), arm->types.size()});
          for (size_t i = 0; i < n; ++i) {
            if (arm->symbols[i] >= 0 && arm->bindings[i] == name &&
                IdentifierSpan(text, arm->span, arm->bindings[i]).m_Start ==
                    decl.m_Start &&
                IdentifierSpan(text, arm->span, arm->bindings[i]).m_End ==
                    decl.m_End) {
              found =
                  LocalBindingInfo{enclosing, &arm->types[i], arm->symbols[i],
                                   nullptr, arm->bindings[i]};
              return;
            }
          }
        }
      }
    }
    void VisitStmt(const Stmt& st) {
      if (found) {
        return;
      }
      if ((st.kind == Stmt::Binding || st.kind == Stmt::IfLet ||
           st.kind == Stmt::For) &&
          st.symbol >= 0 && st.name == name && st.span.m_Start <= decl.m_Start &&
          decl.m_End <= st.span.m_End) {
        const Span id = IdentifierSpan(text, st.span, st.name);
        if (id.m_Start == decl.m_Start && id.m_End == decl.m_End) {
          found = LocalBindingInfo{
              enclosing, &st.type, st.symbol,
              st.kind == Stmt::Binding ? st.expr.get() : nullptr, st.name};
          return;
        }
      }
      for (const Expr* e :
           {st.expr.get(), st.condition.get(), st.place.get()}) {
        if (e) {
          VisitExpr(*e);
        }
      }
      for (const auto& s_inner : st.statements) {
        if (s_inner) {
          VisitStmt(*s_inner);
        }
      }
      for (const auto* branch : {st.body.get(), st.otherwise.get(),
                                 st.init.get(), st.increment.get()}) {
        if (branch) {
          VisitStmt(*branch);
        }
      }
    }
  };
  Finder finder{enclosing, text, name, decl, std::nullopt};
  if (enclosing->body) {
    finder.VisitStmt(*enclosing->body);
  }
  return finder.found;
}

const Function* ClosureFromExpr(const Program& program, const Module& module,
                                const Expr* e, int depth = 0) {
  if (!e || depth > 16) {
    return nullptr;
  }
  if (e->type.form == Type::Named && program.structures) {
    if (auto it = program.structures->find(e->type.name);
        it != program.structures->end() && it->second->closure) {
      return it->second->closure;
    }
  }
  if (e->kind == Expr::Name && e->text.starts_with("$closure")) {
    for (const auto& f : module.functions) {
      if (f.name == e->text && f.closure) {
        return &f;
      }
    }
  }
  for (const auto& a : e->args) {
    if (const auto* hit =
            ClosureFromExpr(program, module, a.get(), depth + 1)) {
      return hit;
    }
  }
  return nullptr;
}

enum class CapQuery { kCopy, kTransfer, kShare };

std::string CapFailingPath(const Program& program, const Type& t,
                           CapQuery query, std::set<std::string>& seen,
                           int depth = 0) {
  if (depth > 24) {
    return {};
  }
  const Caps c = t.caps();
  if ((query == CapQuery::kCopy && c.m_Copyable) ||
      (query == CapQuery::kTransfer && c.m_Transfer) ||
      (query == CapQuery::kShare && c.m_Share)) {
    return {};
  }
  const std::string shown = "`" + display_type(t) + "`";
  switch (t.form) {
    case Type::Owner:
      if (query == CapQuery::kCopy) {
        return shown + " is an owner (`own`)";
      }
      return t.element
                 ? CapFailingPath(program, *t.element, query, seen, depth + 1)
                 : shown;
    case Type::MutableReference:
      if (query == CapQuery::kCopy) {
        return shown + " is an exclusive reference";
      }
      return t.element
                 ? CapFailingPath(program, *t.element, query, seen, depth + 1)
                 : shown;
    case Type::SharedReference:
      return t.element ? CapFailingPath(program, *t.element, CapQuery::kShare,
                                        seen, depth + 1)
                       : shown;
    case Type::Pointer:
    case Type::ConstPointer:
      return shown + " is a raw pointer";
    case Type::Interface:
      return shown + " is a dynamically dispatched interface";
    case Type::Parameter:
      return shown + " lacks `" +
             std::string(query == CapQuery::kCopy       ? "Copy"
                         : query == CapQuery::kTransfer ? "Transfer"
                                                        : "Share") +
             "` bound";
    case Type::Array:
    case Type::Optional:
      return t.element
                 ? CapFailingPath(program, *t.element, query, seen, depth + 1)
                 : shown;
    case Type::Result: {
      if (t.element) {
        if (auto w =
                CapFailingPath(program, *t.element, query, seen, depth + 1);
            !w.empty()) {
          return w;
        }
      }
      return t.error ? CapFailingPath(program, *t.error, query, seen, depth + 1)
                     : std::string();
    }
    case Type::Named: {
      if (!seen.insert(t.name.str()).second) {
        return {};
      }
      if (query == CapQuery::kCopy && t.traits && t.traits->linear) {
        return shown + " is linear";
      }
      if (program.structures) {
        if (auto it = program.structures->find(t.name);
            it != program.structures->end()) {
          const Structure& st = *it->second;
          const Structure* root = st.instance_of ? st.instance_of : &st;
          if (query == CapQuery::kCopy) {
            if (root->not_copy) {
              return shown + " opted out of `Copy` (`!Copy`)";
            }
            if (program.strict_capability_promises && root->public_symbol &&
                !root->tuple && !root->promised_copy && !root->promised_plain) {
              return shown + " is a public type without `impl Copy`";
            }
            if (st.has_destructor()) {
              return shown + " defines `drop fn`";
            }
          } else if ((query == CapQuery::kTransfer && root->not_transfer) ||
                     (query == CapQuery::kShare && root->not_share)) {
            return shown + " opted out of `" +
                   std::string(query == CapQuery::kTransfer ? "Transfer"
                                                            : "Share") +
                   "`";
          }
          for (const auto& f : st.fields) {
            if (auto w =
                    CapFailingPath(program, f.type, query, seen, depth + 1);
                !w.empty()) {
              return "field `" + f.name + ": " + display_type(f.type) + "` (" +
                     w + ")";
            }
          }
        }
      }
      if (program.enumerations) {
        if (auto it = program.enumerations->find(t.name);
            it != program.enumerations->end()) {
          const Enumeration& en = *it->second;
          const Enumeration* root = en.instance_of ? en.instance_of : &en;
          if (query == CapQuery::kCopy) {
            if (root->not_copy) {
              return shown + " opted out of `Copy` (`!Copy`)";
            }
            if (program.strict_capability_promises && root->public_symbol &&
                !root->promised_copy && !root->promised_plain) {
              return shown + " is a public type without `impl Copy`";
            }
            if (en.has_destructor()) {
              return shown + " defines `drop fn`";
            }
          } else if ((query == CapQuery::kTransfer && root->not_transfer) ||
                     (query == CapQuery::kShare && root->not_share)) {
            return shown + " opted out of `" +
                   std::string(query == CapQuery::kTransfer ? "Transfer"
                                                            : "Share") +
                   "`";
          }
          for (const auto& v : en.variants) {
            for (const auto& f : v.fields) {
              if (auto w =
                      CapFailingPath(program, f.type, query, seen, depth + 1);
                  !w.empty()) {
                return "variant `" + v.name + "." + f.name + ": " +
                       display_type(f.type) + "` (" + w + ")";
              }
            }
          }
        }
      }
      return shown + " lacks capability";
    }
    default:
      return {};
  }
}

bool InterestingOwnershipCaps(const Type& type) {
  const Caps c = type.caps();
  return !c.m_Copyable || !c.m_Transfer || !c.m_Share || c.m_Borrows || c.m_Linear ||
         c.m_Cleanup;
}

void AppendCapabilityLines(std::vector<std::string>& lines,
                           const Program& program, const Type& type,
                           bool force = false) {
  if (!force && !InterestingOwnershipCaps(type)) {
    return;
  }
  const Caps c = type.caps();
  std::string summary = std::string("Caps: `Copy=") +
                        (c.m_Copyable ? "yes" : "no") +
                        "`, `Transfer=" + (c.m_Transfer ? "yes" : "no") +
                        "`, `Share=" + (c.m_Share ? "yes" : "no") +
                        "`, `Plain=" + (c.m_Plain ? "yes" : "no") + "`";
  if (c.m_Linear) {
    summary += ", `Linear`";
  }
  if (c.m_Cleanup) {
    summary += ", `Drop`";
  }
  if (c.m_Borrows) {
    summary += ", `Borrows`";
  }
  lines.push_back(std::move(summary));
  const auto add_fail = [&](const char* label, CapQuery q) {
    std::set<std::string> seen;
    const std::string why = CapFailingPath(program, type, q, seen);
    if (!why.empty()) {
      lines.push_back(std::string("!") + label + ": " + why);
    }
  };
  if (!c.m_Copyable) {
    add_fail("Copy", CapQuery::kCopy);
  }
  if (!c.m_Transfer) {
    add_fail("Transfer", CapQuery::kTransfer);
  }
  if (!c.m_Share) {
    add_fail("Share", CapQuery::kShare);
  }
}

std::string FormatCapturesLine(const Function& closure_fn) {
  if (!closure_fn.closure || closure_fn.closure_captures.empty()) {
    return {};
  }
  std::string out = "Closure captures: ";
  for (size_t i = 0; i < closure_fn.closure_captures.size(); ++i) {
    const auto& cap = closure_fn.closure_captures[i];
    const char* mode = cap.moved ? (cap.consumed ? "move, once" : "move")
                       : (cap.reborrow == 2 || cap.assigned || cap.receiver ||
                          cap.written_through)
                           ? "&mut"
                           : "&";
    if (i > 0) {
      out += ", ";
    }
    out += "`" + cap.name + "` (" + mode + ")";
  }
  return out;
}

struct AsyncAwaitSummary {
  size_t await_points = 0;
  std::vector<std::tuple<std::string, int, const Type*>> live_bindings;
};

AsyncAwaitSummary CollectAsyncLiveVars(const Function& fn) {
  AsyncAwaitSummary summary;
  if (!fn.async_function || !fn.body) {
    return summary;
  }
  struct BindingSpan {
    std::string name;
    int symbol = -1;
    const Type* type = nullptr;
    size_t first_def = 0;
    size_t last_use = 0;
  };
  std::vector<BindingSpan> bindings;
  std::vector<size_t> await_positions;
  bindings.reserve(fn.parameters.size());
  for (const auto& p : fn.parameters) {
    bindings.push_back({p.name, p.symbol, &p.type, p.span.m_Start, p.span.m_End});
  }
  struct AsyncCollector {
    std::vector<BindingSpan>& bindings;
    std::vector<size_t>& await_positions;
    void RecordUse(const std::string& name, int sym, size_t end_pos) {
      for (auto it = bindings.rbegin(); it != bindings.rend(); ++it) {
        if ((sym >= 0 && it->symbol == sym) || (sym < 0 && it->name == name)) {
          it->last_use = std::max(it->last_use, end_pos);
          return;
        }
      }
    }
    void VisitExpr(const Expr& e) {
      if (e.kind == Expr::Await) {
        await_positions.push_back(e.span.m_Start);
      }
      if (e.kind == Expr::Name && !e.text.empty()) {
        RecordUse(e.text, e.symbol, e.span.m_End);
      }
      for (const auto& a : e.args) {
        if (a) {
          VisitExpr(*a);
        }
      }
      for (const auto& arm : e.arms) {
        if (!arm) {
          continue;
        }
        const size_t n = std::min(
            {arm->bindings.size(), arm->symbols.size(), arm->types.size()});
        for (size_t i = 0; i < n; ++i) {
          if (arm->symbols[i] >= 0 && !arm->bindings[i].empty() &&
              arm->bindings[i] != "_" && !arm->bindings[i].starts_with('$')) {
            bindings.push_back({arm->bindings[i], arm->symbols[i],
                                &arm->types[i], arm->span.m_Start,
                                arm->span.m_Start});
          }
        }
        if (arm->guard) {
          VisitExpr(*arm->guard);
        }
        if (arm->body) {
          VisitStmt(*arm->body);
        }
        if (arm->expr) {
          VisitExpr(*arm->expr);
        }
      }
    }
    void VisitStmt(const Stmt& st) {
      if ((st.kind == Stmt::Binding || st.kind == Stmt::IfLet ||
           st.kind == Stmt::For) &&
          !st.name.Empty() && !st.name.StartsWith('$')) {
        const size_t init_use =
            st.kind == Stmt::Binding ? st.span.m_End : st.span.m_Start;
        bindings.push_back(
            {st.name, st.symbol, &st.type, st.span.m_Start, init_use});
      }
      for (const Expr* e :
           {st.expr.get(), st.condition.get(), st.place.get()}) {
        if (e) {
          VisitExpr(*e);
        }
      }
      for (const auto& inner : st.statements) {
        if (inner) {
          VisitStmt(*inner);
        }
      }
      for (const Stmt* branch : {st.body.get(), st.otherwise.get(),
                                 st.init.get(), st.increment.get()}) {
        if (branch) {
          VisitStmt(*branch);
        }
      }
    }
  };
  AsyncCollector collector{bindings, await_positions};
  collector.VisitStmt(*fn.body);
  summary.await_points = await_positions.size();
  for (const auto& b : bindings) {
    const bool crosses = std::ranges::any_of(await_positions, [&](size_t aw) {
      return b.first_def < aw && aw < b.last_use;
    });
    if (crosses) {
      summary.live_bindings.emplace_back(b.name, b.symbol, b.type);
    }
  }
  return summary;
}

std::string FormatAsyncFrameLine(const Function& fn) {
  if (!fn.async_function) {
    return {};
  }
  size_t states = fn.async_op ? fn.async_op->async_states : 0;
  std::vector<std::string> held;
  if (fn.async_op && !fn.async_op->async_slots.empty() && states > 0) {
    const Structure& op = *fn.async_op;
    for (const auto& slot : op.async_slots) {
      if (slot.value >= op.fields.size()) {
        continue;
      }
      const auto& field = op.fields[slot.value];
      const auto dollar = field.name.find('$');
      const std::string_view bare =
          dollar == std::string::npos
              ? std::string_view(field.name)
              : std::string_view(field.name).substr(0, dollar);
      if (bare.empty() || bare.starts_with('$')) {
        continue;
      }
      held.push_back("`" + std::string(bare) + ": " + display_type(field.type) +
                     "`");
    }
  } else {
    const auto summary = CollectAsyncLiveVars(fn);
    states = summary.await_points;
    for (const auto& [bname, sym, btype] : summary.live_bindings) {
      held.push_back("`" + bname +
                     (btype ? ": " + display_type(*btype) : std::string()) +
                     "`");
    }
  }
  std::string out = "Live across await (" + std::to_string(states) +
                    (states == 1 ? " await point): " : " await points): ");
  if (held.empty()) {
    out += "none";
  } else {
    for (size_t i = 0; i < held.size(); ++i) {
      if (i > 0) {
        out += ", ";
      }
      out += held[i];
    }
  }
  return out;
}

}  // namespace

std::string OwnershipHoverNotes(const Analysis& analysis,
                                const SymbolReference& found,
                                const std::string& systems) {
  if (!analysis.program || found.target.empty()) {
    return {};
  }
  const Program& program = *analysis.program;
  const Unit* unit = UnitByPath(program, found.target);
  if (!unit) {
    return {};
  }
  std::vector<std::string> lines;
  const auto matches_span = [&](Span outer) {
    return outer.m_Start <= found.declaration.m_Start &&
           found.declaration.m_End <= outer.m_End;
  };
  switch (found.kind) {
    case SymbolReference::Function:
    case SymbolReference::Method: {
      for (const auto& fn : unit->module.functions) {
        if (describe(*unit, fn).declaration.m_Start != found.declaration.m_Start ||
            describe(*unit, fn).declaration.m_End != found.declaration.m_End) {
          continue;
        }
        if (!fn.inferred_receiver_view.active &&
            fn.exported_receiver_view.active &&
            systems.find("receiver view:") == std::string::npos) {
          const std::string formatted =
              format_receiver_view(program, fn, fn.exported_receiver_view);
          if (!formatted.empty()) {
            lines.push_back("Receiver view: `" + formatted + "`");
          }
        }
        if (fn.result.contains_borrow()) {
          std::vector<std::string> origins;
          const auto append_fields = [&](std::string base) {
            for (const auto& field_name : fn.borrow_from_fields) {
              base += "." + field_name;
            }
            return base;
          };
          if (!fn.borrow_from.empty()) {
            origins.push_back(append_fields(fn.borrow_from));
          } else if (fn.borrow_source &&
                     *fn.borrow_source < fn.parameters.size()) {
            origins.push_back(
                append_fields(fn.parameters[*fn.borrow_source].name));
          }
          for (const auto& more : fn.borrow_from_more) {
            origins.push_back(more);
          }
          if (origins.empty()) {
            lines.push_back("Borrow origin: static read-only");
          } else {
            std::string origin_line = "Borrow origin: `from ";
            for (size_t i = 0; i < origins.size(); ++i) {
              if (i > 0) {
                origin_line += ", ";
              }
              origin_line += origins[i];
            }
            origin_line += '`';
            lines.push_back(std::move(origin_line));
          }
        }
        if (const std::string cap_line = FormatCapturesLine(fn);
            !cap_line.empty()) {
          lines.push_back(cap_line);
        }
        if (const std::string async_line = FormatAsyncFrameLine(fn);
            !async_line.empty()) {
          lines.push_back(async_line);
        }
        if (fn.result.form == Type::Owner && fn.result.element) {
          lines.push_back("Allocation: returns heap-allocated `own " +
                          display_type(*fn.result.element) + "`");
        } else if (!fn.public_symbol) {
          const auto card = doc::DeriveContract(program, *unit, fn);
          if (card.alloc != doc::ContractLevel::kNo) {
            lines.push_back(std::string("Allocation: alloc=") +
                            doc::ContractLevelName(card.alloc));
          }
        }
        break;
      }
      break;
    }
    case SymbolReference::Structure:
      for (const auto& st : unit->module.structures) {
        if (!matches_span(st.span)) {
          continue;
        }
        if (!st.poisoned && !st.placeholder) {
          if (st.closure) {
            if (const std::string cap_line = FormatCapturesLine(*st.closure);
                !cap_line.empty()) {
              lines.push_back(cap_line);
            }
          }
          AppendCapabilityLines(lines, program, st.type, true);
        }
        break;
      }
      break;
    case SymbolReference::Enumeration:
      for (const auto& en : unit->module.enumerations) {
        if (!matches_span(en.span)) {
          continue;
        }
        if (!en.poisoned && !en.placeholder) {
          AppendCapabilityLines(lines, program, en.type, true);
        }
        break;
      }
      break;
    case SymbolReference::Field:
      for (const auto& st : unit->module.structures) {
        if (!matches_span(st.span)) {
          continue;
        }
        for (const auto& field : st.fields) {
          if (field.span.m_Start <= found.declaration.m_Start &&
              found.declaration.m_End <= field.span.m_End) {
            AppendCapabilityLines(lines, program, field.type);
            if (field.type.form == Type::Owner && field.type.element) {
              lines.push_back("Allocation: owns heap `own " +
                              display_type(*field.type.element) + "`");
            }
            break;
          }
        }
        break;
      }
      break;
    case SymbolReference::Constant:
      for (const auto& constant : unit->module.constants) {
        if (matches_span(constant.span) && !constant.poisoned &&
            constant.expr) {
          AppendCapabilityLines(lines, program, constant.expr->type);
          break;
        }
      }
      break;
    case SymbolReference::Local: {
      if (const auto info = FindLocalBinding(unit->module, unit->source->m_Text,
                                             found.declaration);
          info && info->type) {
        const Type& local_type = *info->type;
        if (local_type.form == Type::Owner && local_type.element) {
          lines.push_back("Allocation: owns heap `own " +
                          display_type(*local_type.element) + "`");
        }
        const Function* closure_fn =
            ClosureFromExpr(program, unit->module, info->initializer);
        if (!closure_fn && local_type.form == Type::Named &&
            program.structures) {
          if (auto st = program.structures->find(local_type.name);
              st != program.structures->end()) {
            closure_fn = st->second->closure;
          }
        }
        if (closure_fn) {
          if (const std::string cap_line = FormatCapturesLine(*closure_fn);
              !cap_line.empty()) {
            lines.push_back(cap_line);
          } else {
            lines.push_back("Closure captures: none");
          }
        }
        if (info->fn && info->fn->async_function) {
          size_t states =
              info->fn->async_op ? info->fn->async_op->async_states : 0;
          bool live = false;
          if (states > 0 && info->fn->async_op &&
              !info->fn->async_op->async_slots.empty() && info->symbol >= 0) {
            live = std::ranges::any_of(info->fn->async_op->async_slots,
                                       [&](const Structure::AsyncSlot& slot) {
                                         return slot.symbol == info->symbol;
                                       });
          } else {
            const auto summary = CollectAsyncLiveVars(*info->fn);
            states = summary.await_points;
            live = std::ranges::any_of(
                summary.live_bindings, [&](const auto& entry) {
                  const auto& [bname, bsym, bt] = entry;
                  return (info->symbol >= 0 && bsym == info->symbol) ||
                         (info->symbol < 0 && !info->name.empty() &&
                          bname == info->name);
                });
          }
          if (states > 0) {
            lines.push_back(
                std::string("Across await: ") +
                (live ? "live in async frame (" + std::to_string(states) +
                            (states == 1 ? " await point)" : " await points)")
                      : "not stored across await"));
          }
        }
        AppendCapabilityLines(lines, program, local_type);
      }
      break;
    }
    default:
      break;
  }
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      out += '\n';
    }
    out += lines[i];
  }
  return out;
}

}  // namespace Agni::lsp
