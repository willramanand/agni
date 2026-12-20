#include "integrations/veyl/symbol_index.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "diagnostic_render.hpp"
#include "diagnostics/stop.h"
#include "package/package_graph.h"
#include "platform/files.h"
#include "protocol/Json.hpp"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/lexer.h"
#include "syntax/token.h"

namespace crux::project {
namespace fs = std::filesystem;
namespace {
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;
using Names = std::map<std::string, std::string>;
using Position = std::tuple<std::string, size_t, size_t>;

std::string MemberName(std::string_view owner, std::string_view name) {
  std::string result;
  result.reserve(owner.size() + 1 + name.size());
  result.append(owner).append(".").append(name);
  return result;
}

std::string Value(const Json& node, std::string_view name) {
  const auto* text = node.StringAt(name);
  return text ? *text : "";
}
const std::vector<Json>& List(const Json& node, std::string_view name) {
  static const std::vector<Json> kEmpty;
  const auto* array = node.Get(name);
  return array && array->IsArray() ? array->Items() : kEmpty;
}
std::string Leaf(const std::string& name) {
  return name.substr(name.rfind('.') + 1);
}
void BindUnique(Names& names, const std::string& key, const std::string& name) {
  auto [it, fresh] = names.emplace(key, name);
  if (!fresh && it->second != name) {
    it->second.clear();
  }
}
std::string FindName(const Names& names, const std::string& key) {
  const auto it = names.find(key);
  return it == names.end() ? "" : it->second;
}
std::string TypeLabel(const Json& node) {
  auto ty = Value(node, "type");
  auto row = Value(node, "row");
  if (!row.empty()) {
    ty += "<" + row + ">";
  }
  if (auto* optional = node.Get("optional");
      optional && optional->AsBoolean()) {
    ty += '?';
  }
  return ty;
}
Json Location(const Position& position) {
  const auto& [file, start, end] = position;
  auto result = Json::Object();
  result.Set("file", Json::String(file));
  result.Set("start", Json::Number(static_cast<int64_t>(start)));
  result.Set("end", Json::Number(static_cast<int64_t>(end)));
  return result;
}

struct Symbol {
  std::string kind, detail, type;
  Position definition;
  std::set<Position> uses;
};

bool Letter(char c) {
  return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || c == '_';
}

// UIX uses XML comments and markup text in addition to expression comments.
// Keep byte positions in the original buffer, never a normalized copy.
std::vector<Token> UixTokens(std::string_view text) {
  std::vector<Token> result;
  bool markup = false, tag = false, control = false;
  size_t expr = 0;
  for (size_t i = 0; i < text.size();) {
    const auto start = i;
    const char c = text[i++];
    const auto rest = text.substr(start);
    if (rest.starts_with("<!--") || rest.starts_with("/*") ||
        rest.starts_with("//")) {
      const std::string_view end = c == '<'         ? "-->"
                                   : text[i] == '*' ? "*/"
                                                    : "\n";
      const auto pos = text.find(end, i + 1);
      if (pos == std::string_view::npos) {
        break;
      }
      i = pos + end.size();
      continue;
    }
    if (markup && !tag && !expr && !control && c != '@' && c != '<' &&
        c != '{' && c != '}') {
      continue;
    }
    if (c == '"' || c == '\'') {
      while (i < text.size()) {
        char next = text[i++];
        if (next == c) {
          break;
        }
        if (next == '\\' && i < text.size()) {
          ++i;
        }
      }
      result.push_back({"", {start, i}, Token::kText});
      continue;
    }
    if (c == '<' && expr == 0 && !control &&
        (markup || start == 0 ||
         std::string_view(" \t\r\n}").find(text[start - 1]) !=
             std::string_view::npos)) {
      markup = tag = true;
    }
    if (markup && !tag && !expr) {
      if (c == '@') {
        control = true;
      }
      if (!control && c != '{' && c != '}') {
        continue;
      }
    }
    if (c == '>' && !expr) {
      tag = false;
    }
    if (c == '{') {
      if (control) {
        control = false;
      } else {
        ++expr;
      }
    }
    if (c == '}' && expr) {
      --expr;
    }
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
      continue;
    }
    if (Letter(c)) {
      while (i < text.size() &&
             (Letter(text[i]) || (text[i] >= '0' && text[i] <= '9'))) {
        ++i;
      }
    }
    result.push_back({std::string(text.substr(start, i - start)),
                      {start, i},
                      Letter(c) ? Token::kWord : Token::kSymbol});
  }
  return result;
}

struct File {
  std::string path, text, unit;
  std::vector<Token> tokens;
  const std::string& Word(size_t index) const {
    static const std::string kEmpty;
    return index < tokens.size() ? tokens[index].text : kEmpty;
  }
  Position At(size_t index, size_t offset = 0) const {
    const auto span = tokens[index].span;
    return {path, span.start + offset, span.end};
  }
  std::string DeclaredUnit() const {
    for (size_t i = 0; i + 2 < tokens.size(); ++i) {
      if (Word(i) == "@" &&
          (Word(i + 1) == "component" || Word(i + 1) == "module")) {
        std::string name = Word(i + 2);
        for (i += 3; Word(i) == "."; i += 2) {
          name += "." + Word(i + 1);
        }
        return name;
      }
    }
    return {};
  }
  std::optional<Position> Locate(const Json& decl,
                                 const std::string& name) const {
    const auto start = decl.IntegerAt("start").value_or(-1);
    const auto end = decl.IntegerAt("end").value_or(-1);
    if (start < 0 || end <= start || static_cast<uint64_t>(end) > text.size()) {
      return {};
    }
    auto token = std::lower_bound(
        tokens.begin(), tokens.end(), static_cast<size_t>(start),
        [](const Token& item, size_t byte) { return item.span.start < byte; });
    for (; token != tokens.end() && token->span.end <= static_cast<size_t>(end);
         ++token) {
      if (token->kind == Token::kWord && token->text == name) {
        return Position{path, token->span.start, token->span.end};
      }
    }
    return {};
  }
};

std::expected<std::string, std::string> ReadFileText(const fs::path& path) {
  auto read = ReadBounded(path, size_t{256} * 1024 * 1024);
  if (read.status != BoundedRead::kOk) {
    return std::unexpected("cannot read file: " + path.string());
  }
  return std::move(read.text);
}

struct Index {
  const Package& owner;
  std::string_view module_name;
  std::map<std::string, File> files;
  std::map<std::string, Symbol> symbols;
  Names modules, components, types, wrappers, native_modules;
  std::vector<std::string> uix;
  Index(const Package& package, std::string_view module)
      : owner(package), module_name(module) {}

