// textDocument/prepareRename and textDocument/rename
// (history.md#editor-tooling-r3 R3c.4, D214, D250): the site set is the one
// textDocument/references answers (D247); a rename refuses keywords,
// non-identifiers, names already spelled in an affected scope and declarations
// outside the workspace folders, and answers versioned documentChanges
// (`changes` for a client without workspaceEdit.documentChanges). Builtin type
// names are refused as new names.
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ProjectNavigation.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "lsp/Workspace.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
namespace {
std::string Spelled(const std::string& text, Span span) {
  return span.m_End <= text.size() && span.m_Start < span.m_End
             ? text.substr(span.m_Start, span.m_End - span.m_Start)
             : std::string{};
}
bool Blank(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
bool Word(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' ||
         static_cast<unsigned char>(c) >= 0x80;
}
// Comments and text literals come from one lexer-order scan per text per
// request (text_scan.hpp, c-debt-batch3: was a forward scan from byte 0 per
// probe, O(sites x n)): block comments do not nest, `\` escapes in text, char
// literals ('"') are skipped, so a `/*` inside a line comment or a text (`//
// src/*.agni`) opens nothing (batch 19 review). The last token starting at or
// before `at`, or null.
const ScanToken* TokenFrom(const TextScan& scan, size_t at) {
  auto after = std::partition_point(
      scan.tokens.begin(), scan.tokens.end(),
      [&](const ScanToken& token) { return token.span.m_Start <= at; });
  return after == scan.tokens.begin() ? nullptr : &*--after;
}
// `at` sits inside a `//` comment, a `/* */` comment or a text literal (batch
// 18 review:
// `// see import\nm::name()` is no symbol import).
bool InComment(const TextScan& scan, size_t at) {
  const auto* token = at == 0 ? nullptr : TokenFrom(scan, at - 1);
  return token &&
         (at < token->span.m_End ||
          (token->kind == ScanToken::kLineComment && at == token->span.m_End));
}
// The start of the `//` or `/* */` comment holding byte `at`, or npos (code or
// a text literal).
size_t CommentHolding(const TextScan& scan, size_t at) {
  const auto* token = TokenFrom(scan, at);
  return token && token->kind != ScanToken::kString && at < token->span.m_End
             ? token->span.m_Start
             : std::string::npos;
}
// `m::name`: the site's own qualifier picks its module, so the bare new name
// cannot capture it. A symbol import (`import m::name;`) binds `name` in the
// module, so it stays a collision unless an alias (`as other`) binds another
// name.
bool Qualified(const std::string& text, const TextScan& scan, Span span) {
  // Blanks and comments before `at` (c-debt-batch2: `import a /*x*/ ::b`),
  // stepping to the comment's start. Lexer-order scan, so `// see a */` +
  // newline is a line comment (c-debt-batch3), not the end of a block comment.
  const auto skip_back = [&](size_t& at) {
    while (true) {
      while (at > 0 && Blank(text[at - 1])) {
        --at;
      }
      const auto open =
          at == 0 ? std::string::npos : CommentHolding(scan, at - 1);
      if (open == std::string::npos) {
        return;
      }
      at = open;
    }
  };
  auto at = std::min(span.m_Start, text.size());
  skip_back(at);
  if (at < 2 || text[at - 1] != ':' || text[at - 2] != ':') {
    return false;
  }
  // Walk the path back token by token (`seg :: seg :: `), then the one word
  // before it must be the `import` keyword. A char walk over words / blanks
  // crossed lines and comments, so
  // `// helpers\nimport m::name;` hid the import (batch 17 review).
  auto from = at;
  while (true) {
    from -= 2;  // the `::`
    skip_back(from);
    const auto end = from;
    while (from > 0 && Word(text[from - 1])) {
      --from;
    }
    if (from == end) {
      return true;  // `::` without a segment before it
    }
    skip_back(from);
    if (from < 2 || text[from - 1] != ':' || text[from - 2] != ':') {
      break;
    }
  }
  auto keyword = from;
  while (keyword > 0 && Word(text[keyword - 1])) {
    --keyword;
  }
  if (from - keyword != 6 || text.compare(keyword, 6, "import") != 0 ||
      InComment(scan, keyword)) {
    return true;
  }
  auto after = std::min(span.m_End, text.size());
  while (after < text.size() && Blank(text[after])) {
    ++after;
  }
  return text.compare(after, 2, "as") == 0 && after + 2 < text.size() &&
         !Word(text[after + 2]);
}
bool Under(const std::string& key, const std::string& folder) {
  return key.starts_with(folder) &&
         (key.size() == folder.size() || key[folder.size()] == '/' ||
          folder.ends_with('/'));
}
}  // namespace
// Edits only target open documents or files under the workspace folders
// ("Security").
bool Server::Editable(const std::string& key) const {
  if (documents_.contains(key)) {
    return true;
  }
  return std::any_of(
      folders_.begin(), folders_.end(),
      [&](const fs::path& folder) { return Under(key, PathKey(folder)); });
}
// The declaration (or alias binding) under the cursor, or `failure` set with
// why not.
std::optional<Server::RenameTarget> Server::FindRenameTarget(
    Document& document, const Json& params) {
  const auto refuse = [&](std::string why) -> std::optional<RenameTarget> {
    failure_.emplace(kRequestFailed, "cannot rename: " + std::move(why));
    return std::nullopt;
  };
  if (!Current(document)) {
    if (interrupted_) {
      return std::nullopt;
    }
    return refuse("the document has no analysis");
  }
  RenameTarget renamed;
  renamed.analysis =
      document.analysis;  // held: waiting for the index may install another
  const auto& analysis = *renamed.analysis;
  const LineIndex lines(analysis.source->m_Text);
  const auto offset = lines.Offset(params.Get("position"), utf8_);
  if (!offset) {
    return refuse("the position is outside the document");
  }
  const auto found = ResolveAt(*renamed.analysis, *offset);
  if (!found || found->m_Target.empty() ||
      found->m_Declaration.m_End <= found->m_Declaration.m_Start) {
    return refuse("no symbol at this position");
  }
  renamed.found = *found;
  renamed.name = Spelled(analysis.source->m_Text, found->m_Span);
  std::string declared;
  if (const auto* text = UnitText(analysis, found->m_Target)) {
    declared = Spelled(*text, found->m_Declaration);
  }
  if (declared.empty()) {
    return refuse("the declaration's source is not loaded");
  }
  // An `as` alias spells the declaration under another name: renaming it
  // renames only the alias binding and its uses in this module (D214). Only an
  // importable item can be bound under another name. The declaration span
  // should be exactly the name bytes; when it is not (a resolver fallback to
  // the whole item), the spelling comparison says nothing, so refuse rather
  // than edit the wrong set of sites.
  const auto kind = found->m_Kind;
  const bool aliasable =
      kind != SymbolReference::Kind::Local && kind != SymbolReference::Kind::Field &&
      kind != SymbolReference::Kind::Variant && kind != SymbolReference::Kind::Method;
  if (kind != SymbolReference::Kind::Module && !ValidIdentifier(declared)) {
    return refuse("the declaration of '" + renamed.name + "' is not located");
  }
  if (!aliasable && renamed.name != declared) {
    return refuse("the declaration of '" + renamed.name + "' is spelled '" +
                  declared + "'");
  }
  renamed.alias = renamed.name != declared;
  if (!renamed.alias && kind == SymbolReference::Kind::Module) {
    return refuse("modules are renamed by moving their file");
  }
  if (!ValidIdentifier(renamed.name)) {
    return refuse("'" + renamed.name + "' is not an identifier");
  }
  if (!renamed.alias && !Editable(PathKey(fs::path(found->m_Target)))) {
    return refuse("'" + declared +
                  "' is declared outside the workspace folders");
  }
  return renamed;
}
Json Server::PrepareRename(Document& document, const Json& params) {
  if (auto ui =
          ProjectRequest(document, params, NavigationKind::kPrepareRename)) {
    return std::move(*ui);
  }
  const auto renamed = FindRenameTarget(document, params);
  if (!renamed) {
    return {};
  }
  const LineIndex lines(renamed->analysis->source->m_Text);
  return Json::Object()
      .Set("range", lines.Range(renamed->found.m_Span, utf8_))
      .Set("placeholder", Json::String(renamed->name));
}
// D214 / D250: every site spelled like the renamed name, after the collision
// check over every affected file (each file holding an edited site; for a
// local, its item only).
Json Server::Rename(Document& document, const Json& params) {
  const auto& name = *params.StringAt("newName");
  const auto refuse = [&](std::string why) -> Json {
    failure_.emplace(kRequestFailed, "cannot rename: " + std::move(why));
    return {};
  };
  if (ReservedWord(name)) {
    return refuse("'" + name + "' is a keyword");
  }
  if (!ValidIdentifier(name)) {
    return refuse("'" + name + "' is not an identifier");
  }
  if (IsBuiltinTypeName(name)) {
    return refuse("'" + name + "' is a builtin type name");
  }
  if (auto ui = ProjectRequest(document, params, NavigationKind::kRename)) {
    return std::move(*ui);
  }
  const auto renamed = FindRenameTarget(document, params);
  if (!renamed) {
    return {};
  }
  const auto& analysis = *renamed->analysis;
  const auto& found = renamed->found;
  const auto index = CurrentWorkspace();
  if (interrupted_) {
    return {};
  }
  // c-debt-batch5 nit BUG (D-C111): a file whose load failed (E0003 misplaced
  // import, a syntax error) has no uses in the workspace index, so a rename
  // edited only the other files and broke it silently. Refuse rather than apply
  // a partial site set: the document itself or, for a declaration, any such
  // file that spells the name. Other errors keep the file indexed and do not
  // block a rename.
  if (index) {
    const bool everywhere =
        found.m_Kind != SymbolReference::Kind::Local && !renamed->alias;
    for (const auto& file : index->degraded) {
      const bool mentions =
          !file.text || file.text->find(renamed->name) != std::string::npos;
      if (file.key == document.key || (everywhere && mentions)) {
        return refuse("'" + file.path +
                      "' has errors that hide its uses; fix them first");
      }
    }
  }
  auto sites = DeclarationSites(analysis, found, true, index.get());
  const auto own_key = document.key;
  std::erase_if(sites, [&](const Site& site) {
    // Alias: its binding + uses in this file. Declaration: every site spelled
    // like it (alias spellings keep their alias).
    return (renamed->alias && site.key != own_key) ||
           Spelled(*site.text, site.span) != renamed->name;
  });
  if (sites.empty()) {
    return refuse("no site of '" + renamed->name + "' found");
  }
  if (sites.size() > kMaxRenameEdits) {
    return refuse(std::to_string(sites.size()) + " edits exceed the limit of " +
                  std::to_string(kMaxRenameEdits));
  }
  for (const auto& site : sites) {
    if (!Editable(site.key)) {
      return refuse("'" + site.path + "' is outside the workspace folders");
    }
  }
  if (name == renamed->name) {
    return document_changes_
               ? Json::Object().Set("documentChanges", Json::Array())
               : Json::Object().Set("changes", Json::Object());
  }
  // Collision (D250): another declaration's site spelled `name` in an affected
  // file. A local only looks inside its own item (from the item's start to the
  // next item's start).
  std::unordered_set<std::string> affected;
  for (const auto& site : sites) {
    affected.insert(site.key);
  }
  std::optional<Span> scope;
  const Unit* own_unit = nullptr;
  if (found.m_Kind == SymbolReference::Kind::Local && analysis.program) {
    // The document's own unit (not necessarily units[0], e.g. under a package
    // entry).
    for (const auto& unit : analysis.program->m_Units) {
      if (unit->m_Source->m_Path == analysis.source->m_Path) {
        own_unit = unit.get();
        break;
      }
    }
  }
  if (found.m_Kind == SymbolReference::Kind::Local) {
    static const Module
        kNone;  // unit not found: the whole document is the item
    const auto& module = own_unit ? own_unit->m_Module : kNone;
    std::vector<size_t> starts;
    starts.reserve(module.m_Functions.size());
    for (const auto& function :
         module.m_Functions) {  // methods `fn T.m` included
      starts.push_back(function.m_Span.m_Start);
    }
    for (const auto& structure : module.m_Structures) {
      starts.push_back(structure.m_Span.m_Start);
    }
    for (const auto& enumeration : module.m_Enumerations) {
      starts.push_back(enumeration.m_Span.m_Start);
    }
    for (const auto& constant : module.m_Constants) {
      starts.push_back(constant.m_Span.m_Start);
    }
    for (const auto& alias : module.m_Aliases) {
      starts.push_back(alias.m_Span.m_Start);
    }
    for (const auto& global : module.m_Globals) {
      starts.push_back(global.m_Span.m_Start);
    }
    std::sort(starts.begin(), starts.end());
    Span item{0, analysis.source->m_Text.size()};
    for (const auto start : starts) {
      if (start <= found.m_Declaration.m_Start) {
        item.m_Start = start;
      } else {
        item.m_End = start;
        break;
      }
    }
    scope = item;
    affected = {own_key};
  }
  const auto target_key = PathKey(fs::path(found.m_Target));
  const auto identity = DeclarationIdentity(target_key, found.m_Declaration);
  std::unordered_map<std::string, std::string> keys;
  const auto key_of = [&](const std::string& path) -> const std::string& {
    auto known = keys.find(path);
    if (known == keys.end()) {
      known = keys.emplace(path, PathKey(fs::path(path))).first;
    }
    return known->second;
  };
  const auto in_scope = [&](const std::string& key, Span span) {
    return affected.contains(key) &&
           (!scope || (span.m_Start >= scope->m_Start && span.m_End <= scope->m_End));
  };
  const auto collides = [&](const std::string& where) {
    return refuse("'" + name + "' already names another symbol in " + where);
  };
  // One comment / text scan per file per request (c-debt-batch3), built on the
  // first site.
  std::unordered_map<const std::string*, TextScan> scans;
  const auto qualified_site = [&](const std::string& text, Span span) {
    auto found = scans.find(&text);
    if (found == scans.end()) {
      found = scans.emplace(&text, ScanText(text)).first;
    }
    // A truncated scan reads past-cut comments as code (is1-c3 review): not
    // qualified, so the site counts as a collision and the rename refuses.
    return !found->second.truncated && Qualified(text, found->second, span);
  };
  for (const auto& reference : analysis.index.m_References) {
    const auto& key = key_of(reference.m_File);
    if (!in_scope(key, reference.m_Span) || reference.m_Target.empty()) {
      continue;
    }
    if (key_of(reference.m_Target) == target_key &&
        reference.m_Declaration.m_Start == found.m_Declaration.m_Start &&
        reference.m_Declaration.m_End == found.m_Declaration.m_End) {
      continue;  // the renamed symbol itself
    }
    const auto* text = UnitText(analysis, reference.m_File);
    // D374: a qualified site resolving into another file than the renamed
    // symbol's keeps its meaning after the rename; same-file targets still
    // collide (two decls one module).
    if (text && Spelled(*text, reference.m_Span) == name &&
        !(key_of(reference.m_Target) != target_key &&
          qualified_site(*text, reference.m_Span))) {
      return collides(reference.m_File);
    }
  }
  if (index && !scope) {
    for (const auto& [other, others] : index->references) {
      if (other == identity) {
        continue;
      }
      const bool elsewhere = other.substr(0, other.rfind('#')) != target_key;
      for (const auto& site : others) {
        const auto& file = index->files[site.file];
        if (in_scope(file.key, site.span) &&
            Spelled(*file.text, site.span) == name &&
            !(elsewhere && qualified_site(*file.text, site.span))) {
          return collides(file.path);
        }
      }
    }
  }
  // Versioned documentChanges: open documents carry their version, other files
  // null. A client without workspaceEdit.documentChanges gets the unversioned
  // `changes` map (uri -> edits).
  auto changes = Json::Array();
  auto by_uri = Json::Object();
  LineIndex* lines = nullptr;
  std::unique_ptr<LineIndex> owned;
  Json edits;
  std::string current_key;
  const auto flush = [&](const Site& last) {
    auto uri = PathUri(fs::path(last.path));
    Json version;
    if (auto open = documents_.find(last.key); open != documents_.end()) {
      uri = open->second.uri;
      version = Json::Number(open->second.version);
    }
    if (!document_changes_) {
      by_uri.Set(std::move(uri), std::move(edits));
      return;
    }
    changes.Push(
        Json::Object()
            .Set("textDocument", Json::Object()
                                     .Set("uri", Json::String(std::move(uri)))
                                     .Set("version", std::move(version)))
            .Set("edits", std::move(edits)));
  };
  for (size_t i = 0; i < sites.size(); ++i) {
    const auto& site = sites[i];
    if (site.key != current_key) {
      if (i) {
        flush(sites[i - 1]);
      }
      current_key = site.key;
      owned = std::make_unique<LineIndex>(*site.text);
      lines = owned.get();
      edits = Json::Array();
    }
    edits.Push(Json::Object()
                   .Set("range", lines->Range(site.span, utf8_))
                   .Set("newText", Json::String(name)));
  }
  flush(sites.back());
  if (document_changes_) {
    auto result = Json::Object();
    result.Set("documentChanges", std::move(changes));
    return result;
  }
  auto result = Json::Object();
  result.Set("changes", std::move(by_uri));
  return result;
}
}  // namespace Agni::lsp
