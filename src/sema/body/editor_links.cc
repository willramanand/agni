#include "sema/body/editor_links.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/binding_scopes.h"
#include "sema/body/declaration_owner.h"
#include "sema/body/references.h"
#include "sema/body/symbols.h"
#include "sema/member_lookup.h"
#include "sema/types/aliases.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni {

void EditorLinks::RecordRequirement(const Function* method, const Unit* owner,
                                    const Function* requirement) {
  bound_requirements_[method] = {owner, requirement};
}
void EditorLinks::RecordSyntheticCall(const Expr* call) {
  synthetic_deref_calls_.insert(call);
}
void EditorLinks::RecordDeref(const Expr& deref, const Expr* call_ptr,
                              const Type& base) {
  deref_hops_by_node_[&deref] = {
      call_ptr,
      program_.lang_interface(LangItem::Deref),
      program_.lang_interface(LangItem::DerefMut),
      base,
      deref.type,
  };
}
std::string EditorLinks::FormatDerefNote(
    const std::vector<DerefHop>& hops) const {
  if (hops.empty()) {
    return {};
  }
  std::string note = "Via deref: `" +
                     display_diagnostic_type(program_, hops.front().from) + "`";
  for (const auto& hop : hops) {
    const bool is_mut = hop.call && hop.call->text == "deref_mut";
    const Interface* iface =
        is_mut && hop.write_iface ? hop.write_iface : hop.read_iface;
    note += " -> `";
    if (iface) {
      note += iface->name;
      note += "::";
    }
    note += hop.call ? hop.call->text : std::string("deref");
    note += "` -> `";
    note += display_diagnostic_type(program_, hop.to);
    note += '`';
  }
  return note;
}

void EditorLinks::RefreshDerefNotes(const Expr* call) {
  if (!program_.resolutions) {
    return;
  }
  const auto found = deref_traces_by_call_.find(call);
  if (found == deref_traces_by_call_.end()) {
    return;
  }
  for (const auto& trace : found->second) {
    if (trace.ref_index < program_.resolutions->references.size()) {
      program_.resolutions->references[trace.ref_index].deref_note =
          FormatDerefNote(trace.hops);
    }
  }
}