  std::expected<File*, std::string> OpenFile(const fs::path& path) {
    std::error_code ec;
    auto key_path = fs::canonical(path, ec);
    if (ec) {
      return std::unexpected("cannot resolve file: " + path.string());
    }
    auto key = key_path.string();
    auto [it, added] = files.try_emplace(key);
    auto& doc = it->second;
    if (!added) {
      return &doc;
    }
    doc.path = key;
    auto text = ReadFileText(path);
    if (!text) return std::unexpected(text.error());
    doc.text = std::move(*text);
    if (path.extension() == ".uix") {
      doc.tokens = UixTokens(doc.text);
      doc.unit = doc.DeclaredUnit();
      if (!doc.unit.empty()) {
        BindUnique(modules, doc.unit, key);
      }
      uix.push_back(key);
    } else {
      Source source{key, std::move(doc.text), {}};
      // Wave R6: replace when platform callers use Try*
      try {
        doc.tokens = Lex(source);
      } catch (const Stop&) {
        // A consumer is often half-edited while its UI contract builds.
        doc.tokens.clear();
      }
      doc.text = std::move(source.text);
    }
    return &doc;
  }

  void Use(const std::string& key, const Position& pos) {
    auto it = symbols.find(key);
    if (it == symbols.end() || it->second.definition == pos) {
      return;
    }
    const auto& [path, begin, end] = pos;
    if (files.at(path).text.compare(begin, end - begin, Leaf(key)) == 0) {
      it->second.uses.insert(pos);
    }
  }

