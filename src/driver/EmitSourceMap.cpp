#include "driver/EmitSourceMap.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "support/json_escape/JsonEscape.hpp"

namespace Agni
{
namespace
{
auto IsAsciiDigit(char ch) noexcept -> bool
{
    return ch >= '0' && ch <= '9';
}

auto IsAsciiSpace(char ch) noexcept -> bool
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

auto TrimWhitespace(std::string_view sv) noexcept -> std::string_view
{
    while (!sv.empty() && IsAsciiSpace(sv.front()))
    {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && IsAsciiSpace(sv.back()))
    {
        sv.remove_suffix(1);
    }
    return sv;
}

auto NormalizePathSlashes(std::string path) -> std::string
{
    for (char& ch : path)
    {
        if (ch == '\\')
        {
            ch = '/';
        }
    }
    return path;
}

auto CombineSourcePath(std::string_view dir, std::string_view file) -> std::string
{
    std::string normFile = NormalizePathSlashes(std::string(file));
    if (dir.empty() || dir == ".")
    {
        return normFile;
    }
    if (normFile.empty())
    {
        return NormalizePathSlashes(std::string(dir));
    }
    if (normFile.front() == '/' || (normFile.size() >= 2 && normFile[1] == ':'))
    {
        return normFile;
    }
    std::string normDir = NormalizePathSlashes(std::string(dir));
    if (normDir.back() != '/')
    {
        normDir.push_back('/');
    }
    return normDir + normFile;
}

auto ParseUnsigned(std::string_view sv, std::size_t& pos) -> std::optional<std::size_t>
{
    while (pos < sv.size() && (sv[pos] == ' ' || sv[pos] == '\t'))
    {
        ++pos;
    }
    if (pos >= sv.size() || !IsAsciiDigit(sv[pos]))
    {
        return std::nullopt;
    }
    std::size_t value = 0;
    while (pos < sv.size() && IsAsciiDigit(sv[pos]))
    {
        value = value * 10 + static_cast<std::size_t>(sv[pos] - '0');
        ++pos;
    }
    return value;
}

auto ParseQuotedString(std::string_view sv, std::size_t& pos) -> std::optional<std::string>
{
    while (pos < sv.size() && (sv[pos] == ' ' || sv[pos] == '\t'))
    {
        ++pos;
    }
    if (pos >= sv.size() || sv[pos] != '"')
    {
        return std::nullopt;
    }
    ++pos;
    std::string out;
    while (pos < sv.size())
    {
        const char k_Ch = sv[pos++];
        if (k_Ch == '"')
        {
            return out;
        }
        if (k_Ch == '\\' && pos < sv.size())
        {
            const char k_Esc = sv[pos++];
            switch (k_Esc)
            {
            case '\\':
                out.push_back('\\');
                break;
            case '"':
                out.push_back('"');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'r':
                out.push_back('\r');
                break;
            default:
                out.push_back(k_Esc);
                break;
            }
        }
        else
        {
            out.push_back(k_Ch);
        }
    }
    return std::nullopt;
}

auto FindMetadataStringField(std::string_view body, std::string_view key) -> std::optional<std::string>
{
    std::size_t pos = 0;
    while (pos < body.size())
    {
        const std::size_t k_Found = body.find(key, pos);
        if (k_Found == std::string_view::npos)
        {
            return std::nullopt;
        }
        const bool k_LeftOk = k_Found == 0 || body[k_Found - 1] == ' ' || body[k_Found - 1] == '(' ||
                              body[k_Found - 1] == ',' || body[k_Found - 1] == '\t';
        if (k_LeftOk)
        {
            std::size_t valPos = k_Found + key.size();
            return ParseQuotedString(body, valPos);
        }
        pos = k_Found + key.size();
    }
    return std::nullopt;
}

auto FindMetadataRefField(std::string_view body, std::string_view key) -> std::optional<std::size_t>
{
    std::size_t pos = 0;
    while (pos < body.size())
    {
        const std::size_t k_Found = body.find(key, pos);
        if (k_Found == std::string_view::npos)
        {
            return std::nullopt;
        }
        const bool k_LeftOk = k_Found == 0 || body[k_Found - 1] == ' ' || body[k_Found - 1] == '(' ||
                              body[k_Found - 1] == ',' || body[k_Found - 1] == '\t';
        if (k_LeftOk)
        {
            std::size_t valPos = k_Found + key.size();
            while (valPos < body.size() && (body[valPos] == ' ' || body[valPos] == '\t'))
            {
                ++valPos;
            }
            if (valPos < body.size() && body[valPos] == '!')
            {
                ++valPos;
                return ParseUnsigned(body, valPos);
            }
        }
        pos = k_Found + key.size();
    }
    return std::nullopt;
}

auto FindMetadataIntField(std::string_view body, std::string_view key) -> std::optional<std::size_t>
{
    std::size_t pos = 0;
    while (pos < body.size())
    {
        const std::size_t k_Found = body.find(key, pos);
        if (k_Found == std::string_view::npos)
        {
            return std::nullopt;
        }
        const bool k_LeftOk = k_Found == 0 || body[k_Found - 1] == ' ' || body[k_Found - 1] == '(' ||
                              body[k_Found - 1] == ',' || body[k_Found - 1] == '\t';
        if (k_LeftOk)
        {
            std::size_t valPos = k_Found + key.size();
            return ParseUnsigned(body, valPos);
        }
        pos = k_Found + key.size();
    }
    return std::nullopt;
}

auto ParseDefineSymbol(std::string_view line) -> std::string
{
    const std::size_t k_At = line.find('@');
    if (k_At == std::string_view::npos)
    {
        return {};
    }
    std::size_t pos = k_At + 1;
    if (pos < line.size() && line[pos] == '"')
    {
        if (const auto k_Quoted = ParseQuotedString(line, pos))
        {
            return *k_Quoted;
        }
        return {};
    }
    const std::size_t k_Start = pos;
    while (pos < line.size())
    {
        const char k_Ch = line[pos];
        if (k_Ch == '(' || k_Ch == ' ' || k_Ch == '\t' || k_Ch == ',' || k_Ch == '{')
        {
            break;
        }
        ++pos;
    }
    return std::string(line.substr(k_Start, pos - k_Start));
}

auto ExtractDbgId(std::string_view line) -> std::optional<std::size_t>
{
    const std::size_t k_Pos = line.find("!dbg !");
    if (k_Pos == std::string_view::npos)
    {
        return std::nullopt;
    }
    std::size_t numPos = k_Pos + 6;
    return ParseUnsigned(line, numPos);
}

auto ForEachLine(std::string_view text, const auto& fn) -> void
{
    std::size_t pos = 0;
    while (pos <= text.size())
    {
        const std::size_t k_Nl = text.find('\n', pos);
        const std::size_t k_End = k_Nl == std::string_view::npos ? text.size() : k_Nl;
        std::string_view line = text.substr(pos, k_End - pos);
        if (!line.empty() && line.back() == '\r')
        {
            line.remove_suffix(1);
        }
        fn(line);
        if (k_Nl == std::string_view::npos)
        {
            break;
        }
        pos = k_Nl + 1;
    }
}

auto IsCodeSectionDirective(std::string_view trimmed, bool& outIsCode) -> bool
{
    if (trimmed == ".text" || trimmed.starts_with(".text "))
    {
        outIsCode = true;
        return true;
    }
    if (trimmed == ".data" || trimmed == ".bss" || trimmed == ".rodata" || trimmed.starts_with(".data ") ||
        trimmed.starts_with(".bss ") || trimmed.starts_with(".rodata "))
    {
        outIsCode = false;
        return true;
    }
    if (trimmed.starts_with(".section"))
    {
        std::string_view rest = trimmed.substr(8);
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
        {
            rest.remove_prefix(1);
        }
        if (rest.starts_with(".text") || rest.starts_with("\".text") || rest.starts_with("__TEXT,__text"))
        {
            outIsCode = true;
        }
        else
        {
            outIsCode = false;
        }
        return true;
    }
    return false;
}

auto IsTempOrLocalLabel(std::string_view label) noexcept -> bool
{
    if (label.empty() || label.front() == '.' || label.front() == '$')
    {
        return true;
    }
    if (label.starts_with("LBB") || label.starts_with("Ltmp") || label.starts_with("LPC") ||
        label.starts_with("L_str") || label.starts_with("L.str"))
    {
        return true;
    }
    return false;
}

void AppendBlocksJson(std::string& out, const std::vector<EmitSourceBlock>& blocks)
{
    out.push_back('[');
    for (std::size_t i = 0; i < blocks.size(); ++i)
    {
        if (i != 0)
        {
            out.push_back(',');
        }
        const auto& b = blocks[i];
        out += "{\"file\":";
        Support::AppendJsonString(out, b.m_File);
        out += ",\"line\":";
        out += std::to_string(b.m_Line);
        out += ",\"col\":";
        out += std::to_string(b.m_Col);
        out += ",\"symbol\":";
        Support::AppendJsonString(out, b.m_Symbol);
        out += ",\"text\":";
        Support::AppendJsonString(out, b.m_Text);
        out.push_back('}');
    }
    out.push_back(']');
}
} // namespace

auto ParseLlvmIrSourceMapBlocks(std::string_view llvmIr) -> std::vector<EmitSourceBlock>
{
    struct SubprogramInfo
    {
        std::string m_Symbol;
        std::optional<std::size_t> m_FileId;
    };
    struct ScopeInfo
    {
        std::optional<std::size_t> m_ParentId;
        std::optional<std::size_t> m_FileId;
    };
    struct LocationInfo
    {
        std::size_t m_Line = 0;
        std::size_t m_Col = 0;
        std::optional<std::size_t> m_ScopeId;
        bool m_Inlined = false;
    };

    std::unordered_map<std::size_t, std::string> files;
    std::unordered_map<std::size_t, SubprogramInfo> subprograms;
    std::unordered_map<std::size_t, ScopeInfo> scopes;
    std::unordered_map<std::size_t, LocationInfo> locations;
    std::unordered_map<std::string, std::string> symbolToFile;

    // Pass 1: parse debug metadata nodes (!N = ...).
    ForEachLine(
        llvmIr,
        [&](std::string_view line)
        {
            if (line.size() < 5 || line[0] != '!' || !IsAsciiDigit(line[1]))
            {
                return;
            }
            std::size_t pos = 1;
            const auto k_Id = ParseUnsigned(line, pos);
            if (!k_Id)
            {
                return;
            }
            const std::size_t k_Eq = line.find('=', pos);
            if (k_Eq == std::string_view::npos)
            {
                return;
            }
            const std::string_view k_Rhs = TrimWhitespace(line.substr(k_Eq + 1));
            if (k_Rhs.starts_with("!DIFile("))
            {
                const std::string k_Dir = FindMetadataStringField(k_Rhs, "directory:").value_or("");
                const std::string k_File = FindMetadataStringField(k_Rhs, "filename:").value_or("");
                files[*k_Id] = CombineSourcePath(k_Dir, k_File);
            }
            else if (k_Rhs.starts_with("distinct !DISubprogram(") || k_Rhs.starts_with("!DISubprogram("))
            {
                const auto k_Link = FindMetadataStringField(k_Rhs, "linkageName:");
                const auto k_Name = FindMetadataStringField(k_Rhs, "name:");
                std::string sym = (k_Link && !k_Link->empty()) ? *k_Link : k_Name.value_or("");
                const auto k_FileId = FindMetadataRefField(k_Rhs, "file:");
                subprograms[*k_Id] = SubprogramInfo{std::move(sym), k_FileId};
            }
            else if (k_Rhs.starts_with("distinct !DILexicalBlock(") || k_Rhs.starts_with("!DILexicalBlock(") ||
                     k_Rhs.starts_with("distinct !DILexicalBlockFile(") || k_Rhs.starts_with("!DILexicalBlockFile("))
            {
                scopes[*k_Id] = ScopeInfo{FindMetadataRefField(k_Rhs, "scope:"), FindMetadataRefField(k_Rhs, "file:")};
            }
            else if (k_Rhs.starts_with("distinct !DILocation(") || k_Rhs.starts_with("!DILocation("))
            {
                LocationInfo info;
                info.m_Line = FindMetadataIntField(k_Rhs, "line:").value_or(0);
                info.m_Col = FindMetadataIntField(k_Rhs, "column:").value_or(0);
                info.m_ScopeId = FindMetadataRefField(k_Rhs, "scope:");
                info.m_Inlined = FindMetadataRefField(k_Rhs, "inlinedAt:").has_value();
                locations[*k_Id] = info;
            }
        });

    for (const auto& [k_Id, k_Sp] : subprograms)
    {
        (void)k_Id;
        if (!k_Sp.m_Symbol.empty() && k_Sp.m_FileId)
        {
            if (const auto k_FileIt = files.find(*k_Sp.m_FileId); k_FileIt != files.end())
            {
                symbolToFile.try_emplace(k_Sp.m_Symbol, k_FileIt->second);
            }
        }
    }

    const auto k_ResolveScope = [&](std::optional<std::size_t> scopeId, std::string& outFile, std::string& outSymbol)
    {
        std::optional<std::size_t> chosenFile;
        std::optional<std::size_t> cur = scopeId;
        for (int depth = 0; depth < 128 && cur.has_value(); ++depth)
        {
            if (const auto k_SpIt = subprograms.find(*cur); k_SpIt != subprograms.end())
            {
                if (!chosenFile && k_SpIt->second.m_FileId)
                {
                    chosenFile = k_SpIt->second.m_FileId;
                }
                if (outSymbol.empty() && !k_SpIt->second.m_Symbol.empty())
                {
                    outSymbol = k_SpIt->second.m_Symbol;
                }
                break;
            }
            if (const auto k_ScIt = scopes.find(*cur); k_ScIt != scopes.end())
            {
                if (!chosenFile && k_ScIt->second.m_FileId)
                {
                    chosenFile = k_ScIt->second.m_FileId;
                }
                cur = k_ScIt->second.m_ParentId;
                continue;
            }
            break;
        }
        if (chosenFile)
        {
            if (const auto k_FileIt = files.find(*chosenFile); k_FileIt != files.end())
            {
                outFile = k_FileIt->second;
            }
        }
    };

    // Pass 2: walk defines and instructions and attach exact source spans.
    std::vector<EmitSourceBlock> blocks;
    bool inFunction = false;
    std::string currentSymbol;
    std::string currentFile;
    std::size_t lastLine = 0;
    std::size_t lastCol = 0;

    ForEachLine(
        llvmIr,
        [&](std::string_view line)
        {
            if (!inFunction)
            {
                if (line.starts_with("define "))
                {
                    inFunction = true;
                    currentSymbol = ParseDefineSymbol(line);
                    currentFile.clear();
                    lastLine = 0;
                    lastCol = 0;
                    if (const auto k_Dbg = ExtractDbgId(line))
                    {
                        if (const auto k_SpIt = subprograms.find(*k_Dbg); k_SpIt != subprograms.end())
                        {
                            if (k_SpIt->second.m_FileId)
                            {
                                if (const auto k_FileIt = files.find(*k_SpIt->second.m_FileId); k_FileIt != files.end())
                                {
                                    currentFile = k_FileIt->second;
                                }
                            }
                            if (!k_SpIt->second.m_Symbol.empty())
                            {
                                currentSymbol = k_SpIt->second.m_Symbol;
                            }
                        }
                    }
                    if (currentFile.empty())
                    {
                        if (const auto k_It = symbolToFile.find(currentSymbol); k_It != symbolToFile.end())
                        {
                            currentFile = k_It->second;
                        }
                    }
                    const std::string_view k_Trim = TrimWhitespace(line);
                    blocks.push_back({currentFile, 0, 0, currentSymbol, std::string(k_Trim)});
                }
                return;
            }
            if (line == "}")
            {
                inFunction = false;
                currentSymbol.clear();
                currentFile.clear();
                lastLine = 0;
                lastCol = 0;
                return;
            }
            const std::string_view k_Trim = TrimWhitespace(line);
            if (k_Trim.empty() || k_Trim.starts_with(';'))
            {
                return;
            }
            // Label lines start at column 0 (no leading indentation).
            const bool k_Indented = line.front() == ' ' || line.front() == '\t';
            if (!k_Indented)
            {
                return;
            }
            std::string blockFile = currentFile;
            std::size_t blockLine = lastLine;
            std::size_t blockCol = lastCol;
            std::string blockSymbol = currentSymbol;
            if (const auto k_DbgId = ExtractDbgId(k_Trim))
            {
                if (const auto k_LocIt = locations.find(*k_DbgId); k_LocIt != locations.end())
                {
                    std::string resolvedFile;
                    std::string resolvedSym;
                    k_ResolveScope(k_LocIt->second.m_ScopeId, resolvedFile, resolvedSym);
                    if (!resolvedFile.empty())
                    {
                        blockFile = resolvedFile;
                        if (currentFile.empty() && !k_LocIt->second.m_Inlined)
                        {
                            currentFile = resolvedFile;
                        }
                    }
                    if (!resolvedSym.empty())
                    {
                        blockSymbol = resolvedSym;
                    }
                    blockLine = k_LocIt->second.m_Line;
                    blockCol = k_LocIt->second.m_Col;
                    if (!k_LocIt->second.m_Inlined && (resolvedSym.empty() || resolvedSym == currentSymbol))
                    {
                        lastLine = blockLine;
                        lastCol = blockCol;
                    }
                }
            }
            blocks.push_back({std::move(blockFile), blockLine, blockCol, std::move(blockSymbol), std::string(k_Trim)});
        });

    return blocks;
}

auto ParseAsmSourceMapBlocks(std::string_view asmText) -> std::vector<EmitSourceBlock>
{
    std::unordered_map<std::size_t, std::string> files;
    std::vector<EmitSourceBlock> blocks;

    bool inCode = true;
    std::string currentSymbol;
    std::string currentFile;
    std::size_t currentLine = 0;
    std::size_t currentCol = 0;

    ForEachLine(asmText,
                [&](std::string_view line)
                {
                    const std::string_view k_Trim = TrimWhitespace(line);
                    if (k_Trim.empty() || k_Trim.starts_with('#') || k_Trim.starts_with(';') ||
                        k_Trim.starts_with("//") || k_Trim.starts_with("/*"))
                    {
                        return;
                    }
                    if (k_Trim.starts_with('.'))
                    {
                        if (IsCodeSectionDirective(k_Trim, inCode))
                        {
                            return;
                        }
                        const auto k_MatchDirective = [](std::string_view lineView, std::string_view name,
                                                         std::size_t& outPos) -> bool
                        {
                            if (!lineView.starts_with(name) || lineView.size() <= name.size())
                            {
                                return false;
                            }
                            const char k_Sep = lineView[name.size()];
                            if (k_Sep != ' ' && k_Sep != '\t')
                            {
                                return false;
                            }
                            outPos = name.size() + 1;
                            return true;
                        };
                        std::size_t pos = 0;
                        if (k_MatchDirective(k_Trim, ".file", pos))
                        {
                            if (const auto k_Num = ParseUnsigned(k_Trim, pos))
                            {
                                const auto k_First = ParseQuotedString(k_Trim, pos);
                                if (k_First)
                                {
                                    const auto k_Second = ParseQuotedString(k_Trim, pos);
                                    files[*k_Num] = k_Second ? CombineSourcePath(*k_First, *k_Second)
                                                             : NormalizePathSlashes(*k_First);
                                }
                            }
                            return;
                        }
                        if (k_MatchDirective(k_Trim, ".cv_file", pos))
                        {
                            if (const auto k_Num = ParseUnsigned(k_Trim, pos))
                            {
                                if (const auto k_Path = ParseQuotedString(k_Trim, pos))
                                {
                                    files[*k_Num] = NormalizePathSlashes(*k_Path);
                                }
                            }
                            return;
                        }
                        if (k_MatchDirective(k_Trim, ".loc", pos))
                        {
                            const auto k_FileNo = ParseUnsigned(k_Trim, pos);
                            const auto k_LineNo = ParseUnsigned(k_Trim, pos);
                            const auto k_ColNo = ParseUnsigned(k_Trim, pos);
                            if (k_FileNo)
                            {
                                if (const auto k_It = files.find(*k_FileNo); k_It != files.end())
                                {
                                    currentFile = k_It->second;
                                }
                            }
                            if (k_LineNo)
                            {
                                currentLine = *k_LineNo;
                                currentCol = k_ColNo.value_or(0);
                            }
                            return;
                        }
                        if (k_MatchDirective(k_Trim, ".cv_loc", pos))
                        {
                            // .cv_loc FunctionId FileId [Line [Column ...]]
                            const auto k_FuncId = ParseUnsigned(k_Trim, pos);
                            (void)k_FuncId;
                            const auto k_FileNo = ParseUnsigned(k_Trim, pos);
                            const auto k_LineNo = ParseUnsigned(k_Trim, pos);
                            const auto k_ColNo = ParseUnsigned(k_Trim, pos);
                            if (k_FileNo)
                            {
                                if (const auto k_It = files.find(*k_FileNo); k_It != files.end())
                                {
                                    currentFile = k_It->second;
                                }
                            }
                            if (k_LineNo)
                            {
                                currentLine = *k_LineNo;
                                currentCol = k_ColNo.value_or(0);
                            }
                            return;
                        }
                        return;
                    }
                    if (!inCode)
                    {
                        return;
                    }
                    // Strip trailing inline comments outside quotes before label detection.
                    std::string_view codeOnly = k_Trim;
                    {
                        bool inQuote = false;
                        for (std::size_t ci = 0; ci < k_Trim.size(); ++ci)
                        {
                            const char k_Ch = k_Trim[ci];
                            if (k_Ch == '"' && (ci == 0 || k_Trim[ci - 1] != '\\'))
                            {
                                inQuote = !inQuote;
                            }
                            else if (!inQuote && (k_Ch == '#' || k_Ch == ';' ||
                                                  (k_Ch == '/' && ci + 1 < k_Trim.size() && k_Trim[ci + 1] == '/')))
                            {
                                codeOnly = TrimWhitespace(k_Trim.substr(0, ci));
                                break;
                            }
                        }
                    }
                    // Label line?
                    if (!codeOnly.empty() && codeOnly.back() == ':')
                    {
                        const std::string_view k_Label = codeOnly.substr(0, codeOnly.size() - 1);
                        if (k_Label.size() >= 2 && k_Label.front() == '"' && k_Label.back() == '"')
                        {
                            std::size_t qpos = 0;
                            if (const auto k_Unq = ParseQuotedString(k_Label, qpos))
                            {
                                if (!IsTempOrLocalLabel(*k_Unq))
                                {
                                    currentSymbol = *k_Unq;
                                    currentLine = 0;
                                    currentCol = 0;
                                }
                            }
                        }
                        else if (!IsTempOrLocalLabel(k_Label))
                        {
                            currentSymbol = std::string(k_Label);
                            currentLine = 0;
                            currentCol = 0;
                        }
                        return;
                    }
                    // Instruction line.
                    blocks.push_back({currentFile, currentLine, currentCol, currentSymbol, std::string(k_Trim)});
                });

    return blocks;
}

auto FormatEmitSourceMapJson(std::string_view kind, std::string_view target, int optLevel,
                             const std::vector<EmitSourceBlock>& blocks) -> std::string
{
    std::string out;
    out.reserve(blocks.size() * 96 + 128);
    out += "{\"schema_version\":\"1.0\",\"kind\":";
    Support::AppendJsonString(out, kind);
    out += ",\"target\":";
    Support::AppendJsonString(out, target);
    out += ",\"opt_level\":";
    out += std::to_string(optLevel);
    out += ",\"blocks\":";
    AppendBlocksJson(out, blocks);
    out += "}\n";
    return out;
}

auto FormatMultiEmitSourceMapJson(std::string_view target, int optLevel,
                                  const std::vector<EmitArtifactBlocks>& artifacts) -> std::string
{
    std::string out;
    out.reserve(artifacts.size() * 256 + 128);
    out += "{\"schema_version\":\"1.0\",\"target\":";
    Support::AppendJsonString(out, target);
    out += ",\"opt_level\":";
    out += std::to_string(optLevel);
    out += ",\"artifacts\":[";
    for (std::size_t i = 0; i < artifacts.size(); ++i)
    {
        if (i != 0)
        {
            out.push_back(',');
        }
        out += "{\"kind\":";
        Support::AppendJsonString(out, artifacts[i].m_Kind);
        out += ",\"blocks\":";
        AppendBlocksJson(out, artifacts[i].m_Blocks);
        out.push_back('}');
    }
    out += "]}\n";
    return out;
}

auto BuildLlvmIrSourceMapJson(std::string_view llvmIr, std::string_view target, int optLevel) -> std::string
{
    return FormatEmitSourceMapJson("llvm-ir", target, optLevel, ParseLlvmIrSourceMapBlocks(llvmIr));
}

auto BuildAsmSourceMapJson(std::string_view asmText, std::string_view target, int optLevel) -> std::string
{
    return FormatEmitSourceMapJson("asm", target, optLevel, ParseAsmSourceMapBlocks(asmText));
}
} // namespace Agni
