#include "integrations/veyl/SymbolIndex.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "diagnostic_render.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Files.hpp"
#include "protocol/Json.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;
using Names = std::map<std::string, std::string>;
using Position = std::tuple<std::string, size_t, size_t>;

auto MemberName(std::string_view owner, std::string_view name) -> std::string
{
    std::string result;
    result.reserve(owner.size() + 1 + name.size());
    result.append(owner).append(".").append(name);
    return result;
}

auto Value(const Json& node, std::string_view name) -> std::string
{
    const auto* text = node.StringAt(name);
    return text ? *text : "";
}
auto List(const Json& node, std::string_view name) -> const std::vector<Json>&
{
    static const std::vector<Json> k_Empty;
    const auto* array = node.Get(name);
    return array && array->IsArray() ? array->Items() : k_Empty;
}
auto Leaf(const std::string& name) -> std::string
{
    return name.substr(name.rfind('.') + 1);
}
void BindUnique(Names& names, const std::string& key, const std::string& name)
{
    auto [it, fresh] = names.emplace(key, name);
    if (!fresh && it->second != name)
    {
        it->second.clear();
    }
}
auto FindName(const Names& names, const std::string& key) -> std::string
{
    const auto k_It = names.find(key);
    return k_It == names.end() ? "" : k_It->second;
}
auto TypeLabel(const Json& node) -> std::string
{
    auto ty = Value(node, "type");
    const auto k_Row = Value(node, "row");
    if (!k_Row.empty())
    {
        ty += "<" + k_Row + ">";
    }
    if (auto* optional = node.Get("optional"); optional && optional->AsBoolean())
    {
        ty += '?';
    }
    return ty;
}
auto Location(const Position& position) -> Json
{
    const auto& [k_File, k_Start, k_End] = position;
    auto result = Json::Object();
    result.Set("file", Json::String(k_File));
    result.Set("start", Json::Number(static_cast<int64_t>(k_Start)));
    result.Set("end", Json::Number(static_cast<int64_t>(k_End)));
    return result;
}

struct Symbol
{
    std::string m_Kind, m_Detail, m_Type;
    Position m_Definition;
    std::set<Position> m_Uses;
};

auto Letter(char c) -> bool
{
    return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || c == '_';
}

// UIX uses XML comments and markup text in addition to expression comments.
// Keep byte positions in the original buffer, never a normalized copy.
auto UixTokens(std::string_view text) -> std::vector<Token>
{
    std::vector<Token> result;
    bool markup = false;
    bool tag = false;
    bool control = false;
    size_t expr = 0;
    for (size_t i = 0; i < text.size();)
    {
        const auto k_Start = i;
        const char k_C = text[i++];
        const auto k_Rest = text.substr(k_Start);
        if (k_Rest.starts_with("<!--") || k_Rest.starts_with("/*") || k_Rest.starts_with("//"))
        {
            const std::string_view k_End = k_C == '<' ? "-->" : text[i] == '*' ? "*/" : "\n";
            const auto k_Pos = text.find(k_End, i + 1);
            if (k_Pos == std::string_view::npos)
            {
                break;
            }
            i = k_Pos + k_End.size();
            continue;
        }
        if (markup && !tag && !expr && !control && k_C != '@' && k_C != '<' && k_C != '{' && k_C != '}')
        {
            continue;
        }
        if (k_C == '"' || k_C == '\'')
        {
            while (i < text.size())
            {
                const char k_Next = text[i++];
                if (k_Next == k_C)
                {
                    break;
                }
                if (k_Next == '\\' && i < text.size())
                {
                    ++i;
                }
            }
            result.push_back({"", {k_Start, i}, Token::Kind::Text});
            continue;
        }
        if (k_C == '<' && expr == 0 && !control &&
            (markup || k_Start == 0 || std::string_view(" \t\r\n}").find(text[k_Start - 1]) != std::string_view::npos))
        {
            markup = tag = true;
        }
        if (markup && !tag && !expr)
        {
            if (k_C == '@')
            {
                control = true;
            }
            if (!control && k_C != '{' && k_C != '}')
            {
                continue;
            }
        }
        if (k_C == '>' && !expr)
        {
            tag = false;
        }
        if (k_C == '{')
        {
            if (control)
            {
                control = false;
            }
            else
            {
                ++expr;
            }
        }
        if (k_C == '}' && expr)
        {
            --expr;
        }
        if (k_C == ' ' || k_C == '\n' || k_C == '\r' || k_C == '\t')
        {
            continue;
        }
        if (Letter(k_C))
        {
            while (i < text.size() && (Letter(text[i]) || (text[i] >= '0' && text[i] <= '9')))
            {
                ++i;
            }
        }
        result.push_back({std::string(text.substr(k_Start, i - k_Start)),
                          {k_Start, i},
                          Letter(k_C) ? Token::Kind::Word : Token::Kind::Symbol});
    }
    return result;
}

