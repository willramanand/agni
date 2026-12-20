#include "sema/body/EditorLinks.hpp"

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
#include "sema/body/BindingScopes.hpp"
#include "sema/body/DeclarationOwner.hpp"
#include "sema/body/References.hpp"
#include "sema/body/Symbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/types/Aliases.hpp"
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
      program_.LangInterface(LangItem::Deref),
      program_.LangInterface(LangItem::DerefMut),
      base,
      deref.m_Type,
  };
}
std::string EditorLinks::FormatDerefNote(
    const std::vector<DerefHop>& hops) const {
  if (hops.empty()) {
    return {};
  }
  std::string note = "Via deref: `" +
                     DisplayDiagnosticType(program_, hops.front().from) + "`";
  for (const auto& hop : hops) {
    const bool is_mut = hop.call && hop.call->m_Text == "deref_mut";
    const Interface* iface =
        is_mut && hop.write_iface ? hop.write_iface : hop.read_iface;
    note += " -> `";
    if (iface) {
      note += iface->m_Name;
      note += "::";
    }
    note += hop.call ? hop.call->m_Text : std::string("deref");
    note += "` -> `";
    note += DisplayDiagnosticType(program_, hop.to);
    note += '`';
  }
  return note;
}

void EditorLinks::RefreshDerefNotes(const Expr* call) {
  if (!program_.m_Resolutions) {
    return;
  }
  const auto found = deref_traces_by_call_.find(call);
  if (found == deref_traces_by_call_.end()) {
    return;
  }
  for (const auto& trace : found->second) {
    if (trace.ref_index < program_.m_Resolutions->m_References.size()) {
      program_.m_Resolutions->m_References[trace.ref_index].m_DerefNote =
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
       cur = cur->m_Args.empty() ? nullptr : cur->m_Args[0].Get()) {
    if (const auto it = deref_hops_by_node_.find(cur);
        it != deref_hops_by_node_.end()) {
      hops.push_back(it->second);
    }
  }
  if (hops.empty()) {
    return;
  }
  std::reverse(hops.begin(), hops.end());
  program_.m_Resolutions->m_References[*ref_index].m_DerefNote =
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
  Module* target = &unit_.m_Module;
  auto member = name;
  if (auto selected = FindModuleMember(program_, unit_, name)) {
    target = selected->first;
    member = selected->second;
  } else if (name.find('.') != std::string::npos) {
    return {};
  }
  if (const auto alias = FindVisibleAlias(program_, unit_, name);
      alias && alias->alias.m_Resolved) {
    return Describe(alias->owner, alias->alias);
  }
  const auto key = target->m_Name + '.' + member;
  if (auto found = program_.m_Structures->find(key);
      found != program_.m_Structures->end()) {
    if (const auto* owner =
            FindUnitByModule(program_, found->second->m_ModuleName)) {
      return Describe(*owner, *found->second);
    }
  }
  if (auto found = program_.m_Enumerations->find(key);
      found != program_.m_Enumerations->end()) {
    if (const auto* owner =
            FindUnitByModule(program_, found->second->m_ModuleName)) {
      return Describe(*owner, *found->second);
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
      if (const auto* owner = FindUnitByModule(program_, target->m_Name)) {
        IndexLink(program_, source_, segments[i], DescribeModule(*owner));
      }
    } else if (auto nominal = IndexNominal(prefix)) {
      IndexLink(program_, source_, segments[i], std::move(*nominal));
    }
  }
  return segments;
}
void EditorLinks::IndexName(const Expr& e) {
  if (!program_.m_Resolutions) {
    return;
  }
  const auto segments = IndexQualifiers(e.m_Text, e.m_Span);
  if (segments.empty()) {
    return;
  }
  if (e.m_Text.find('.') == std::string::npos) {
    for (auto scope = scopes_.ReverseBegin(); scope != scopes_.ReverseEnd();
         ++scope) {
      if (auto found = scope->find(e.m_Text); found != scope->end()) {
        if (const auto* declared = symbols_.DeclarationFor(found->second.id)) {
          IndexLink(program_, source_, segments.back(), *declared);
        }
        return;
      }
    }
  }
  if (auto selected = FindModuleMember(program_, unit_, e.m_Text)) {
    for (const auto& constant : selected->first->m_Constants) {
      if (constant.m_Name == selected->second) {
        if (const auto* owner = FindDeclarationOwner(program_, constant)) {
          IndexLink(program_, source_, segments.back(),
                    Describe(*owner, constant));
        }
      }
    }
  }
}
void EditorLinks::IndexMember(const Expr& e, const Field& f) {
  if (!program_.m_Resolutions || e.m_Args.empty()) {
    return;
  }
  Span at = MemberAfter(source_.m_Text, e.m_Args[0]->m_Span.m_End);
  if (e.m_Args[0]->m_Span.m_Start == e.m_Span.m_Start &&
      e.m_Args[0]->m_Span.m_End == e.m_Span.m_End) {
    // Expanded `local.field.field` path: every node shares the whole path span.
    size_t depth = 0;
    for (const Expr* node = &e; node;
         node = node->m_Args.empty() ? nullptr : node->m_Args[0].Get()) {
      if (node->m_Kind == Expr::Kind::Member) {
        ++depth;
      } else if (node->m_Kind == Expr::Kind::Name) {
        break;
      }
    }
    const auto segments = PathSpans(source_.m_Text, e.m_Span.m_Start, e.m_Span.m_End);
    at = depth < segments.size() ? segments[depth] : Span{};
  }
  auto found = program_.m_Structures->find(e.m_Args[0]->m_Type.m_Name);
  if (found == program_.m_Structures->end()) {
    return;
  }
  if (found->second->m_Tuple) {
    if (e.m_Span.m_End >= e.m_Span.m_Start + f.m_Name.size()) {
      const Span field_span{e.m_Span.m_End - f.m_Name.size(), e.m_Span.m_End};
      if (source_.m_Text.compare(field_span.m_Start, f.m_Name.size(), f.m_Name) == 0) {
        SymbolReference ref;
        ref.m_Kind = SymbolReference::Kind::Field;
        ref.m_Detail = DisplayDiagnosticType(program_, e.m_Args[0]->m_Type) + "." +
                     f.m_Name + ": " + DisplayDiagnosticType(program_, f.m_Type);
        IndexLink(program_, source_, field_span, std::move(ref));
      }
    }
    return;
  }
  if (const auto* owner =
          FindUnitByModule(program_, found->second->m_ModuleName)) {
    AttachDerefTrace(
        IndexLink(program_, source_, at, Describe(*owner, *found->second, f)),
        e.m_Args[0].Get());
  }
}
void EditorLinks::IndexCall(const Expr& e, const Function& f, bool instance) {
  if (!program_.m_Resolutions || synthetic_deref_calls_.contains(&e)) {
    return;
  }
  if (const auto bound = bound_requirements_.find(&f);
      bound != bound_requirements_.end()) {
    // A bound call links to the interface requirement (the LSP adds the impls);
    // a static `T.make(..)` / `T.I.make(..)` (R4-1 slice 3) on its last path
    // segment.
    const auto segments = PathSpans(source_.m_Text, e.m_Span.m_Start, e.m_Span.m_End);
    const auto at =
        instance && !e.m_Args.empty() && e.m_Args[0]->m_Span.m_End < e.m_Span.m_End
            ? MemberAfter(source_.m_Text, e.m_Args[0]->m_Span.m_End)
        : segments.empty() ? Span{}
                           : segments.back();
    AttachDerefTrace(
        IndexLink(program_, source_, at,
                  Describe(*bound->second.first, *bound->second.second)),
        instance && !e.m_Args.empty() ? e.m_Args[0].Get() : nullptr);
    return;
  }
  const auto* owner = FindDeclarationOwner(program_, f);
  if (!owner) {
    for (const auto& cand : program_.m_Units) {
      for (const auto& sm : cand->m_Module.m_SynthesizedMethods) {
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
  if (instance && !e.m_Args.empty() && e.m_Args[0]->m_Span.m_End < e.m_Span.m_End) {
    AttachDerefTrace(IndexLink(program_, source_,
                               MemberAfter(source_.m_Text, e.m_Args[0]->m_Span.m_End),
                               Describe(*owner, f)),
                     e.m_Args[0].Get());
    return;
  }
  const auto segments = instance
                            ? PathSpans(source_.m_Text, e.m_Span.m_Start, e.m_Span.m_End)
                            : IndexQualifiers(e.m_Text, e.m_Span);
  if (!segments.empty()) {
    const auto ref_idx =
        IndexLink(program_, source_, segments.back(), Describe(*owner, f));
    if (instance && !e.m_Args.empty()) {
      AttachDerefTrace(ref_idx, e.m_Args[0].Get());
    }
  } else if (!instance && f.m_MethodType) {
    if (const auto at =
            OnTypeMember(e.m_Span, f.m_Name.substr(f.m_Name.rfind('.') + 1));
        at.m_End > at.m_Start) {
      IndexLink(program_, source_, at, Describe(*owner, f));
      IndexGenericTypePath(e);
    }
  }
}
// `m::Pair<u8>.make()`: path_spans stops at `<`, so IndexQualifiers never
// matched; link the module and type segments before the type args
// (c-raw-mem-ed2, `memory::Uninit<u32>.new()`).
void EditorLinks::IndexGenericTypePath(const Expr& e) {
  const auto segments = PathSpans(source_.m_Text, e.m_Span.m_Start, e.m_Span.m_End);
  const auto parts = PathParts(e.m_Text);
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
      if (const auto* owner = FindUnitByModule(program_, target->m_Name)) {
        IndexLink(program_, source_, segments[i], DescribeModule(*owner));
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
  if (!program_.m_Resolutions) {
    return;
  }
  auto found = program_.m_Structures->find(e.m_Type.m_Name);
  if (found == program_.m_Structures->end()) {
    return;
  }
  const auto* owner = FindUnitByModule(program_, found->second->m_ModuleName);
  if (!owner) {
    return;
  }
  if (!e.m_Text.empty()) {
    const auto segments = IndexQualifiers(e.m_Text, e.m_Span);
    if (!segments.empty()) {
      // `P { .. }` with `type P = Point;` names the alias, as a type position
      // does.
      const auto alias = FindVisibleAlias(program_, unit_, e.m_Text);
      auto target = alias && alias->alias.m_Resolved
                        ? Describe(alias->owner, alias->alias)
                        : Describe(*owner, *found->second);
      // c-c5g-ed (D485, D-C101): a bare generic literal `Pair { a: 1 as u8, b:
      // 2 }` hovers the instance its fields inferred (`struct Pair<u8, i32>`),
      // built from the instance's own args (c-unsafe-ed: nested
      // `Pair<Holder<u8>, i32>` too).
      const auto& args = found->second->m_InstanceArgs;
      if (!alias && found->second->m_InstanceOf && !args.empty() &&
          e.m_Text.find('<') == std::string::npos &&
          target.m_Detail.find('<') == std::string::npos) {
        std::string shown = "<";
        for (size_t i = 0; i < args.size(); ++i) {
          shown += (i ? ", " : "") + DisplayDiagnosticType(program_, args[i]);
        }
        target.m_Detail += shown + '>';
      }
      IndexLink(program_, source_, segments.back(), std::move(target));
    }
  }
  for (size_t i = 0; i < e.m_Args.size() && i < e.m_FieldNames.size(); ++i) {
    const auto at = IdentifierBefore(source_.m_Text, e.m_Args[i]->m_Span.m_Start, ':');
    for (const auto& field : found->second->m_Fields) {
      if (field.m_Name == e.m_FieldNames[i] &&
          at.m_End - at.m_Start == field.m_Name.size() &&
          source_.m_Text.compare(at.m_Start, at.m_End - at.m_Start, field.m_Name) == 0) {
        IndexLink(program_, source_, at,
                  Describe(*owner, *found->second, field));
      }
    }
  }
}
void EditorLinks::IndexVariant(const std::string& text, Span span,
                               const Enumeration& enumeration, size_t variant) {
  if (!program_.m_Resolutions || enumeration.m_Type.m_Form == Type::Form::Result) {
    return;
  }
  const auto* owner = FindUnitByModule(program_, enumeration.m_ModuleName);
  const auto segments = IndexQualifiers(text, span);
  if (owner && !segments.empty()) {
    IndexLink(program_, source_, segments.back(),
              Describe(*owner, enumeration, variant));
  }
}

}  // namespace Agni
