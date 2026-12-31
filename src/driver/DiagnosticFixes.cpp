#include "driver/DiagnosticFixes.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "driver/FileRequest.hpp"
#include "ImportInsertion.hpp"
#include "platform/Files.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
auto IsIdentStart(char c) -> bool
{
    return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}

auto IsIdentChar(char c) -> bool
{
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

auto IsPlainIdent(std::string_view s) -> bool
{
    if (s.empty() || !IsIdentStart(s.front()))
    {
        return false;
    }
    for (const char k_C : s)
    {
        if (!IsIdentChar(k_C))
        {
            return false;
        }
    }
    return true;
}

auto Trim(std::string_view s) -> std::string_view
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0)
    {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0)
    {
        s.remove_suffix(1);
    }
    return s;
}

auto NormalizeModulePath(std::string_view path) -> std::string
{
    std::string out;
    out.reserve(path.size() + 4);
    for (const char k_C : path)
    {
        if (k_C == '.')
        {
            out.append("::");
        }
        else if (std::isspace(static_cast<unsigned char>(k_C)) == 0)
        {
            out.push_back(k_C);
        }
    }
    return out;
}

auto SegmentCount(std::string_view path) -> std::size_t
{
    if (path.empty())
    {
        return 0;
    }
    std::size_t count = 1;
    std::size_t pos = 0;
    while ((pos = path.find("::", pos)) != std::string_view::npos)
    {
        ++count;
        pos += 2;
    }
    return count;
}

auto LastSegment(std::string_view path) -> std::string_view
{
    const auto k_Pos = path.rfind("::");
    if (k_Pos == std::string_view::npos)
    {
        return path;
    }
    return path.substr(k_Pos + 2);
}