struct File
{
    std::string m_Path, m_Text, m_Unit;
    std::vector<Token> m_Tokens;
    [[nodiscard]]
    auto Word(size_t index) const -> const std::string&
    {
        static const std::string k_Empty;
        return index < m_Tokens.size() ? m_Tokens[index].m_Text : k_Empty;
    }
    [[nodiscard]]
    auto At(size_t index, size_t offset = 0) const -> Position
    {
        const auto k_Span = m_Tokens[index].m_Span;
        return {m_Path, k_Span.m_Start + offset, k_Span.m_End};
    }
    [[nodiscard]]
    auto DeclaredUnit() const -> std::string
    {
        for (size_t i = 0; i + 2 < m_Tokens.size(); ++i)
        {
            if (Word(i) == "@" && (Word(i + 1) == "component" || Word(i + 1) == "module"))
            {
                std::string name = Word(i + 2);
                for (i += 3; Word(i) == "."; i += 2)
                {
                    name += "." + Word(i + 1);
                }
                return name;
            }
        }
        return {};
    }
    [[nodiscard]]
    auto Locate(const Json& decl, const std::string& name) const -> std::optional<Position>
    {
        const auto k_Start = decl.IntegerAt("start").value_or(-1);
        const auto k_End = decl.IntegerAt("end").value_or(-1);
        if (k_Start < 0 || k_End <= k_Start || static_cast<uint64_t>(k_End) > m_Text.size())
        {
            return {};
        }
        auto token = std::lower_bound(m_Tokens.begin(), m_Tokens.end(), static_cast<size_t>(k_Start),
                                      [](const Token& item, size_t byte)
                                      {
                                          return item.m_Span.m_Start < byte;
                                      });
        for (; token != m_Tokens.end() && token->m_Span.m_End <= static_cast<size_t>(k_End); ++token)
        {
            if (token->m_Kind == Token::Kind::Word && token->m_Text == name)
            {
                return Position{m_Path, token->m_Span.m_Start, token->m_Span.m_End};
            }
        }
        return {};
    }
};

auto ReadFileText(const Fs::path& path) -> std::expected<std::string, std::string>
{
    auto read = ReadBounded(path, size_t{256} * 1024 * 1024);
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return std::unexpected("cannot read file: " + path.string());
    }
    return std::move(read.m_Text);
}

struct Index
{
    const Package& m_Owner;
    std::string_view m_ModuleName;
    std::map<std::string, File> m_Files;
    std::map<std::string, Symbol> m_Symbols;
    Names m_Modules, m_Components, m_Types, m_Wrappers, m_NativeModules;
    std::vector<std::string> m_Uix;
    Index(const Package& package, std::string_view module) : m_Owner(package), m_ModuleName(module)
    {
    }

    auto OpenFile(const Fs::path& path) -> std::expected<File*, std::string>
    {
        std::error_code ec;
        const auto k_KeyPath = Fs::canonical(path, ec);
        if (ec)
        {
            return std::unexpected("cannot resolve file: " + path.string());
        }
        const auto k_Key = k_KeyPath.string();
        auto [it, added] = m_Files.try_emplace(k_Key);
        auto& doc = it->second;
        if (!added)
        {
            return &doc;
        }
        doc.m_Path = k_Key;
        auto text = ReadFileText(path);
        if (!text)
        {
            return std::unexpected(text.error());
        }
        doc.m_Text = std::move(*text);
        if (path.extension() == ".uix")
        {
            doc.m_Tokens = UixTokens(doc.m_Text);
            doc.m_Unit = doc.DeclaredUnit();
            if (!doc.m_Unit.empty())
            {
                BindUnique(m_Modules, doc.m_Unit, k_Key);
            }
            m_Uix.push_back(k_Key);
        }
        else
        {
            Source source{k_Key, std::move(doc.m_Text), {}};
            if (!TryLex(source, doc.m_Tokens))
            {
                // A consumer is often half-edited while its UI contract builds.
                doc.m_Tokens.clear();
            }
            doc.m_Text = std::move(source.m_Text);
        }
        return &doc;
    }

