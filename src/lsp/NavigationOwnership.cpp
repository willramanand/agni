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
#include "doc/Model.hpp"
#include "lsp/Documents.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Type.hpp"
#include "sema/ReceiverView.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni::lsp {
namespace {

const Unit* UnitByPath(const Program& program, const std::string& path) {
  for (const auto& u : program.m_Units) {
    if (u->m_Source && u->m_Source->m_Path == path) {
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
  for (const auto& f : module.m_Functions) {
    if (f.m_Span.m_Start <= decl.m_Start && decl.m_End <= f.m_Span.m_End) {
      if (!enclosing || (f.m_Span.m_End - f.m_Span.m_Start) <
                            (enclosing->m_Span.m_End - enclosing->m_Span.m_Start)) {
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
  for (const auto& p : enclosing->m_Parameters) {
    if (p.m_Name == name &&
        same_span(IdentifierSpan(text, p.m_Span, p.m_Name), decl)) {
      return LocalBindingInfo{enclosing, &p.m_Type, p.m_Symbol, nullptr, p.m_Name};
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
      for (const auto& a : e.m_Args) {
        if (a) {
          VisitExpr(*a);
        }
      }
      for (const auto& arm : e.m_Arms) {
        if (!arm || found) {
          continue;
        }
        if (arm->m_Span.m_Start <= decl.m_Start && decl.m_End <= arm->m_Span.m_End) {
          if (arm->m_Guard) {
            VisitExpr(*arm->m_Guard);
          }
          if (arm->m_Expr) {
            VisitExpr(*arm->m_Expr);
          }
          if (arm->m_Body) {
            VisitStmt(*arm->m_Body);
          }
          if (found) {
            return;
          }
          const size_t n = std::min(
              {arm->m_Bindings.size(), arm->m_Symbols.size(), arm->m_Types.size()});
          for (size_t i = 0; i < n; ++i) {
            if (arm->m_Symbols[i] >= 0 && arm->m_Bindings[i] == name &&
                IdentifierSpan(text, arm->m_Span, arm->m_Bindings[i]).m_Start ==
                    decl.m_Start &&
                IdentifierSpan(text, arm->m_Span, arm->m_Bindings[i]).m_End ==
                    decl.m_End) {
              found =
                  LocalBindingInfo{enclosing, &arm->m_Types[i], arm->m_Symbols[i],
                                   nullptr, arm->m_Bindings[i]};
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
      if ((st.m_Kind == Stmt::Kind::Binding || st.m_Kind == Stmt::Kind::IfLet ||
           st.m_Kind == Stmt::Kind::For) &&
          st.m_Symbol >= 0 && st.m_Name == name && st.m_Span.m_Start <= decl.m_Start &&
          decl.m_End <= st.m_Span.m_End) {
        const Span id = IdentifierSpan(text, st.m_Span, st.m_Name);
        if (id.m_Start == decl.m_Start && id.m_End == decl.m_End) {
          found = LocalBindingInfo{
              enclosing, &st.m_Type, st.m_Symbol,
              st.m_Kind == Stmt::Kind::Binding ? st.m_Expr.Get() : nullptr, st.m_Name};
          return;
        }
      }
      for (const Expr* e :
           {st.m_Expr.Get(), st.m_Condition.Get(), st.m_Place.Get()}) {
        if (e) {
          VisitExpr(*e);
        }
      }
      for (const auto& s_inner : st.m_Statements) {
        if (s_inner) {
          VisitStmt(*s_inner);
        }
      }
      for (const auto* branch : {st.m_Body.Get(), st.m_Otherwise.Get(),
                                 st.m_Init.Get(), st.m_Increment.Get()}) {
        if (branch) {
          VisitStmt(*branch);
        }
      }
    }
  };
  Finder finder{enclosing, text, name, decl, std::nullopt};
  if (enclosing->m_Body) {
    finder.VisitStmt(*enclosing->m_Body);
  }
  return finder.found;
}

const Function* ClosureFromExpr(const Program& program, const Module& module,
                                const Expr* e, int depth = 0) {
  if (!e || depth > 16) {
    return nullptr;
  }
  if (e->m_Type.m_Form == Type::Form::Named && program.m_Structures) {
    if (auto it = program.m_Structures->find(e->m_Type.m_Name);
        it != program.m_Structures->end() && it->second->m_Closure) {
      return it->second->m_Closure;
    }
  }
  if (e->m_Kind == Expr::Kind::Name && e->m_Text.starts_with("$closure")) {
    for (const auto& f : module.m_Functions) {
      if (f.m_Name == e->m_Text && f.m_Closure) {
        return &f;
      }
    }
  }
  for (const auto& a : e->m_Args) {
    if (const auto* hit =
            ClosureFromExpr(program, module, a.Get(), depth + 1)) {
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
  const Caps c = t.Caps();
  if ((query == CapQuery::kCopy && c.m_Copyable) ||
      (query == CapQuery::kTransfer && c.m_Transfer) ||
      (query == CapQuery::kShare && c.m_Share)) {
    return {};
  }
  const std::string shown = "`" + DisplayType(t) + "`";
  switch (t.m_Form) {
    case Type::Form::Owner:
      if (query == CapQuery::kCopy) {
        return shown + " is an owner (`own`)";
      }
      return t.m_Element
                 ? CapFailingPath(program, *t.m_Element, query, seen, depth + 1)
                 : shown;
    case Type::Form::MutableReference:
      if (query == CapQuery::kCopy) {
        return shown + " is an exclusive reference";
      }
      return t.m_Element
                 ? CapFailingPath(program, *t.m_Element, query, seen, depth + 1)
                 : shown;
    case Type::Form::SharedReference:
      return t.m_Element ? CapFailingPath(program, *t.m_Element, CapQuery::kShare,
                                        seen, depth + 1)
                       : shown;
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
      return shown + " is a raw pointer";
    case Type::Form::Interface:
      return shown + " is a dynamically dispatched interface";
    case Type::Form::Parameter:
      return shown + " lacks `" +
             std::string(query == CapQuery::kCopy       ? "Copy"
                         : query == CapQuery::kTransfer ? "Transfer"
                                                        : "Share") +
             "` bound";
    case Type::Form::Array:
    case Type::Form::Optional:
      return t.m_Element
                 ? CapFailingPath(program, *t.m_Element, query, seen, depth + 1)
                 : shown;
    case Type::Form::Result: {
      if (t.m_Element) {
        if (auto w =
                CapFailingPath(program, *t.m_Element, query, seen, depth + 1);
            !w.empty()) {
          return w;
        }
      }
      return t.m_Error ? CapFailingPath(program, *t.m_Error, query, seen, depth + 1)
                     : std::string();
    }
    case Type::Form::Named: {
      if (!seen.insert(t.m_Name.Str()).second) {
        return {};
      }
      if (query == CapQuery::kCopy && t.m_Traits && t.m_Traits->m_Linear) {
        return shown + " is linear";
      }
      if (program.m_Structures) {
        if (auto it = program.m_Structures->find(t.m_Name);
            it != program.m_Structures->end()) {
          const Structure& st = *it->second;
          const Structure* root = st.m_InstanceOf ? st.m_InstanceOf : &st;
          if (query == CapQuery::kCopy) {
            if (root->m_NotCopy) {
              return shown + " opted out of `Copy` (`!Copy`)";
            }
            if (program.m_StrictCapabilityPromises && root->m_PublicSymbol &&
                !root->m_Tuple && !root->m_PromisedCopy && !root->m_PromisedPlain) {
              return shown + " is a public type without `impl Copy`";
            }
            if (st.HasDestructor()) {
              return shown + " defines `drop fn`";
            }
          } else if ((query == CapQuery::kTransfer && root->m_NotTransfer) ||
                     (query == CapQuery::kShare && root->m_NotShare)) {
            return shown + " opted out of `" +
                   std::string(query == CapQuery::kTransfer ? "Transfer"
                                                            : "Share") +
                   "`";
          }
          for (const auto& f : st.m_Fields) {
            if (auto w =
                    CapFailingPath(program, f.m_Type, query, seen, depth + 1);
                !w.empty()) {
              return "field `" + f.m_Name + ": " + DisplayType(f.m_Type) + "` (" +
                     w + ")";
            }
          }
        }
      }
      if (program.m_Enumerations) {
        if (auto it = program.m_Enumerations->find(t.m_Name);
            it != program.m_Enumerations->end()) {
          const Enumeration& en = *it->second;
          const Enumeration* root = en.m_InstanceOf ? en.m_InstanceOf : &en;
          if (query == CapQuery::kCopy) {
            if (root->m_NotCopy) {
              return shown + " opted out of `Copy` (`!Copy`)";
            }
            if (program.m_StrictCapabilityPromises && root->m_PublicSymbol &&
                !root->m_PromisedCopy && !root->m_PromisedPlain) {
              return shown + " is a public type without `impl Copy`";
            }
            if (en.HasDestructor()) {
              return shown + " defines `drop fn`";
            }
          } else if ((query == CapQuery::kTransfer && root->m_NotTransfer) ||
                     (query == CapQuery::kShare && root->m_NotShare)) {
            return shown + " opted out of `" +
                   std::string(query == CapQuery::kTransfer ? "Transfer"
                                                            : "Share") +
                   "`";
          }
          for (const auto& v : en.m_Variants) {
            for (const auto& f : v.m_Fields) {
              if (auto w =
                      CapFailingPath(program, f.m_Type, query, seen, depth + 1);
                  !w.empty()) {
                return "variant `" + v.m_Name + "." + f.m_Name + ": " +
                       DisplayType(f.m_Type) + "` (" + w + ")";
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
  const Caps c = type.Caps();
  return !c.m_Copyable || !c.m_Transfer || !c.m_Share || c.m_Borrows || c.m_Linear ||
         c.m_Cleanup;
}

void AppendCapabilityLines(std::vector<std::string>& lines,
                           const Program& program, const Type& type,
                           bool force = false) {
  if (!force && !InterestingOwnershipCaps(type)) {
    return;
  }
  const Caps c = type.Caps();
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
  if (!closure_fn.m_Closure || closure_fn.m_ClosureCaptures.empty()) {
    return {};
  }
  std::string out = "Closure captures: ";
  for (size_t i = 0; i < closure_fn.m_ClosureCaptures.size(); ++i) {
    const auto& cap = closure_fn.m_ClosureCaptures[i];
    const char* mode = cap.m_Moved ? (cap.m_Consumed ? "move, once" : "move")
                       : (cap.m_Reborrow == 2 || cap.m_Assigned || cap.m_Receiver ||
                          cap.m_WrittenThrough)
                           ? "&mut"
                           : "&";
    if (i > 0) {
      out += ", ";
    }
    out += "`" + cap.m_Name + "` (" + mode + ")";
  }
  return out;
}

struct AsyncAwaitSummary {
  size_t await_points = 0;
  std::vector<std::tuple<std::string, int, const Type*>> live_bindings;
};

AsyncAwaitSummary CollectAsyncLiveVars(const Function& fn) {
  AsyncAwaitSummary summary;
  if (!fn.m_AsyncFunction || !fn.m_Body) {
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
  bindings.reserve(fn.m_Parameters.size());
  for (const auto& p : fn.m_Parameters) {
    bindings.push_back({p.m_Name, p.m_Symbol, &p.m_Type, p.m_Span.m_Start, p.m_Span.m_End});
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
      if (e.m_Kind == Expr::Kind::Await) {
        await_positions.push_back(e.m_Span.m_Start);
      }
      if (e.m_Kind == Expr::Kind::Name && !e.m_Text.empty()) {
        RecordUse(e.m_Text, e.m_Symbol, e.m_Span.m_End);
      }
      for (const auto& a : e.m_Args) {
        if (a) {
          VisitExpr(*a);
        }
      }
      for (const auto& arm : e.m_Arms) {
        if (!arm) {
          continue;
        }
        const size_t n = std::min(
            {arm->m_Bindings.size(), arm->m_Symbols.size(), arm->m_Types.size()});
        for (size_t i = 0; i < n; ++i) {
          if (arm->m_Symbols[i] >= 0 && !arm->m_Bindings[i].empty() &&
              arm->m_Bindings[i] != "_" && !arm->m_Bindings[i].starts_with('$')) {
            bindings.push_back({arm->m_Bindings[i], arm->m_Symbols[i],
                                &arm->m_Types[i], arm->m_Span.m_Start,
                                arm->m_Span.m_Start});
          }
        }
        if (arm->m_Guard) {
          VisitExpr(*arm->m_Guard);
        }
        if (arm->m_Body) {
          VisitStmt(*arm->m_Body);
        }
        if (arm->m_Expr) {
          VisitExpr(*arm->m_Expr);
        }
      }
    }
    void VisitStmt(const Stmt& st) {
      if ((st.m_Kind == Stmt::Kind::Binding || st.m_Kind == Stmt::Kind::IfLet ||
           st.m_Kind == Stmt::Kind::For) &&
          !st.m_Name.Empty() && !st.m_Name.StartsWith('$')) {
        const size_t init_use =
            st.m_Kind == Stmt::Kind::Binding ? st.m_Span.m_End : st.m_Span.m_Start;
        bindings.push_back(
            {st.m_Name, st.m_Symbol, &st.m_Type, st.m_Span.m_Start, init_use});
      }
      for (const Expr* e :
           {st.m_Expr.Get(), st.m_Condition.Get(), st.m_Place.Get()}) {
        if (e) {
          VisitExpr(*e);
        }
      }
      for (const auto& inner : st.m_Statements) {
        if (inner) {
          VisitStmt(*inner);
        }
      }
      for (const Stmt* branch : {st.m_Body.Get(), st.m_Otherwise.Get(),
                                 st.m_Init.Get(), st.m_Increment.Get()}) {
        if (branch) {
          VisitStmt(*branch);
        }
      }
    }
  };
  AsyncCollector collector{bindings, await_positions};
  collector.VisitStmt(*fn.m_Body);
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
  if (!fn.m_AsyncFunction) {
    return {};
  }
  size_t states = fn.m_AsyncOp ? fn.m_AsyncOp->m_AsyncStates : 0;
  std::vector<std::string> held;
  if (fn.m_AsyncOp && !fn.m_AsyncOp->m_AsyncSlots.empty() && states > 0) {
    const Structure& op = *fn.m_AsyncOp;
    for (const auto& slot : op.m_AsyncSlots) {
      if (slot.m_Value >= op.m_Fields.size()) {
        continue;
      }
      const auto& field = op.m_Fields[slot.m_Value];
      const auto dollar = field.m_Name.find('$');
      const std::string_view bare =
          dollar == std::string::npos
              ? std::string_view(field.m_Name)
              : std::string_view(field.m_Name).substr(0, dollar);
      if (bare.empty() || bare.starts_with('$')) {
        continue;
      }
      held.push_back("`" + std::string(bare) + ": " + DisplayType(field.m_Type) +
                     "`");
    }
  } else {
    const auto summary = CollectAsyncLiveVars(fn);
    states = summary.await_points;
    for (const auto& [bname, sym, btype] : summary.live_bindings) {
      held.push_back("`" + bname +
                     (btype ? ": " + DisplayType(*btype) : std::string()) +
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
  if (!analysis.program || found.m_Target.empty()) {
    return {};
  }
  const Program& program = *analysis.program;
  const Unit* unit = UnitByPath(program, found.m_Target);
  if (!unit) {
    return {};
  }
  std::vector<std::string> lines;
  const auto matches_span = [&](Span outer) {
    return outer.m_Start <= found.m_Declaration.m_Start &&
           found.m_Declaration.m_End <= outer.m_End;
  };
  switch (found.m_Kind) {
    case SymbolReference::Kind::Function:
    case SymbolReference::Kind::Method: {
      for (const auto& fn : unit->m_Module.m_Functions) {
        if (Describe(*unit, fn).m_Declaration.m_Start != found.m_Declaration.m_Start ||
            Describe(*unit, fn).m_Declaration.m_End != found.m_Declaration.m_End) {
          continue;
        }
        if (!fn.m_InferredReceiverView.m_Active &&
            fn.m_ExportedReceiverView.m_Active &&
            systems.find("receiver view:") == std::string::npos) {
          const std::string formatted =
              FormatReceiverView(program, fn, fn.m_ExportedReceiverView);
          if (!formatted.empty()) {
            lines.push_back("Receiver view: `" + formatted + "`");
          }
        }
        if (fn.m_Result.ContainsBorrow()) {
          std::vector<std::string> origins;
          const auto append_fields = [&](std::string base) {
            for (const auto& field_name : fn.m_BorrowFromFields) {
              base += "." + field_name;
            }
            return base;
          };
          if (!fn.m_BorrowFrom.empty()) {
            origins.push_back(append_fields(fn.m_BorrowFrom));
          } else if (fn.m_BorrowSource &&
                     *fn.m_BorrowSource < fn.m_Parameters.size()) {
            origins.push_back(
                append_fields(fn.m_Parameters[*fn.m_BorrowSource].m_Name));
          }
          for (const auto& more : fn.m_BorrowFromMore) {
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
        if (fn.m_Result.m_Form == Type::Form::Owner && fn.m_Result.m_Element) {
          lines.push_back("Allocation: returns heap-allocated `own " +
                          DisplayType(*fn.m_Result.m_Element) + "`");
        } else if (!fn.m_PublicSymbol) {
          const auto card = Doc::DeriveContract(program, *unit, fn);
          if (card.m_Alloc != Doc::ContractLevel::No) {
            lines.push_back(std::string("Allocation: alloc=") +
                            Doc::ContractLevelName(card.m_Alloc));
          }
        }
        break;
      }
      break;
    }
    case SymbolReference::Kind::Structure:
      for (const auto& st : unit->m_Module.m_Structures) {
        if (!matches_span(st.m_Span)) {
          continue;
        }
        if (!st.m_Poisoned && !st.m_Placeholder) {
          if (st.m_Closure) {
            if (const std::string cap_line = FormatCapturesLine(*st.m_Closure);
                !cap_line.empty()) {
              lines.push_back(cap_line);
            }
          }
          AppendCapabilityLines(lines, program, st.m_Type, true);
        }
        break;
      }
      break;
    case SymbolReference::Kind::Enumeration:
      for (const auto& en : unit->m_Module.m_Enumerations) {
        if (!matches_span(en.m_Span)) {
          continue;
        }
        if (!en.m_Poisoned && !en.m_Placeholder) {
          AppendCapabilityLines(lines, program, en.m_Type, true);
        }
        break;
      }
      break;
    case SymbolReference::Kind::Field:
      for (const auto& st : unit->m_Module.m_Structures) {
        if (!matches_span(st.m_Span)) {
          continue;
        }
        for (const auto& field : st.m_Fields) {
          if (field.m_Span.m_Start <= found.m_Declaration.m_Start &&
              found.m_Declaration.m_End <= field.m_Span.m_End) {
            AppendCapabilityLines(lines, program, field.m_Type);
            if (field.m_Type.m_Form == Type::Form::Owner && field.m_Type.m_Element) {
              lines.push_back("Allocation: owns heap `own " +
                              DisplayType(*field.m_Type.m_Element) + "`");
            }
            break;
          }
        }
        break;
      }
      break;
    case SymbolReference::Kind::Constant:
      for (const auto& constant : unit->m_Module.m_Constants) {
        if (matches_span(constant.m_Span) && !constant.m_Poisoned &&
            constant.m_Expr) {
          AppendCapabilityLines(lines, program, constant.m_Expr->m_Type);
          break;
        }
      }
      break;
    case SymbolReference::Kind::Local: {
      if (const auto info = FindLocalBinding(unit->m_Module, unit->m_Source->m_Text,
                                             found.m_Declaration);
          info && info->type) {
        const Type& local_type = *info->type;
        if (local_type.m_Form == Type::Form::Owner && local_type.m_Element) {
          lines.push_back("Allocation: owns heap `own " +
                          DisplayType(*local_type.m_Element) + "`");
        }
        const Function* closure_fn =
            ClosureFromExpr(program, unit->m_Module, info->initializer);
        if (!closure_fn && local_type.m_Form == Type::Form::Named &&
            program.m_Structures) {
          if (auto st = program.m_Structures->find(local_type.m_Name);
              st != program.m_Structures->end()) {
            closure_fn = st->second->m_Closure;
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
        if (info->fn && info->fn->m_AsyncFunction) {
          size_t states =
              info->fn->m_AsyncOp ? info->fn->m_AsyncOp->m_AsyncStates : 0;
          bool live = false;
          if (states > 0 && info->fn->m_AsyncOp &&
              !info->fn->m_AsyncOp->m_AsyncSlots.empty() && info->symbol >= 0) {
            live = std::ranges::any_of(info->fn->m_AsyncOp->m_AsyncSlots,
                                       [&](const Structure::AsyncSlot& slot) {
                                         return slot.m_Symbol == info->symbol;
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