auto ExtractBetween(std::string_view text, std::string_view prefix, char endChar) -> std::optional<std::string_view>
{
    const auto k_Start = text.find(prefix);
    if (k_Start == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_ValStart = k_Start + prefix.size();
    const auto k_End = text.find(endChar, k_ValStart);
    if (k_End == std::string_view::npos || k_End == k_ValStart)
    {
        return std::nullopt;
    }
    return text.substr(k_ValStart, k_End - k_ValStart);
}

auto LexTextQuiet(std::string_view filePath, std::string_view text, std::vector<Token>& tokens) -> bool
{
    Source scratch{std::string(filePath), std::string(text), {}};
    tokens.clear();
    return TryLex(scratch, tokens) && scratch.m_Diagnostics.empty();
}

auto FindLastImportEnd(const std::string& filePath, const std::string& text) -> std::size_t
{
    std::vector<Token> tokens;
    if (!LexTextQuiet(filePath, text, tokens))
    {
        return 0;
    }
    std::size_t lastEnd = 0;
    int braceDepth = 0;
    for (std::size_t i = 0; i < tokens.size(); ++i)
    {
        const auto& tok = tokens[i];
        if (tok.m_Kind == Token::Kind::End)
        {
            break;
        }
        if (tok.m_Kind == Token::Kind::Symbol)
        {
            if (tok.m_Text == "{")
            {
                ++braceDepth;
            }
            else if (tok.m_Text == "}")
            {
                if (braceDepth > 0)
                {
                    --braceDepth;
                }
            }
            continue;
        }
        if (braceDepth != 0)
        {
            continue;
        }
        const bool k_PubImport = tok.m_Kind == Token::Kind::Word && tok.m_Text == "pub" && i + 1 < tokens.size() &&
                                 tokens[i + 1].m_Kind == Token::Kind::Word && tokens[i + 1].m_Text == "import";
        const bool k_Import = tok.m_Kind == Token::Kind::Word && tok.m_Text == "import";
        if (k_PubImport || k_Import)
        {
            int groupDepth = 0;
            for (std::size_t j = i + (k_PubImport ? 2 : 1); j < tokens.size(); ++j)
            {
                const auto& cur = tokens[j];
                if (cur.m_Kind == Token::Kind::End)
                {
                    break;
                }
                if (cur.m_Kind == Token::Kind::Symbol && cur.m_Text == "{")
                {
                    ++groupDepth;
                }
                else if (cur.m_Kind == Token::Kind::Symbol && cur.m_Text == "}")
                {
                    if (groupDepth > 0)
                    {
                        --groupDepth;
                    }
                }
                else if (groupDepth == 0 && cur.m_Kind == Token::Kind::Symbol && cur.m_Text == ";")
                {
                    lastEnd = std::max(lastEnd, cur.m_Span.m_End);
                    i = j;
                    break;
                }
            }
        }
    }
    return lastEnd;
}

auto CollectAlreadyImported(const std::string& filePath, const std::string& text) -> std::set<std::string>
{
    std::set<std::string> imported;
    std::vector<Token> tokens;
    if (!LexTextQuiet(filePath, text, tokens))
    {
        return imported;
    }
    int braceDepth = 0;
    for (std::size_t i = 0; i < tokens.size(); ++i)
    {
        const auto& tok = tokens[i];
        if (tok.m_Kind == Token::Kind::End)
        {
            break;
        }
        if (tok.m_Kind == Token::Kind::Symbol)
        {
            if (tok.m_Text == "{")
            {
                ++braceDepth;
            }
            else if (tok.m_Text == "}" && braceDepth > 0)
            {
                --braceDepth;
            }
            continue;
        }
        if (braceDepth != 0 || tok.m_Kind != Token::Kind::Word || tok.m_Text != "import")
        {
            continue;
        }
        std::string prefix;
        std::size_t j = i + 1;
        while (j < tokens.size() && tokens[j].m_Kind != Token::Kind::End)
        {
            const auto& cur = tokens[j];
            if (cur.m_Kind == Token::Kind::Symbol && cur.m_Text == ";")
            {
                if (!prefix.empty())
                {
                    imported.insert(NormalizeModulePath(prefix));
                }
                i = j;
                break;
            }
            if (cur.m_Kind == Token::Kind::Word && cur.m_Text == "as")
            {
                if (!prefix.empty())
                {
                    imported.insert(NormalizeModulePath(prefix));
                }
                while (j < tokens.size() && !(tokens[j].m_Kind == Token::Kind::Symbol && tokens[j].m_Text == ";"))
                {
                    ++j;
                }
                i = j;
                break;
            }
            if (cur.m_Kind == Token::Kind::Symbol && cur.m_Text == "{")
            {
                ++j;
                std::string item;
                while (j < tokens.size() && tokens[j].m_Kind != Token::Kind::End)
                {
                    if (tokens[j].m_Kind == Token::Kind::Symbol && tokens[j].m_Text == "}")
                    {
                        if (!item.empty())
                        {
                            imported.insert(NormalizeModulePath(prefix + item));
                        }
                        break;
                    }
                    if (tokens[j].m_Kind == Token::Kind::Symbol && tokens[j].m_Text == ",")
                    {
                        if (!item.empty())
                        {
                            imported.insert(NormalizeModulePath(prefix + item));
                            item.clear();
                        }
                    }
                    else if (tokens[j].m_Kind == Token::Kind::Word && tokens[j].m_Text != "as")
                    {
                        if (item.empty())
                        {
                            item = tokens[j].m_Text;
                        }
                    }
                    ++j;
                }
                while (j < tokens.size() && !(tokens[j].m_Kind == Token::Kind::Symbol && tokens[j].m_Text == ";"))
                {
                    ++j;
                }
                i = j;
                break;
            }
            prefix.append(cur.m_Text);
            ++j;
        }
    }
    return imported;
}

struct ModuleIndex
{
    bool m_Loaded = false;
    std::set<std::string> m_Modules;
    // Public symbol name -> set of canonical module paths exporting it.
    std::map<std::string, std::set<std::string>> m_SymbolToModules;
    // Unqualified struct name -> map<fieldName, fieldTypeSpelling>
    std::map<std::string, std::map<std::string, std::string>> m_StructFields;
};

auto ParseModuleName(const std::vector<Token>& tokens) -> std::string
{
    for (std::size_t i = 0; i < tokens.size(); ++i)
    {
        if (tokens[i].m_Kind == Token::Kind::Word && tokens[i].m_Text == "module")
        {
            std::string path;
            for (std::size_t j = i + 1; j < tokens.size(); ++j)
            {
                if (tokens[j].m_Kind == Token::Kind::Symbol && tokens[j].m_Text == ";")
                {
                    return NormalizeModulePath(path);
                }
                if (tokens[j].m_Kind == Token::Kind::Word ||
                    (tokens[j].m_Kind == Token::Kind::Symbol && (tokens[j].m_Text == "::" || tokens[j].m_Text == ".")))
                {
                    path.append(tokens[j].m_Text);
                }
                else
                {
                    break;
                }
            }
            break;
        }
    }
    return {};
}

void RecordStructFieldsFromTokens(const std::vector<Token>& tokens,
                                  std::map<std::string, std::map<std::string, std::string>>& outStructs)
{
    int braceDepth = 0;
    for (std::size_t i = 0; i < tokens.size(); ++i)
    {
        const auto& tok = tokens[i];
        if (tok.m_Kind == Token::Kind::End)
        {
            break;
        }
        if (tok.m_Kind == Token::Kind::Symbol)
        {
            if (tok.m_Text == "{")
            {
                ++braceDepth;
            }
            else if (tok.m_Text == "}" && braceDepth > 0)
            {
                --braceDepth;
            }
            continue;
        }
        if (braceDepth != 0 || tok.m_Kind != Token::Kind::Word || tok.m_Text != "struct")
        {
            continue;
        }
        if (i + 2 >= tokens.size() || tokens[i + 1].m_Kind != Token::Kind::Word)
        {
            continue;
        }
        const std::string& structName = tokens[i + 1].m_Text;
        std::size_t j = i + 2;
        int angleDepth = 0;
        while (j < tokens.size() && tokens[j].m_Kind != Token::Kind::End)
        {
            if (tokens[j].m_Kind == Token::Kind::Symbol)
            {
                if (tokens[j].m_Text == "<")
                {
                    ++angleDepth;
                }
                else if (tokens[j].m_Text == ">" && angleDepth > 0)
                {
                    --angleDepth;
                }
                else if (angleDepth == 0 && tokens[j].m_Text == "{")
                {
                    break;
                }
                else if (angleDepth == 0 && tokens[j].m_Text == ";")
                {
                    j = tokens.size();
                    break;
                }
            }
            ++j;
        }
        if (j >= tokens.size() || tokens[j].m_Kind != Token::Kind::Symbol || tokens[j].m_Text != "{")
        {
            continue;
        }
        // Parse top-level fields inside `{ ... }`.
        std::map<std::string, std::string> fields;
        int depth = 1;
        std::size_t k = j + 1;
        while (k < tokens.size() && tokens[k].m_Kind != Token::Kind::End && depth > 0)
        {
            // Skip leading annotations `@...(...)`.
            while (depth == 1 && k < tokens.size() && tokens[k].m_Kind == Token::Kind::Symbol &&
                   tokens[k].m_Text == "@")
            {
                ++k;
                while (
                    k < tokens.size() && tokens[k].m_Kind != Token::Kind::End &&
                    (tokens[k].m_Kind == Token::Kind::Word || (tokens[k].m_Kind == Token::Kind::Symbol &&
                                                               (tokens[k].m_Text == "::" || tokens[k].m_Text == "."))))
                {
                    ++k;
                }
                if (k < tokens.size() && tokens[k].m_Kind == Token::Kind::Symbol && tokens[k].m_Text == "(")
                {
                    int paren = 1;
                    ++k;
                    while (k < tokens.size() && paren > 0 && tokens[k].m_Kind != Token::Kind::End)
                    {
                        if (tokens[k].m_Kind == Token::Kind::Symbol && tokens[k].m_Text == "(")
                        {
                            ++paren;
                        }
                        else if (tokens[k].m_Kind == Token::Kind::Symbol && tokens[k].m_Text == ")")
                        {
                            --paren;
                        }
                        ++k;
                    }
                }
            }
            // Skip visibility modifiers `pub`, `pub(pkg)`.
            if (depth == 1 && k < tokens.size() && tokens[k].m_Kind == Token::Kind::Word && tokens[k].m_Text == "pub")
            {
                ++k;
                if (k < tokens.size() && tokens[k].m_Kind == Token::Kind::Symbol && tokens[k].m_Text == "(")
                {
                    int paren = 1;
                    ++k;
                    while (k < tokens.size() && paren > 0 && tokens[k].m_Kind != Token::Kind::End)
                    {
                        if (tokens[k].m_Kind == Token::Kind::Symbol && tokens[k].m_Text == "(")
                        {
                            ++paren;
                        }
                        else if (tokens[k].m_Kind == Token::Kind::Symbol && tokens[k].m_Text == ")")
                        {
                            --paren;
                        }
                        ++k;
                    }
                }
            }
            if (depth == 1 && k + 2 < tokens.size() && tokens[k].m_Kind == Token::Kind::Word &&
                tokens[k + 1].m_Kind == Token::Kind::Symbol && tokens[k + 1].m_Text == ":")
            {
                const std::string& fieldName = tokens[k].m_Text;
                k += 2;
                std::string typeText;
                int nested = 0;
                while (k < tokens.size() && tokens[k].m_Kind != Token::Kind::End)
                {
                    const auto& t = tokens[k];
                    if (t.m_Kind == Token::Kind::Symbol)
                    {
                        if (t.m_Text == "(" || t.m_Text == "[" || t.m_Text == "<" || t.m_Text == "{")
                        {
                            ++nested;
                        }
                        else if (t.m_Text == ")" || t.m_Text == "]" || t.m_Text == ">")
                        {
                            if (nested > 0)
                            {
                                --nested;
                            }
                        }
                        else if (t.m_Text == "}")
                        {
                            if (nested == 0)
                            {
                                --depth;
                                ++k;
                                break;
                            }
                            --nested;
                        }
                        else if (nested == 0 && (t.m_Text == "," || t.m_Text == ";" || t.m_Text == "="))
                        {
                            if (t.m_Text == "=")
                            {
                                // Skip default value until comma/semicolon/closing brace.
                                ++k;
                                int defNested = 0;
                                while (k < tokens.size() && tokens[k].m_Kind != Token::Kind::End)
                                {
                                    const auto& dt = tokens[k];
                                    if (dt.m_Kind == Token::Kind::Symbol)
                                    {
                                        if (dt.m_Text == "(" || dt.m_Text == "[" || dt.m_Text == "{")
                                        {
                                            ++defNested;
                                        }
                                        else if (dt.m_Text == ")" || dt.m_Text == "]")
                                        {
                                            if (defNested > 0)
                                            {
                                                --defNested;
                                            }
                                        }
                                        else if (dt.m_Text == "}")
                                        {
                                            if (defNested == 0)
                                            {
                                                break;
                                            }
                                            --defNested;
                                        }
                                        else if (defNested == 0 && (dt.m_Text == "," || dt.m_Text == ";"))
                                        {
                                            ++k;
                                            break;
                                        }
                                    }
                                    ++k;
                                }
                            }
                            else
                            {
                                ++k;
                            }
                            break;
                        }
                    }
                    typeText.append(t.m_Text);
                    ++k;
                }
                if (!typeText.empty())
                {
                    fields.emplace(fieldName, std::move(typeText));
                }
                continue;
            }
            if (k < tokens.size() && tokens[k].m_Kind == Token::Kind::Symbol)
            {
                if (tokens[k].m_Text == "{")
                {
                    ++depth;
                }
                else if (tokens[k].m_Text == "}")
                {
                    --depth;
                }
            }
            ++k;
        }
        if (!fields.empty())
        {
            outStructs[structName] = std::move(fields);
        }
        i = k > i ? k - 1 : i;
    }
}

void IndexModuleTokens(const std::string& modulePath, const std::vector<Token>& tokens, ModuleIndex& index)
{
    if (modulePath.empty())
    {
        return;
    }
    index.m_Modules.insert(modulePath);
    int braceDepth = 0;
    for (std::size_t i = 0; i < tokens.size(); ++i)
    {
        const auto& tok = tokens[i];
        if (tok.m_Kind == Token::Kind::End)
        {
            break;
        }
        if (tok.m_Kind == Token::Kind::Symbol)
        {
            if (tok.m_Text == "{")
            {
                ++braceDepth;
            }
            else if (tok.m_Text == "}" && braceDepth > 0)
            {
                --braceDepth;
            }
            continue;
        }
        if (braceDepth != 0 || tok.m_Kind != Token::Kind::Word || tok.m_Text != "pub")
        {
            continue;
        }
        if (i + 1 >= tokens.size() || tokens[i + 1].m_Kind != Token::Kind::Word)
        {
            continue;
        }
        std::size_t j = i + 1;
        // Handle `pub import path::Name;` and `pub import path::{A, B};`.
        if (tokens[j].m_Text == "import")
        {
            ++j;
            std::string lastWord;
            bool inGroup = false;
            while (j < tokens.size() && tokens[j].m_Kind != Token::Kind::End)
            {
                const auto& cur = tokens[j];
                if (cur.m_Kind == Token::Kind::Symbol && cur.m_Text == ";")
                {
                    if (!inGroup && !lastWord.empty() && IsPlainIdent(lastWord))
                    {
                        index.m_SymbolToModules[lastWord].insert(modulePath);
                    }
                    i = j;
                    break;
                }
                if (cur.m_Kind == Token::Kind::Symbol && cur.m_Text == "{")
                {
                    inGroup = true;
                    ++j;
                    while (j < tokens.size() && tokens[j].m_Kind != Token::Kind::End)
                    {
                        if (tokens[j].m_Kind == Token::Kind::Symbol && tokens[j].m_Text == "}")
                        {
                            break;
                        }
                        if (tokens[j].m_Kind == Token::Kind::Word && tokens[j].m_Text != "as" &&
                            IsPlainIdent(tokens[j].m_Text))
                        {
                            const bool k_IsAliasTarget =
                                j > 0 && tokens[j - 1].m_Kind == Token::Kind::Word && tokens[j - 1].m_Text == "as";
                            if (!k_IsAliasTarget)
                            {
                                index.m_SymbolToModules[tokens[j].m_Text].insert(modulePath);
                            }
                        }
                        ++j;
                    }
                    continue;
                }
                if (cur.m_Kind == Token::Kind::Word && cur.m_Text == "as" && j + 1 < tokens.size() &&
                    tokens[j + 1].m_Kind == Token::Kind::Word)
                {
                    lastWord = tokens[j + 1].m_Text;
                    ++j;
                }
                else if (cur.m_Kind == Token::Kind::Word)
                {
                    lastWord = cur.m_Text;
                }
                ++j;
            }
            continue;
        }
        // Skip optional declaration modifiers.
        while (j < tokens.size() && tokens[j].m_Kind == Token::Kind::Word &&
               (tokens[j].m_Text == "async" || tokens[j].m_Text == "unsafe" || tokens[j].m_Text == "const" ||
                tokens[j].m_Text == "ref" || tokens[j].m_Text == "c" || tokens[j].m_Text == "reflect" ||
                tokens[j].m_Text == "distinct" || tokens[j].m_Text == "extern"))
        {
            if (tokens[j].m_Text == "extern" && j + 1 < tokens.size() && tokens[j + 1].m_Kind == Token::Kind::Word &&
                tokens[j + 1].m_Text == "C")
            {
                j += 2;
                continue;
            }
            ++j;
        }
        if (j + 1 >= tokens.size() || tokens[j].m_Kind != Token::Kind::Word)
        {
            continue;
        }
        const std::string& kw = tokens[j].m_Text;
        if (kw == "fn" || kw == "struct" || kw == "enum" || kw == "interface" || kw == "type" || kw == "let" ||
            kw == "static" || kw == "var")
        {
            if (tokens[j + 1].m_Kind == Token::Kind::Word && IsPlainIdent(tokens[j + 1].m_Text))
            {
                // Skip associated methods like `fn Type.method` or `fn Type::method`.
                if (kw == "fn" && j + 2 < tokens.size() && tokens[j + 2].m_Kind == Token::Kind::Symbol &&
                    (tokens[j + 2].m_Text == "." || tokens[j + 2].m_Text == "::"))
                {
                    continue;
                }
                index.m_SymbolToModules[tokens[j + 1].m_Text].insert(modulePath);
            }
        }
    }
}

void ScanDirectoryForModules(const Fs::path& dir, std::size_t maxFiles, ModuleIndex& index, std::size_t& scanned)
{
    std::error_code ec;
    if (dir.empty() || !Fs::is_directory(dir, ec) || ec)
    {
        return;
    }
    Fs::recursive_directory_iterator it(dir, Fs::directory_options::skip_permission_denied, ec);
    const Fs::recursive_directory_iterator k_End;
    for (; !ec && it != k_End && scanned < maxFiles; it.increment(ec))
    {
        std::error_code entryEc;
        const Fs::path& p = it->path();
        if (it->is_directory(entryEc) && !entryEc)
        {
            const std::string k_Name = p.filename().string();
            if (k_Name == ".git" || k_Name == ".agni" || k_Name == "build" || k_Name == "out" || k_Name == "target" ||
                k_Name == "third_party")
            {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(entryEc) || entryEc || p.extension() != ".agni")
        {
            continue;
        }
        ++scanned;
        const auto k_Read = ReadBounded(p, SourceSizeLimit());
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            continue;
        }
        std::vector<Token> tokens;
        if (!LexTextQuiet(p.string(), k_Read.m_Text, tokens))
        {
            continue;
        }
        const std::string k_ModPath = ParseModuleName(tokens);
        IndexModuleTokens(k_ModPath, tokens, index);
        RecordStructFieldsFromTokens(tokens, index.m_StructFields);
    }
}

auto EnsureModuleIndex(const Source& source, ModuleIndex& index) -> const ModuleIndex&
{
    if (index.m_Loaded)
    {
        return index;
    }
    index.m_Loaded = true;
    std::size_t scanned = 0;
    const auto& stdRoot = ShippedStdRoot();
    if (!stdRoot.empty())
    {
        ScanDirectoryForModules(stdRoot / "std", 512, index, scanned);
    }
    if (!source.m_Path.empty())
    {
        std::error_code ec;
        const Fs::path k_Parent = Fs::path(source.m_Path).parent_path();
        if (!k_Parent.empty() && Fs::is_directory(k_Parent, ec) && !ec)
        {
            std::size_t localScanned = 0;
            ScanDirectoryForModules(k_Parent, 128, index, localScanned);
        }
    }
    return index;
}

auto PickBestModuleCandidates(const std::set<std::string>& raw, const std::string& selfModule)
    -> std::vector<std::string>
{
    std::vector<std::string> candidates;
    std::vector<std::string> stdFacades;
    for (const auto& mod : raw)
    {
        if (mod.empty() || mod == selfModule)
        {
            continue;
        }
        candidates.push_back(mod);
        if (mod.starts_with("std::") && SegmentCount(mod) == 2)
        {
            stdFacades.push_back(mod);
        }
    }
    if (stdFacades.size() == 1)
    {
        return stdFacades;
    }
    if (!stdFacades.empty())
    {
        return stdFacades;
    }
    return candidates;
}

auto DefaultExprForType(std::string_view rawType) -> std::optional<std::string>
{
    const std::string_view k_Type = Trim(rawType);
    if (k_Type.empty())
    {
        return std::nullopt;
    }
    if (k_Type.ends_with('?'))
    {
        return std::string("null");
    }
    if (k_Type == "bool")
    {
        return std::string("false");
    }
    if (k_Type == "StringView")
    {
        return std::string("\"\"");
    }
    if (k_Type == "char")
    {
        return std::string("'\\0'");
    }
    if (k_Type == "f16" || k_Type == "bf16" || k_Type == "f32" || k_Type == "f64" || k_Type == "c_float" ||
        k_Type == "c_double")
    {
        return std::string("0.0");
    }
    if (k_Type == "i8" || k_Type == "i16" || k_Type == "i32" || k_Type == "i64" || k_Type == "i128" ||
        k_Type == "isize" || k_Type == "u8" || k_Type == "u16" || k_Type == "u32" || k_Type == "u64" ||
        k_Type == "u128" || k_Type == "usize" || k_Type == "c_int" || k_Type == "c_uint" || k_Type == "c_short" ||
        k_Type == "c_ushort" || k_Type == "c_long" || k_Type == "c_ulong" || k_Type == "c_longlong" ||
        k_Type == "c_ulonglong" || k_Type == "c_char" || k_Type == "c_schar" || k_Type == "c_uchar" ||
        k_Type == "c_size" || k_Type == "c_ptrdiff")
    {
        return std::string("0");
    }
    return std::nullopt;
}

auto PrecededByKeyword(std::string_view text, std::size_t pos, std::string_view kw) -> bool
{
    while (pos > 0 && std::isspace(static_cast<unsigned char>(text[pos - 1])) != 0)
    {
        --pos;
    }
    if (pos < kw.size())
    {
        return false;
    }
    if (text.compare(pos - kw.size(), kw.size(), kw) != 0)
    {
        return false;
    }
    return pos == kw.size() || !IsIdentChar(text[pos - kw.size() - 1]);
}

auto StartsWithKeyword(std::string_view text, std::string_view kw) -> bool
{
    if (!text.starts_with(kw))
    {
        return false;
    }
    return text.size() == kw.size() || !IsIdentChar(text[kw.size()]);
}

auto ValidEditForText(std::size_t textSize, const MachineFixEdit& edit) -> bool
{
    return edit.m_StartByte <= edit.m_EndByte && edit.m_EndByte <= textSize;
}

void SynthesizeImportEdit(const Diagnostic& d, const std::string& file, const std::string& text, Span span,
                          const Source& rootSource, ModuleIndex& moduleIndex, std::vector<MachineFixEdit>& outEdits)
{
    // 1. Prefer existing compiler-generated import review edit.
    if (d.m_Facts && !d.m_Facts->m_Reviews.empty())
    {
        const auto& review = d.m_Facts->m_Reviews.front();
        if (review.m_Title.starts_with("Import ") && !review.m_Edits.empty())
        {
            bool valid = true;
            std::vector<MachineFixEdit> candidateEdits;
            for (const auto& [k_Bytes, k_Repl] : review.m_Edits)
            {
                const std::string k_EditFile = review.m_File.empty() ? file : review.m_File;
                MachineFixEdit edit{k_EditFile, k_Bytes.m_Start, k_Bytes.m_End, k_Repl, "machine-applicable"};
                if (k_EditFile == file && !ValidEditForText(text.size(), edit))
                {
                    valid = false;
                    break;
                }
                candidateEdits.push_back(std::move(edit));
            }
            if (valid && !candidateEdits.empty())
            {
                outEdits = std::move(candidateEdits);
                return;
            }
        }
    }

    // 2. Check explicit compiler hint "`import <path>;`" in diagnostic message.
    if (const auto k_Hint = ExtractBetween(d.m_Message, "`import ", ';'))
    {
        const std::string k_ImportPath = NormalizeModulePath(*k_Hint);
        if (!k_ImportPath.empty())
        {
            const std::size_t k_LastImport = FindLastImportEnd(file, text);
            const auto k_Pos = ImportPosition(text, k_LastImport);
            if (k_Pos.m_At <= text.size())
            {
                outEdits.push_back(
                    {file, k_Pos.m_At, k_Pos.m_At, k_Pos.Line("import " + k_ImportPath + ';'), "machine-applicable"});
                return;
            }
        }
    }

    // 3. Extract unresolved symbol/module name.
    std::string symbol;
    const bool k_IsModuleLookup = (d.m_Code == "E0110");
    if (k_IsModuleLookup)
    {
        if (const auto* missingMod = std::get_if<MissingModule>(d.m_Subject.get());
            missingMod && !missingMod->m_Path.empty())
        {
            symbol = NormalizeModulePath(missingMod->m_Path);
        }
        else if (const auto k_Quoted = ExtractBetween(d.m_Message, "path '", '\''))
        {
            symbol = NormalizeModulePath(*k_Quoted);
        }
        else if (const auto k_Alias = ExtractBetween(d.m_Message, "alias '", '\''))
        {
            symbol = NormalizeModulePath(*k_Alias);
        }
    }
    else
    {
        if (d.m_Facts && IsPlainIdent(d.m_Facts->m_Place))
        {
            symbol = d.m_Facts->m_Place;
        }
        else if (const auto k_Type = ExtractBetween(d.m_Message, "unknown type '", '\''))
        {
            symbol = std::string(*k_Type);
        }
        else if (const auto k_Fn = ExtractBetween(d.m_Message, "unknown function '", '\''))
        {
            symbol = std::string(*k_Fn);
        }
        else if (const auto k_Name = ExtractBetween(d.m_Message, "unknown name '", '\''))
        {
            symbol = std::string(*k_Name);
        }
        else if (span.m_Start < span.m_End && span.m_End <= text.size())
        {
            const std::string_view k_Written(text.data() + span.m_Start, span.m_End - span.m_Start);
            if (IsPlainIdent(k_Written))
            {
                symbol = std::string(k_Written);
            }
        }
    }
    if (symbol.empty())
    {
        return;
    }

    const auto& idx = EnsureModuleIndex(rootSource, moduleIndex);
    std::vector<Token> fileTokens;
    std::string selfModule;
    if (LexTextQuiet(file, text, fileTokens))
    {
        selfModule = ParseModuleName(fileTokens);
    }
    const auto k_Already = CollectAlreadyImported(file, text);

    std::string importTarget;
    std::string applicability;
    if (k_IsModuleLookup)
    {
        std::set<std::string> matches;
        if (idx.m_Modules.contains(symbol) && symbol != selfModule)
        {
            matches.insert(symbol);
        }
        else
        {
            const std::string k_Suffix = "::" + symbol;
            for (const auto& mod : idx.m_Modules)
            {
                if (mod == selfModule)
                {
                    continue;
                }
                if (mod.ends_with(k_Suffix) || LastSegment(mod) == symbol)
                {
                    matches.insert(mod);
                }
            }
        }
        const auto k_Best = PickBestModuleCandidates(matches, selfModule);
        if (k_Best.empty())
        {
            return;
        }
        importTarget = k_Best.front();
        applicability = k_Best.size() == 1 ? "machine-applicable" : "maybe-incorrect";
    }
    else
    {
        const auto k_Found = idx.m_SymbolToModules.find(symbol);
        if (k_Found == idx.m_SymbolToModules.end())
        {
            return;
        }
        const auto k_Best = PickBestModuleCandidates(k_Found->second, selfModule);
        if (k_Best.empty())
        {
            return;
        }
        importTarget = k_Best.front() + "::" + symbol;
        applicability = k_Best.size() == 1 ? "machine-applicable" : "maybe-incorrect";
    }

    if (k_Already.contains(importTarget))
    {
        return;
    }
    const std::size_t k_LastImport = FindLastImportEnd(file, text);
    const auto k_Pos = ImportPosition(text, k_LastImport);
    if (k_Pos.m_At > text.size())
    {
        return;
    }
    outEdits.push_back({file, k_Pos.m_At, k_Pos.m_At, k_Pos.Line("import " + importTarget + ';'), applicability});
}

void SynthesizeE0205Edit(const Diagnostic& d, const std::string& file, const std::string& text, Span span,
                         std::vector<MachineFixEdit>& outEdits)
{
    // 1. Prefer BorrowChecker's verified review edit (checks IsolatedMove).
    if (d.m_Facts && !d.m_Facts->m_Reviews.empty())
    {
        const auto& review = d.m_Facts->m_Reviews.front();
        const std::string k_App = d.m_Facts->m_Reviews.size() == 1 ? "machine-applicable" : "maybe-incorrect";
        std::vector<MachineFixEdit> candidateEdits;
        bool valid = true;
        for (const auto& [k_Bytes, k_Repl] : review.m_Edits)
        {
            const std::string k_EditFile = review.m_File.empty() ? file : review.m_File;
            MachineFixEdit edit{k_EditFile, k_Bytes.m_Start, k_Bytes.m_End, k_Repl, k_App};
            if (k_EditFile == file && !ValidEditForText(text.size(), edit))
            {
                valid = false;
                break;
            }
            candidateEdits.push_back(std::move(edit));
        }
        if (valid && !candidateEdits.empty())
        {
            outEdits = std::move(candidateEdits);
            return;
        }
    }

    if (span.m_Start >= span.m_End || span.m_End > text.size())
    {
        return;
    }
    const std::string_view k_Written(text.data() + span.m_Start, span.m_End - span.m_Start);

    // 2. Static / element cannot be moved out -> borrow with `&`.
    if (d.m_Message.find("borrow it with `&`") != std::string::npos)
    {
        if (!k_Written.starts_with('&'))
        {
            outEdits.push_back({file, span.m_Start, span.m_Start, "&", "machine-applicable"});
        }
        return;
    }
    if (d.m_Message.find("borrow it (`&") != std::string::npos)
    {
        if (!k_Written.starts_with('&'))
        {
            outEdits.push_back({file, span.m_Start, span.m_Start, "&", "maybe-incorrect"});
        }
        return;
    }

    // 3. Explicit move required on noncopyable value / field.
    if (d.m_Message.find("requires explicit move") != std::string::npos ||
        d.m_Message.find("requires explicit `move`") != std::string::npos)
    {
        if (!StartsWithKeyword(k_Written, "move") && !PrecededByKeyword(text, span.m_Start, "move"))
        {
            outEdits.push_back({file, span.m_Start, span.m_Start, "move ", "maybe-incorrect"});
        }
    }
}

void SynthesizeMissingFieldEdit(const Diagnostic& d, const std::string& file, const std::string& text, Span span,
                                const Source& rootSource, ModuleIndex& moduleIndex,
                                std::vector<MachineFixEdit>& outEdits)
{
    const auto k_FieldOpt = ExtractBetween(d.m_Message, "missing required initializer field '", '\'');
    if (!k_FieldOpt || k_FieldOpt->empty())
    {
        return;
    }
    const std::string k_Field(*k_FieldOpt);
    if (span.m_Start >= span.m_End || span.m_End > text.size())
    {
        return;
    }
    // Locate closing `}` of the struct initializer.
    std::size_t closeBrace = span.m_End;
    while (closeBrace > span.m_Start && std::isspace(static_cast<unsigned char>(text[closeBrace - 1])) != 0)
    {
        --closeBrace;
    }
    if (closeBrace == span.m_Start || text[closeBrace - 1] != '}')
    {
        return;
    }
    --closeBrace;

    // Locate matching opening `{`.
    std::size_t openBrace = closeBrace;
    int depth = 1;
    while (openBrace > span.m_Start && depth > 0)
    {
        --openBrace;
        if (text[openBrace] == '}')
        {
            ++depth;
        }
        else if (text[openBrace] == '{')
        {
            --depth;
        }
    }
    if (depth != 0)
    {
        return;
    }

    // Parse unqualified struct name immediately before `{` (skipping optional `<...>`).
    std::size_t nameEnd = openBrace;
    while (nameEnd > span.m_Start && std::isspace(static_cast<unsigned char>(text[nameEnd - 1])) != 0)
    {
        --nameEnd;
    }
    if (nameEnd > span.m_Start && text[nameEnd - 1] == '>')
    {
        int angle = 1;
        --nameEnd;
        while (nameEnd > span.m_Start && angle > 0)
        {
            --nameEnd;
            if (text[nameEnd] == '>')
            {
                ++angle;
            }
            else if (text[nameEnd] == '<')
            {
                --angle;
            }
        }
        while (nameEnd > span.m_Start && std::isspace(static_cast<unsigned char>(text[nameEnd - 1])) != 0)
        {
            --nameEnd;
        }
    }
    std::size_t nameStart = nameEnd;
    while (nameStart > span.m_Start && IsIdentChar(text[nameStart - 1]))
    {
        --nameStart;
    }
    if (nameStart == nameEnd)
    {
        return;
    }
    const std::string k_StructName = text.substr(nameStart, nameEnd - nameStart);

    // Resolve field type from current file first, then module index.
    std::optional<std::string> fieldType;
    {
        std::vector<Token> tokens;
        std::map<std::string, std::map<std::string, std::string>> localStructs;
        if (LexTextQuiet(file, text, tokens))
        {
            RecordStructFieldsFromTokens(tokens, localStructs);
            if (const auto k_St = localStructs.find(k_StructName); k_St != localStructs.end())
            {
                if (const auto k_F = k_St->second.find(k_Field); k_F != k_St->second.end())
                {
                    fieldType = k_F->second;
                }
            }
        }
    }
    if (!fieldType)
    {
        const auto& idx = EnsureModuleIndex(rootSource, moduleIndex);
        if (const auto k_St = idx.m_StructFields.find(k_StructName); k_St != idx.m_StructFields.end())
        {
            if (const auto k_F = k_St->second.find(k_Field); k_F != k_St->second.end())
            {
                fieldType = k_F->second;
            }
        }
    }
    if (!fieldType)
    {
        return;
    }
    const auto k_Default = DefaultExprForType(*fieldType);
    if (!k_Default)
    {
        return;
    }

    // If the initializer contains `..` right before `}`, insert before `..`.
    std::size_t insertAt = closeBrace;
    {
        std::size_t probe = closeBrace;
        while (probe > openBrace + 1 && std::isspace(static_cast<unsigned char>(text[probe - 1])) != 0)
        {
            --probe;
        }
        if (probe >= openBrace + 3 && text[probe - 1] == '.' && text[probe - 2] == '.')
        {
            insertAt = probe - 2;
        }
    }

    std::size_t prev = insertAt;
    while (prev > openBrace + 1 && std::isspace(static_cast<unsigned char>(text[prev - 1])) != 0)
    {
        --prev;
    }
    std::string replacement;
    const bool k_BeforeRest = insertAt < closeBrace;
    if (prev <= openBrace + 1)
    {
        replacement =
            k_BeforeRest ? (" " + k_Field + ": " + *k_Default + ", ") : (" " + k_Field + ": " + *k_Default + " ");
    }
    else if (text[prev - 1] == ',')
    {
        replacement = " " + k_Field + ": " + *k_Default + ", ";
    }
    else
    {
        replacement = k_BeforeRest ? (", " + k_Field + ": " + *k_Default + ", ") : (", " + k_Field + ": " + *k_Default);
    }
    if (insertAt == closeBrace && insertAt > 0 && text[insertAt - 1] != ' ' && text[insertAt - 1] != '\n' &&
        text[insertAt - 1] != '\t' && !replacement.starts_with(','))
    {
        replacement.insert(replacement.begin(), ' ');
    }
    if (insertAt <= text.size())
    {
        outEdits.push_back({file, insertAt, insertAt, std::move(replacement), "maybe-incorrect"});
    }
}

void SynthesizeDiscardEdit(const Diagnostic& d, const std::string& file, const std::string& text, Span span,
                           std::vector<MachineFixEdit>& outEdits)
{
    if (d.m_Fix)
    {
        const Span k_FixSpan = d.m_FixRange.m_End > d.m_FixRange.m_Start ? d.m_FixRange : span;
        MachineFixEdit edit{file, k_FixSpan.m_Start, k_FixSpan.m_End, *d.m_Fix, "machine-applicable"};
        if (ValidEditForText(text.size(), edit))
        {
            outEdits.push_back(std::move(edit));
        }
        return;
    }
    if (d.m_Code == "W0938" && span.m_Start < span.m_End && span.m_End <= text.size())
    {
        const std::string_view k_Written(text.data() + span.m_Start, span.m_End - span.m_Start);
        if (StartsWithKeyword(k_Written, "discard"))
        {
            std::size_t end = span.m_Start + 7;
            while (end < text.size() && (text[end] == ' ' || text[end] == '\t'))
            {
                ++end;
            }
            outEdits.push_back({file, span.m_Start, end, "", "machine-applicable"});
        }
        return;
    }
    if (d.m_Code == "E0301" && span.m_Start < span.m_End && span.m_End <= text.size())
    {
        if (d.m_Message.find("match") != std::string::npos || d.m_Message.find("pattern") != std::string::npos ||
            d.m_Message.find("catch-all") != std::string::npos || d.m_Message.find("tuple") != std::string::npos)
        {
            return;
        }
        const std::string_view k_Written(text.data() + span.m_Start, span.m_End - span.m_Start);
        if (StartsWithKeyword(k_Written, "discard") || StartsWithKeyword(k_Written, "let") ||
            StartsWithKeyword(k_Written, "var") || StartsWithKeyword(k_Written, "return") ||
            StartsWithKeyword(k_Written, "if") || StartsWithKeyword(k_Written, "match") ||
            StartsWithKeyword(k_Written, "for") || StartsWithKeyword(k_Written, "while") ||
            StartsWithKeyword(k_Written, "defer") || StartsWithKeyword(k_Written, "break") ||
            StartsWithKeyword(k_Written, "continue") || k_Written.starts_with("..") || k_Written.starts_with('_'))
        {
            return;
        }
        std::size_t prev = span.m_Start;
        while (prev > 0 && std::isspace(static_cast<unsigned char>(text[prev - 1])) != 0)
        {
            --prev;
        }
        if (prev == 0 || text[prev - 1] == ';' || text[prev - 1] == '{' || text[prev - 1] == '}')
        {
            outEdits.push_back({file, span.m_Start, span.m_Start, "discard ", "maybe-incorrect"});
        }
    }
}

void SynthesizeW0928Edit(const Diagnostic& d, const std::string& file, const std::string& text, Span span,
                         std::vector<MachineFixEdit>& outEdits)
{
    if (d.m_Fix)
    {
        const Span k_FixSpan = d.m_FixRange.m_End > d.m_FixRange.m_Start ? d.m_FixRange : span;
        MachineFixEdit edit{file, k_FixSpan.m_Start, k_FixSpan.m_End, *d.m_Fix, "machine-applicable"};
        if (ValidEditForText(text.size(), edit))
        {
            outEdits.push_back(std::move(edit));
        }
        return;
    }
    if (span.m_Start >= text.size())
    {
        return;
    }
    std::size_t lineStart = span.m_Start;
    while (lineStart > 0 && text[lineStart - 1] != '\n')
    {
        --lineStart;
    }
    bool blankBefore = true;
    for (std::size_t i = lineStart; i < span.m_Start; ++i)
    {
        if (text[i] != ' ' && text[i] != '\t')
        {
            blankBefore = false;
            break;
        }
    }
    if (blankBefore)
    {
        const std::string k_Indent = text.substr(lineStart, span.m_Start - lineStart);
        const auto k_Nl = text.find('\n', lineStart);
        const std::string_view k_Eol =
            (k_Nl != std::string::npos && k_Nl > 0 && text[k_Nl - 1] == '\r') ? "\r\n" : "\n";
        std::string repl = k_Indent + "// allow(W0928): explain why ignoring this error is safe";
        repl.append(k_Eol);
        outEdits.push_back({file, lineStart, lineStart, std::move(repl), "maybe-incorrect"});
        return;
    }
    outEdits.push_back({file, span.m_Start, span.m_Start,
                        "/* allow(W0928): explain why ignoring this error is safe */ ", "maybe-incorrect"});
}

void SynthesizeOne(const Diagnostic& d, const Source& rootSource,
                   std::unordered_map<std::string, std::string>& fileCache, ModuleIndex& moduleIndex,
                   std::vector<MachineFixEdit>& outEdits)
{
    if (!d.m_MachineEdits.empty())
    {
        return;
    }
    const auto k_Loc = d.m_Location.value_or(rootSource.Locate(d.m_Span));
    const std::string& file = k_Loc.m_File.empty() ? rootSource.m_Path : k_Loc.m_File;
    const std::string* textPtr = nullptr;
    if (file == rootSource.m_Path ||
        (!rootSource.m_Path.empty() && SamePath(Fs::path(file), Fs::path(rootSource.m_Path))))
    {
        textPtr = &rootSource.m_Text;
    }
    else if (!file.empty())
    {
        auto it = fileCache.find(file);
        if (it == fileCache.end())
        {
            const auto k_Read = ReadBounded(Fs::path(file), SourceSizeLimit());
            it = fileCache.emplace(file, k_Read.m_Status == BoundedRead::Status::Ok ? k_Read.m_Text : std::string{})
                     .first;
        }
        if (!it->second.empty())
        {
            textPtr = &it->second;
        }
    }
    if (!textPtr)
    {
        return;
    }
    const std::string& text = *textPtr;
    const Span k_Span = (k_Loc.m_Bytes.m_End > k_Loc.m_Bytes.m_Start) ? k_Loc.m_Bytes : d.m_Span;

    if (d.m_Code == "E0205")
    {
        SynthesizeE0205Edit(d, file, text, k_Span, outEdits);
    }
    else if (d.m_Code == "E0100" || d.m_Code == "E0110")
    {
        SynthesizeImportEdit(d, file, text, k_Span, rootSource, moduleIndex, outEdits);
    }
    else if (d.m_Code == "E0103")
    {
        SynthesizeMissingFieldEdit(d, file, text, k_Span, rootSource, moduleIndex, outEdits);
    }
    else if (d.m_Code == "W0938" || d.m_Code == "E0301")
    {
        SynthesizeDiscardEdit(d, file, text, k_Span, outEdits);
    }
    else if (d.m_Code == "W0928")
    {
        SynthesizeW0928Edit(d, file, text, k_Span, outEdits);
    }
    else if (d.m_Fix)
    {
        const Span k_FixSpan = d.m_FixRange.m_End > d.m_FixRange.m_Start ? d.m_FixRange : k_Span;
        MachineFixEdit edit{file, k_FixSpan.m_Start, k_FixSpan.m_End, *d.m_Fix, "machine-applicable"};
        if (ValidEditForText(text.size(), edit))
        {
            outEdits.push_back(std::move(edit));
        }
    }
}

void DiagnosticFixesHookImpl(const Source& source, std::vector<std::vector<MachineFixEdit>>& diagEdits,
                             std::vector<std::vector<MachineFixEdit>>& warnEdits)
{
    std::unordered_map<std::string, std::string> fileCache;
    ModuleIndex moduleIndex;
    diagEdits.resize(source.m_Diagnostics.size());
    for (std::size_t i = 0; i < source.m_Diagnostics.size(); ++i)
    {
        SynthesizeOne(source.m_Diagnostics[i], source, fileCache, moduleIndex, diagEdits[i]);
    }
    warnEdits.resize(source.m_Warnings.size());
    for (std::size_t i = 0; i < source.m_Warnings.size(); ++i)
    {
        SynthesizeOne(source.m_Warnings[i], source, fileCache, moduleIndex, warnEdits[i]);
    }
}
} // namespace

