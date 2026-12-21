// textDocument/inlayHint (history.md#editor-tooling-r3 R3c.5 slice 2, D221,
// D252): from the document's own analysis only. Three kinds, each behind its
// own setting (all on by default):
//   - binding types: `: T` after a local binding written without a type;
//   - parameter names: `name:` before each call argument, unless the argument
//   is that name;
//   - borrow sources: ` from p` after a borrow-returning signature that left
//   `from` implied.
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "language/LangItems.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/IntervalIndex.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "model/Ast.hpp"
#include "protocol/Json.hpp"
#include "sema/Reflection.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
namespace {
bool Space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
size_t SkipSpace(const std::string& text, size_t at, size_t end) {
  while (at < end && Space(text[at])) {
    ++at;
  }
  return at;
}
using Hint = InlayHintItem;
// The type of a `let x: T` / `var x: T` binding detail, or empty.
std::string BindingType(const std::string& detail) {
  if (detail.rfind("let ", 0) != 0 && detail.rfind("var ", 0) != 0) {
    return {};
  }
  const auto colon = detail.find(": ");
  return colon == std::string::npos ? std::string{} : detail.substr(colon + 2);
}
bool Word(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}
// True for `Type.method(` where `name` is `Type.method`: the identifier before
// the dot at `callee` is the method's type (a type alias spelling is not
// recognized).
bool TypeQualified(const std::string& text, size_t callee,
                   const std::string& name) {
  const auto dot = name.rfind('.');
  if (dot == std::string::npos || callee == 0 || text[callee - 1] != '.') {
    return false;
  }
  auto type_start = name.find_last_of(":.", dot - 1);
  type_start = type_start == std::string::npos || dot == 0 ? 0 : type_start + 1;
  const auto type = std::string_view(name).substr(type_start, dot - type_start);
  size_t start = callee - 1;
  while (start > 0 && Word(text[start - 1])) {
    --start;
  }
  return std::string_view(text).substr(start, callee - 1 - start) == type;
}
bool TypeHasParam(const Type& t) {
  if (t.m_Form == Type::Form::Parameter ||
      (t.m_Form == Type::Form::Named && t.m_Name.Str() == "Self") ||
      (t.m_Traits && t.m_Traits->m_Parametric)) {
    return true;
  }
  if ((t.m_Element && TypeHasParam(*t.m_Element)) ||
      (t.m_Error && TypeHasParam(*t.m_Error))) {
    return true;
  }
  if ((t.SignatureLeaf() || t.IsTupleType()) && t.m_Params) {
    for (const auto& param : *t.m_Params) {
      if (TypeHasParam(param)) {
        return true;
      }
    }
  }
  return false;
}
}  // namespace

// D367: per analysis, the text scan (call frames), own-file references with a
// usable span by end offset, and each call reference's [callee end, argument
// list end] for the range start.
struct HintIndex {
  TextScan scan;
  std::vector<uint32_t> by_end;  // reference ids, ascending span.end
  IntervalIndex calls;           // id = reference id
};
namespace {
std::shared_ptr<const HintIndex> BuildHintIndex(const Analysis& analysis) {
  auto index = std::make_shared<HintIndex>();
  const auto& text = analysis.source->m_Text;
  const auto& path = analysis.source->m_Path;
  const auto& references = analysis.index.m_References;
  index->scan = ScanText(text);
  const auto& frames = index->scan.frames;
  std::vector<IntervalIndex::Entry> calls;
  for (size_t id = 0; id < references.size(); ++id) {
    const auto& reference = references[id];
    if (reference.m_File != path || reference.m_Span.m_End <= reference.m_Span.m_Start ||
        reference.m_Span.m_End > text.size()) {
      continue;
    }
    index->by_end.push_back(static_cast<uint32_t>(id));
    if (reference.m_Kind != SymbolReference::Kind::Function &&
        reference.m_Kind != SymbolReference::Kind::Method) {
      continue;
    }
    const auto open = SkipSpace(text, reference.m_Span.m_End, text.size());
    const auto frame = std::lower_bound(
        frames.begin(), frames.end(), open,
        [](const ScanFrame& f, size_t at) { return f.start < at; });
    if (open < text.size() && text[open] == '(' && frame != frames.end() &&
        frame->start == open && frame->end != TextScan::kUnclosed) {
      calls.push_back({reference.m_Span.m_End, frame->end, id});
    }
  }
  std::stable_sort(index->by_end.begin(), index->by_end.end(),
                   [&](uint32_t a, uint32_t b) {
                     return references[a].m_Span.m_End < references[b].m_Span.m_End;
                   });
  index->calls = IntervalIndex(std::move(calls));
  return index;
}
}  // namespace

