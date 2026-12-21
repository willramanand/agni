// textDocument/completion (history.md#editor-tooling-r3 R3b.6, D207, D208,
// D232): the text is re-analyzed with the probe identifier at the cursor; the
// checker records what it knew where that lookup failed (CompletionProbe) and
// the candidates are read from the checked Program.
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/CompletionInternal.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Server.hpp"
#include "protocol/Json.hpp"
#include "sema/NameLookup.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;

Json Server::Completion(Document& document, const Json& params) {
  const auto& text = document.text;
  const LineIndex lines(text);
  const auto offset = lines.Offset(params.Get("position"), utf8_);
  auto empty = Json::Object()
                   .Set("isIncomplete", Json::Boolean(false))
                   .Set("items", Json::Array());
  if (!offset) {
    return empty;
  }
  const auto lexical = Scan(text, *offset);
  if (lexical.hidden) {
    return empty;  // inside a comment or a text literal
  }
  size_t start = *offset;
  while (start > 0 && IdentifierChar(text[start - 1])) {
    --start;
  }
  size_t end = *offset;
  while (end < text.size() && IdentifierChar(text[end])) {
    ++end;
  }
  const auto prefix = text.substr(start, *offset - start);
  size_t after = end;
  while (after < text.size() && (text[after] == ' ' || text[after] == '\t')) {
    ++after;
  }
  // UA.7: `@m::` annotation slot, answered from the checked program (or
  // last-good base when the incomplete `@m::` failed parsing) without probing.
  if (const auto ann = AnnotationSlot(text, start, end, lexical); ann) {
    const auto* base = Current(document);
    if (interrupted_) {
      return empty;
    }
    if ((!base || !base->program || base->program->m_Units.empty()) &&
        document.base && document.base->program &&
        !document.base->program->m_Units.empty()) {
      base = document.base.get();
    }
    if ((!base || !base->program || base->program->m_Units.empty()) &&
        document.probe_base && document.probe_base->program &&
        !document.probe_base->program->m_Units.empty()) {
      base = document.probe_base.get();
    }
    if (!base || !base->program || base->program->m_Units.empty()) {
      return empty;
    }
    auto items = Json::Array();
    for (auto& candidate :
         AnnotationCandidates(*base->program, *base->program->m_Units.front(),
                              ann->first, ann->second)) {
      auto item =
          Json::Object()
              .Set("label", Json::String(candidate.label))
              .Set("kind", Json::Number(candidate.kind))
              .Set("sortText", Json::String(std::string(1, candidate.group) +
                                            candidate.label))
              .Set("detail", Json::String(candidate.detail));
      if (!candidate.documentation.empty()) {
        item.Set("documentation",
                 Json::Object()
                     .Set("kind", Json::String("markdown"))
                     .Set("value", Json::String(candidate.documentation)));
      }
      items.Push(std::move(item));
    }
    return Json::Object()
        .Set("isIncomplete", Json::Boolean(false))
        .Set("items", std::move(items));
  }
  // IS1 C3: a conformance list / statement interface or `fn S.` method name,
  // answered from the current analysis (no probe: the slot is item-level text
  // the checker skips).
  std::string slot_owner;
  if (const auto slot = lexical.open.empty()
                            ? FindConformanceSlot(text, start, &slot_owner)
                            : ConformanceSlot::kNone;
      slot != ConformanceSlot::kNone) {
    auto* base = Current(document);
    if (!base || !base->program || base->program->m_Units.empty()) {
      return empty;
    }
    auto items = Json::Array();
    for (auto& candidate : ConformanceCandidates(*base, slot, slot_owner)) {
      items.Push(
          Json::Object()
              .Set("label", Json::String(candidate.label))
              .Set("kind", Json::Number(candidate.kind))
              .Set("sortText", Json::String(std::string(1, candidate.group) +
                                            candidate.label))
              .Set("detail", Json::String(candidate.detail)));
    }
    return Json::Object()
        .Set("isIncomplete", Json::Boolean(false))
        .Set("items", std::move(items));
  }
  // Probe analyses (D207): a text that already spells the probe gets scope
  // completion only.
  std::shared_ptr<Analysis> analyzed;
  // D339: the module declaration's name offers top-level keywords only (probe
  // kind None), which the current analysis answers as well; no probe, and the
  // probe base stays this module's.
  const bool has_current = Current(document) != nullptr;
  if (interrupted_) {
    return empty;
  }
  if (has_current && ModuleNameSlot(text, start)) {
    analyzed = document.analysis;
  } else if (text.find(k_ProbeIdentifier) == std::string::npos) {
    // Each probe text with its probe identifier's offset (the recheck's focus,
    // D270): every in-place variant spells it at `start`.
    std::vector<std::pair<std::string, size_t>> texts;
    if (const auto qualifier = TypeSlot(text, start)) {
      if (auto slot = SlotProbeText(text, start, *qualifier)) {
        texts.push_back(std::move(*slot));
      }
    }
    for (auto& candidate : ProbeTexts(text, start, end, lexical)) {
      texts.emplace_back(std::move(candidate), start);
    }
    for (auto& [candidate, focus] : texts) {
      // D256: an earlier miss is let go so this probe may recheck its program;
      // kept only if this probe did not consume it. A base the recheck rejected
      // after committing keeps a half-rechecked program.
      const bool offered = analyzed && analyzed->reusable;
      const std::weak_ptr<Analysis> miss = std::exchange(analyzed, nullptr);
      auto result =
          Probe(document, std::move(candidate), focus);  // on the worker (D212)
      if (interrupted_) {
        return {};
      }
      if (auto kept = miss.lock();
          kept && kept->program && (kept->reusable || !offered)) {
        analyzed = std::move(kept);
      }
      if (!result) {
        continue;  // failed (logged)
      }
      const bool hit = result->index.m_Probe.m_Kind != CompletionProbe::Kind::None;
      if (!analyzed || hit) {
        analyzed = std::move(result);
      }
      if (hit) {
        ++stats_.probe_hits;
        break;
      }
    }
  }
  if (!analyzed || !analyzed->program || analyzed->program->m_Units.empty() ||
      !analyzed->program->m_Structures) {
    analyzed = Current(document) ? document.analysis : nullptr;
    if (interrupted_) {
      return empty;
    }
  }
  // D237: details are spelled by the chosen analysis's own plan; a probe
  // analysis may be the only one (analysis is deferred to idle, and refuse()
  // drops it).
  const PackageSpellingScope spelling(analyzed ? analyzed->spellings : nullptr);
  std::vector<Candidate> candidates;
  const auto auto_imports = [&](const Analysis& chosen, bool types_only) {
    const auto index = CurrentWorkspace();
    if (interrupted_ || !index) {
      return;
    }
    std::string root_module;
    for (const auto& unit : chosen.program->m_Units) {
      if (PathKey(fs::path(unit->m_Source->m_Path)) ==
          PathKey(fs::path(chosen.source->m_Path))) {
        root_module = unit->m_Module.m_Name;
      }
    }
    // Import lines go into the document's own text: its current analysis's
    // imports, else the probe's when they all end before the cursor (a probe
    // text differs only after it).
    const auto* base = Current(document);
    if (interrupted_) {
      return;
    }
    const auto& imports = base ? base->imports : chosen.imports;
    for (const auto& [path, where] : imports) {
      (void)path;
      if (!base && where.m_End > start) {
        return;
      }
    }
    const auto place = FindImportInsertion(text, imports);
    // Modules the document already imports whole -> the name each one binds
    // (its alias, else its last path segment): a symbol there is offered
    // qualified, no import edit.
    std::map<std::string, std::string> bound;
    // A symbol import (`import m::f;`) binds a symbol, not a module: never a
    // qualifier.
    const auto names_symbol = [&](const std::string& path, size_t last) {
      const auto owner = path.substr(0, last), name = path.substr(last + 2);
      return std::any_of(
          index->symbols.begin(), index->symbols.end(), [&](const auto& s) {
            return s.name == name &&
                   ImportModulePath(s.module, s.package_entry) == owner;
          });
    };
    for (const auto& [path, where] : imports) {
      const auto last = path.rfind("::");
      if (last != std::string::npos && names_symbol(path, last)) {
        continue;
      }
      std::string name =
          last == std::string::npos ? path : path.substr(last + 2);
      if (where.m_Start <= where.m_End && where.m_End <= text.size()) {
        const auto line =
            std::string_view(text).substr(where.m_Start, where.m_End - where.m_Start);
        if (const auto as = line.rfind(" as "); as != std::string_view::npos) {
          auto alias = line.substr(as + 4);
          while (!alias.empty() && !IdentifierChar(alias.back())) {
            alias.remove_suffix(1);
          }
          while (!alias.empty() && !IdentifierChar(alias.front())) {
            alias.remove_prefix(1);
          }
          if (!alias.empty()) {
            name = std::string(alias);
          }
        }
      }
      bound.emplace(path, std::move(name));
    }
    std::set<std::string> labels;
    for (const auto& candidate : candidates) {
      labels.insert(candidate.label);
    }
    std::set<std::string> offered;  // import paths
    size_t added = 0;
    for (const auto& symbol : index->symbols) {
      if (added >= kMaxAutoImportItems) {
        break;
      }
      if (!symbol.public_symbol || symbol.module.empty() ||
          symbol.module == root_module || labels.contains(symbol.name) ||
          !StartsWithFolded(symbol.name, prefix)) {
        continue;
      }
      int kind = 0;
      switch (symbol.kind) {  // LSP SymbolKind -> CompletionItemKind
        case 12:
          kind = kFunctionItem;
          break;
        case 23:
          kind = kStructItem;
          break;
        case 10:
          kind = kEnumItem;
          break;
        case 14:
          kind = kConstantItem;
          break;
        case 26:
          kind = kTypeItem;
          break;
        default:
          continue;
      }
      if (types_only && kind != kStructItem && kind != kEnumItem &&
          kind != kTypeItem) {
        continue;
      }
      const auto module = ImportModulePath(symbol.module, symbol.package_entry);
      if (!module) {
        continue;
      }
      const auto path = *module + "::" + symbol.name;
      if (!offered.insert(path).second) {
        continue;
      }
      Candidate candidate{symbol.name,      kind, kAutoImports,
                          "import " + path, {},   {}};
      if (const auto whole = bound.find(*module); whole != bound.end()) {
        candidate.insert = whole->second + "::" + symbol.name;
        candidate.detail = candidate.insert;
      } else {
        candidate.import_line = place.line("import " + path + ';');
        candidate.import_at = place.at;
      }
      candidates.push_back(std::move(candidate));
      ++added;
    }
  };
  if (analyzed && analyzed->program && !analyzed->program->m_Units.empty() &&
      analyzed->program->m_Structures) {
    const auto& probe = analyzed->index.m_Probe;
    candidates = CollectCandidates(*analyzed->program, probe, snippets_,
                                   after >= text.size() || text[after] != '(',
                                   lexical.open.empty());
    // Auto-import (R3c.6, D254): pub top-level workspace symbols of other
    // modules that the scope does not already offer, each adding its `import`
    // line. Unqualified scope and type slots only, once a prefix is typed.
    const bool types_only =
        probe.m_Kind == CompletionProbe::Kind::Type && probe.m_Module.empty();
    if ((probe.m_Kind == CompletionProbe::Kind::Scope || types_only) &&
        !prefix.empty()) {
      auto_imports(*analyzed, types_only);
      if (interrupted_) {
        return empty;
      }
    }
  }
  // Response cap: past max_completion_items, the prefix narrows first, then the
  // list is cut and marked incomplete so the client asks again as the user
  // types.
  bool incomplete = false;
  if (candidates.size() > kMaxCompletionItems) {
    incomplete = true;
    std::stable_partition(candidates.begin(), candidates.end(),
                          [&](const Candidate& item) {
                            return StartsWithFolded(item.label, prefix);
                          });
    candidates.resize(kMaxCompletionItems);
    ++stats_.truncated_responses;
  }
  auto items = Json::Array();
  const LineIndex edit_lines(text);
  for (auto& candidate : candidates) {
    auto item =
        Json::Object()
            .Set("label", Json::String(candidate.label))
            .Set("kind", Json::Number(candidate.kind))
            .Set("sortText", Json::String(std::string(1, candidate.group) +
                                          candidate.label));
    if (!candidate.detail.empty()) {
      item.Set("detail", Json::String(std::move(candidate.detail)));
    }
    if (!candidate.documentation.empty()) {
      item.Set("documentation",
               Json::Object()
                   .Set("kind", Json::String("markdown"))
                   .Set("value", Json::String(candidate.documentation)));
    }
    if (!candidate.snippet.empty()) {
      item.Set("insertText", Json::String(std::move(candidate.snippet)));
      item.Set("insertTextFormat", Json::Number(2));
    } else if (!candidate.insert.empty()) {
      item.Set("filterText", Json::String(candidate.label));
      item.Set("insertText", Json::String(std::move(candidate.insert)));
    }
    if (!candidate.import_line.empty()) {
      const Span at{candidate.import_at, candidate.import_at};
      item.Set("additionalTextEdits",
               Json::Array().Push(
                   Json::Object()
                       .Set("range", edit_lines.Range(at, utf8_))
                       .Set("newText",
                            Json::String(std::move(candidate.import_line)))));
    }
    items.Push(std::move(item));
  }
  return Json::Object()
      .Set("isIncomplete", Json::Boolean(incomplete))
      .Set("items", std::move(items));
}

}  // namespace Agni::lsp