void EditorLinks::AttachDerefTrace(std::optional<size_t> ref_index,
                                   const Expr* receiver_expr) {
  if (!ref_index || !receiver_expr || deref_hops_by_node_.empty()) {
    return;
  }
  std::vector<DerefHop> hops;
  for (const Expr* cur = receiver_expr; cur;
       cur = cur->args.empty() ? nullptr : cur->args[0].get()) {
    if (const auto it = deref_hops_by_node_.find(cur);
        it != deref_hops_by_node_.end()) {
      hops.push_back(it->second);
    }
  }
  if (hops.empty()) {
    return;
  }
  std::reverse(hops.begin(), hops.end());
  program_.resolutions->references[*ref_index].deref_note =
      FormatDerefNote(hops);
  for (const auto& hop : hops) {
    if (hop.call) {
      deref_traces_by_call_[hop.call].push_back({*ref_index, hops});
    }
  }
}
namespace {
std::vector<std::string> PathParts(const std::string& name) {
  std::vector<std::string> parts;
  size_t start = name.starts_with('.') ? 1 : 0;
  while (start <= name.size()) {
    const auto dot = name.find('.', start);
    parts.push_back(name.substr(start, dot - start));
    if (dot == std::string::npos) {
      break;
    }
    start = dot + 1;
  }
  return parts;
}
}  // namespace
std::optional<SymbolReference> EditorLinks::IndexNominal(
    const std::string& name) {
  Module* target = &unit_.module;
  auto member = name;
  if (auto selected = FindModuleMember(program_, unit_, name)) {
    target = selected->first;
    member = selected->second;
  } else if (name.find('.') != std::string::npos) {
    return {};
  }
  if (const auto alias = FindVisibleAlias(program_, unit_, name);
      alias && alias->alias.resolved) {
    return describe(alias->owner, alias->alias);
  }
  const auto key = target->name + '.' + member;
  if (auto found = program_.structures->find(key);
      found != program_.structures->end()) {
    if (const auto* owner =
            FindUnitByModule(program_, found->second->module_name)) {
      return describe(*owner, *found->second);
    }
  }
  if (auto found = program_.enumerations->find(key);
      found != program_.enumerations->end()) {
    if (const auto* owner =
            FindUnitByModule(program_, found->second->module_name)) {
      return describe(*owner, *found->second);
    }
  }
  return {};
}
// Links every qualifier of `name` (modules, then types) and returns the
// identifier spans.
std::vector<Span> EditorLinks::IndexQualifiers(const std::string& name,
                                               Span span) {
  auto segments = PathSpans(source_.m_Text, span.m_Start, span.m_End);
  const auto parts = PathParts(name);
  if (segments.size() == parts.size() + 1 &&
      source_.m_Text.compare(segments.front().m_Start,
                           segments.front().m_End - segments.front().m_Start,
                           "new") == 0) {
    segments.erase(segments.begin());
  }
  // The root of an expanded `local.field` path carries the whole path span;
  // keep its prefix.
  if (segments.size() > parts.size()) {
    const auto gap_start = segments[parts.size() - 1].m_End;
    const auto gap = source_.m_Text.substr(
        gap_start, segments[parts.size()].m_Start - gap_start);
    if (gap.find(':') == std::string::npos) {
      segments.resize(parts.size());
    }
  }
  if (segments.size() != parts.size()) {
    return {};
  }
  for (size_t i = 0; i < parts.size(); ++i) {
    const auto& segment = segments[i];
    // c-raw-mem-ed4: `Self.make(..)` in a method was rewritten to the owner
    // (D482); the `Self` segment links to it. A single-segment `Self { .. }`
    // literal never gets here (a lone `Self` segment is refused by the `i + 1
    // == parts.size()` rule below); it is linked outside IndexQualifiers.
    if ((segment.m_End - segment.m_Start != parts[i].size() ||
         source_.m_Text.compare(segment.m_Start, segment.m_End - segment.m_Start,
                              parts[i]) != 0) &&
        (i + 1 == parts.size() ||
         source_.m_Text.compare(segment.m_Start, segment.m_End - segment.m_Start,
                              "Self") != 0)) {
      return {};
    }
  }
  std::string prefix;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    prefix += (i ? "." : "") + parts[i];
    if (scopes_.HasLocalRoot(prefix)) {
      break;
    }
    if (auto* target = ExactModule(program_, unit_, prefix)) {
      if (const auto* owner = FindUnitByModule(program_, target->name)) {
        IndexLink(program_, source_, segments[i], describe_module(*owner));
      }
    } else if (auto nominal = IndexNominal(prefix)) {
      IndexLink(program_, source_, segments[i], std::move(*nominal));
    }
  }
  return segments;
}
void EditorLinks::IndexName(const Expr& e) {
  if (!program_.resolutions) {
    return;
  }
  const auto segments = IndexQualifiers(e.text, e.span);
  if (segments.empty()) {
    return;
  }
  if (e.text.find('.') == std::string::npos) {
    for (auto scope = scopes_.ReverseBegin(); scope != scopes_.ReverseEnd();
         ++scope) {
      if (auto found = scope->find(e.text); found != scope->end()) {
        if (const auto* declared = symbols_.DeclarationFor(found->second.id)) {
          IndexLink(program_, source_, segments.back(), *declared);
        }
        return;
      }
    }
  }
  if (auto selected = FindModuleMember(program_, unit_, e.text)) {
    for (const auto& constant : selected->first->constants) {
      if (constant.name == selected->second) {
        if (const auto* owner = FindDeclarationOwner(program_, constant)) {
          IndexLink(program_, source_, segments.back(),
                    describe(*owner, constant));
        }
      }
    }
  }
}
void EditorLinks::IndexMember(const Expr& e, const Field& f) {
  if (!program_.resolutions || e.args.empty()) {
    return;
  }
  Span at = MemberAfter(source_.m_Text, e.args[0]->span.m_End);
  if (e.args[0]->span.m_Start == e.span.m_Start &&
      e.args[0]->span.m_End == e.span.m_End) {
    // Expanded `local.field.field` path: every node shares the whole path span.
    size_t depth = 0;
    for (const Expr* node = &e; node;
         node = node->args.empty() ? nullptr : node->args[0].get()) {
      if (node->kind == Expr::Member) {
        ++depth;
      } else if (node->kind == Expr::Name) {
        break;
      }
    }
    const auto segments = PathSpans(source_.m_Text, e.span.m_Start, e.span.m_End);
    at = depth < segments.size() ? segments[depth] : Span{};
  }
  auto found = program_.structures->find(e.args[0]->type.name);
  if (found == program_.structures->end()) {
    return;
  }
  if (found->second->tuple) {
    if (e.span.m_End >= e.span.m_Start + f.name.size()) {
      const Span field_span{e.span.m_End - f.name.size(), e.span.m_End};
      if (source_.m_Text.compare(field_span.m_Start, f.name.size(), f.name) == 0) {
        SymbolReference ref;
        ref.kind = SymbolReference::Field;
        ref.detail = display_diagnostic_type(program_, e.args[0]->type) + "." +
                     f.name + ": " + display_diagnostic_type(program_, f.type);
        IndexLink(program_, source_, field_span, std::move(ref));
      }
    }
    return;
  }
  if (const auto* owner =
          FindUnitByModule(program_, found->second->module_name)) {
    AttachDerefTrace(
        IndexLink(program_, source_, at, describe(*owner, *found->second, f)),
        e.args[0].get());
  }
}
void EditorLinks::IndexCall(const Expr& e, const Function& f, bool instance) {
  if (!program_.resolutions || synthetic_deref_calls_.contains(&e)) {
    return;
  }
  if (const auto bound = bound_requirements_.find(&f);
      bound != bound_requirements_.end()) {
    // A bound call links to the interface requirement (the LSP adds the impls);
    // a static `T.make(..)` / `T.I.make(..)` (R4-1 slice 3) on its last path
    // segment.
    const auto segments = PathSpans(source_.m_Text, e.span.m_Start, e.span.m_End);
    const auto at =
        instance && !e.args.empty() && e.args[0]->span.m_End < e.span.m_End
            ? MemberAfter(source_.m_Text, e.args[0]->span.m_End)
        : segments.empty() ? Span{}
                           : segments.back();
    AttachDerefTrace(
        IndexLink(program_, source_, at,
                  describe(*bound->second.first, *bound->second.second)),
        instance && !e.args.empty() ? e.args[0].get() : nullptr);
    return;
  }
  const auto* owner = FindDeclarationOwner(program_, f);
  if (!owner) {
    for (const auto& cand : program_.units) {
      for (const auto& sm : cand->module.synthesized_methods) {
        if (sm.get() == &f) {
          owner = cand.get();
          break;
        }
      }
      if (owner) {
        break;
      }
    }
  }
  if (!owner) {
    return;
  }
  if (instance && !e.args.empty() && e.args[0]->span.m_End < e.span.m_End) {
    AttachDerefTrace(IndexLink(program_, source_,
                               MemberAfter(source_.m_Text, e.args[0]->span.m_End),
                               describe(*owner, f)),
                     e.args[0].get());
    return;
  }
  const auto segments = instance
                            ? PathSpans(source_.m_Text, e.span.m_Start, e.span.m_End)
                            : IndexQualifiers(e.text, e.span);
  if (!segments.empty()) {
    const auto ref_idx =
        IndexLink(program_, source_, segments.back(), describe(*owner, f));
    if (instance && !e.args.empty()) {
      AttachDerefTrace(ref_idx, e.args[0].get());
    }
  } else if (!instance && f.method_type) {
    if (const auto at =
            OnTypeMember(e.span, f.name.substr(f.name.rfind('.') + 1));
        at.m_End > at.m_Start) {
      IndexLink(program_, source_, at, describe(*owner, f));
      IndexGenericTypePath(e);
    }
  }
}
// `m::Pair<u8>.make()`: path_spans stops at `<`, so IndexQualifiers never
// matched; link the module and type segments before the type args
// (c-raw-mem-ed2, `memory::Uninit<u32>.new()`).
void EditorLinks::IndexGenericTypePath(const Expr& e) {
  const auto segments = PathSpans(source_.m_Text, e.span.m_Start, e.span.m_End);
  const auto parts = PathParts(e.text);
  if (segments.empty() || segments.size() + 1 != parts.size()) {
    return;
  }
  std::string prefix;
  std::vector<std::string> names;
  for (size_t i = 0; i < segments.size(); ++i) {
    const auto& segment = segments[i];
    names.push_back(
        source_.m_Text.substr(segment.m_Start, segment.m_End - segment.m_Start));
    // c-raw-mem-ed4: `Twin<u8>.make()` was rewritten to the alias target
    // (D483); the type segment keeps its spelling, so it links to the alias.
    if (names.back() != parts[i] && i + 1 != segments.size()) {
      return;
    }
  }
  for (size_t i = 0; i < segments.size(); ++i) {
    prefix += (i ? "." : "") + names[i];
    if (scopes_.HasLocalRoot(prefix)) {
      return;
    }
    if (auto* target = ExactModule(program_, unit_, prefix)) {
      if (const auto* owner = FindUnitByModule(program_, target->name)) {
        IndexLink(program_, source_, segments[i], describe_module(*owner));
      }
    } else if (auto nominal = IndexNominal(prefix)) {
      IndexLink(program_, source_, segments[i], std::move(*nominal));
    }
  }
}
// `Pair<u8, u64>.make(..)` / `m::Pair<u8>.make(..)` (c5 slice 3): path_spans
// stops at `<`, so the method is the member right after the type args' closing
// `>` (c-generic-methods).
Span EditorLinks::OnTypeMember(Span span, const std::string& name) const {
  const auto& text = source_.m_Text;
  const auto end = std::min(span.m_End, text.size());
  int depth = 0;
  for (size_t i = span.m_Start; i < end; ++i) {
    const char c = text[i];
    if (c == '<') {
      ++depth;
    } else if (c == '>' && depth > 0) {
      if (--depth != 0) {
        continue;
      }
      size_t at = i + 1;
      while (at < end &&
             (text[at] == ' ' || text[at] == '\t' || text[at] == '\n')) {
        ++at;
      }
      if (at >= end || text[at] != '.') {
        return {};
      }
      ++at;
      while (at < end &&
             (text[at] == ' ' || text[at] == '\t' || text[at] == '\n')) {
        ++at;
      }
      const auto finish = at + name.size();
      const bool ident_after =
          finish < end &&
          (std::isalnum(static_cast<unsigned char>(text[finish])) ||
           text[finish] == '_');
      if (finish <= end && text.compare(at, name.size(), name) == 0 &&
          !ident_after) {
        return {at, finish};
      }
      return {};
    } else if (depth == 0 && (c == '(' || c == '{' || c == ';')) {
      return {};
    }
  }
  return {};
}
void EditorLinks::IndexInitializer(const Expr& e) {
  if (!program_.resolutions) {
    return;
  }
  auto found = program_.structures->find(e.type.name);
  if (found == program_.structures->end()) {
    return;
  }
  const auto* owner = FindUnitByModule(program_, found->second->module_name);
  if (!owner) {
    return;
  }
  if (!e.text.empty()) {
    const auto segments = IndexQualifiers(e.text, e.span);
    if (!segments.empty()) {
      // `P { .. }` with `type P = Point;` names the alias, as a type position
      // does.
      const auto alias = FindVisibleAlias(program_, unit_, e.text);
      auto target = alias && alias->alias.resolved
                        ? describe(alias->owner, alias->alias)
                        : describe(*owner, *found->second);
      // c-c5g-ed (D485, D-C101): a bare generic literal `Pair { a: 1 as u8, b:
      // 2 }` hovers the instance its fields inferred (`struct Pair<u8, i32>`),
      // built from the instance's own args (c-unsafe-ed: nested
      // `Pair<Holder<u8>, i32>` too).
      const auto& args = found->second->instance_args;
      if (!alias && found->second->instance_of && !args.empty() &&
          e.text.find('<') == std::string::npos &&
          target.detail.find('<') == std::string::npos) {
        std::string shown = "<";
        for (size_t i = 0; i < args.size(); ++i) {
          shown += (i ? ", " : "") + display_diagnostic_type(program_, args[i]);
        }
        target.detail += shown + '>';
      }
      IndexLink(program_, source_, segments.back(), std::move(target));
    }
  }
  for (size_t i = 0; i < e.args.size() && i < e.field_names.size(); ++i) {
    const auto at = IdentifierBefore(source_.m_Text, e.args[i]->span.m_Start, ':');
    for (const auto& field : found->second->fields) {
      if (field.name == e.field_names[i] &&
          at.m_End - at.m_Start == field.name.size() &&
          source_.m_Text.compare(at.m_Start, at.m_End - at.m_Start, field.name) == 0) {
        IndexLink(program_, source_, at,
                  describe(*owner, *found->second, field));
      }
    }
  }
}
void EditorLinks::IndexVariant(const std::string& text, Span span,
                               const Enumeration& enumeration, size_t variant) {
  if (!program_.resolutions || enumeration.type.form == Type::Result) {
    return;
  }
  const auto* owner = FindUnitByModule(program_, enumeration.module_name);
  const auto segments = IndexQualifiers(text, span);
  if (owner && !segments.empty()) {
    IndexLink(program_, source_, segments.back(),
              describe(*owner, enumeration, variant));
  }
}

}  // namespace Agni