bool Server::ApplyHintSettings(const Json* settings) {
  bool changed = false;
  const auto apply = [&](const char* key, bool& value) {
    if (const auto setting = InlayHintSetting(settings, key);
        setting && *setting != value) {
      value = *setting;
      changed = true;
    }
  };
  apply("bindingTypes", hint_settings_.binding_types);
  apply("parameterNames", hint_settings_.parameter_names);
  apply("borrowSources", hint_settings_.borrow_sources);
  apply("moves", hint_settings_.moves);
  return changed;
}

Json Server::InlayHints(Document& document, const Json& params) {
  auto* analysis = Current(document);
  if (!analysis) {
    return {};
  }
  const auto& text = analysis->source->m_Text;
  const LineIndex lines(text);
  const auto* range = params.Get("range");
  const auto range_from = lines.Offset(range->Get("start"), utf8_);
  const auto range_to = lines.Offset(range->Get("end"), utf8_);
  if (!range_from || !range_to || *range_to < *range_from) {
    return Json::Array();
  }
  const auto collect = [&](size_t from, size_t to) {
    const auto inside = [&](size_t offset) {
      return from <= offset && offset <= to;
    };
    const auto& path = analysis->source->m_Path;
    std::vector<Hint> hints;
    if (!analysis->hint_index) {
      analysis->hint_index = BuildHintIndex(*analysis);
    }
    const auto& index = *analysis->hint_index;
    const auto* scan = &index.scan;
    const auto& references = analysis->index.m_References;
    // D367: only references ending inside the range, plus calls whose callee
    // ends before it and whose argument list reaches into it, instead of every
    // reference before the end.
    std::vector<uint32_t> visit;
    for (const auto id : index.calls.Containing(from)) {
      if (references[id].m_Span.m_End < from) {
        visit.push_back(static_cast<uint32_t>(id));
      }
    }
    const auto first = std::lower_bound(
        index.by_end.begin(), index.by_end.end(), from,
        [&](uint32_t id, size_t at) { return references[id].m_Span.m_End < at; });
    for (auto at = first;
         at != index.by_end.end() && references[*at].m_Span.m_End <= to; ++at) {
      visit.push_back(*at);
    }
    stats_.hint_references += static_cast<int64_t>(visit.size());
    for (const auto id : visit) {
      const auto& reference = references[id];
      const bool declaration =
          reference.m_Target == path &&
          reference.m_Span.m_Start == reference.m_Declaration.m_Start &&
          reference.m_Span.m_End == reference.m_Declaration.m_End;
      if (reference.m_Kind == SymbolReference::Kind::Local && declaration) {
        if (!hint_settings_.binding_types || !inside(reference.m_Span.m_End)) {
          continue;
        }
        // Written type (`let x: T`, parameters) -> no hint.
        const auto next = SkipSpace(text, reference.m_Span.m_End, text.size());
        if (next < text.size() && text[next] == ':') {
          continue;
        }
        const auto type = BindingType(reference.m_Detail);
        if (!type.empty()) {
          hints.push_back(
              {reference.m_Span.m_End, ": " + type, 1, false, false, {}});
        }
        continue;
      }
      if (declaration || !hint_settings_.parameter_names ||
          !analysis->program ||
          (reference.m_Kind != SymbolReference::Kind::Function &&
           reference.m_Kind != SymbolReference::Kind::Method)) {
        continue;
      }
      const auto open = SkipSpace(text, reference.m_Span.m_End, text.size());
      if (open >= text.size() || text[open] != '(') {
        continue;  // named, not called
      }
      const auto callee = FunctionAt(*analysis->program, reference);
      if (!callee) {
        continue;
      }
      const auto frame_at = std::lower_bound(
          scan->frames.begin(), scan->frames.end(), open,
          [](const ScanFrame& frame, size_t at) { return frame.start < at; });
      if (frame_at == scan->frames.end() || frame_at->start != open ||
          frame_at->end == TextScan::kUnclosed || frame_at->end < from) {
        continue;
      }
      const auto frame = static_cast<int32_t>(frame_at - scan->frames.begin());
      const auto& parameters = callee->function->m_Parameters;
      // `value.method(...)`: the receiver is not an argument.
      // `Type.method(value, ...)` passes it first, so it is labelled like any
      // parameter (D362).
      const size_t start_parameter =
          callee->function->m_Receiver &&
                  !TypeQualified(text, reference.m_Span.m_Start,
                                 callee->function->m_Name)
              ? 1
              : 0;
      size_t parameter = start_parameter;
      size_t argument = open + 1;
      const auto label = [&](size_t start, size_t end) {
        start = SkipSpace(text, start, end);
        if (parameter >= parameters.size() || start >= end || !inside(start)) {
          return;
        }
        const auto& name = parameters[parameter].m_Name;
        auto finish = end;
        while (finish > start && Space(text[finish - 1])) {
          --finish;
        }
        const bool same = text.compare(start, finish - start, name) == 0;
        if (!same && !name.empty() && name != "_") {
          hints.push_back({start, name + ":", 2, false, true, {}});
        }
      };
      size_t comma_count = 0;
      for (const auto& cut : scan->Cuts(frame)) {
        if (!cut.comma) {
          continue;
        }
        label(argument, cut.end);
        ++parameter;
        ++comma_count;
        argument = cut.next;
      }
      label(argument, frame_at->end);
      const bool trailing_arg =
          SkipSpace(text, argument, frame_at->end) < frame_at->end;
      const size_t written_args = comma_count + (trailing_arg ? 1 : 0);
      if (!parameters.empty() &&
          start_parameter + written_args + 1 == parameters.size() &&
          inside(frame_at->end)) {
        const auto& last_type = parameters.back().m_Type;
        const Structure* st = nullptr;
        if (last_type.m_Form == Type::Form::Named && !last_type.m_Args &&
            analysis->program && analysis->program->m_Structures) {
          if (auto found =
                  analysis->program->m_Structures->find(last_type.m_Name.Str());
              found != analysis->program->m_Structures->end()) {
            st = found->second;
          }
        }
        if (st && analysis->program->IsLangItem(Agni::LangItem::Caller, st)) {
          const auto slash = path.find_last_of("/\\");
          const auto basename =
              slash == std::string::npos ? path : path.substr(slash + 1);
          const auto line =
              analysis->source->Position(reference.m_Span.m_Start).first;
          const bool has_prior = written_args > 0 || comma_count > 0;
          hints.push_back({frame_at->end,
                           (has_prior ? std::string(", ") : std::string()) +
                               parameters.back().m_Name + ": " + basename + ":" +
                               std::to_string(line),
                           2,
                           false,
                           false,
                           {}});
        }
      }
    }
    // Borrow sources the checker inferred (D221): root unit signatures without
    // `from`.
    if (hint_settings_.borrow_sources && analysis->program &&
        !analysis->program->m_Units.empty() &&
        analysis->program->m_Units[0]->m_Source->m_Path == path) {
      for (const auto& function :
           analysis->program->m_Units[0]->m_Module.m_Functions) {
        if (!function.m_BorrowFrom.empty() || !function.m_BorrowSource ||
            !function.m_Body || function.m_Poisoned || function.m_Placeholder ||
            *function.m_BorrowSource >= function.m_Parameters.size() ||
            !function.m_Result.ContainsBorrow() ||
            (function.m_Receiver && *function.m_BorrowSource == 0)) {
          // D252: a receiver source is the obvious default; only parameter
          // sources show.
          continue;
        }
        // Comments between the result type and the body are skipped
        // (c-debt-batch1).
        auto at = index.scan.CodeEndBefore(text, function.m_Body->m_Span.m_Start,
                                           function.m_Span.m_Start);
        if (at >= 2 && text.compare(at - 2, 2, "=>") == 0) {
          at = index.scan.CodeEndBefore(text, at - 2, function.m_Span.m_Start);
        }
        if (inside(at)) {
          hints.push_back(
              {at,
               "from " + function.m_Parameters[*function.m_BorrowSource].m_Name,
               1,
               true,
               false,
               {},
               true});
        }
      }
    }
    // Move sites the borrow check reported (D261, D282): `moved` after the
    // value of each `move`. A file the check never reached (syntax error,
    // stopped earlier) has no facts and no hints.
    if (hint_settings_.moves) {
      for (const auto& move : analysis->facts.m_Moves) {
        if (move.m_Source->m_Path == path && move.m_Value.m_End <= text.size() &&
            inside(move.m_Value.m_End)) {
          hints.push_back({move.m_Value.m_End, "moved", 0, true, false,
                           "`" +
                               text.substr(move.m_Value.m_Start,
                                           move.m_Value.m_End - move.m_Value.m_Start) +
                               "` moves here: later uses are errors",
                           true});
        }
      }
    }
    // UA.7: concrete `const for (f in meta::fields<T>())` /
    // `meta::variants<E>()` hints.
    if (hint_settings_.binding_types && analysis->program &&
        !analysis->program->m_Units.empty() &&
        analysis->program->m_Units[0]->m_Source->m_Path == path) {
      const auto& root_mod = analysis->program->m_Units[0]->m_Module;
      std::function<void(const Stmt&)> visit_stmt;
      std::function<void(const Expr&)> visit_expr;
      visit_expr = [&](const Expr& e) {
        for (const auto& arg : e.m_Args) {
          if (arg) {
            visit_expr(*arg);
          }
        }
        for (const auto& arm : e.m_Arms) {
          if (arm) {
            if (arm->m_Expr) {
              visit_expr(*arm->m_Expr);
            }
            if (arm->m_Body) {
              visit_stmt(*arm->m_Body);
            }
          }
        }
      };
      visit_stmt = [&](const Stmt& st) {
        if (st.m_Kind == Stmt::Kind::ConstFor && st.m_ConstFor && st.m_Body) {
          const auto& info = *st.m_ConstFor;
          if (!TypeHasParam(info.m_TargetType)) {
            const auto at = index.scan.CodeEndBefore(text, st.m_Body->m_Span.m_Start,
                                                     st.m_Span.m_Start);
            if (at > st.m_Span.m_Start && inside(at)) {
              if (info.m_Kind == Stmt::ConstForInfo::Kind::Fields &&
                  analysis->program->m_Structures) {
                const auto found = analysis->program->m_Structures->find(
                    info.m_TargetType.m_Name.Str());
                if (found != analysis->program->m_Structures->end()) {
                  size_t count = 0;
                  for (const auto& field : found->second->m_Fields) {
                    if (MetaFieldVisible(*found->second, field,
                                           root_mod.m_Name)) {
                      ++count;
                    }
                  }
                  hints.push_back({at, "x " + std::to_string(count) + " fields",
                                   1, true, false,
                                   "unrolls over " + std::to_string(count) +
                                       " visible fields",
                                   false});
                }
              } else if (info.m_Kind == Stmt::ConstForInfo::Kind::Variants &&
                         analysis->program->m_Enumerations) {
                const auto found = analysis->program->m_Enumerations->find(
                    info.m_TargetType.m_Name.Str());
                if (found != analysis->program->m_Enumerations->end()) {
                  size_t count = 0;
                  for (const auto& variant : found->second->m_Variants) {
                    if (!variant.m_Inactive) {
                      ++count;
                    }
                  }
                  hints.push_back(
                      {at, "x " + std::to_string(count) + " variants", 1, true,
                       false,
                       "unrolls over " + std::to_string(count) + " variants",
                       false});
                }
              }
            }
          }
        }
        for (const auto& child : st.m_Statements) {
          if (child) {
            visit_stmt(*child);
          }
        }
        for (const auto* child : {st.m_Body.Get(), st.m_Otherwise.Get(),
                                  st.m_Init.Get(), st.m_Increment.Get()}) {
          if (child) {
            visit_stmt(*child);
          }
        }
        for (const auto* e :
             {st.m_Expr.Get(), st.m_Condition.Get(), st.m_Place.Get()}) {
          if (e) {
            visit_expr(*e);
          }
        }
      };
      for (const auto& function : root_mod.m_Functions) {
        if (function.m_Poisoned || function.m_Placeholder || !function.m_Body) {
          continue;
        }
        visit_stmt(*function.m_Body);
      }
    }
    return hints;
  };
  const auto from = *range_from, to = *range_to;
  auto hints = collect(from, to);
  // Last-good hints per function (D375, history.md#editor-r3d "Last-good inlay
  // hints"): a syntax error anywhere skips the borrow check, so `moved` /
  // `from` hints would drop file-wide.
  if (analysis->program && !analysis->program->m_Units.empty() &&
      analysis->program->m_Units[0]->m_Source->m_Path == analysis->source->m_Path) {
    const auto& functions = analysis->program->m_Units[0]->m_Module.m_Functions;
    std::unordered_set<std::string> present;
    std::unordered_map<std::string, size_t> seen;
    // Hints only the borrow check produces (`moved`, inferred `from p`): the
    // ones a syntax error drops and the memo keeps. Flagged where made, not
    // matched by label text.
    const auto borrow_derived = [](const Hint& hint) { return hint.borrow; };
    for (const auto& function : functions) {
      const auto lo = std::min(function.m_Span.m_Start, text.size());
      const auto hi =
          std::min(std::max(function.m_Span.m_End,
                            function.m_Body ? function.m_Body->m_Span.m_End : 0),
                   text.size());
      // A method's name already carries its owner (`Point.sum`), so same-name
      // methods on two types differ; twins of one name (target_conditions
      // variants) get an ordinal.
      auto key = (function.m_Receiver ? "method " : "fn ") + function.m_Name;
      if (const auto twin = ++seen[key]; twin > 1) {
        key += "#" + std::to_string(twin);
      }
      present.insert(key);
      const auto cover_from = std::max(lo, from), cover_to = std::min(hi, to);
      if (lo >= hi || cover_from > cover_to) {
        continue;
      }
      const auto own = [&](const Hint& hint) {
        return cover_from <= hint.offset && hint.offset <= cover_to;
      };
      const std::string_view spelled(text.data() + lo, hi - lo);
      if (!analysis->syntax_failed) {
        if (function.m_Placeholder || function.m_PartialBody) {
          continue;
        }
        // `had` before operator[]: an insert may rehash and invalidate a found
        // iterator.
        const bool had = document.hint_memo.contains(key);
        auto& memo = document.hint_memo[key];
        const bool extend = had && memo.text == spelled &&
                            memo.covered_from <= cover_to - lo + 1 &&
                            cover_from - lo <= memo.covered_to + 1;
        if (!extend) {
          memo = HintMemo{
              std::string(spelled), cover_from - lo, cover_to - lo, {}};
        }
        std::erase_if(memo.hints, [&](const Hint& hint) {
          return cover_from - lo <= hint.offset && hint.offset <= cover_to - lo;
        });
        for (const auto& hint : hints) {
          if (own(hint) && borrow_derived(hint)) {
            memo.hints.push_back(hint);
            memo.hints.back().offset -= lo;
          }
        }
        memo.covered_from = std::min(memo.covered_from, cover_from - lo);
        memo.covered_to = std::max(memo.covered_to, cover_to - lo);
        continue;
      }
      const auto found = document.hint_memo.find(key);
      if (found == document.hint_memo.end() || found->second.text != spelled) {
        continue;  // changed (the broken function itself): its current hints
                   // only
      }
      const auto& memo = found->second;
      const auto kept_from = std::max(cover_from, lo + memo.covered_from);
      const auto kept_to = std::min(cover_to, lo + memo.covered_to);
      if (kept_from > kept_to) {
        continue;
      }
      // Only the borrow facts come from the memo; binding / parameter hints
      // stay fresh, so a callee's renamed parameter relabels its callers even
      // while another fn is broken.
      std::erase_if(hints, [&](const Hint& hint) {
        return kept_from <= hint.offset && hint.offset <= kept_to &&
               borrow_derived(hint);
      });
      for (const auto& hint : memo.hints) {
        if (kept_from <= hint.offset + lo && hint.offset + lo <= kept_to) {
          hints.push_back(hint);
          hints.back().offset += lo;
        }
      }
    }
    if (!analysis->syntax_failed) {
      std::erase_if(document.hint_memo, [&](const auto& entry) {
        return !present.contains(entry.first);
      });
    }
  }
  std::stable_sort(
      hints.begin(), hints.end(),
      [](const Hint& a, const Hint& b) { return a.offset < b.offset; });
  if (hints.size() > kMaxInlayHints) {
    hints.resize(kMaxInlayHints);
    ++stats_.truncated_responses;
    ShowMessage(2, "Agni inlay hints cut at " + std::to_string(kMaxInlayHints) +
                       " hints for " + document.uri);
  }
  auto result = Json::Array();
  for (auto& hint : hints) {
    auto item = Json::Object()
                    .Set("position", lines.Position(hint.offset, utf8_))
                    .Set("label", Json::String(std::move(hint.label)));
    if (hint.kind != 0) {
      item.Set("kind", Json::Number(hint.kind));
    }
    if (!hint.tooltip.empty()) {
      item.Set("tooltip", Json::String(std::move(hint.tooltip)));
    }
    if (hint.pad_left) {
      item.Set("paddingLeft", Json::Boolean(true));
    }
    if (hint.pad_right) {
      item.Set("paddingRight", Json::Boolean(true));
    }
    result.Push(std::move(item));
  }
  return result;
}
}  // namespace Agni::lsp
