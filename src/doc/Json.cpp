// `agni doc --format json` (docs/history.md#crux-doc "Model + JSON",
// schema 1.1).

#include <algorithm>
#include <cstddef>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "doc/DocComment.hpp"
#include "doc/Model.hpp"
#include "doc/SourceTexts.hpp"
#include "model/LanguageMode.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Unit.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/PackagePlan.hpp"
#include "source/Span.hpp"
#include "syntax/Selection.hpp"

namespace Agni::Doc
{
namespace
{

auto IsSpaceChar(char c) -> bool
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

auto IsIdentChar(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

auto VisibilityText(bool isPublic, bool isPackageOnly) -> std::string_view
{
    if (!isPublic)
    {
        return "private";
    }
    return isPackageOnly ? "pub(pkg)" : "pub";
}

// Skips balanced `(...)` or `{...}` starting at `text[at]`, respecting quoted literals.
auto SkipBalanced(std::string_view text, size_t at, char open, char close) -> size_t
{
    int depth = 0;
    char quote = '\0';
    bool escaped = false;
    for (; at < text.size(); ++at)
    {
        const char k_C = text[at];
        if (quote != '\0')
        {
            if (escaped)
            {
                escaped = false;
            }
            else if (k_C == '\\')
            {
                escaped = true;
            }
            else if (k_C == quote)
            {
                quote = '\0';
            }
            continue;
        }
        if (k_C == '"' || k_C == '\'')
        {
            quote = k_C;
            continue;
        }
        if (k_C == open)
        {
            ++depth;
        }
        else if (k_C == close)
        {
            if (--depth == 0)
            {
                return at + 1;
            }
        }
    }
    return text.size();
}

// Declaration text from `start` to the first `stops` char outside brackets,
// leading `@...` annotation prefixes dropped, whitespace runs folded to one space.
auto Signature(std::string_view text, size_t start, std::string_view stops) -> std::string
{
    size_t at = start;
    while (at < text.size())
    {
        while (at < text.size() && IsSpaceChar(text[at]))
        {
            ++at;
        }
        if (at >= text.size() || text[at] != '@')
        {
            break;
        }
        ++at;
        while (at < text.size() && (IsIdentChar(text[at]) || text[at] == ':' || text[at] == '.'))
        {
            ++at;
        }
        size_t next = at;
        while (next < text.size() && IsSpaceChar(text[next]))
        {
            ++next;
        }
        if (next < text.size() && text[next] == '(')
        {
            at = SkipBalanced(text, next, '(', ')');
        }
        else if (next < text.size() && text[next] == '{')
        {
            at = SkipBalanced(text, next, '{', '}');
        }
        else
        {
            at = next;
        }
    }
    std::string out;
    int depth = 0;
    bool space = false;
    for (; at < text.size(); ++at)
    {
        const char k_C = text[at];
        if (depth == 0 && stops.find(k_C) != std::string_view::npos)
        {
            break;
        }
        depth += k_C == '(' || k_C == '[' || k_C == '{' ? 1 : k_C == ')' || k_C == ']' || k_C == '}' ? -1 : 0;
        if (k_C == ' ' || k_C == '\t' || k_C == '\r' || k_C == '\n')
        {
            space = !out.empty();
            continue;
        }
        if (space)
        {
            out += ' ';
            space = false;
        }
        out += k_C;
    }
    return out;
}

auto Targets(const std::vector<TargetPredicate>& conditions) -> std::string
{
    std::string out = "[";
    for (size_t i = 0; i < conditions.size(); ++i)
    {
        out += (i ? "," : "") + Agni::Support::JsonString(TargetConditionText(conditions[i]));
    }
    return out + "]";
}

struct Entry
{
    size_t m_Start;
    std::string m_Id, m_Kind, m_Summary, m_Json;
};

struct Writer
{
    const Program& m_Program;
    size_t m_Index;
    const Unit& m_Unit;
    std::string m_ModuleId;
    ContractIndex& m_Contracts;
    std::vector<Entry> m_Entries;

    std::string m_File;

    // `"doc","summary","tags","links","examples"` members of a block (empty block
    // = empty values). An example carries its own file + fence line, so a
    // doc-test runner needs no other field (history.md#crux-doc "`@example`
    // doc-tests").
    auto Block(Span doc, std::string& summary) const -> std::string
    {
        DocComment comment;
        std::vector<DocLink> links;
        std::vector<DocExample> examples;
        if (doc.m_End != 0)
        {
            comment = ParseDocComment(m_Unit.m_Source->m_Text, doc);
            links = DocLinks(m_Unit.m_Source->m_Text, doc);
            examples = DocExamples(m_Unit.m_Source->m_Text, doc);
        }
        summary = comment.m_Summary;
        std::ostringstream out;
        out << "\"summary\":" << Agni::Support::JsonString(comment.m_Summary)
            << ",\"doc\":" << Agni::Support::JsonString(comment.m_Body) << ",\"tags\":[";
        for (size_t i = 0; i < comment.m_Tags.size(); ++i)
        {
            const auto& tag = comment.m_Tags[i];
            out << (i ? "," : "") << "{\"name\":" << Agni::Support::JsonString(tag.m_Name)
                << ",\"argument\":" << Agni::Support::JsonString(tag.m_Argument)
                << ",\"text\":" << Agni::Support::JsonString(tag.m_Text) << '}';
        }
        out << "],\"links\":[";
        for (size_t i = 0; i < links.size(); ++i)
        {
            auto target = ResolveLink(m_Program, m_Index, links[i].m_Path);
            out << (i ? "," : "") << "{\"path\":" << Agni::Support::JsonString(links[i].m_Path)
                << ",\"label\":" << Agni::Support::JsonString(links[i].m_Label)
                << ",\"target\":" << (target ? Agni::Support::JsonString(*target) : "null") << '}';
        }
        out << "],\"examples\":[";
        for (size_t i = 0; i < examples.size(); ++i)
        {
            const auto& example = examples[i];
            const auto k_Line = m_Unit.m_Source->Locate({example.m_Fence, example.m_Fence}).m_Start.first;
            out << (i ? "," : "") << "{\"file\":" << Agni::Support::JsonString(m_File) << ",\"line\":" << k_Line
                << ",\"attrs\":" << Agni::Support::JsonString(example.m_Attrs)
                << ",\"code\":" << Agni::Support::JsonString(example.m_Code)
                << ",\"output\":" << (example.m_Output ? Agni::Support::JsonString(*example.m_Output) : "null") << '}';
        }
        out << ']';
        return out.str();
    }

    static auto ContractJson(const ContractCard& card) -> std::string
    {
        return std::string("{\"alloc\":") + Agni::Support::JsonString(ContractLevelName(card.m_Alloc)) +
               ",\"panics\":" + Agni::Support::JsonString(ContractLevelName(card.m_Panics)) +
               ",\"blocks\":" + Agni::Support::JsonString(ContractLevelName(card.m_Blocks)) +
               ",\"thread\":" + Agni::Support::JsonString(ThreadContractName(card.m_Thread)) + '}';
    }

    static auto ReceiverModeText(const Function& f, bool isRequirement) -> std::string_view
    {
        if (f.m_AssociatedSyntax || (!isRequirement && f.m_Name.find('.') == std::string::npos))
        {
            return "none";
        }
        switch (f.m_WrittenReceiverMode)
        {
        case Function::WrittenReceiverMode::Shared:
            return "shared";
        case Function::WrittenReceiverMode::Mutable:
            return "mutable";
        case Function::WrittenReceiverMode::ByValue:
            return "move";
        case Function::WrittenReceiverMode::FieldView:
            return "field_view";
        case Function::WrittenReceiverMode::None:
            break;
        }
        if (!f.m_Parameters.empty() && f.m_Parameters[0].m_Name == "self")
        {
            const auto k_Form = f.m_Parameters[0].m_Type.m_Form;
            if (k_Form == Type::Form::SharedReference)
            {
                return "shared";
            }
            if (k_Form == Type::Form::MutableReference)
            {
                return "mutable";
            }
            return "move";
        }
        return "none";
    }

    static auto ParamDefaultText(std::string_view text, const Parameter& p) -> std::string
    {
        if (p.m_DefaultSpan.m_End > p.m_DefaultSpan.m_Start && p.m_DefaultSpan.m_End <= text.size())
        {
            const auto k_IsWs = [](char c) -> bool
            {
                return c == ' ' || c == '\t' || c == '\r' || c == '\n';
            };
            size_t at = p.m_DefaultSpan.m_Start;
            while (at < p.m_DefaultSpan.m_End && k_IsWs(text[at]))
            {
                ++at;
            }
            if (at < p.m_DefaultSpan.m_End && text[at] == '=')
            {
                ++at;
                while (at < p.m_DefaultSpan.m_End && k_IsWs(text[at]))
                {
                    ++at;
                }
            }
            std::string out;
            bool space = false;
            char quote = '\0';
            bool escaped = false;
            for (; at < p.m_DefaultSpan.m_End; ++at)
            {
                const char k_C = text[at];
                if (quote != '\0')
                {
                    out += k_C;
                    if (escaped)
                    {
                        escaped = false;
                    }
                    else if (k_C == '\\')
                    {
                        escaped = true;
                    }
                    else if (k_C == quote)
                    {
                        quote = '\0';
                    }
                    continue;
                }
                if (k_IsWs(k_C))
                {
                    space = !out.empty();
                    continue;
                }
                if (space)
                {
                    out += ' ';
                    space = false;
                }
                out += k_C;
                if (k_C == '"' || k_C == '\'')
                {
                    quote = k_C;
                    escaped = false;
                }
            }
            if (!out.empty())
            {
                return out;
            }
        }
        if (p.m_DefaultExpr)
        {
            return p.m_DefaultExpr->m_Text;
        }
        return {};
    }

    static auto BetaFunctionExtraJson(std::string_view sourceText, const Function& f, bool isRequirement) -> std::string
    {
        const bool k_HasSelf = !f.m_AssociatedSyntax && !f.m_Parameters.empty() && f.m_Parameters[0].m_Name == "self" &&
                               (isRequirement || f.m_Name.find('.') != std::string::npos);
        const size_t k_Offset = k_HasSelf ? 1 : 0;
        const size_t k_RawRequired = isRequirement ? f.m_Parameters.size() : RequiredParameterCount(f);
        const size_t k_Required = k_RawRequired > k_Offset ? k_RawRequired - k_Offset : 0;
        std::ostringstream out;
        out << ",\"receiver_mode\":" << Agni::Support::JsonString(ReceiverModeText(f, isRequirement));
        if (f.m_AssociatedSyntax)
        {
            out << ",\"associated\":true";
        }
        out << ",\"required_parameters\":" << k_Required << ",\"parameters\":[";
        bool first = true;
        for (size_t pi = k_Offset; pi < f.m_Parameters.size(); ++pi)
        {
            const auto& param = f.m_Parameters[pi];
            if (!first)
            {
                out << ',';
            }
            first = false;
            const bool k_HasDefault = !isRequirement && param.m_HasDefault;
            out << "{\"name\":" << Agni::Support::JsonString(param.m_Name)
                << ",\"required\":" << (k_HasDefault ? "false" : "true") << ",\"default\":";
            if (k_HasDefault)
            {
                out << Agni::Support::JsonString(ParamDefaultText(sourceText, param));
            }
            else
            {
                out << "null";
            }
            out << '}';
        }
        out << ']';
        return out.str();
    }

    void Item(const std::string& kind, const std::string& name, std::string_view visibility, Span span, Span doc,
              std::string_view stops, const std::string& targetJson = "[]",
              std::optional<ContractCard> contract = std::nullopt, std::string_view extraJson = {})
    {
        Entry entry{span.m_Start, m_ModuleId + "::" + name, kind, "", ""};
        const auto k_Location = m_Unit.m_Source->Locate(span);
        std::ostringstream out;
        out << "{\"id\":" << Agni::Support::JsonString(entry.m_Id) << ",\"kind\":" << Agni::Support::JsonString(kind)
            << ",\"name\":" << Agni::Support::JsonString(name)
            << ",\"visibility\":" << Agni::Support::JsonString(visibility)
            << ",\"signature\":" << Agni::Support::JsonString(Signature(m_Unit.m_Source->m_Text, span.m_Start, stops))
            << ",\"targets\":" << targetJson << ",\"file\":" << Agni::Support::JsonString(m_File)
            << ",\"line\":" << k_Location.m_Start.first;
        if (contract)
        {
            out << ",\"contract\":" << ContractJson(*contract);
        }
        out << extraJson << ',' << Block(doc, entry.m_Summary) << '}';
        entry.m_Json = out.str();
        m_Entries.push_back(std::move(entry));
    }

    void Run()
    {
        const Module& module = m_Unit.m_Module;
        const bool k_Beta2026 = module.m_LanguageMode == LanguageMode::Beta2026;
        // Keep established links when a method has only one spelling. In a
        // collision the inherent method owns the short name regardless of order.
        std::unordered_set<std::string> values;
        for (const auto& s : module.m_Structures)
        {
            for (const auto& field : s.m_Fields)
            {
                values.insert(s.m_Name + "." + field.m_Name);
            }
        }
        for (const auto& e : module.m_Enumerations)
        {
            for (const auto& variant : e.m_Variants)
            {
                values.insert(e.m_Name + "." + variant.m_Name);
            }
        }
        std::unordered_map<std::string_view, size_t> methods;
        for (const auto& f : module.m_Functions)
        {
            if (f.m_DestructorTarget.empty() && !f.m_Test && f.m_Name.find('.') != std::string::npos)
            {
                ++methods[f.m_Name];
            }
        }
        for (const auto& f : module.m_Functions)
        {
            if (f.m_DestructorTarget.empty() && !f.m_Test)
            {
                const auto k_Card = DeriveContract(m_Program, m_Unit, f, &m_Contracts);
                const bool k_Qualify = f.m_ConformanceQualifier && methods[f.m_Name] > 1;
                auto name = k_Qualify ? QualifiedMemberName(f) : f.m_Name;
                if (k_Beta2026 && f.m_AssociatedSyntax && !k_Qualify)
                {
                    if (const auto k_Dot = name.find('.'); k_Dot != std::string::npos)
                    {
                        name.replace(k_Dot, 1, "::");
                    }
                }
                if (values.contains(name))
                {
                    name += "()";
                }
                const std::string k_Extra =
                    k_Beta2026 ? BetaFunctionExtraJson(m_Unit.m_Source->m_Text, f, false) : std::string{};
                Item(f.m_Name.find('.') == std::string::npos ? "fn" : "method", name,
                     VisibilityText(f.m_PublicSymbol, f.m_PackageOnly || module.IsPkgOnly(f.m_Name)), f.m_Span, f.m_Doc,
                     "{;", Targets(f.m_TargetConditions), k_Card, k_Extra);
            }
        }
        for (const auto& c : module.m_Constants)
        {
            Item("const", c.m_Name, VisibilityText(c.m_PublicSymbol, module.IsPkgOnly(c.m_Name)), c.m_Span, c.m_Doc,
                 "=;", Targets(c.m_TargetConditions));
        }
        for (const auto& a : module.m_Aliases)
        {
            Item("type", a.m_Name, VisibilityText(a.m_PublicSymbol, module.IsPkgOnly(a.m_Name)), a.m_Span, a.m_Doc, ";",
                 Targets(a.m_TargetConditions));
        }
        for (const auto& g : module.m_Globals)
        {
            Item("global", g.m_Name, VisibilityText(g.m_PublicSymbol, module.IsPkgOnly(g.m_Name)), g.m_Span, g.m_Doc,
                 "=;", Targets(g.m_TargetConditions));
        }
        for (size_t si = 0; si < module.m_Structures.size(); ++si)
        {
            const auto& s = module.m_Structures[si];
            std::string extra;
            if (k_Beta2026)
            {
                bool firstDel = true;
                for (const auto& conf : module.m_Conformances)
                {
                    if (conf.m_Owner == si && !conf.m_OwnerEnumeration && !conf.m_DelegateField.empty())
                    {
                        extra += firstDel ? ",\"delegations\":[" : ",";
                        firstDel = false;
                        extra += "{\"interface\":" + Agni::Support::JsonString(QualifierText(conf.m_InterfaceType)) +
                                 ",\"field\":" + Agni::Support::JsonString(conf.m_DelegateField) + '}';
                    }
                }
                if (!firstDel)
                {
                    extra += ']';
                }
            }
            const bool k_StructPkgOnly = module.IsPkgOnly(s.m_Name);
            Item("struct", s.m_Name, VisibilityText(s.m_PublicSymbol, k_StructPkgOnly), s.m_Span, s.m_Doc, "{;",
                 Targets(s.m_TargetConditions), std::nullopt, extra);
            for (const auto& field : s.m_Fields)
            {
                Item("field", s.m_Name + "." + field.m_Name,
                     VisibilityText(s.m_PublicSymbol && field.m_PublicSymbol, k_StructPkgOnly || field.m_PackageOnly),
                     field.m_Span, field.m_Doc, ",;}");
            }
        }
        for (const auto& e : module.m_Enumerations)
        {
            const auto k_EnumVis = VisibilityText(e.m_PublicSymbol, module.IsPkgOnly(e.m_Name));
            Item("enum", e.m_Name, k_EnumVis, e.m_Span, e.m_Doc, "{;", Targets(e.m_TargetConditions));
            for (const auto& variant : e.m_Variants)
            {
                Item("variant", e.m_Name + "." + variant.m_Name, k_EnumVis, variant.m_Span, variant.m_Doc, ",;}");
            }
        }
        for (const auto& i : module.m_Interfaces)
        {
            std::string ifaceExtra;
            if (k_Beta2026 && !i.m_Parents.empty())
            {
                ifaceExtra = ",\"parents\":[";
                for (size_t pi = 0; pi < i.m_Parents.size(); ++pi)
                {
                    ifaceExtra += (pi ? "," : "") + Agni::Support::JsonString(QualifierText(i.m_Parents[pi].m_Type));
                }
                ifaceExtra += ']';
            }
            const auto k_IfaceVis = VisibilityText(i.m_PublicSymbol, module.IsPkgOnly(i.m_Name));
            Item("interface", i.m_Name, k_IfaceVis, i.m_Span, i.m_Doc, "{;", Targets(i.m_TargetConditions),
                 std::nullopt, ifaceExtra);
            for (const auto& requirement : i.m_Requirements)
            {
                auto card = DeriveSignatureContract(m_Program, requirement);
                if (i.m_Name == "Allocator")
                {
                    card.m_Alloc = ContractLevel::May;
                }
                else if (i.m_Name == "Read" || i.m_Name == "Write" || i.m_Name == "Flush" || i.m_Name == "Seek")
                {
                    card.m_Blocks = ContractLevel::May;
                    card.m_Panics = ContractLevel::May;
                }
                else if (i.m_Name != "Eq" && i.m_Name != "Order" && i.m_Name != "Hash" && i.m_Name != "Describe" &&
                         i.m_Name != "Copy" && i.m_Name != "Operation")
                {
                    card.m_Panics = ContractLevel::May;
                }
                const std::string k_ReqName = (k_Beta2026 && requirement.m_AssociatedSyntax)
                                                  ? (i.m_Name + "::" + requirement.m_Name)
                                                  : (i.m_Name + "." + requirement.m_Name);
                const std::string k_ReqExtra =
                    k_Beta2026 ? BetaFunctionExtraJson(m_Unit.m_Source->m_Text, requirement, true) : std::string{};
                Item("method", k_ReqName, k_IfaceVis, requirement.m_Span, requirement.m_Doc, "{;", "[]", card,
                     k_ReqExtra);
            }
            for (const auto& type : i.m_Types)
            {
                // The signature starts at `[ref] type`, not the name.
                Span head = type.m_Span;
                head.m_Start = type.m_Head == std::string::npos ? head.m_Start : type.m_Head;
                Item("type", i.m_Name + "." + type.m_Name, k_IfaceVis, head, type.m_Doc, ";");
            }
        }
        std::sort(m_Entries.begin(), m_Entries.end(),
                  [](const Entry& a, const Entry& b)
                  {
                      return a.m_Start < b.m_Start;
                  });
    }
};

} // namespace

auto DocJson(const Program& program, const SourcePlan* plan, SourceTexts* sources) -> std::string
{
    std::ostringstream out;
    if (program.m_Units.empty())
    {
        return "{}";
    }
    const auto& package = program.m_Units[0]->m_PackageId;
    std::string name = package.empty() ? SpellModule(program.m_Units[0]->m_Module.m_Name) : package;
    std::optional<std::string> version;
    if (plan)
    {
        if (const auto k_Entry = plan->m_Packages.find(plan->m_EntryPackage); k_Entry != plan->m_Packages.end())
        {
            name = k_Entry->second.m_Name.empty() ? name : k_Entry->second.m_Name;
            if (!k_Entry->second.m_Version.empty())
            {
                version = k_Entry->second.m_Version;
            }
        }
    }
    // Versioned only from a project source plan (agni.toml), else null (D319).
    // 1.1 (additive): `examples[]` on every block.
    out << "{\"schema_version\":\"1.1\",\"package\":{\"name\":" << Agni::Support::JsonString(name)
        << ",\"version\":" << (version ? Agni::Support::JsonString(*version) : std::string("null"))
        << "},\"modules\":[";
    ContractIndex contracts = BuildContractIndex(program);
    std::vector<std::tuple<std::string, std::string, std::string>> index;
    bool first = true;
    const bool k_EntryIsStd = program.m_Units[0]->m_ShippedStd;
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        const Unit& unit = *program.m_Units[i];
        // Package sites document the package's own units; single-file `--std-root`
        // doc builds (such as `doc-examples-std`, where `plan == nullptr`) still
        // emit imported `std` units.
        if (unit.m_PackageId != package || (plan != nullptr && unit.m_ShippedStd && !k_EntryIsStd))
        {
            continue;
        }
        auto file = unit.m_RuntimePath.empty() ? unit.m_Source->m_Path : unit.m_RuntimePath;
        if (unit.m_ShippedStd && !k_EntryIsStd)
        {
            // Runtime paths outside a standalone file's root collapse to a basename.
            // Keep, for example, error.agni distinct from std/io/error.agni.
            file = unit.m_Module.m_Name;
            std::replace(file.begin(), file.end(), '.', '/');
            file += ".agni";
        }
        if (sources)
        {
            sources->emplace(file, unit.m_Source->m_Text);
        }
        Writer writer{program, i, unit, SpellModule(unit.m_Module.m_Name), contracts, {}, std::move(file)};
        writer.Run();
        std::string summary;
        out << (first ? "" : ",") << "{\"path\":" << Agni::Support::JsonString(writer.m_ModuleId) << ','
            << writer.Block(unit.m_Module.m_Doc, summary) << ",\"items\":[";
        first = false;
        index.emplace_back(writer.m_ModuleId, "module", summary);
        for (size_t j = 0; j < writer.m_Entries.size(); ++j)
        {
            const auto& entry = writer.m_Entries[j];
            out << (j ? "," : "") << entry.m_Json;
            index.emplace_back(entry.m_Id, entry.m_Kind, entry.m_Summary);
        }
        out << "]}";
    }
    std::sort(index.begin(), index.end());
    out << "],\"index\":[";
    for (size_t i = 0; i < index.size(); ++i)
    {
        const auto& [k_Id, k_Kind, k_Summary] = index[i];
        out << (i ? "," : "") << "{\"path\":" << Agni::Support::JsonString(k_Id)
            << ",\"kind\":" << Agni::Support::JsonString(k_Kind)
            << ",\"summary\":" << Agni::Support::JsonString(k_Summary) << '}';
    }
    out << "]}\n";
    return out.str();
}

} // namespace Agni::Doc