    void Use(const std::string& key, const Position& pos)
    {
        const auto k_It = m_Symbols.find(key);
        if (k_It == m_Symbols.end() || k_It->second.m_Definition == pos)
        {
            return;
        }
        const auto& [k_Path, k_Begin, k_End] = pos;
        if (m_Files.at(k_Path).m_Text.compare(k_Begin, k_End - k_Begin, Leaf(key)) == 0)
        {
            k_It->second.m_Uses.insert(pos);
        }
    }

    void Details(const Json& meta, const std::string& host)
    {
        m_Symbols[host].m_Detail = "component " + host;
        for (const auto& item : List(meta, "slots"))
        {
            const auto k_Name = Value(item, "name");
            auto& field = m_Symbols[MemberName(host, k_Name)];
            field.m_Detail = Value(item, "kind") + " " + k_Name + ": " + TypeLabel(item);
            field.m_Type = Value(item, "row");
            if (field.m_Type.empty())
            {
                field.m_Type = Value(item, "type");
            }
        }
        for (const auto& item : List(meta, "events"))
        {
            const auto k_Name = Value(item, "name");
            std::string sig = "event " + k_Name + "(";
            bool first = true;
            for (const auto& arg : List(item, "args"))
            {
                const auto k_Key = Value(arg, "name");
                auto& param = m_Symbols[MemberName(MemberName(host, k_Name), k_Key)];
                param.m_Detail = k_Key + ": " + TypeLabel(arg);
                if (!first)
                {
                    sig += ", ";
                }
                sig += param.m_Detail;
                first = false;
            }
            m_Symbols[MemberName(host, k_Name)].m_Detail = sig + ")";
        }
        for (const auto& type : List(meta, "types"))
        {
            const auto k_Name = Value(type, "name");
            m_Symbols[k_Name].m_Detail = Value(type, "kind") + " " + k_Name;
            BindUnique(m_Types, Leaf(k_Name), k_Name);
            for (const auto& field : List(type, "fields"))
            {
                const auto k_Key = Value(field, "name");
                auto& member = m_Symbols[MemberName(k_Name, k_Key)];
                member.m_Detail = k_Key + ": " + TypeLabel(field);
                member.m_Type = Value(field, "type");
            }
            for (const auto& member : List(type, "members"))
            {
                const auto k_Key = Value(member, "name");
                auto* tag = member.Get("tag");
                if (tag)
                {
                    m_Symbols[MemberName(k_Name, k_Key)].m_Detail = k_Key + " = " + tag->Text();
                }
            }
        }
    }

    auto Metadata(const Fs::path& path) -> std::expected<void, std::string>
    {
        auto text = ReadFileText(path);
        if (!text)
        {
            return std::unexpected(text.error());
        }
        const auto k_MetaOutcome = TryParseJson(*text);
        if (!k_MetaOutcome.m_Value)
        {
            return std::unexpected(k_MetaOutcome.m_Error);
        }
        const auto& meta = *k_MetaOutcome.m_Value;
        const auto k_Host = Value(meta, "component");
        if (k_Host.empty())
        {
            return {};
        }
        BindUnique(m_Components, Leaf(k_Host), k_Host);
        BindUnique(m_Wrappers, path.stem().stem().string(), k_Host);
        Details(meta, k_Host);
        const auto* source = meta.Get("source");
        if (!source)
        {
            return {};
        }
        for (const auto& declaration : List(*source, "declarations"))
        {
            const auto k_Key = Value(declaration, "name");
            const auto k_Kind = Value(declaration, "kind");
            const auto k_Unit = Value(declaration, "unit");
            auto filename = FindName(m_Modules, k_Unit);
            // Inferred component names have no written declaration. Match only
            // a unique file stem and verify every written member at its span.
            if (filename.empty() && !m_Modules.contains(k_Unit))
            {
                for (const auto& input : m_Uix)
                {
                    const auto& f = m_Files.at(input);
                    if ((!f.m_Unit.empty() && f.m_Unit != k_Unit) || Fs::path(input).stem() != Leaf(k_Unit))
                    {
                        continue;
                    }
                    if (!filename.empty())
                    {
                        filename.clear();
                        break;
                    }
                    filename = input;
                }
                if (!filename.empty())
                {
                    m_Files.at(filename).m_Unit = k_Unit;
                    m_Modules.emplace(k_Unit, filename);
                }
            }
            if (filename.empty())
            {
                continue;
            }
            auto& f = m_Files.at(filename);
            const auto k_Pos = f.Locate(declaration, Leaf(k_Key));
            if (!k_Pos)
            {
                continue;
            }
            auto& symbol = m_Symbols[k_Key];
            symbol.m_Kind = k_Kind;
            symbol.m_Definition = *k_Pos;
            if (symbol.m_Detail.empty())
            {
                const auto k_Begin = std::get<1>(*k_Pos);
                const bool k_Param = k_Kind == "parameter" || k_Kind == "content_parameter";
                auto end = f.m_Text.find_first_of(k_Param ? ",)\r\n" : "{\r\n", k_Begin);
                if (end == std::string::npos)
                {
                    end = f.m_Text.size();
                }
                while (end > k_Begin && (f.m_Text[end - 1] == ' ' || f.m_Text[end - 1] == '\t'))
                {
                    --end;
                }
                const std::string k_Heading = k_Kind == "handler" ? "fn " : k_Param ? "" : k_Kind + " ";
                symbol.m_Detail = k_Heading + f.m_Text.substr(k_Begin, std::min(size_t{256}, end - k_Begin));
            }
        }
        return {};
    }

