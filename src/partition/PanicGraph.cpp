#include "partition/PanicGraph.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
// The runtime callees that end the process (D1005): `agni_panic` (every check,
// trap and `panic`) and `agni_allocate` (allocation failure, P0005). Other
// runtime and `extern C` callees have no Agni body and are taken as returning
// (D1006).
constexpr std::string_view k_PanicSymbol = "agni_panic";
// The graph node for a call through a function pointer (`call ... %reg(`): any
// target, so assumed to panic (D1007); never a function name (no `<` in a
// symbol).
constexpr std::string_view k_IndirectNode = "<call through a function pointer>";

auto SymbolChar(char c) -> bool
{
    const auto k_U = static_cast<unsigned char>(c);
    return std::isalnum(k_U) || c == '$' || c == '.' || c == '_' || c == '-';
}

// The callee of the call at `line[at..]`: `@name` / `@"name"` before `(`, the
// indirect node for
// `%reg(`, nullopt for an intrinsic or an unrecognized shape. Skips the result
// type (which may hold `%` / `@`-free literal structs and named types not
// followed by `(`).
auto CalleeAt(std::string_view line, size_t at) -> std::optional<std::string>
{
    for (; at < line.size(); ++at)
    {
        const char k_Sigil = line[at];
        if (k_Sigil != '@' && k_Sigil != '%')
        {
            continue;
        }
        size_t end = at + 1;
        std::string name;
        if (end < line.size() && line[end] == '"')
        {
            const auto k_Close = line.find('"', end + 1);
            if (k_Close == std::string_view::npos)
            {
                return std::nullopt;
            }
            name = std::string(line.substr(end + 1, k_Close - end - 1));
            end = k_Close + 1;
        }
        else
        {
            while (end < line.size() && SymbolChar(line[end]))
            {
                ++end;
            }
            name = std::string(line.substr(at + 1, end - at - 1));
        }
        if (end >= line.size() || line[end] != '(')
        {
            at = end - 1; // a type name or operand: keep looking
            continue;
        }
        if (k_Sigil == '%')
        {
            return std::string(k_IndirectNode);
        }
        if (name.starts_with("llvm."))
        {
            return std::nullopt;
        }
        return name;
    }
    return std::nullopt;
}

// The `define`d function's symbol on a `define ... @name(` line.
auto DefinedSymbol(std::string_view line) -> std::optional<std::string>
{
    const auto k_At = line.find('@');
    if (k_At == std::string_view::npos)
    {
        return std::nullopt;
    }
    auto name = CalleeAt(line, k_At);
    if (!name || *name == k_IndirectNode)
    {
        return std::nullopt;
    }
    return name;
}

// The panic code a `agni_panic` call passes (`@.panic.P0001` or `@.panic.linear.0`), else "panic".
auto PanicCode(std::string_view line) -> std::string
{
    constexpr std::string_view k_Prefix = "@.panic.";
    const auto k_At = line.find(k_Prefix);
    if (k_At == std::string_view::npos)
    {
        return "panic";
    }
    size_t end = k_At + k_Prefix.size();
    while (end < line.size() && std::isalnum(static_cast<unsigned char>(line[end])))
    {
        ++end;
    }
    const std::string_view k_Code = line.substr(k_At + k_Prefix.size(), end - k_At - k_Prefix.size());
    if (k_Code.empty())
    {
        return "panic";
    }
    const bool k_LinearBoundary =
        end == line.size() || line[end] == '.' || line[end] == ',' || line[end] == ')' || line[end] == ' ';
    if (k_Code == "linear" && k_LinearBoundary)
    {
        return "P0009";
    }
    return std::string(k_Code);
}
} // namespace