  void Details(const Json& meta, const std::string& host) {
    symbols[host].detail = "component " + host;
    for (const auto& item : List(meta, "slots")) {
      auto name = Value(item, "name");
      auto& field = symbols[MemberName(host, name)];
      field.detail = Value(item, "kind") + " " + name + ": " + TypeLabel(item);
      field.type = Value(item, "row");
      if (field.type.empty()) {
        field.type = Value(item, "type");
      }
    }
    for (const auto& item : List(meta, "events")) {
      auto name = Value(item, "name");
      std::string sig = "event " + name + "(";
      bool first = true;
      for (const auto& arg : List(item, "args")) {
        auto key = Value(arg, "name");
        auto& param = symbols[MemberName(MemberName(host, name), key)];
        param.detail = key + ": " + TypeLabel(arg);
        if (!first) {
          sig += ", ";
        }
        sig += param.detail;
        first = false;
      }
      symbols[MemberName(host, name)].detail = sig + ")";
    }
    for (const auto& type : List(meta, "types")) {
      auto name = Value(type, "name");
      symbols[name].detail = Value(type, "kind") + " " + name;
      BindUnique(types, Leaf(name), name);
      for (const auto& field : List(type, "fields")) {
        auto key = Value(field, "name");
        auto& member = symbols[MemberName(name, key)];
        member.detail = key + ": " + TypeLabel(field);
        member.type = Value(field, "type");
      }
      for (const auto& member : List(type, "members")) {
        auto key = Value(member, "name");
        auto* tag = member.Get("tag");
        if (tag) {
          symbols[MemberName(name, key)].detail = key + " = " + tag->Text();
        }
      }
    }
  }

  std::expected<void, std::string> Metadata(const fs::path& path) {
    auto text = ReadFileText(path);
    if (!text) return std::unexpected(text.error());
    const auto meta_outcome = TryParseJson(*text);
    if (!meta_outcome.m_Value) {
      return std::unexpected(meta_outcome.m_Error);
    }
    const auto& meta = *meta_outcome.m_Value;
    const auto host = Value(meta, "component");
    if (host.empty()) {
      return {};
    }
    BindUnique(components, Leaf(host), host);
    BindUnique(wrappers, path.stem().stem().string(), host);
    Details(meta, host);
    const auto* source = meta.Get("source");
    if (!source) {
      return {};
    }
    for (const auto& declaration : List(*source, "declarations")) {
      const auto key = Value(declaration, "name");
      const auto kind = Value(declaration, "kind");
      const auto unit = Value(declaration, "unit");
      auto filename = FindName(modules, unit);
      // Inferred component names have no written declaration. Match only
      // a unique file stem and verify every written member at its span.
      if (filename.empty() && !modules.contains(unit)) {
        for (const auto& input : uix) {
          auto& f = files.at(input);
          if ((!f.unit.empty() && f.unit != unit) ||
              fs::path(input).stem() != Leaf(unit)) {
            continue;
          }
          if (!filename.empty()) {
            filename.clear();
            break;
          }
          filename = input;
        }
        if (!filename.empty()) {
          files.at(filename).unit = unit;
          modules.emplace(unit, filename);
        }
      }
      if (filename.empty()) {
        continue;
      }
      auto& f = files.at(filename);
      const auto pos = f.Locate(declaration, Leaf(key));
      if (!pos) {
        continue;
      }
      auto& symbol = symbols[key];
      symbol.kind = kind;
      symbol.definition = *pos;
      if (symbol.detail.empty()) {
        const auto begin = std::get<1>(*pos);
        const bool param = kind == "parameter" || kind == "content_parameter";
        auto end = f.text.find_first_of(param ? ",)\r\n" : "{\r\n", begin);
        if (end == std::string::npos) {
          end = f.text.size();
        }
        while (end > begin &&
               (f.text[end - 1] == ' ' || f.text[end - 1] == '\t')) {
          --end;
        }
        const std::string heading = kind == "handler" ? "fn "
                                    : param           ? ""
                                                      : kind + " ";
        symbol.detail =
            heading + f.text.substr(begin, std::min(size_t{256}, end - begin));
      }
    }
    return {};
  }