    auto NativeModels(const Fs::path& revision) -> std::expected<void, std::string>
    {
        const auto k_Map = revision / "models/types.origin.json";
        std::error_code ec;
        if (!Fs::is_regular_file(k_Map, ec) || ec)
        {
            return {};
        }
        auto text = ReadFileText(k_Map);
        if (!text)
        {
            return std::unexpected(text.error());
        }
        const auto k_OriginsOutcome = TryParseJson(*text);
        if (!k_OriginsOutcome.m_Value)
        {
            return std::unexpected(k_OriginsOutcome.m_Error);
        }
        const auto& origins = *k_OriginsOutcome.m_Value;
        for (const auto& decl : List(origins, "declarations"))
        {
            const auto k_Key = Value(decl, "id");
            const auto k_It = m_Symbols.find(k_Key);
            if (k_It == m_Symbols.end())
            {
                continue;
            }
            const Fs::path k_Relative = Value(decl, "file");
            if (k_Relative.is_absolute() || k_Relative.has_root_name() ||
                std::ranges::find(k_Relative, "..") != k_Relative.end())
            {
                continue;
            }
            const auto k_Path = m_Owner.m_SourceRoot / k_Relative;
            if (!Fs::is_regular_file(k_Path, ec) || ec)
            {
                continue;
            }
            auto doc = OpenFile(k_Path);
            if (!doc)
            {
                return std::unexpected(doc.error());
            }
            auto pos = (*doc)->Locate(decl, Leaf(k_Key));
            if (!pos)
            {
                continue;
            }
            auto& symbol = k_It->second;
            if (!std::get<0>(symbol.m_Definition).empty())
            {
                symbol.m_Uses.insert(symbol.m_Definition);
            }
            symbol.m_Definition = *pos;
            if (symbol.m_Kind == "enum" || symbol.m_Kind == "record")
            {
                const auto k_Native = Value(decl, "native");
                m_NativeModules[k_Key] = k_Native.substr(0, k_Native.rfind("::"));
            }
        }
        return {};
    }

    [[nodiscard]]
    auto DataType(const std::string& key) const -> std::string
    {
        const auto k_It = m_Symbols.find(key);
        return k_It == m_Symbols.end() ? "" : k_It->second.m_Type;
    }

