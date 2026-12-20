#include "diagnostics/ItemPaths.hpp"

#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
auto PathChar(char c) -> bool
{
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}
struct ItemPaths
{
    std::unordered_set<std::string> m_Items, m_Modules, m_Aliases;
    explicit ItemPaths(const Program& program)
    {
        if (program.m_Structures)
        {
            for (const auto& [k_Name, k_Structure] : *program.m_Structures)
            {
                m_Items.insert(k_Name);
            }
        }
        if (program.m_Enumerations)
        {
            for (const auto& [k_Name, k_Enumeration] : *program.m_Enumerations)
            {
                m_Items.insert(k_Name);
            }
        }
        for (const auto& unit : program.m_Units)
        {
            const auto& module = unit->m_Module;
            m_Modules.insert(module.m_Name);
            const auto k_Add = [&](const std::string& name)
            {
                m_Items.insert(module.m_Name + '.' + name);
            };
            for (const auto& function : module.m_Functions)
            {
                k_Add(function.m_Name);
            }
            for (const auto& constant : module.m_Constants)
            {
                k_Add(constant.m_Name);
            }
            for (const auto& alias : module.m_Aliases)
            {
                k_Add(alias.m_Name);
            }
            for (const auto& import : module.m_Imports)
            {
                if (!import.m_Alias.empty())
                {
                    m_Aliases.insert(import.m_Alias);
                }
            }
        }
    }
    // `run` = `seg(.seg)+`: how many leading dots become `::` (0 = leave it).
    [[nodiscard]]
    auto QualifierDots(std::string_view run) const -> size_t
    {
        std::vector<size_t> dots;
        for (size_t i = 0; i < run.size(); ++i)
        {
            if (run[i] == '.')
            {
                dots.push_back(i);
            }
        }
        for (size_t k = 0; k < dots.size(); ++k)
        { // shortest item prefix: `main.Point`.create
            const auto k_Prefix = std::string(run.substr(0, k + 1 < dots.size() ? dots[k + 1] : run.size()));
            if (m_Items.contains(k_Prefix))
            {
                return k + 1;
            }
        }
        if (m_Modules.contains(std::string(run)))
        {
            return dots.size();
        }
        if (m_Aliases.contains(std::string(run.substr(0, dots[0]))))
        {
            return 1;
        }
        return 0;
    }
    [[nodiscard]]
    auto Respell(const std::string& text) const -> std::string
    {
        std::string out;
        size_t copied = 0;
        for (size_t at = 0; at < text.size();)
        {
            if (!PathChar(text[at]) || (at > 0 && (PathChar(text[at - 1]) || text[at - 1] == '.' ||
                                                   text[at - 1] == '/' || text[at - 1] == '\\')))
            {
                ++at;
                continue;
            }
            auto end = at;
            bool dotted = false;
            while (end < text.size())
            {
                while (end < text.size() && PathChar(text[end]))
                {
                    ++end;
                }
                if (end + 1 < text.size() && text[end] == '.' && PathChar(text[end + 1]))
                {
                    dotted = true;
                    ++end;
                    continue;
                }
                break;
            }
            if (dotted)
            {
                if (auto dots = QualifierDots(std::string_view(text).substr(at, end - at)))
                {
                    out.append(text, copied, at - copied);
                    for (auto i = at; i < end; ++i)
                    {
                        if (text[i] == '.' && dots > 0)
                        {
                            out += "::";
                            --dots;
                        }
                        else
                        {
                            out += text[i];
                        }
                    }
                    copied = end;
                }
            }
            at = end;
        }
        if (copied == 0)
        {
            return text;
        }
        out.append(text, copied);
        return out;
    }
};
// A dotted run (`seg.seg`) is the only text respell can change; most
// diagnostics have none.
auto HasDottedRun(const std::string& text) -> bool
{
    for (size_t i = 1; i + 1 < text.size(); ++i)
    {
        if (text[i] == '.' && PathChar(text[i - 1]) && PathChar(text[i + 1]))
        {
            return true;
        }
    }
    return false;
}
} // namespace
void SpellItemPaths(const Program& program, Source& root, size_t start)
{
    if (start >= root.m_Diagnostics.size())
    {
        return;
    }
    // The name sets copy every item of the program: built once, on the first
    // dotted text only.
    std::optional<ItemPaths> paths;
    const auto k_Respell = [&](const std::string& text)
    {
        if (!HasDottedRun(text))
        {
            return text;
        }
        if (!paths)
        {
            paths.emplace(program);
        }
        return paths->Respell(text);
    };
    for (auto i = start; i < root.m_Diagnostics.size(); ++i)
    {
        auto& diagnostic = root.m_Diagnostics[i];
        diagnostic.m_Message = k_Respell(diagnostic.m_Message);
        for (auto& [where, note] : diagnostic.m_Related)
        {
            note = k_Respell(note);
        }
    }
}

} // namespace Agni