  std::expected<void, std::string> NativeModels(const fs::path& revision) {
    const auto map = revision / "models/types.origin.json";
    std::error_code ec;
    if (!fs::is_regular_file(map, ec) || ec) {
      return {};
    }
    auto text = ReadFileText(map);
    if (!text) return std::unexpected(text.error());
    const auto origins_outcome = TryParseJson(*text);
    if (!origins_outcome.m_Value) {
      return std::unexpected(origins_outcome.m_Error);
    }
    const auto& origins = *origins_outcome.m_Value;
    for (const auto& decl : List(origins, "declarations")) {
      const auto key = Value(decl, "id");
      const auto it = symbols.find(key);
      if (it == symbols.end()) {
        continue;
      }
      const fs::path relative = Value(decl, "file");
      if (relative.is_absolute() || relative.has_root_name() ||
          std::ranges::find(relative, "..") != relative.end()) {
        continue;
      }
      const auto path = owner.source_root / relative;
      if (!fs::is_regular_file(path, ec) || ec) {
        continue;
      }
      auto doc = OpenFile(path);
      if (!doc) return std::unexpected(doc.error());
      auto pos = (*doc)->Locate(decl, Leaf(key));
      if (!pos) {
        continue;
      }
      auto& symbol = it->second;
      if (!std::get<0>(symbol.definition).empty()) {
        symbol.uses.insert(symbol.definition);
      }
      symbol.definition = *pos;
      if (symbol.kind == "enum" || symbol.kind == "record") {
        const auto native = Value(decl, "native");
        native_modules[key] = native.substr(0, native.rfind("::"));
      }
    }
    return {};
  }

  std::string DataType(const std::string& key) const {
    auto it = symbols.find(key);
    return it == symbols.end() ? "" : it->second.type;
  }

  void UixReferences(const File& f) {
    if (f.unit.empty()) {
      return;
    }
    Names rows;
    std::string callable, tag;
    int depth = 0, tag_depth = -1;
    bool in_tag = false;
    auto w = [&](size_t i) -> const std::string& { return f.Word(i); };
    for (size_t i = 0; i < f.tokens.size(); ++i) {
      const auto& name = w(i);
      if (name == "{") {
        ++depth;
      }
      if (name == "}" && --depth <= 0) {
        callable.clear();
      }
      if (name == "<" && f.tokens[i].kind == Token::kSymbol &&
          (w(i + 1) == "/" ||
           (i + 1 < f.tokens.size() && f.tokens[i + 1].kind == Token::kWord)) &&
          w(i - 1) != "list" && w(i - 1) != "model") {
        in_tag = true;
        tag_depth = depth;
        tag = FindName(components, w(i + 1));
      }
      if (name == ">" && depth == tag_depth) {
        in_tag = false;
      }
      if (name == "@") {
        callable = w(i + 1) == "fn" ? f.unit + "." + w(i + 2) : "";
        if (w(i + 1) == "foreach" && w(i + 2) == "(" && w(i + 4) == "in") {
          BindUnique(rows, w(i + 3), DataType(f.unit + "." + w(i + 5)));
        }
        continue;
      }
      if (f.tokens[i].kind != Token::kWord || w(i - 1) == "@") {
        continue;
      }
      if (in_tag && depth == tag_depth && w(i + 1) == "=") {
        if (!tag.empty()) {
          Use(MemberName(tag, name), f.At(i));
        }
        continue;
      }
      if (w(i - 1) == ".") {
        const auto& base = w(i - 2);
        auto owner_type = FindName(rows, base);
        if (owner_type.empty()) {
          owner_type = DataType(f.unit + "." + base);
        }
        if (owner_type.empty()) {
          owner_type = FindName(types, base);
        }
        if (!owner_type.empty()) {
          Use(MemberName(owner_type, name), f.At(i));
        } else if (const auto target = FindName(types, name); !target.empty()) {
          Use(target, f.At(i));
        }
        continue;
      }
      if ((w(i - 1) == "<" && w(i - 2) != "list" && w(i - 2) != "model") ||
          (w(i - 1) == "/" && w(i - 2) == "<")) {
        Use(FindName(components, name), f.At(i));
        continue;
      }
      if (w(i + 1) == ":" && w(i - 1) != ":") {
        continue;
      }
      if (!callable.empty() && symbols.contains(MemberName(callable, name))) {
        Use(MemberName(callable, name), f.At(i));
      } else if (symbols.contains(MemberName(f.unit, name))) {
        Use(MemberName(f.unit, name), f.At(i));
      } else {
        Use(FindName(types, name), f.At(i));
      }
    }
  }