void InitDiagnosticFixesHook()
{
    SetDiagnosticFixesHook(&DiagnosticFixesHookImpl);
}

void PopulateDiagnosticFixes(Source& source)
{
    std::vector<std::vector<MachineFixEdit>> diagEdits;
    std::vector<std::vector<MachineFixEdit>> warnEdits;
    DiagnosticFixesHookImpl(source, diagEdits, warnEdits);
    for (std::size_t i = 0; i < source.m_Diagnostics.size() && i < diagEdits.size(); ++i)
    {
        if (source.m_Diagnostics[i].m_MachineEdits.empty() && !diagEdits[i].empty())
        {
            source.m_Diagnostics[i].m_MachineEdits = std::move(diagEdits[i]);
        }
    }
    for (std::size_t i = 0; i < source.m_Warnings.size() && i < warnEdits.size(); ++i)
    {
        if (source.m_Warnings[i].m_MachineEdits.empty() && !warnEdits[i].empty())
        {
            source.m_Warnings[i].m_MachineEdits = std::move(warnEdits[i]);
        }
    }
}

void PopulateDiagnosticFixes(Source& source, const FileRequest& request)
{
    if (!request.m_IncludeFixes)
    {
        return;
    }
    PopulateDiagnosticFixes(source);
}

} // namespace Agni
