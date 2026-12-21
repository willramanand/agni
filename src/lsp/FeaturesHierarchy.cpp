// Call hierarchy (history.md#editor-tooling-r3 R3c.6, D254):
// textDocument/prepareCallHierarchy, callHierarchy/incomingCalls and
// callHierarchy/outgoingCalls over the workspace index. An item the client
// sends back is re-resolved from its uri + selectionRange against the index
// (its `data` is never read, Security); a call is any reference site to a
// function or method that lies inside another function's declaration. Results
// are capped at max_call_hierarchy_calls.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/Workspace.hpp"
#include "protocol/Json.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
namespace {
bool Callable(const WorkspaceIndex::Symbol& symbol) {
  return (symbol.kind == 12 || symbol.kind == 6) &&
         symbol.extent.m_End > symbol.extent.m_Start;
}
bool Inside(Span outer, Span inner) {
  return outer.m_Start <= inner.m_Start && inner.m_End <= outer.m_End;
}
// The callable whose declaration holds `span` in `file` (the innermost when
// nested).
std::optional<size_t> Enclosing(const WorkspaceIndex& index, uint32_t file,
                                Span span) {
  std::optional<size_t> best;
  for (size_t i = 0; i < index.symbols.size(); ++i) {
    const auto& symbol = index.symbols[i];
    if (symbol.file != file || !Callable(symbol) ||
        !Inside(symbol.extent, span)) {
      continue;
    }
    if (!best || Inside(index.symbols[*best].extent, symbol.extent)) {
      best = i;
    }
  }
  return best;
}
}  // namespace

Json Server::PrepareCallHierarchy(Document& document, const Json& params) {
  auto* analysis = Current(document);
  if (!analysis) {
    return {};
  }
  const LineIndex here(analysis->source->m_Text);
  const auto offset = here.Offset(params.Get("position"), utf8_);
  if (!offset) {
    return {};
  }
  const auto found = ResolveAt(*analysis, *offset);
  if (!found || found->m_Target.empty() ||
      found->m_Declaration.m_End <= found->m_Declaration.m_Start) {
    return {};
  }
  const auto index = CurrentWorkspace();
  if (!index) {
    return {};
  }
  const auto target_key = PathKey(fs::path(found->m_Target));
  for (const auto& symbol : index->symbols) {
    const auto& file = index->files[symbol.file];
    if (Callable(symbol) && file.key == target_key &&
        symbol.span.m_Start == found->m_Declaration.m_Start &&
        symbol.span.m_End == found->m_Declaration.m_End) {
      const LineIndex lines(*file.text);
      auto uri = PathUri(fs::path(file.path));
      if (auto open = documents_.find(file.key); open != documents_.end()) {
        uri = open->second.uri;
      }
      return Json::Array().Push(
          Json::Object()
              .Set("name", Json::String(symbol.name))
              .Set("kind", Json::Number(symbol.kind))
              .Set("detail", Json::String(symbol.container))
              .Set("uri", Json::String(std::move(uri)))
              .Set("range", lines.Range(symbol.extent, utf8_))
              .Set("selectionRange", lines.Range(symbol.span, utf8_)));
    }
  }
  return {};
}

Json Server::CallHierarchy(const Json& params, bool incoming) {
  auto result = Json::Array();
  const auto* item = params.Get("item");
  const auto path = UriPath(*item->StringAt("uri"));
  const auto index = CurrentWorkspace();
  if (!path || !index) {
    return result;
  }
  // Re-resolve the item: the callable whose name holds selectionRange.start in
  // that file.
  const auto key = PathKey(*path);
  std::optional<uint32_t> file_id;
  for (uint32_t i = 0; i < index->files.size() && !file_id; ++i) {
    if (index->files[i].key == key) {
      file_id = i;
    }
  }
  if (!file_id) {
    return result;
  }
  const auto at = LineIndex(*index->files[*file_id].text)
                      .Offset(item->Get("selectionRange")->Get("start"), utf8_);
  std::optional<size_t> subject;
  for (size_t i = 0; i < index->symbols.size() && at && !subject; ++i) {
    const auto& symbol = index->symbols[i];
    if (Callable(symbol) && symbol.file == *file_id &&
        symbol.span.m_Start <= *at && *at <= symbol.span.m_End) {
      subject = i;
    }
  }
  if (!subject) {
    return result;
  }
  const auto& picked = index->symbols[*subject];
  const auto identity_of = [&](const WorkspaceIndex::Symbol& symbol) {
    return DeclarationIdentity(index->files[symbol.file].key, symbol.span);
  };
  // other symbol index -> call sites (file, span); sorted for a stable answer.
  std::map<size_t, std::vector<WorkspaceIndex::Site>> calls;
  if (incoming) {
    if (const auto* sites = index->Sites(identity_of(picked))) {
      for (const auto& site : *sites) {
        if (site.declaration) {
          continue;
        }
        if (const auto caller = Enclosing(*index, site.file, site.span)) {
          calls[*caller].push_back(site);
        }
      }
    }
  } else {
    std::unordered_map<std::string, size_t> callables;
    for (size_t i = 0; i < index->symbols.size(); ++i) {
      if (Callable(index->symbols[i])) {
        callables.emplace(identity_of(index->symbols[i]), i);
      }
    }
    for (const auto& [identity, sites] : index->references) {
      const auto callee = callables.find(identity);
      if (callee == callables.end()) {
        continue;
      }
      for (const auto& site : sites) {
        if (!site.declaration && site.file == picked.file &&
            Inside(picked.extent, site.span) &&
            Enclosing(*index, site.file, site.span) == subject) {
          calls[callee->second].push_back(site);
        }
      }
    }
  }
  if (calls.size() > kMaxCallHierarchyCalls) {
    ++stats_.truncated_responses;
    ShowMessage(2, std::string(incoming ? "callHierarchy/incomingCalls"
                                        : "callHierarchy/outgoingCalls") +
                       ": " + std::to_string(calls.size()) +
                       " results, showing the first " +
                       std::to_string(kMaxCallHierarchyCalls));
  }
  std::map<uint32_t, std::unique_ptr<LineIndex>> lines;
  const auto lines_of = [&](uint32_t file) -> const LineIndex& {
    auto& slot = lines[file];
    if (!slot) {
      slot = std::make_unique<LineIndex>(*index->files[file].text);
    }
    return *slot;
  };
  size_t emitted = 0;
  for (auto& [other, sites] : calls) {
    if (emitted++ >= kMaxCallHierarchyCalls) {
      break;
    }
    const auto& symbol = index->symbols[other];
    const auto& file = index->files[symbol.file];
    auto uri = PathUri(fs::path(file.path));
    if (auto open = documents_.find(file.key); open != documents_.end()) {
      uri = open->second.uri;
    }
    const auto& symbol_lines = lines_of(symbol.file);
    auto entry =
        Json::Object()
            .Set("name", Json::String(symbol.name))
            .Set("kind", Json::Number(symbol.kind))
            .Set("detail", Json::String(symbol.container))
            .Set("uri", Json::String(std::move(uri)))
            .Set("range", symbol_lines.Range(symbol.extent, utf8_))
            .Set("selectionRange", symbol_lines.Range(symbol.span, utf8_));
    std::sort(sites.begin(), sites.end());
    auto ranges = Json::Array();
    for (const auto& site : sites) {
      ranges.Push(lines_of(site.file).Range(site.span, utf8_));
    }
    result.Push(Json::Object()
                    .Set(incoming ? "from" : "to", std::move(entry))
                    .Set("fromRanges", std::move(ranges)));
  }
  return result;
}
}  // namespace Agni::lsp