    void UixReferences(const File& f)
    {
        if (f.m_Unit.empty())
        {
            return;
        }
        Names rows;
        std::string callable;
        std::string tag;
        int depth = 0;
        int tagDepth = -1;
        bool inTag = false;
        const auto k_W = [&](size_t i) -> const std::string&
        {
            return f.Word(i);
        };
        for (size_t i = 0; i < f.m_Tokens.size(); ++i)
        {
            const auto& name = k_W(i);
            if (name == "{")
            {
                ++depth;
            }
            if (name == "}" && --depth <= 0)
            {
                callable.clear();
            }
            if (name == "<" && f.m_Tokens[i].m_Kind == Token::Kind::Symbol &&
                (k_W(i + 1) == "/" || (i + 1 < f.m_Tokens.size() && f.m_Tokens[i + 1].m_Kind == Token::Kind::Word)) &&
                k_W(i - 1) != "list" && k_W(i - 1) != "model")
            {
                inTag = true;
                tagDepth = depth;
                tag = FindName(m_Components, k_W(i + 1));
            }
            if (name == ">" && depth == tagDepth)
            {
                inTag = false;
            }
            if (name == "@")
            {
                callable = k_W(i + 1) == "fn" ? f.m_Unit + "." + k_W(i + 2) : "";
                if (k_W(i + 1) == "foreach" && k_W(i + 2) == "(" && k_W(i + 4) == "in")
                {
                    BindUnique(rows, k_W(i + 3), DataType(f.m_Unit + "." + k_W(i + 5)));
                }
                continue;
            }
            if (f.m_Tokens[i].m_Kind != Token::Kind::Word || k_W(i - 1) == "@")
            {
                continue;
            }
            if (inTag && depth == tagDepth && k_W(i + 1) == "=")
            {
                if (!tag.empty())
                {
                    Use(MemberName(tag, name), f.At(i));
                }
                continue;
            }
            if (k_W(i - 1) == ".")
            {
                const auto& base = k_W(i - 2);
                auto ownerType = FindName(rows, base);
                if (ownerType.empty())
                {
                    ownerType = DataType(f.m_Unit + "." + base);
                }
                if (ownerType.empty())
                {
                    ownerType = FindName(m_Types, base);
                }
                if (!ownerType.empty())
                {
                    Use(MemberName(ownerType, name), f.At(i));
                }
                else if (const auto k_Target = FindName(m_Types, name); !k_Target.empty())
                {
                    Use(k_Target, f.At(i));
                }
                continue;
            }
            if ((k_W(i - 1) == "<" && k_W(i - 2) != "list" && k_W(i - 2) != "model") ||
                (k_W(i - 1) == "/" && k_W(i - 2) == "<"))
            {
                Use(FindName(m_Components, name), f.At(i));
                continue;
            }
            if (k_W(i + 1) == ":" && k_W(i - 1) != ":")
            {
                continue;
            }
            if (!callable.empty() && m_Symbols.contains(MemberName(callable, name)))
            {
                Use(MemberName(callable, name), f.At(i));
            }
            else if (m_Symbols.contains(MemberName(f.m_Unit, name)))
            {
                Use(MemberName(f.m_Unit, name), f.At(i));
            }
            else
            {
                Use(FindName(m_Types, name), f.At(i));
            }
        }
    }