void PanicGraph::AddModule(std::string_view text)
{
    std::vector<std::string>* body = nullptr;
    std::string current;
    std::set<std::string> seen;
    size_t start = 0;
    while (start < text.size())
    {
        auto end = text.find('\n', start);
        if (end == std::string_view::npos)
        {
            end = text.size();
        }
        const auto k_Line = text.substr(start, end - start);
        start = end + 1;
        if (k_Line.starts_with("define "))
        {
            const auto k_Name = DefinedSymbol(k_Line);
            body = k_Name ? &m_Calls[*k_Name] : nullptr;
            current = k_Name ? *k_Name : std::string();
            seen.clear();
            if (body)
            {
                seen.insert(body->begin(), body->end());
            }
            continue;
        }
        if (k_Line == "}")
        {
            body = nullptr;
            continue;
        }
        if (!body)
        {
            continue;
        }
        const auto k_Call = k_Line.find("call ");
        if (k_Call == std::string_view::npos || (k_Call > 0 && k_Line[k_Call - 1] != ' ' && k_Line[k_Call - 1] != '\t'))
        {
            continue;
        }
        const auto k_Callee = CalleeAt(k_Line, k_Call + 5);
        if (!k_Callee)
        {
            continue;
        }
        if (*k_Callee == k_PanicSymbol && !m_PanicCodes.contains(current))
        {
            m_PanicCodes.emplace(current, PanicCode(k_Line));
        }
        if (seen.insert(*k_Callee).second)
        {
            body->push_back(*k_Callee);
        }
    }
}

auto PanicGraph::ShortestPath(const std::string& entry, const std::unordered_map<std::string, std::string>& display,
                              const std::set<std::string>& allowed) const -> std::optional<std::string>
{
    const auto k_NameOf = [&](const std::string& symbol) -> std::string
    {
        if (const auto k_Found = display.find(symbol); k_Found != display.end())
        {
            return k_Found->second;
        }
        if (const auto k_Generic = symbol.rfind("$g"); k_Generic != std::string::npos)
        {
            if (const auto k_Found = display.find(symbol.substr(0, k_Generic)); k_Found != display.end())
            {
                return k_Found->second;
            }
        }
        return symbol;
    };
    const auto k_Sink = [&](const std::string& node) -> std::optional<std::string>
    {
        if (node == k_PanicSymbol)
        {
            return std::string(k_PanicSymbol);
        }
        if (node == k_AllocationSymbol && !allowed.contains(std::string(k_AllocationSymbol)))
        {
            return std::string(k_AllocationSymbol) + " (P0005 allocation failure)";
        }
        if (node == k_IndirectNode)
        {
            return std::string(k_IndirectNode) + " (assumed to panic)";
        }
        return std::nullopt;
    };
    if (allowed.contains(k_NameOf(entry)))
    {
        return std::nullopt;
    }
    // Breadth-first: the reported chain is a shortest one.
    std::unordered_map<std::string, std::string> parent{{entry, ""}};
    std::deque<std::string> queue{entry};
    std::optional<std::pair<std::string, std::string>> hit; // (caller, sink text)
    while (!queue.empty() && !hit)
    {
        const auto k_Node = queue.front();
        queue.pop_front();
        const auto k_Calls = m_Calls.find(k_Node);
        if (k_Calls == m_Calls.end())
        {
            continue; // no Crux body: runtime / extern C (D1006)
        }
        for (const auto& callee : k_Calls->second)
        {
            if (auto text = k_Sink(callee))
            {
                if (callee == k_PanicSymbol)
                {
                    *text += " (" + m_PanicCodes.at(k_Node) + ")";
                }
                hit.emplace(k_Node, *text);
                break;
            }
            if (!parent.contains(callee) && !allowed.contains(k_NameOf(callee)))
            {
                parent.emplace(callee, k_Node);
                queue.push_back(callee);
            }
        }
    }
    if (!hit)
    {
        return std::nullopt;
    }
    std::vector<std::string> chain{hit->second};
    for (auto node = hit->first; !node.empty(); node = parent[node])
    {
        chain.push_back(k_NameOf(node));
    }
    std::reverse(chain.begin(), chain.end());
    std::string path;
    for (const auto& step : chain)
    {
        path += (path.empty() ? "" : " -> ") + step;
    }

    return path;
}

} // namespace Agni