  void AgniReferences(const File& f, const std::string& generated) {
    const bool wrapper = !generated.empty();
    auto w = [&](size_t i) -> const std::string& { return f.Word(i); };
    Names visible;
    if (wrapper) {
      visible.emplace(Leaf(generated), generated);
    }
    // A bare same-spelled identifier in an unrelated Agni file is not a
    // reference. Require an import, a matched declaration, or a receiver.
    for (size_t i = 0; i < f.tokens.size(); ++i) {
      if (w(i) != "import") {
        continue;
      }
      const bool ui = wrapper || w(i + 1) == module_name;
      auto specific = ui ? FindName(wrappers, w(i + 3)) : "";
      std::string origin;
      for (size_t j = i + 1; w(j + 1) == "::"; j += 2) {
        if (!origin.empty()) {
          origin += "::";
        }
        origin += w(j);
      }
      for (++i; i < f.tokens.size() && w(i) != ";"; ++i) {
        const auto& word = w(i);
        if (w(i + 1) == "::" || w(i - 1) == "as") {
          continue;
        }
        auto target = ui ? FindName(components, word) : "";
        if (!specific.empty() && Leaf(specific) == word) {
          target = specific;
        }
        if (target.empty()) {
          target = FindName(types, word);
          if (!ui &&
              (origin.empty() || FindName(native_modules, target) != origin)) {
            continue;
          }
        }
        if (target.empty()) {
          continue;
        }
        BindUnique(visible, w(i + 1) == "as" ? w(i + 2) : word, target);
        Use(target, f.At(i));
      }
    }
    for (const auto& [key, symbol] : symbols) {
      if (std::get<0>(symbol.definition) == f.path &&
          (symbol.kind == "enum" || symbol.kind == "record")) {
        BindUnique(visible, Leaf(key), key);
      }
    }
    std::vector<Names> scopes(1);
    Names params;
    bool function = false;
    auto resolved = [&](const std::string& name) {
      for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
        if (auto found = it->find(name); found != it->end()) {
          return found->second;
        }
      }
      return FindName(visible, name);
    };
    auto from_getter = [&](size_t i) {
      auto receiver = resolved(w(i));
      if (w(i + 1) != ".") {
        return receiver;
      }
      if (w(i + 2).starts_with("get_")) {
        return DataType(receiver + "." + w(i + 2).substr(4));
      }
      if (w(i + 2).starts_with("mount")) {
        return receiver;
      }
      return std::string{};
    };
    const auto& tokens = f.tokens;
    for (size_t i = 0; i < tokens.size(); ++i) {
      const auto& name = w(i);
      if (name == "{") {
        scopes.push_back(std::move(params));
        params.clear();
        function = false;
        auto owner_name = resolved(w(i - 1));
        if (wrapper && w(i - 1).ends_with("_Args")) {
          auto key = Leaf(generated) + "_";
          if (w(i - 1).starts_with(key)) {
            owner_name =
                generated + "." +
                w(i - 1).substr(key.size(), w(i - 1).size() - key.size() - 5);
          }
        } else if (wrapper && w(i - 1).ends_with("Projection")) {
          owner_name =
              FindName(types, w(i - 1).substr(0, w(i - 1).size() - 10));
        }
        if (w(i - 1).ends_with("_Props")) {
          owner_name =
              FindName(components, w(i - 1).substr(0, w(i - 1).size() - 6));
        }
        if (!owner_name.empty()) {
          scopes.back()["$literal"] = owner_name;
        }
        continue;
      }
      if (name == "}") {
        if (scopes.size() > 1) {
          scopes.pop_back();
        }
        continue;
      }
      if (tokens[i].kind != Token::kWord) {
        continue;
      }
      if (name == "fn") {
        function = true;
        params.clear();
      }
      if (function && w(i + 1) == ":" && (w(i - 1) == "(" || w(i - 1) == ",")) {
        size_t j = i + 2;
        if (w(j) == "&") {
          ++j;
        }
        if (w(j) == "mut") {
          ++j;
        }
        params[name] = FindName(visible, w(j));
      }
      if (name == "let" || name == "var") {
        const auto offset = w(i + 1) == "(" ? 2U : 1U;
        const auto& var = w(i + offset);
        size_t j = i + offset + 1;
        if (offset == 2) {
          while (j < tokens.size() && w(j) != ")" && w(j) != ";") {
            ++j;
          }
        }
        if (w(j) == ")") {
          ++j;
        }
        std::string type;
        if (w(j) == "=") {
          type = from_getter(j + (w(j + 1) == "try" ? 2 : 1));
        }
        if (w(j) == ":") {
          type = resolved(w(j + (w(j + 1) == "&" ? 2 : 1)));
        }
        scopes.back()[var] = type;
        continue;
      }
      if (w(i - 1) == "." && w(i + 1) == "(") {
        auto receiver = resolved(w(i - 2));
        if (wrapper && (w(i - 2) == "self" || w(i - 2) == "parent")) {
          receiver = generated;
        }
        if (!receiver.empty() && symbols.contains(receiver) &&
            symbols.at(receiver).kind == "component") {
          for (const std::string_view method :
               {"decode_event_", "watch_", "clear_", "read_", "upsert_",
                "remove_", "set_", "get_", "on_"}) {
            if (name.starts_with(method)) {
              Use(MemberName(receiver,
                             std::string_view(name).substr(method.size())),
                  f.At(i, method.size()));
              break;
            }
          }
        }
      } else if (w(i - 1) == ".") {
        auto receiver = resolved(w(i - 2));
        if (wrapper && (w(i - 2) == "Slot" || w(i - 2) == "Event" ||
                        w(i - 2) == "props")) {
          receiver = generated;
        }
        if (!receiver.empty()) {
          Use(MemberName(receiver, name), f.At(i));
        } else if (w(i - 2) == ":" && w(i - 3) != "") {
          const auto field = FindName(scopes.back(), "$literal");
          Use(MemberName(DataType(MemberName(field, w(i - 3))), name), f.At(i));
        }
      } else if (w(i + 1) == ":") {
        const auto key = FindName(scopes.back(), "$literal");
        if (!key.empty()) {
          Use(MemberName(key, name), f.At(i));
        } else if (wrapper && w(i - 1) == "pub") {
          Use(MemberName(generated, name), f.At(i));
        }
      } else if (w(i - 1) != "let" && w(i - 1) != "var" && w(i - 1) != "fn") {
        Use(FindName(visible, name), f.At(i));
      }
    }
  }