    void AgniReferences(const File& f, const std::string& generated)
    {
        const bool k_Wrapper = !generated.empty();
        auto w = [&](size_t i) -> const std::string&
        {
            return f.Word(i);
        };
        Names visible;
        if (k_Wrapper)
        {
            visible.emplace(Leaf(generated), generated);
        }
        // A bare same-spelled identifier in an unrelated Agni file is not a
        // reference. Require an import, a matched declaration, or a receiver.
        for (size_t i = 0; i < f.m_Tokens.size(); ++i)
        {
            if (w(i) != "import")
            {
                continue;
            }
            const bool k_Ui = k_Wrapper || w(i + 1) == m_ModuleName;
            const auto k_Specific = k_Ui ? FindName(m_Wrappers, w(i + 3)) : "";
            std::string origin;
            for (size_t j = i + 1; w(j + 1) == "::"; j += 2)
            {
                if (!origin.empty())
                {
                    origin += "::";
                }
                origin += w(j);
            }
            for (++i; i < f.m_Tokens.size() && w(i) != ";"; ++i)
            {
                const auto& word = w(i);
                if (w(i + 1) == "::" || w(i - 1) == "as")
                {
                    continue;
                }
                auto target = k_Ui ? FindName(m_Components, word) : "";
                if (!k_Specific.empty() && Leaf(k_Specific) == word)
                {
                    target = k_Specific;
                }
                if (target.empty())
                {
                    target = FindName(m_Types, word);
                    if (!k_Ui && (origin.empty() || FindName(m_NativeModules, target) != origin))
                    {
                        continue;
                    }
                }
                if (target.empty())
                {
                    continue;
                }
                BindUnique(visible, w(i + 1) == "as" ? w(i + 2) : word, target);
                Use(target, f.At(i));
            }
        }
        for (const auto& [k_Key, k_Symbol] : m_Symbols)
        {
            if (std::get<0>(k_Symbol.m_Definition) == f.m_Path &&
                (k_Symbol.m_Kind == "enum" || k_Symbol.m_Kind == "record"))
            {
                BindUnique(visible, Leaf(k_Key), k_Key);
            }
        }
        std::vector<Names> scopes(1);
        Names params;
        bool function = false;
        auto resolved = [&](const std::string& name)
        {
            for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
            {
                if (const auto k_Found = it->find(name); k_Found != it->end())
                {
                    return k_Found->second;
                }
            }
            return FindName(visible, name);
        };
        const auto k_FromGetter = [&](size_t i)
        {
            auto receiver = resolved(w(i));
            if (w(i + 1) != ".")
            {
                return receiver;
            }
            if (w(i + 2).starts_with("get_"))
            {
                return DataType(receiver + "." + w(i + 2).substr(4));
            }
            if (w(i + 2).starts_with("mount"))
            {
                return receiver;
            }
            return std::string{};
        };
        const auto& tokens = f.m_Tokens;
        for (size_t i = 0; i < tokens.size(); ++i)
        {
            const auto& name = w(i);
            if (name == "{")
            {
                scopes.push_back(std::move(params));
                params.clear();
                function = false;
                auto ownerName = resolved(w(i - 1));
                if (k_Wrapper && w(i - 1).ends_with("_Args"))
                {
                    const auto k_Key = Leaf(generated) + "_";
                    if (w(i - 1).starts_with(k_Key))
                    {
                        ownerName = generated + "." + w(i - 1).substr(k_Key.size(), w(i - 1).size() - k_Key.size() - 5);
                    }
                }
                else if (k_Wrapper && w(i - 1).ends_with("Projection"))
                {
                    ownerName = FindName(m_Types, w(i - 1).substr(0, w(i - 1).size() - 10));
                }
                if (w(i - 1).ends_with("_Props"))
                {
                    ownerName = FindName(m_Components, w(i - 1).substr(0, w(i - 1).size() - 6));
                }
                if (!ownerName.empty())
                {
                    scopes.back()["$literal"] = ownerName;
                }
                continue;
            }
            if (name == "}")
            {
                if (scopes.size() > 1)
                {
                    scopes.pop_back();
                }
                continue;
            }
            if (tokens[i].m_Kind != Token::Kind::Word)
            {
                continue;
            }
            if (name == "fn")
            {
                function = true;
                params.clear();
            }
            if (function && w(i + 1) == ":" && (w(i - 1) == "(" || w(i - 1) == ","))
            {
                size_t j = i + 2;
                if (w(j) == "&")
                {
                    ++j;
                }
                if (w(j) == "mut")
                {
                    ++j;
                }
                params[name] = FindName(visible, w(j));
            }
            if (name == "let" || name == "var")
            {
                const auto k_Offset = w(i + 1) == "(" ? 2U : 1U;
                const auto& var = w(i + k_Offset);
                size_t j = i + k_Offset + 1;
                if (k_Offset == 2)
                {
                    while (j < tokens.size() && w(j) != ")" && w(j) != ";")
                    {
                        ++j;
                    }
                }
                if (w(j) == ")")
                {
                    ++j;
                }
                std::string type;
                if (w(j) == "=")
                {
                    type = k_FromGetter(j + (w(j + 1) == "try" ? 2 : 1));
                }
                if (w(j) == ":")
                {
                    type = resolved(w(j + (w(j + 1) == "&" ? 2 : 1)));
                }
                scopes.back()[var] = type;
                continue;
            }
            if (w(i - 1) == "." && w(i + 1) == "(")
            {
                auto receiver = resolved(w(i - 2));
                if (k_Wrapper && (w(i - 2) == "self" || w(i - 2) == "parent"))
                {
                    receiver = generated;
                }
                if (!receiver.empty() && m_Symbols.contains(receiver) && m_Symbols.at(receiver).m_Kind == "component")
                {
                    for (const std::string_view k_Method :
                         {"decode_event_", "watch_", "clear_", "read_", "upsert_", "remove_", "set_", "get_", "on_"})
                    {
                        if (name.starts_with(k_Method))
                        {
                            Use(MemberName(receiver, std::string_view(name).substr(k_Method.size())),
                                f.At(i, k_Method.size()));
                            break;
                        }
                    }
                }
            }
            else if (w(i - 1) == ".")
            {
                auto receiver = resolved(w(i - 2));
                if (k_Wrapper && (w(i - 2) == "Slot" || w(i - 2) == "Event" || w(i - 2) == "props"))
                {
                    receiver = generated;
                }
                if (!receiver.empty())
                {
                    Use(MemberName(receiver, name), f.At(i));
                }
                else if (w(i - 2) == ":" && w(i - 3) != "")
                {
                    const auto k_Field = FindName(scopes.back(), "$literal");
                    Use(MemberName(DataType(MemberName(k_Field, w(i - 3))), name), f.At(i));
                }
            }
            else if (w(i + 1) == ":")
            {
                const auto k_Key = FindName(scopes.back(), "$literal");
                if (!k_Key.empty())
                {
                    Use(MemberName(k_Key, name), f.At(i));
                }
                else if (k_Wrapper && w(i - 1) == "pub")
                {
                    Use(MemberName(generated, name), f.At(i));
                }
            }
            else if (w(i - 1) != "let" && w(i - 1) != "var" && w(i - 1) != "fn")
            {
                Use(FindName(visible, name), f.At(i));
            }
        }
    }

