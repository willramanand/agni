#include "lsp/CompletionInternal.hpp"

#include "analysis/Resolution.hpp"
#include "lsp/Docs.hpp"
#include "lsp/Documents.hpp"
#include "lsp/TextScan.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/NameLookup.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Annotations.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lsp
{
namespace
{

// The interface `path` names from `unit` (bare = this module's; `a.b.I` through
// exact_unit).
auto InterfaceFrom(const Program& program, const Unit& unit, const std::string& path) -> const Interface*
{
    const Unit* home = &unit;
    auto name = path;
    if (const auto k_Dot = path.rfind('.'); k_Dot != std::string::npos)
    {
        name = path.substr(k_Dot + 1);
        home = ExactUnit(program, unit, path.substr(0, k_Dot));
    }
    if (!home)
    {
        return nullptr;
    }
    for (const auto& interface : home->m_Module.m_Interfaces)
    {
        if (interface.m_Name == name)
        {
            return &interface;
        }
    }
    return nullptr;
}

// UA.7: annotation completion after `@m::` / `@m::Prefix` filtered by site
// target.
enum class AnnTarget : uint8_t
{
    Struct = 1U << 0U,
    Enum = 1U << 1U,
    Field = 1U << 2U,
    Variant = 1U << 3U,
    Fn = 1U << 4U,
    Async = 1U << 5U,
};

auto EnclosingDeclKeyword(const std::string& text, const TextScan& scan, int32_t frame) -> char
{
    if (frame < 0)
    {
        return '\0';
    }
    const auto& cur = scan.m_Frames[static_cast<size_t>(frame)];
    const size_t k_Limit = cur.m_Parent >= 0 ? scan.m_Frames[static_cast<size_t>(cur.m_Parent)].m_Start + 1 : 0;
    size_t p = cur.m_Start;
    size_t parens = 0;
    size_t brackets = 0;
    size_t angles = 0;
    while (p > k_Limit)
    {
        const char k_C = text[p - 1];
        if (k_C == ')')
        {
            ++parens;
            --p;
        }
        else if (k_C == '(')
        {
            if (parens == 0)
            {
                break;
            }
            --parens;
            --p;
        }
        else if (k_C == ']')
        {
            ++brackets;
            --p;
        }
        else if (k_C == '[')
        {
            if (brackets == 0)
            {
                break;
            }
            --brackets;
            --p;
        }
        else if (k_C == '>')
        {
            ++angles;
            --p;
        }
        else if (k_C == '<')
        {
            if (angles == 0)
            {
                break;
            }
            --angles;
            --p;
        }
        else if (parens == 0 && brackets == 0 && angles == 0)
        {
            if (k_C == ';' || k_C == '{' || k_C == '}' || k_C == '@')
            {
                break;
            }
            if (IdentifierChar(k_C))
            {
                const size_t k_Wstart = WordBack(text, p);
                const std::string_view k_W(text.data() + k_Wstart, p - k_Wstart);
                if (k_W == "struct" || k_W == "union")
                {
                    return 's';
                }
                if (k_W == "enum")
                {
                    return 'e';
                }
                if (k_W == "fn")
                {
                    return 'f';
                }
                p = k_Wstart;
                continue;
            }
            --p;
        }
        else
        {
            --p;
        }
    }
    return '\0';
}

auto AnnotationTargetMask(const std::string& text, size_t start, size_t end, const Lexical& lexical) -> uint8_t
{
    if (!lexical.m_Open.empty())
    {
        const auto k_Ts = ScanText(text, {start});
        int32_t frame = k_Ts.m_Innermost[0];
        if (frame == TextScan::k_Unseen)
        {
            // Budget exhausted before `start`: scope is unknown (never treat
            // as top-level scope and never suggest document-only annotations,
            // CR-264).
            return 0;
        }
        while (frame >= 0 && k_Ts.m_Frames[static_cast<size_t>(frame)].m_Open != '{')
        {
            frame = k_Ts.m_Frames[static_cast<size_t>(frame)].m_Parent;
        }
        if (frame < 0)
        {
            return 0x1FU;
        }
        const char k_Kind = EnclosingDeclKeyword(text, k_Ts, frame);
        if (k_Kind == 's')
        {
            return static_cast<uint8_t>(AnnTarget::Field);
        }
        if (k_Kind == 'e')
        {
            return static_cast<uint8_t>(AnnTarget::Variant);
        }
        int32_t parent = k_Ts.m_Frames[static_cast<size_t>(frame)].m_Parent;
        while (parent >= 0 && k_Ts.m_Frames[static_cast<size_t>(parent)].m_Open != '{')
        {
            parent = k_Ts.m_Frames[static_cast<size_t>(parent)].m_Parent;
        }
        if (parent >= 0 && EnclosingDeclKeyword(text, k_Ts, parent) == 'e')
        {
            return static_cast<uint8_t>(AnnTarget::Field);
        }
        return 0x1FU;
    }
    const auto k_SkipWsComments = [&](size_t& p)
    {
        while (p < text.size())
        {
            if (text[p] == ' ' || text[p] == '\t' || text[p] == '\r' || text[p] == '\n')
            {
                ++p;
            }
            else if (text.compare(p, 2, "//") == 0)
            {
                const auto k_Nl = text.find('\n', p);
                p = k_Nl == std::string::npos ? text.size() : k_Nl + 1;
            }
            else if (text.compare(p, 2, "/*") == 0)
            {
                const auto k_Close = text.find("*/", p + 2);
                p = k_Close == std::string::npos ? text.size() : k_Close + 2;
            }
            else
            {
                break;
            }
        }
    };
    const auto k_SkipBalanced = [&](size_t& p, char open, char close)
    {
        if (p >= text.size() || text[p] != open)
        {
            return;
        }
        int depth = 1;
        ++p;
        while (p < text.size() && depth > 0)
        {
            if (text.compare(p, 2, "//") == 0)
            {
                const auto k_Nl = text.find('\n', p);
                p = k_Nl == std::string::npos ? text.size() : k_Nl + 1;
            }
            else if (text.compare(p, 2, "/*") == 0)
            {
                const auto k_C = text.find("*/", p + 2);
                p = k_C == std::string::npos ? text.size() : k_C + 2;
            }
            else if (text[p] == '"')
            {
                ++p;
                while (p < text.size() && text[p] != '"' && text[p] != '\n')
                {
                    p += text[p] == '\\' ? 2 : 1;
                }
                if (p < text.size())
                {
                    ++p;
                }
            }
            else
            {
                if (text[p] == open)
                {
                    ++depth;
                }
                else if (text[p] == close)
                {
                    --depth;
                }
                ++p;
            }
        }
    };
    size_t p = end;
    bool async = false;
    while (p < text.size())
    {
        k_SkipWsComments(p);
        if (p >= text.size())
        {
            break;
        }
        if (text[p] == '@')
        {
            ++p;
            k_SkipWsComments(p);
            while (p < text.size())
            {
                if (IdentifierChar(text[p]))
                {
                    ++p;
                }
                else if (text.compare(p, 2, "::") == 0)
                {
                    p += 2;
                }
                else
                {
                    break;
                }
            }
            k_SkipWsComments(p);
            if (p < text.size() && text[p] == '(')
            {
                k_SkipBalanced(p, '(', ')');
            }
            else if (p < text.size() && text[p] == '{')
            {
                k_SkipBalanced(p, '{', '}');
            }
            continue;
        }
        if (IdentifierChar(text[p]))
        {
            const size_t k_Wstart = p;
            while (p < text.size() && IdentifierChar(text[p]))
            {
                ++p;
            }
            const std::string_view k_Word(text.data() + k_Wstart, p - k_Wstart);
            if (k_Word == "struct" || k_Word == "union")
            {
                return static_cast<uint8_t>(AnnTarget::Struct);
            }
            if (k_Word == "enum")
            {
                return static_cast<uint8_t>(AnnTarget::Enum);
            }
            if (k_Word == "fn")
            {
                return async ? static_cast<uint8_t>(static_cast<unsigned>(AnnTarget::Fn) |
                                                    static_cast<unsigned>(AnnTarget::Async))
                             : static_cast<uint8_t>(AnnTarget::Fn);
            }
            async = async || k_Word == "async";
            if (k_Word == "pub" || k_Word == "c" || k_Word == "ref" || k_Word == "reflect" || k_Word == "linear" ||
                k_Word == "unsafe" || k_Word == "const" || k_Word == "async" || k_Word == "inline" ||
                k_Word == "noinline" || k_Word == "extern" || k_Word == "export" || k_Word == "C")
            {
                continue;
            }
            break;
        }
        break;
    }
    return static_cast<uint8_t>(static_cast<unsigned>(AnnTarget::Struct) | static_cast<unsigned>(AnnTarget::Enum) |
                                static_cast<unsigned>(AnnTarget::Fn) | static_cast<unsigned>(AnnTarget::Async));
}

} // namespace

// IS1 C3: item-level slots the probe analysis does not model. `struct S impl
// |`, `u32 impl |`, `.. impl A, |` (an interface of a conformance list /
// statement) and `fn S.|` (a method of a local type: its unmet requirements
// first, then its methods).
auto FindConformanceSlot(const std::string& text, size_t start, std::string* owner) -> ConformanceSlot
{
    const auto [k_Word, k_At] = WordBefore(text, start);
    if (k_Word == "impl")
    {
        return ConformanceSlot::Interface;
    }
    if (k_Word == "unsafe" && WordBefore(text, k_At).first == "impl")
    {
        return ConformanceSlot::Interface;
    }
    const auto k_Before = SkipBlankBack(text, start);
    if (k_Word.empty() && k_Before > 0 && text[k_Before - 1] == ',')
    {
        // `.. impl A, B<u8>, |`: back over the list on its line to its `impl`.
        const auto k_Line = text.rfind('\n', k_Before - 1);
        const auto k_From = k_Line == std::string::npos ? 0 : k_Line + 1;
        const auto k_Head = std::string_view(text).substr(k_From, k_Before - k_From);
        const auto k_Impl = k_Head.rfind(" impl ");
        // A `<` still open (`impl Into<u8, |`) = a type argument, not a list item
        // (is1-c3 review).
        int angles = 0;
        if (k_Impl != std::string_view::npos)
        {
            for (const char k_C : k_Head.substr(k_Impl))
            {
                angles += k_C == '<' ? 1 : k_C == '>' && angles > 0 ? -1 : 0;
            }
        }
        if (k_Impl != std::string_view::npos && angles == 0 &&
            k_Head.find_first_of("{}();=", k_Impl) == std::string_view::npos)
        {
            return ConformanceSlot::Interface;
        }
        return ConformanceSlot::None;
    }
    if (k_Word.empty() && k_Before == start && k_Before > 0 && text[k_Before - 1] == '.')
    {
        const auto k_End = k_Before - 1;
        const auto k_ReceiverStart = WordBack(text, k_End);
        if (k_ReceiverStart < k_End && WordBefore(text, k_ReceiverStart).first == "fn")
        {
            *owner = text.substr(k_ReceiverStart, k_End - k_ReceiverStart);
            return ConformanceSlot::Method;
        }
    }
    return ConformanceSlot::None;
}

auto ConformanceCandidates(const Analysis& analysis, ConformanceSlot slot, const std::string& owner)
    -> std::vector<Candidate>
{
    std::vector<Candidate> out;
    if (!analysis.m_Program || analysis.m_Program->m_Units.empty())
    {
        return out;
    }
    const auto& program = *analysis.m_Program;
    const auto& root = *program.m_Units.front();
    if (slot == ConformanceSlot::Interface)
    {
        for (const auto& interface : root.m_Module.m_Interfaces)
        {
            out.push_back({interface.m_Name,
                           static_cast<int>(ItemKind::InterfaceItem),
                           Group::Items,
                           "interface " + interface.m_Name,
                           {},
                           {},
                           {},
                           0,
                           {}});
        }
        // Whole-module imports: `alias::I` for each pub interface (spelled like a
        // bound).
        for (const auto& [k_Path, k_Where] : analysis.m_Imports)
        {
            auto binding = k_Path.substr(k_Path.rfind("::") == std::string::npos ? 0 : k_Path.rfind("::") + 2);
            if (k_Where.m_End <= analysis.m_Source->m_Text.size())
            {
                const auto k_Line = analysis.m_Source->m_Text.substr(k_Where.m_Start, k_Where.m_End - k_Where.m_Start);
                if (const auto k_As = k_Line.rfind(" as "); k_As != std::string::npos)
                {
                    auto alias = k_Line.substr(k_As + 4);
                    while (!alias.empty() && !IdentifierChar(alias.back()))
                    {
                        alias.pop_back();
                    }
                    binding = alias;
                }
            }
            const auto* home = ExactUnit(program, root, binding);
            if (!home || home == &root)
            {
                continue;
            }
            for (const auto& interface : home->m_Module.m_Interfaces)
            {
                if (interface.m_PublicSymbol)
                {
                    out.push_back({binding + "::" + interface.m_Name,
                                   static_cast<int>(ItemKind::InterfaceItem),
                                   Group::Items,
                                   "interface " + interface.m_Name,
                                   {},
                                   {},
                                   {},
                                   0,
                                   {}});
                }
            }
        }
        out.push_back({"unsafe",
                       static_cast<int>(ItemKind::KeywordItem),
                       Group::Keywords,
                       "unsafe conformance marker (Share / Transfer)",
                       {},
                       {},
                       {},
                       0,
                       {}});
        return out;
    }
    // Method slot: requirements of the owner's conformances with no `fn owner.m`
    // yet (group Group::Locals sorts them first), then the owner's existing methods.
    std::set<std::string> have;
    for (const auto& function : root.m_Module.m_Functions)
    {
        if (function.m_Name.size() > owner.size() + 1 && function.m_Name.starts_with(owner) &&
            function.m_Name[owner.size()] == '.')
        {
            have.insert(function.m_Name.substr(owner.size() + 1));
        }
    }
    std::set<std::string> offered;
    for (const auto& c : root.m_Module.m_Conformances)
    {
        if (std::string(c.m_Target.m_Name) != owner)
        {
            continue;
        }
        const auto* interface = InterfaceFrom(program, root, c.m_InterfaceType.m_Name);
        if (!interface)
        {
            continue;
        }
        for (const auto& requirement : interface->m_Requirements)
        {
            if (!have.contains(requirement.m_Name) && offered.insert(requirement.m_Name).second)
            {
                out.push_back({requirement.m_Name,
                               static_cast<int>(ItemKind::MethodItem),
                               Group::Locals,
                               "unmet requirement of " + interface->m_Name,
                               {},
                               {},
                               {},
                               0,
                               {}});
            }
        }
    }
    for (const auto& name : have)
    {
        auto detail = "fn " + owner;
        detail += '.';
        detail += name;
        out.push_back(
            {name, static_cast<int>(ItemKind::MethodItem), Group::Items, std::move(detail), {}, {}, {}, 0, {}});
    }
    return out;
}

auto AnnotationSlot(const std::string& text, size_t start, size_t end, const Lexical& lexical)
    -> std::optional<std::pair<std::string, uint8_t>>
{
    std::vector<std::string> segments;
    size_t at = start;
    for (;;)
    {
        const auto k_Colons = SkipBlankBack(text, at);
        if (k_Colons < 2 || text[k_Colons - 1] != ':' || text[k_Colons - 2] != ':')
        {
            break;
        }
        const auto [k_Seg, k_SegStart] = WordBefore(text, k_Colons - 2);
        if (k_Seg.empty())
        {
            return std::nullopt;
        }
        segments.emplace_back(k_Seg);
        at = k_SegStart;
    }
    if (segments.empty())
    {
        return std::nullopt;
    }
    const auto k_AtSign = SkipBlankBack(text, at);
    if (k_AtSign == 0 || text[k_AtSign - 1] != '@')
    {
        return std::nullopt;
    }
    std::reverse(segments.begin(), segments.end());
    std::string qualifier;
    for (size_t i = 0; i < segments.size(); ++i)
    {
        if (i > 0)
        {
            qualifier += '.';
        }
        qualifier += segments[i];
    }
    return std::pair{std::move(qualifier), AnnotationTargetMask(text, start, end, lexical)};
}

auto AnnotationCandidates(const Program& program, const Unit& root, const std::string& qualifier, uint8_t mask)
    -> std::vector<Candidate>
{
    std::vector<Candidate> out;
    std::set<std::string> seen;
    Docs docs;
    const bool k_Reserved = Annotations::ReservedNamespace(qualifier);
    if (k_Reserved || (qualifier == "task" && (mask & static_cast<uint8_t>(AnnTarget::Async))))
    {
        unsigned builtinMask = 0;
        if (mask & static_cast<uint8_t>(AnnTarget::Struct))
        {
            builtinMask |= Annotations::Target::k_Struct | Annotations::Target::k_CStruct |
                           Annotations::Target::k_CUnion | Annotations::Target::k_Declaration;
        }
        if (mask & static_cast<uint8_t>(AnnTarget::Enum))
        {
            builtinMask |= Annotations::Target::k_Enum | Annotations::Target::k_Declaration;
        }
        if (mask & static_cast<uint8_t>(AnnTarget::Field))
        {
            builtinMask |=
                Annotations::Target::k_Field | Annotations::Target::k_GpuField | Annotations::Target::k_CField;
        }
        if (mask & static_cast<uint8_t>(AnnTarget::Variant))
        {
            builtinMask |= Annotations::Target::k_Variant;
        }
        if (mask & static_cast<uint8_t>(AnnTarget::Fn))
        {
            builtinMask |=
                Annotations::Target::k_Function | Annotations::Target::k_CFunction | Annotations::Target::k_Declaration;
        }
        for (const auto& entry : Annotations::Entries())
        {
            if (entry.m_Space == qualifier && (entry.m_Targets & builtinMask) != 0 &&
                seen.insert(std::string(entry.m_Name)).second)
            {
                out.push_back({std::string(entry.m_Name),
                               static_cast<int>(ItemKind::StructItem),
                               Group::Items,
                               "@" + std::string(entry.m_Space) + "::" + std::string(entry.m_Name),
                               std::string(entry.m_Attaches),
                               {},
                               {},
                               0,
                               {}});
            }
        }
        if (k_Reserved)
        {
            return out;
        }
    }
    const Unit* targetUnit = ExactUnit(program, root, qualifier);
    if (!targetUnit)
    {
        return out;
    }
    const auto k_ConsiderStruct = [&](const std::string& label, const Unit& owner, const Structure& st, bool isPublic)
    {
        // The parser reserves these exact paths even on non-async declarations.
        if (qualifier == "task" && Annotations::Find(qualifier, label))
        {
            return;
        }
        const bool k_IsVisible = isPublic || owner.m_Module.m_Name == root.m_Module.m_Name;
        if (!k_IsVisible || st.m_MetaAnnotationTargets == 0 || (st.m_MetaAnnotationTargets & mask) == 0 ||
            !seen.insert(label).second)
        {
            return;
        }
        auto described = Describe(owner, st);
        std::string doc = described.m_Declaration.m_End > described.m_Declaration.m_Start && owner.m_Source
                              ? docs(owner.m_Source->m_Text, described.m_Declaration)
                              : std::string{};
        out.push_back({label,
                       static_cast<int>(ItemKind::StructItem),
                       Group::Items,
                       ShortDetail(std::move(described.m_Detail)),
                       std::move(doc),
                       {},
                       {},
                       0,
                       {}});
    };
    for (const auto& st : targetUnit->m_Module.m_Structures)
    {
        k_ConsiderStruct(st.m_Name, *targetUnit, st, st.m_PublicSymbol);
    }
    if (targetUnit != &root && program.m_Structures)
    {
        for (const auto& [k_Name, k_Imported] : targetUnit->m_ImportedSymbols)
        {
            if (!k_Imported.m_Reexported || k_Imported.m_Kind != Unit::ImportedSymbol::Kind::Structure ||
                k_Imported.m_Unit >= program.m_Units.size())
            {
                continue;
            }
            const auto& owner = *program.m_Units[k_Imported.m_Unit];
            const auto k_Key = owner.m_Module.m_Name + '.' + k_Imported.m_Name;
            if (const auto k_Found = program.m_Structures->find(k_Key); k_Found != program.m_Structures->end())
            {
                k_ConsiderStruct(k_Name, owner, *k_Found->second, true);
            }
        }
    }
    return out;
}

} // namespace Agni::Lsp