  std::string Serialize() const {
    auto out = Json::Object();
    out.Set("format", Json::Number(1));
    auto entries = Json::Array();
    std::set<std::string> indexed;
    for (const auto& [key, symbol] : symbols) {
      const auto& file = std::get<0>(symbol.definition);
      if (file.empty() || symbol.kind.empty()) {
        continue;
      }
      indexed.insert(file);
      Json node = Location(symbol.definition);
      node.Set("name", Json::String(Leaf(key)));
      node.Set("qualified", Json::String(key));
      node.Set("kind", Json::String(symbol.kind));
      node.Set("detail", Json::String(symbol.detail));
      auto refs = Json::Array();
      for (const auto& pos : symbol.uses) {
        if (pos == symbol.definition) {
          continue;
        }
        indexed.insert(std::get<0>(pos));
        refs.Push(Location(pos));
      }
      node.Set("uses", std::move(refs));
      entries.Push(std::move(node));
    }
    auto hashes = Json::Object();
    for (const auto& path : indexed) {
      hashes.Set(path, Json::String(sha256_hex(files.at(path).text)));
    }
    out.Set("sha256", std::move(hashes));
    out.Set("symbols", std::move(entries));
    return out.Dump() + "\n";
  }
};
}  // namespace

std::expected<bool, std::string> TryIndexSymbols(const Package& owner,
                                                  std::string_view module,
                                                  const fs::path& revision,
                                                  const fs::path& src) {
  Index index(owner, module);
  auto deps_text = ReadFileText(revision / "inputs.json");
  if (!deps_text) return std::unexpected(deps_text.error());
  auto deps_outcome = TryParseJson(*deps_text);
  if (!deps_outcome.m_Value) {
    return std::unexpected(deps_outcome.m_Error);
  }
  auto& deps = *deps_outcome.m_Value;
  std::error_code ec;
  for (const auto& dep : List(deps, "inputs")) {
    if (!dep.IsString()) {
      continue;
    }
    const fs::path path = dep.Text();
    if (path.extension() == ".uix" && fs::is_regular_file(path, ec) && !ec) {
      if (auto ok = index.OpenFile(path); !ok) return std::unexpected(ok.error());
    }
  }
  std::set<fs::path> metadata;
  fs::directory_iterator meta_it(revision / "meta", ec), meta_end;
  if (ec) return std::unexpected(ec.message());
  for (; meta_it != meta_end; meta_it.increment(ec)) {
    std::error_code entry_ec;
    if (meta_it->is_regular_file(entry_ec) && !entry_ec &&
        meta_it->path().filename().string().ends_with(".meta.json")) {
      metadata.insert(meta_it->path());
    }
  }
  if (ec) return std::unexpected(ec.message());
  for (const auto& path : metadata) {
    if (auto ok = index.Metadata(path); !ok) return std::unexpected(ok.error());
  }
  if (auto ok = index.NativeModels(revision); !ok) {
    return std::unexpected(ok.error());
  }
  for (const auto& path : index.uix) {
    index.UixReferences(index.files.at(path));
  }
  for (const auto& [name, host] : index.wrappers) {
    const auto path = src / (name + ".agni");
    if (fs::is_regular_file(path, ec) && !ec) {
      auto doc = index.OpenFile(path);
      if (!doc) return std::unexpected(doc.error());
      index.AgniReferences(**doc, host);
    }
  }
  std::set<fs::path> consumers;
  fs::recursive_directory_iterator it(owner.source_root, ec), end;
  if (ec) return std::unexpected(ec.message());
  for (; it != end; it.increment(ec)) {
    std::error_code entry_ec;
    const auto& path = it->path();
    if ((it->is_symlink(entry_ec) && !entry_ec) ||
        path.filename() == ".agni" || path.filename() == ".git") {
      it.disable_recursion_pending();
    } else if (it->is_regular_file(entry_ec) && !entry_ec &&
               path.extension() == ".agni") {
      consumers.insert(path);
    }
  }
  if (ec) return std::unexpected(ec.message());
  if (!owner.entry.empty() && fs::is_regular_file(owner.entry, ec) && !ec) {
    consumers.insert(owner.entry);
  }
  for (const auto& path : consumers) {
    auto doc = index.OpenFile(path);
    if (!doc) return std::unexpected(doc.error());
    index.AgniReferences(**doc, {});
  }
  const auto report = index.Serialize();
  const auto path = revision / "symbols.json";
  if (fs::is_regular_file(path, ec) && !ec) {
    auto existing = ReadFileText(path);
    if (existing && *existing == report) {
      return false;
    }
  }
  // Wave R6: replace when platform callers use Try*
  try {
    ReplaceFileContents(path, report);
  } catch (const std::exception& err) {
    return std::unexpected(err.what());
  }
  return true;
}

