#include "integrations/veyl/symbol_index.h"

#include "diagnostic_render.hpp"
#include "lsp_json.hpp"
#include "platform/files.h"

#include <algorithm>
#include <set>
#include <tuple>

namespace crux::project {
namespace {
using lsp::Json;
using lsp::parse_json;
using Names = std::map<std::string, std::string>;
using Position = std::tuple<std::string, size_t, size_t>;

std::string member_name(std::string_view owner, std::string_view name) {
    std::string result;
    result.reserve(owner.size() + 1 + name.size());
    result.append(owner).append(".").append(name);
    return result;
}

std::string value(const Json& node, std::string_view name) {
    const auto* text = node.string_at(name);
    return text ? *text : "";
}
const std::vector<Json>& list(const Json& node, std::string_view name) {
    static const std::vector<Json> empty;
    const auto* array = node.get(name);
    return array && array->is_array() ? array->items() : empty;
}
std::string leaf(const std::string& name) {
    return name.substr(name.rfind('.') + 1);
}
void bind_unique(Names& names, const std::string& key, const std::string& name) {
    auto [it, fresh] = names.emplace(key, name);
    if (!fresh && it->second != name) {
        it->second.clear();
    }
}
std::string find_name(const Names& names, const std::string& key) {
    const auto it = names.find(key);
    return it == names.end() ? "" : it->second;
}
std::string type_label(const Json& node) {
    auto ty = value(node, "type");
    auto row = value(node, "row");
    if (!row.empty()) {
        ty += "<" + row + ">";
    }
    if (auto* optional = node.get("optional"); optional && optional->as_boolean()) {
        ty += '?';
    }
    return ty;
}
Json location(const Position& position) {
    const auto& [file, start, end] = position;
    auto result = Json::object();
    result.set("file", Json::string(file));
    result.set("start", Json::number(static_cast<int64_t>(start)));
    result.set("end", Json::number(static_cast<int64_t>(end)));
    return result;
}

struct Symbol {
    std::string kind, detail, type;
    Position definition;
    std::set<Position> uses;
};

bool letter(char c) {
    return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || c == '_';
}

// UIX uses XML comments and markup text in addition to expression comments.
// Keep byte positions in the original buffer, never a normalized copy.
std::vector<Token> uix_tokens(std::string_view text) {
    std::vector<Token> result;
    bool markup = false, tag = false, control = false;
    size_t expr = 0;
    for (size_t i = 0; i < text.size();) {
        const auto start = i;
        const char c = text[i++];
        const auto rest = text.substr(start);
        if (rest.starts_with("<!--") || rest.starts_with("/*") || rest.starts_with("//")) {
            const std::string_view end = c == '<' ? "-->" : text[i] == '*' ? "*/" : "\n";
            const auto pos = text.find(end, i + 1);
            if (pos == std::string_view::npos) {
                break;
            }
            i = pos + end.size();
            continue;
        }
        if (markup && !tag && !expr && !control && c != '@' && c != '<' && c != '{' && c != '}') {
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
            result.push_back({"", {start, i}, Token::Text});
            continue;
        }
        if (c == '<' && expr == 0 && !control &&
            (markup || start == 0 ||
             std::string_view(" \t\r\n}").find(text[start - 1]) != std::string_view::npos)) {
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
        if (letter(c)) {
            while (i < text.size() && (letter(text[i]) || (text[i] >= '0' && text[i] <= '9'))) {
                ++i;
            }
        }
        result.push_back({std::string(text.substr(start, i - start)),
                          {start, i},
                          letter(c) ? Token::Word : Token::Symbol});
    }
    return result;
}

struct File {
    std::string path, text, unit;
    std::vector<Token> tokens;
    const std::string& word(size_t index) const {
        static const std::string empty;
        return index < tokens.size() ? tokens[index].text : empty;
    }
    Position at(size_t index, size_t offset = 0) const {
        const auto span = tokens[index].span;
        return {path, span.start + offset, span.end};
    }
    std::string declared_unit() const {
        for (size_t i = 0; i + 2 < tokens.size(); ++i) {
            if (word(i) == "@" && (word(i + 1) == "component" || word(i + 1) == "module")) {
                std::string name = word(i + 2);
                for (i += 3; word(i) == "."; i += 2) {
                    name += "." + word(i + 1);
                }
                return name;
            }
        }
        return {};
    }
    std::optional<Position> locate(const Json& decl, const std::string& name) const {
        const auto start = decl.integer_at("start").value_or(-1);
        const auto end = decl.integer_at("end").value_or(-1);
        if (start < 0 || end <= start || static_cast<uint64_t>(end) > text.size()) {
            return {};
        }
        auto token =
            std::lower_bound(tokens.begin(), tokens.end(), static_cast<size_t>(start),
                             [](const Token& item, size_t byte) { return item.span.start < byte; });
        for (; token != tokens.end() && token->span.end <= static_cast<size_t>(end); ++token) {
            if (token->kind == Token::Word && token->text == name) {
                return Position{path, token->span.start, token->span.end};
            }
        }
        return {};
    }
};

struct Index {
    const Package& owner;
    std::map<std::string, File> files;
    std::map<std::string, Symbol> symbols;
    Names modules, components, types, wrappers, native_modules;
    std::vector<std::string> uix;
    explicit Index(const Package& owner_) : owner(owner_) {}

    File& file(const fs::path& path) {
        auto key = fs::canonical(path).string();
        auto [it, added] = files.try_emplace(key);
        auto& doc = it->second;
        if (!added) {
            return doc;
        }
        doc.path = key;
        doc.text = ReadWholeFile(path);
        if (path.extension() == ".uix") {
            doc.tokens = uix_tokens(doc.text);
            doc.unit = doc.declared_unit();
            if (!doc.unit.empty()) {
                bind_unique(modules, doc.unit, key);
            }
            uix.push_back(key);
        } else {
            Source source{key, std::move(doc.text), {}};
            try {
                doc.tokens = lex(source);
            } catch (const Stop&) {
                // A consumer is often half-edited while its UI contract builds.
                doc.tokens.clear();
            }
            doc.text = std::move(source.text);
        }
        return doc;
    }

    void use(const std::string& key, const Position& pos) {
        auto it = symbols.find(key);
        if (it == symbols.end() || it->second.definition == pos) {
            return;
        }
        const auto& [path, begin, end] = pos;
        if (files.at(path).text.compare(begin, end - begin, leaf(key)) == 0) {
            it->second.uses.insert(pos);
        }
    }

    void details(const Json& meta, const std::string& host) {
        symbols[host].detail = "component " + host;
        for (const auto& item : list(meta, "slots")) {
            auto name = value(item, "name");
            auto& field = symbols[member_name(host, name)];
            field.detail = value(item, "kind") + " " + name + ": " + type_label(item);
            field.type = value(item, "row");
            if (field.type.empty()) {
                field.type = value(item, "type");
            }
        }
        for (const auto& item : list(meta, "events")) {
            auto name = value(item, "name");
            std::string sig = "event " + name + "(";
            bool first = true;
            for (const auto& arg : list(item, "args")) {
                auto key = value(arg, "name");
                auto& param = symbols[member_name(member_name(host, name), key)];
                param.detail = key + ": " + type_label(arg);
                if (!first) {
                    sig += ", ";
                }
                sig += param.detail;
                first = false;
            }
            symbols[member_name(host, name)].detail = sig + ")";
        }
        for (const auto& type : list(meta, "types")) {
            auto name = value(type, "name");
            symbols[name].detail = value(type, "kind") + " " + name;
            bind_unique(types, leaf(name), name);
            for (const auto& field : list(type, "fields")) {
                auto key = value(field, "name");
                auto& member = symbols[member_name(name, key)];
                member.detail = key + ": " + type_label(field);
                member.type = value(field, "type");
            }
            for (const auto& member : list(type, "members")) {
                auto key = value(member, "name");
                auto* tag = member.get("tag");
                if (tag) {
                    symbols[member_name(name, key)].detail = key + " = " + tag->text();
                }
            }
        }
    }

    void metadata(const fs::path& path) {
        const auto meta = parse_json(ReadWholeFile(path));
        const auto host = value(meta, "component");
        if (host.empty()) {
            return;
        }
        bind_unique(components, leaf(host), host);
        bind_unique(wrappers, path.stem().stem().string(), host);
        details(meta, host);
        const auto* source = meta.get("source");
        if (!source) {
            return;
        }
        for (const auto& declaration : list(*source, "declarations")) {
            const auto key = value(declaration, "name");
            const auto kind = value(declaration, "kind");
            const auto unit = value(declaration, "unit");
            auto filename = find_name(modules, unit);
            // Inferred component names have no written declaration. Match only
            // a unique file stem and verify every written member at its span.
            if (filename.empty() && !modules.contains(unit)) {
                for (const auto& input : uix) {
                    auto& f = files.at(input);
                    if ((!f.unit.empty() && f.unit != unit) ||
                        fs::path(input).stem() != leaf(unit)) {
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
            const auto pos = f.locate(declaration, leaf(key));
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
                while (end > begin && (f.text[end - 1] == ' ' || f.text[end - 1] == '\t')) {
                    --end;
                }
                const std::string heading = kind == "handler" ? "fn " : param ? "" : kind + " ";
                symbol.detail = heading + f.text.substr(begin, std::min(size_t{256}, end - begin));
            }
        }
    }

    void native_models(const fs::path& revision) {
        const auto map = revision / "models/types.origin.json";
        if (!fs::is_regular_file(map)) {
            return;
        }
        const auto origins = parse_json(ReadWholeFile(map));
        for (const auto& decl : list(origins, "declarations")) {
            const auto key = value(decl, "id");
            const auto it = symbols.find(key);
            if (it == symbols.end()) {
                continue;
            }
            const fs::path relative = value(decl, "file");
            if (relative.is_absolute() || relative.has_root_name() ||
                std::ranges::find(relative, "..") != relative.end()) {
                continue;
            }
            const auto path = owner.source_root / relative;
            if (!fs::is_regular_file(path)) {
                continue;
            }
            auto pos = file(path).locate(decl, leaf(key));
            if (!pos) {
                continue;
            }
            auto& symbol = it->second;
            if (!std::get<0>(symbol.definition).empty()) {
                symbol.uses.insert(symbol.definition);
            }
            symbol.definition = *pos;
            if (symbol.kind == "enum" || symbol.kind == "record") {
                const auto native = value(decl, "native");
                native_modules[key] = native.substr(0, native.rfind("::"));
            }
        }
    }

    std::string data_type(const std::string& key) const {
        auto it = symbols.find(key);
        return it == symbols.end() ? "" : it->second.type;
    }

    void uix_references(const File& f) {
        if (f.unit.empty()) {
            return;
        }
        Names rows;
        std::string callable, tag;
        int depth = 0, tag_depth = -1;
        bool in_tag = false;
        auto w = [&](size_t i) -> const std::string& { return f.word(i); };
        for (size_t i = 0; i < f.tokens.size(); ++i) {
            const auto& name = w(i);
            if (name == "{") {
                ++depth;
            }
            if (name == "}" && --depth <= 0) {
                callable.clear();
            }
            if (name == "<" && f.tokens[i].kind == Token::Symbol &&
                (w(i + 1) == "/" ||
                 (i + 1 < f.tokens.size() && f.tokens[i + 1].kind == Token::Word)) &&
                w(i - 1) != "list" && w(i - 1) != "model") {
                in_tag = true;
                tag_depth = depth;
                tag = find_name(components, w(i + 1));
            }
            if (name == ">" && depth == tag_depth) {
                in_tag = false;
            }
            if (name == "@") {
                callable = w(i + 1) == "fn" ? f.unit + "." + w(i + 2) : "";
                if (w(i + 1) == "foreach" && w(i + 2) == "(" && w(i + 4) == "in") {
                    bind_unique(rows, w(i + 3), data_type(f.unit + "." + w(i + 5)));
                }
                continue;
            }
            if (f.tokens[i].kind != Token::Word || w(i - 1) == "@") {
                continue;
            }
            if (in_tag && depth == tag_depth && w(i + 1) == "=") {
                if (!tag.empty()) {
                    use(member_name(tag, name), f.at(i));
                }
                continue;
            }
            if (w(i - 1) == ".") {
                const auto& base = w(i - 2);
                auto owner_type = find_name(rows, base);
                if (owner_type.empty()) {
                    owner_type = data_type(f.unit + "." + base);
                }
                if (owner_type.empty()) {
                    owner_type = find_name(types, base);
                }
                if (!owner_type.empty()) {
                    use(member_name(owner_type, name), f.at(i));
                } else if (const auto target = find_name(types, name); !target.empty()) {
                    use(target, f.at(i));
                }
                continue;
            }
            if ((w(i - 1) == "<" && w(i - 2) != "list" && w(i - 2) != "model") ||
                (w(i - 1) == "/" && w(i - 2) == "<")) {
                use(find_name(components, name), f.at(i));
                continue;
            }
            if (w(i + 1) == ":" && w(i - 1) != ":") {
                continue;
            }
            if (!callable.empty() && symbols.contains(member_name(callable, name))) {
                use(member_name(callable, name), f.at(i));
            } else if (symbols.contains(member_name(f.unit, name))) {
                use(member_name(f.unit, name), f.at(i));
            } else {
                use(find_name(types, name), f.at(i));
            }
        }
    }

    void agni_references(const File& f, const std::string& generated) {
        const bool wrapper = !generated.empty();
        auto w = [&](size_t i) -> const std::string& { return f.word(i); };
        Names visible;
        if (wrapper) {
            visible.emplace(leaf(generated), generated);
        }
        // A bare same-spelled identifier in an unrelated Agni file is not a
        // reference. Require an import, a matched declaration, or a receiver.
        for (size_t i = 0; i < f.tokens.size(); ++i) {
            if (w(i) != "import") {
                continue;
            }
            const bool ui = wrapper || w(i + 1) == owner.veyl->module;
            auto specific = ui ? find_name(wrappers, w(i + 3)) : "";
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
                auto target = ui ? find_name(components, word) : "";
                if (!specific.empty() && leaf(specific) == word) {
                    target = specific;
                }
                if (target.empty()) {
                    target = find_name(types, word);
                    if (!ui && (origin.empty() || find_name(native_modules, target) != origin)) {
                        continue;
                    }
                }
                if (target.empty()) {
                    continue;
                }
                bind_unique(visible, w(i + 1) == "as" ? w(i + 2) : word, target);
                use(target, f.at(i));
            }
        }
        for (const auto& [key, symbol] : symbols) {
            if (std::get<0>(symbol.definition) == f.path &&
                (symbol.kind == "enum" || symbol.kind == "record")) {
                bind_unique(visible, leaf(key), key);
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
            return find_name(visible, name);
        };
        auto from_getter = [&](size_t i) {
            auto receiver = resolved(w(i));
            if (w(i + 1) != ".") {
                return receiver;
            }
            if (w(i + 2).starts_with("get_")) {
                return data_type(receiver + "." + w(i + 2).substr(4));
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
                    auto key = leaf(generated) + "_";
                    if (w(i - 1).starts_with(key)) {
                        owner_name = generated + "." +
                                     w(i - 1).substr(key.size(), w(i - 1).size() - key.size() - 5);
                    }
                } else if (wrapper && w(i - 1).ends_with("Projection")) {
                    owner_name = find_name(types, w(i - 1).substr(0, w(i - 1).size() - 10));
                }
                if (w(i - 1).ends_with("_Props")) {
                    owner_name = find_name(components, w(i - 1).substr(0, w(i - 1).size() - 6));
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
            if (tokens[i].kind != Token::Word) {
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
                params[name] = find_name(visible, w(j));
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
                         {"decode_event_", "watch_", "clear_", "read_", "upsert_", "remove_",
                          "set_", "get_", "on_"}) {
                        if (name.starts_with(method)) {
                            use(member_name(receiver, std::string_view(name).substr(method.size())),
                                f.at(i, method.size()));
                            break;
                        }
                    }
                }
            } else if (w(i - 1) == ".") {
                auto receiver = resolved(w(i - 2));
                if (wrapper && (w(i - 2) == "Slot" || w(i - 2) == "Event" || w(i - 2) == "props")) {
                    receiver = generated;
                }
                if (!receiver.empty()) {
                    use(member_name(receiver, name), f.at(i));
                } else if (w(i - 2) == ":" && w(i - 3) != "") {
                    const auto field = find_name(scopes.back(), "$literal");
                    use(member_name(data_type(member_name(field, w(i - 3))), name), f.at(i));
                }
            } else if (w(i + 1) == ":") {
                const auto key = find_name(scopes.back(), "$literal");
                if (!key.empty()) {
                    use(member_name(key, name), f.at(i));
                } else if (wrapper && w(i - 1) == "pub") {
                    use(member_name(generated, name), f.at(i));
                }
            } else if (w(i - 1) != "let" && w(i - 1) != "var" && w(i - 1) != "fn") {
                use(find_name(visible, name), f.at(i));
            }
        }
    }

    std::string serialize() const {
        auto out = Json::object();
        out.set("format", Json::number(1));
        auto entries = Json::array();
        std::set<std::string> indexed;
        for (const auto& [key, symbol] : symbols) {
            const auto& file = std::get<0>(symbol.definition);
            if (file.empty() || symbol.kind.empty()) {
                continue;
            }
            indexed.insert(file);
            Json node = location(symbol.definition);
            node.set("name", Json::string(leaf(key)));
            node.set("qualified", Json::string(key));
            node.set("kind", Json::string(symbol.kind));
            node.set("detail", Json::string(symbol.detail));
            auto refs = Json::array();
            for (const auto& pos : symbol.uses) {
                if (pos == symbol.definition) {
                    continue;
                }
                indexed.insert(std::get<0>(pos));
                refs.push(location(pos));
            }
            node.set("uses", std::move(refs));
            entries.push(std::move(node));
        }
        auto hashes = Json::object();
        for (const auto& path : indexed) {
            hashes.set(path, Json::string(sha256_hex(files.at(path).text)));
        }
        out.set("sha256", std::move(hashes));
        out.set("symbols", std::move(entries));
        return out.dump() + "\n";
    }
};
} // namespace

bool index_veyl(const Package& owner, const fs::path& revision, const fs::path& src) {
    Index index(owner);
    auto deps = parse_json(ReadWholeFile(revision / "inputs.json"));
    for (const auto& dep : list(deps, "inputs")) {
        if (!dep.is_string()) {
            continue;
        }
        const fs::path path = dep.text();
        if (path.extension() == ".uix" && fs::is_regular_file(path)) {
            index.file(path);
        }
    }
    std::set<fs::path> metadata;
    for (const auto& file : fs::directory_iterator(revision / "meta")) {
        if (file.is_regular_file() && file.path().filename().string().ends_with(".meta.json")) {
            metadata.insert(file.path());
        }
    }
    for (const auto& path : metadata) {
        index.metadata(path);
    }
    index.native_models(revision);
    for (const auto& path : index.uix) {
        index.uix_references(index.files.at(path));
    }
    for (const auto& [name, host] : index.wrappers) {
        const auto path = src / (name + ".agni");
        if (fs::is_regular_file(path)) {
            index.agni_references(index.file(path), host);
        }
    }
    std::set<fs::path> consumers;
    for (fs::recursive_directory_iterator it(owner.source_root), end; it != end; ++it) {
        const auto& path = it->path();
        if (it->is_symlink() || path.filename() == ".agni" || path.filename() == ".git") {
            it.disable_recursion_pending();
        } else if (it->is_regular_file() && path.extension() == ".agni") {
            consumers.insert(path);
        }
    }
    if (!owner.entry.empty() && fs::is_regular_file(owner.entry)) {
        consumers.insert(owner.entry);
    }
    for (const auto& path : consumers) {
        index.agni_references(index.file(path), {});
    }
    const auto report = index.serialize();
    const auto path = revision / "symbols.json";
    if (fs::is_regular_file(path) && ReadWholeFile(path) == report) {
        return false;
    }
    ReplaceFileContents(path, report);
    return true;
}

std::string veyl_binding_notes(const fs::path& revision, const fs::path& src,
                               std::string_view diagnostics) {
    const auto index = parse_json(ReadWholeFile(revision / "symbols.json"));
    std::map<std::string, std::string> texts;
    const auto position = [&](const Json& location) {
        const auto path = value(location, "file");
        auto [it, fresh] = texts.try_emplace(path);
        if (fresh) {
            it->second = ReadWholeFile(path);
        }
        const auto& text = it->second;
        const auto start = static_cast<size_t>(location.integer_at("start").value());
        if (start >= text.size()) {
            throw std::runtime_error("stale UIX declaration");
        }
        const auto prefix = std::string_view(text).substr(0, start);
        const auto line = std::count(prefix.begin(), prefix.end(), '\n') + 1;
        const auto column = start - prefix.rfind('\n');
        return std::make_pair(path + ":" + std::to_string(line) + ":", std::to_string(column));
    };
    std::string notes;
    for (const auto& symbol : list(index, "symbols")) {
        for (const auto& use : list(symbol, "uses")) {
            const auto path = fs::path(value(use, "file"));
            if (path.parent_path() != src || path.extension() != ".agni") {
                continue;
            }
            const auto [generated, col] = position(use);
            if (diagnostics.find(generated) != std::string_view::npos) {
                const auto [original, column] = position(symbol);
                notes +=
                    original + column + ": note: source of " + value(symbol, "qualified") + "\n";
                break;
            }
        }
    }
    return notes;
}
} // namespace crux::project
