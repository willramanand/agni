#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "diagnostic_render.hpp"
#include "integrations/veyl/cache.h"
#include "lsp/positions.h"
#include "lsp/project_navigation.h"
#include "platform/files.h"
#include "protocol/Json.hpp"
#include "source/span.h"

namespace crux::lsp {
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;
namespace {
std::optional<Span> VeylSpan(const Json& site) {
  auto first = site.IntegerAt("start");
  auto last = site.IntegerAt("end");
  if (!first || !last || *first < 0 || *last <= *first) {
    return {};
  }
  return Span{static_cast<size_t>(*first), static_cast<size_t>(*last)};
}

// Clients can present CRLF files with LF-only line endings. The LSP position
// remains the same, but indexed byte spans must refer to the original buffer.
bool SameLines(std::string_view left, std::string_view right) {
  const auto take = [](std::string_view& text) {
    if (text.starts_with("\r\n")) {
      text.remove_prefix(1);
    }
    char c = text.front();
    text.remove_prefix(1);
    return c;
  };
  while (!left.empty() && !right.empty()) {
    if (take(left) != take(right)) {
      return false;
    }
  }
  return left.empty() && right.empty();
}

struct IndexedFile {
  std::string uri, text;
  Json version;
  std::set<std::pair<size_t, size_t>> spans;
};
std::optional<Json> Query(const fs::path& index, const NavigationQuery& query) {
  const auto& params = query.params;
  const auto kind = query.kind;
  const auto utf8 = query.utf8;
  const auto document_changes = query.document_changes;
  const bool rename =
      kind == NavigationKind::kRename || kind == NavigationKind::kPrepareRename;
  const auto reject = [&](const char* why) -> std::optional<Json> {
    if (rename) {
      query.refuse(std::string("cannot rename Veyl declaration: ") + why);
      return Json{};
    }
    return std::nullopt;
  };
  const auto index_read = ReadBounded(index, 16 * size_t{1024} * 1024);
  if (index_read.status != BoundedRead::kOk) {
    return reject("index unavailable, run agni check");
  }
  auto parsed = TryParseJson(index_read.text);
  if (!parsed.m_Value) {
    return reject("index unavailable, run agni check");
  }
  auto& data = *parsed.m_Value;
  const auto* symbols = data.Get("symbols");
  const auto* hashes = data.Get("sha256");
  if (data.IntegerAt("format") != 1 || !symbols || !symbols->IsArray() ||
      !hashes) {
    return std::nullopt;
  }
  const auto saved_read = ReadBounded(query.path, 16 * size_t{1024} * 1024);
  if (saved_read.status != BoundedRead::kOk) {
    return reject("index unavailable, run agni check");
  }
  const auto& saved = saved_read.text;
  if (!SameLines(saved, query.text)) {
    return std::nullopt;
  }
  const LineIndex lines(saved);
  const auto cursor = lines.Offset(params.Get("position"), utf8);
  if (!cursor) {
    return std::nullopt;
  }
  const Json* match = nullptr;
  Span hit;
  for (const auto& symbol : symbols->Items()) {
    const auto test = [&](const Json& site) {
      auto span = VeylSpan(site);
      auto file = site.StringAt("file");
      if (file && span && *cursor >= span->start && *cursor <= span->end &&
          PathKey(*file) == query.key) {
        match = &symbol;
        hit = *span;
      }
    };
    test(symbol);
    if (const auto* uses = symbol.Get("uses")) {
      for (const auto& use : uses->Items()) {
        test(use);
      }
    }
    if (match) {
      break;
    }
  }
  if (!match) {
    return std::nullopt;
  }
  const auto* name = match->StringAt("name");
  const auto* detail = match->StringAt("detail");
  const auto* qualified = match->StringAt("qualified");
  const auto* uses = match->Get("uses");
  if (!name || !detail || !qualified || !uses || !uses->IsArray()) {
    return reject("invalid index");
  }
  const auto* next = params.StringAt("newName");
  if (next && *name != *next) {
    const auto sibling =
        qualified->substr(0, qualified->rfind('.') + 1) + *next;
    for (const auto& symbol : symbols->Items()) {
      if (auto other = symbol.StringAt("qualified");
          other && *other == sibling) {
        return reject("a sibling already has this name");
      }
    }
  }

  // Index paths are project data. Check containment, workspace editability
  // and the exact bytes of each participant, including any unsaved Agni
  // document.
  const auto cache = index.parent_path().parent_path().parent_path();
  const auto root = cache.parent_path().parent_path();
  std::map<std::string, IndexedFile> files;
  Json definition;
  const auto* context = params.Get("context");
  const bool include = context && context->Get("includeDeclaration") &&
                       context->Get("includeDeclaration")->AsBoolean();
  const auto collect = [&](const Json& site, bool declaration) {
    auto path = site.StringAt("file");
    auto span = VeylSpan(site);
    if (!path || !span || !fs::path(*path).is_absolute()) {
      return false;
    }
    std::error_code ec;
    const auto file = fs::canonical(*path, ec);
    if (ec) {
      return false;
    }
    const auto relative = file.lexically_relative(root);
    if (relative.empty() || *relative.begin() == ".." ||
        (file.extension() != ".agni" && file.extension() != ".uix")) {
      return false;
    }
    if (*relative.begin() == ".agni") {
      return !declaration;  // never rewrite a generated wrapper
    }
    const auto key = PathKey(file);
    if (rename && !query.editable(key)) {
      return false;
    }
    auto [it, fresh] = files.try_emplace(key);
    auto& entry = it->second;
    if (fresh) {
      auto file_read = ReadBounded(file, 16 * size_t{1024} * 1024);
      if (file_read.status != BoundedRead::kOk) {
        return false;
      }
      if (auto open = query.open(key)) {
        entry.text = std::move(file_read.text);
        if (!SameLines(entry.text, open->text)) {
          return false;
        }
        entry.uri = open->uri;
        entry.version = Json::Number(open->version);
      } else {
        entry.text = std::move(file_read.text);
        entry.uri = PathUri(file);
      }
      const auto* hash = hashes->StringAt(*path);
      if (!hash || sha256_hex(entry.text) != *hash) {
        return false;
      }
    }
    if (span->end > entry.text.size() ||
        entry.text.compare(span->start, span->end - span->start, *name) != 0) {
      return false;
    }
    if (declaration) {
      definition =
          Json::Object()
              .Set("uri", Json::String(entry.uri))
              .Set("range", LineIndex(entry.text).Range(*span, utf8));
    }
    if (!declaration || include || rename) {
      entry.spans.emplace(span->start, span->end);
    }
    return true;
  };
  if (!collect(*match, true)) {
    return reject("source changed or outside the workspace, run agni check");
  }
  for (const auto& site : uses->Items()) {
    if (!collect(site, false)) {
      return reject(
          "reference changed or outside the workspace, run agni check");
    }
  }
  if (kind == NavigationKind::kDefinition) {
    return definition;
  }
  if (kind == NavigationKind::kHover) {
    return Json::Object()
        .Set("range", lines.Range(hit, utf8))
        .Set("contents",
             Json::Object()
                 .Set("kind", Json::String("plaintext"))
                 .Set("value", Json::String(*qualified + "\n" + *detail)));
  }
  if (kind == NavigationKind::kPrepareRename) {
    return Json::Object()
        .Set("range", lines.Range(hit, utf8))
        .Set("placeholder", Json::String(*name));
  }
  auto results = Json::Array();
  auto by_uri = Json::Object();
  for (const auto& [key, entry] : files) {
    const LineIndex source(entry.text);
    auto edits = Json::Array();
    for (const auto& [start, end] : entry.spans) {
      auto range = source.Range({start, end}, utf8);
      if (!rename) {
        results.Push(Json::Object()
                         .Set("uri", Json::String(entry.uri))
                         .Set("range", std::move(range)));
      } else if (next) {
        edits.Push(Json::Object()
                       .Set("range", std::move(range))
                       .Set("newText", Json::String(*next)));
      }
    }
    if (rename && document_changes) {
      results.Push(
          Json::Object()
              .Set("textDocument", Json::Object()
                                       .Set("uri", Json::String(entry.uri))
                                       .Set("version", entry.version))
              .Set("edits", std::move(edits)));
    } else if (rename) {
      by_uri.Set(entry.uri, std::move(edits));
    }
  }
  if (!rename) {
    return results;
  }
  return document_changes
             ? Json::Object().Set("documentChanges", std::move(results))
             : Json::Object().Set("changes", std::move(by_uri));
}
}  // namespace

std::expected<std::optional<ProjectNavigation>, project::Error>
TryLoadProjectNavigation(project::Graph& graph,
                         const std::function<void(const fs::path&)>& watch) {
  auto index = project::TryAttachProjectCache(graph, watch);
  if (!index) {
    return std::unexpected(index.error());
  }
  if (index->empty()) {
    return std::optional<ProjectNavigation>{std::nullopt};
  }
  return std::optional<ProjectNavigation>{
      ProjectNavigation{std::move(*index), Query}};
}

// Wave R6: remove once cli/lsp switch to Try*
std::optional<ProjectNavigation> LoadProjectNavigation(
    project::Graph& graph, const std::function<void(const fs::path&)>& watch) {
  auto result = TryLoadProjectNavigation(graph, watch);
  if (!result) {
    if (result.error().code.empty()) {
      throw std::runtime_error(result.error().what());
    }
    throw result.error();
  }
  return std::move(*result);
}
}  // namespace crux::lsp