// Wave R6: remove once cli/lsp switch to Try*
bool IndexSymbols(const Package& owner, std::string_view module,
                  const fs::path& revision, const fs::path& src) {
  auto result = TryIndexSymbols(owner, module, revision, src);
  if (!result) throw std::runtime_error(result.error());
  return *result;
}

std::expected<std::string, std::string> TryBindingNotes(
    const fs::path& revision, const fs::path& src,
    std::string_view diagnostics) {
  auto index_text = ReadFileText(revision / "symbols.json");
  if (!index_text) return std::unexpected(index_text.error());
  const auto index_outcome = TryParseJson(*index_text);
  if (!index_outcome.m_Value) {
    return std::unexpected(index_outcome.m_Error);
  }
  const auto& index = *index_outcome.m_Value;
  std::map<std::string, std::string> texts;
  const auto position = [&](const Json& location)
      -> std::expected<std::pair<std::string, std::string>, std::string> {
    const auto path = Value(location, "file");
    auto [it, fresh] = texts.try_emplace(path);
    if (fresh) {
      auto read = ReadFileText(path);
      if (!read) return std::unexpected(read.error());
      it->second = std::move(*read);
    }
    const auto& text = it->second;
    const auto start_opt = location.IntegerAt("start");
    if (!start_opt || *start_opt < 0) {
      return std::unexpected("stale UIX declaration");
    }
    const auto start = static_cast<size_t>(*start_opt);
    if (start >= text.size()) {
      return std::unexpected("stale UIX declaration");
    }
    const auto prefix = std::string_view(text).substr(0, start);
    const auto line = std::count(prefix.begin(), prefix.end(), '\n') + 1;
    const auto column = start - prefix.rfind('\n');
    return std::make_pair(path + ":" + std::to_string(line) + ":",
                          std::to_string(column));
  };
  std::string notes;
  for (const auto& symbol : List(index, "symbols")) {
    for (const auto& use : List(symbol, "uses")) {
      const auto path = fs::path(Value(use, "file"));
      if (path.parent_path() != src || path.extension() != ".agni") {
        continue;
      }
      auto gen_pos = position(use);
      if (!gen_pos) return std::unexpected(gen_pos.error());
      const auto& [generated, col] = *gen_pos;
      (void)col;
      if (diagnostics.find(generated) != std::string_view::npos) {
        auto orig_pos = position(symbol);
        if (!orig_pos) return std::unexpected(orig_pos.error());
        const auto& [original, column] = *orig_pos;
        notes += original + column + ": note: source of " +
                 Value(symbol, "qualified") + "\n";
        break;
      }
    }
  }
  return notes;
}

// Wave R6: remove once cli/lsp switch to Try*
std::string BindingNotes(const fs::path& revision, const fs::path& src,
                         std::string_view diagnostics) {
  auto result = TryBindingNotes(revision, src, diagnostics);
  if (!result) throw std::runtime_error(result.error());
  return std::move(*result);
}
}  // namespace crux::project