    [[nodiscard]]
    auto Serialize() const -> std::string
    {
        auto out = Json::Object();
        out.Set("format", Json::Number(1));
        auto entries = Json::Array();
        std::set<std::string> indexed;
        for (const auto& [k_Key, k_Symbol] : m_Symbols)
        {
            const auto& file = std::get<0>(k_Symbol.m_Definition);
            if (file.empty() || k_Symbol.m_Kind.empty())
            {
                continue;
            }
            indexed.insert(file);
            Json node = Location(k_Symbol.m_Definition);
            node.Set("name", Json::String(Leaf(k_Key)));
            node.Set("qualified", Json::String(k_Key));
            node.Set("kind", Json::String(k_Symbol.m_Kind));
            node.Set("detail", Json::String(k_Symbol.m_Detail));
            auto refs = Json::Array();
            for (const auto& pos : k_Symbol.m_Uses)
            {
                if (pos == k_Symbol.m_Definition)
                {
                    continue;
                }
                indexed.insert(std::get<0>(pos));
                refs.Push(Location(pos));
            }
            node.Set("uses", std::move(refs));
            entries.Push(std::move(node));
        }
        auto hashes = Json::Object();
        for (const auto& path : indexed)
        {
            hashes.Set(path, Json::String(sha256_hex(m_Files.at(path).m_Text)));
        }
        out.Set("sha256", std::move(hashes));
        out.Set("symbols", std::move(entries));
        return out.Dump() + "\n";
    }
};
} // namespace

auto TryIndexSymbols(const Package& owner, std::string_view module, const Fs::path& revision, const Fs::path& src)
    -> std::expected<bool, std::string>
{
    Index index(owner, module);
    auto depsText = ReadFileText(revision / "inputs.json");
    if (!depsText)
    {
        return std::unexpected(depsText.error());
    }
    auto depsOutcome = TryParseJson(*depsText);
    if (!depsOutcome.m_Value)
    {
        return std::unexpected(depsOutcome.m_Error);
    }
    const auto& deps = *depsOutcome.m_Value;
    std::error_code ec;
    for (const auto& dep : List(deps, "inputs"))
    {
        if (!dep.IsString())
        {
            continue;
        }
        const Fs::path k_Path = dep.Text();
        if (k_Path.extension() == ".uix" && Fs::is_regular_file(k_Path, ec) && !ec)
        {
            if (auto ok = index.OpenFile(k_Path); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    std::set<Fs::path> metadata;
    Fs::directory_iterator metaIt(revision / "meta", ec);
    const Fs::directory_iterator k_MetaEnd;
    if (ec)
    {
        return std::unexpected(ec.message());
    }
    for (; metaIt != k_MetaEnd; metaIt.increment(ec))
    {
        std::error_code entryEc;
        if (metaIt->is_regular_file(entryEc) && !entryEc && metaIt->path().filename().string().ends_with(".meta.json"))
        {
            metadata.insert(metaIt->path());
        }
    }
    if (ec)
    {
        return std::unexpected(ec.message());
    }
    for (const auto& path : metadata)
    {
        if (auto ok = index.Metadata(path); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    if (auto ok = index.NativeModels(revision); !ok)
    {
        return std::unexpected(ok.error());
    }
    for (const auto& path : index.m_Uix)
    {
        index.UixReferences(index.m_Files.at(path));
    }
    for (const auto& [k_Name, k_Host] : index.m_Wrappers)
    {
        const auto k_Path = src / (k_Name + ".agni");
        if (Fs::is_regular_file(k_Path, ec) && !ec)
        {
            auto doc = index.OpenFile(k_Path);
            if (!doc)
            {
                return std::unexpected(doc.error());
            }
            index.AgniReferences(**doc, k_Host);
        }
    }
    std::set<Fs::path> consumers;
    Fs::recursive_directory_iterator it(owner.m_SourceRoot, ec);
    const Fs::recursive_directory_iterator k_End;
    if (ec)
    {
        return std::unexpected(ec.message());
    }
    for (; it != k_End; it.increment(ec))
    {
        std::error_code entryEc;
        const auto& path = it->path();
        if ((it->is_symlink(entryEc) && !entryEc) || path.filename() == ".agni" || path.filename() == ".git")
        {
            it.disable_recursion_pending();
        }
        else if (it->is_regular_file(entryEc) && !entryEc && path.extension() == ".agni")
        {
            consumers.insert(path);
        }
    }
    if (ec)
    {
        return std::unexpected(ec.message());
    }
    if (!owner.m_Entry.empty() && Fs::is_regular_file(owner.m_Entry, ec) && !ec)
    {
        consumers.insert(owner.m_Entry);
    }
    for (const auto& path : consumers)
    {
        auto doc = index.OpenFile(path);
        if (!doc)
        {
            return std::unexpected(doc.error());
        }
        index.AgniReferences(**doc, {});
    }
    const auto k_Report = index.Serialize();
    const auto k_Path = revision / "symbols.json";
    if (Fs::is_regular_file(k_Path, ec) && !ec)
    {
        auto existing = ReadFileText(k_Path);
        if (existing && *existing == k_Report)
        {
            return false;
        }
    }
    if (auto ok = TryReplaceFileContents(k_Path, k_Report); !ok)
    {
        return std::unexpected(ok.error());
    }
    return true;
}

auto TryBindingNotes(const Fs::path& revision, const Fs::path& src, std::string_view diagnostics)
    -> std::expected<std::string, std::string>
{
    auto indexText = ReadFileText(revision / "symbols.json");
    if (!indexText)
    {
        return std::unexpected(indexText.error());
    }
    const auto k_IndexOutcome = TryParseJson(*indexText);
    if (!k_IndexOutcome.m_Value)
    {
        return std::unexpected(k_IndexOutcome.m_Error);
    }
    const auto& index = *k_IndexOutcome.m_Value;
    std::map<std::string, std::string> texts;
    const auto k_Position = [&](const Json& location) -> std::expected<std::pair<std::string, std::string>, std::string>
    {
        const auto k_Path = Value(location, "file");
        auto [it, fresh] = texts.try_emplace(k_Path);
        if (fresh)
        {
            auto read = ReadFileText(k_Path);
            if (!read)
            {
                return std::unexpected(read.error());
            }
            it->second = std::move(*read);
        }
        const auto& text = it->second;
        const auto k_StartOpt = location.IntegerAt("start");
        if (!k_StartOpt || *k_StartOpt < 0)
        {
            return std::unexpected("stale UIX declaration");
        }
        const auto k_Start = static_cast<size_t>(*k_StartOpt);
        if (k_Start >= text.size())
        {
            return std::unexpected("stale UIX declaration");
        }
        const auto k_Prefix = std::string_view(text).substr(0, k_Start);
        const auto k_Line = std::count(k_Prefix.begin(), k_Prefix.end(), '\n') + 1;
        const auto k_Column = k_Start - k_Prefix.rfind('\n');
        return std::make_pair(k_Path + ":" + std::to_string(k_Line) + ":", std::to_string(k_Column));
    };
    std::string notes;
    for (const auto& symbol : List(index, "symbols"))
    {
        for (const auto& use : List(symbol, "uses"))
        {
            const auto k_Path = Fs::path(Value(use, "file"));
            if (k_Path.parent_path() != src || k_Path.extension() != ".agni")
            {
                continue;
            }
            auto genPos = k_Position(use);
            if (!genPos)
            {
                return std::unexpected(genPos.error());
            }
            const auto& [k_Generated, k_Col] = *genPos;
            (void)k_Col;
            if (diagnostics.find(k_Generated) != std::string_view::npos)
            {
                auto origPos = k_Position(symbol);
                if (!origPos)
                {
                    return std::unexpected(origPos.error());
                }
                const auto& [k_Original, k_Column] = *origPos;
                notes += k_Original + k_Column + ": note: source of " + Value(symbol, "qualified") + "\n";
                break;
            }
        }
    }
    return notes;
}

} // namespace Agni::Project
