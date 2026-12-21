#include "integrations/veyl/ModelExport.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileExport.hpp"
#include "integrations/veyl/Manifest.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/Load.hpp"
#include "modules/SourceProvider.hpp"
#include "owned_string.hpp"
#include "platform/Files.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "target.hpp"
#include "toml_include.hpp"

namespace Agni::Veyl
{
namespace Fs = std::filesystem;
namespace
{
struct Selection final : ModelSelection
{
    std::string m_Module, m_Generated;
    std::vector<std::string> m_Enums;
    std::vector<std::pair<std::string, std::vector<std::string>>> m_Records;
    auto Load(Source& entry, Module entryModule, const Fs::path& root, const BuildConfig& build) const
        -> Program override;
    [[nodiscard]]
    auto Render(const Program& program) const -> std::map<std::string, std::string> override;
};

auto Identifier(std::string_view s) -> bool
{
    auto alpha = [](char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    return !s.empty() && alpha(s.front()) &&
           std::ranges::all_of(s,
                               [&](char c)
                               {
                                   return alpha(c) || (c >= '0' && c <= '9');
                               });
}

auto Qualified(std::string_view name, std::string_view separator) -> bool
{
    for (;;)
    {
        const auto k_Pos = name.find(separator);
        if (!Identifier(name.substr(0, k_Pos)))
        {
            return false;
        }
        if (k_Pos == std::string_view::npos)
        {
            return true;
        }
        name.remove_prefix(k_Pos + separator.size());
    }
}

auto Names(const toml::node& value, bool types) -> std::expected<std::vector<std::string>, std::string>
{
    const auto* list = value.as_array();
    if (!list || list->empty())
    {
        return std::unexpected("expected a nonempty array of names");
    }
    std::vector<std::string> selected;
    std::set<std::string> seen;
    for (const auto& item : *list)
    {
        const auto* text = item.as_string();
        if (!text || (types ? !Qualified(text->get(), "::") : !Identifier(text->get())))
        {
            return std::unexpected(types ? "invalid Agni enum name" : "invalid field name");
        }
        if (!seen.insert(text->get()).second)
        {
            return std::unexpected("duplicate selection: " + text->get());
        }
        selected.push_back(text->get());
    }
    return selected;
}

void Reject(Source& entry, const Unit& unit, Span span, const std::string& message)
{
    RecordFailure(entry, Diagnostic{"E0005", "Veyl model: " + message, span, unit.m_Source->Locate(span)});
}

struct DiskSources final : SourceProvider
{
    [[nodiscard]]
    auto Text(const Fs::path&) const -> const std::string* override
    {
        return nullptr;
    }
};

auto CheckImports(Program& program, const Selection& selection) -> bool
{
    // Follow both module and selected-symbol imports. Retain predecessor indices,
    // not a copy of the entire chain per module.
    std::vector<size_t> parent(program.m_Units.size(), SIZE_MAX);
    std::vector<size_t> queue{0};
    parent[0] = 0;
    for (size_t i = 0; i < queue.size(); ++i)
    {
        const auto& unit = *program.m_Units[queue[i]];
        for (const auto& edge : unit.m_Module.m_Imports)
        {
            const auto k_Top = edge.m_Path.substr(0, edge.m_Path.find('.'));
            if (k_Top == selection.m_Generated || k_Top == "veyl_models")
            {
                std::string chain;
                std::vector<size_t> path;
                for (auto at = queue[i];; at = parent[at])
                {
                    path.push_back(at);
                    if (!at)
                    {
                        break;
                    }
                }
                for (auto it = path.rbegin(); it != path.rend(); ++it)
                {
                    chain += DisplayName(program.m_Units[*it]->m_Module.m_Name) + " -> ";
                }
                Reject(*program.m_Units[0]->m_Source, unit, edge.m_Span,
                       "generated import cycle: " + chain + DisplayName(edge.m_Path) + " -> " +
                           DisplayName(program.m_Units[0]->m_Module.m_Name));
                return false;
            }
            size_t next = SIZE_MAX;
            if (const auto k_Found = unit.m_ImportPaths.find(edge.m_Path); k_Found != unit.m_ImportPaths.end())
            {
                next = k_Found->second;
            }
            else if (const auto k_Sym = unit.m_SymbolPaths.find(edge.m_Path); k_Sym != unit.m_SymbolPaths.end())
            {
                next = k_Sym->second.m_Unit;
            }
            if (next < parent.size() && !program.m_Units[next]->m_ShippedStd && parent[next] == SIZE_MAX)
            {
                parent[next] = queue[i];
                queue.push_back(next);
            }
        }
    }
    return true;
}

auto TryOpen(const Source& entry, const Fs::path& file) -> std::expected<std::unique_ptr<ModelSelection>, std::string>
{
    const auto k_Read = ReadBounded(file, size_t{1024} * 1024);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::unexpected("cannot read file: " + file.string());
    }
    auto tableRes = TryParseToml(k_Read.m_Text, file.string());
    if (!tableRes)
    {
        return std::unexpected(tableRes.error().description);
    }
    const auto& table = *tableRes;
    for (const auto& [key, _] : table)
    {
        if (key.str() != "module" && key.str() != "generated" && key.str() != "source" && key.str() != "records" &&
            key.str() != "enums")
        {
            return std::unexpected("unknown key: " + std::string(key.str()));
        }
    }
    const auto k_Source = table["source"].value_or<std::string>("");
    if (k_Source.empty() || k_Source.find('\0') != std::string::npos || Fs::path(k_Source).is_absolute() ||
        !SamePath(file.parent_path() / k_Source, entry.m_Path))
    {
        return std::unexpected("source must be a relative path to the checked model file");
    }
    auto result = std::make_unique<Selection>();
    auto& selection = *result;
    selection.m_Module = table["module"].value_or<std::string>("");
    selection.m_Generated = table.contains("generated") ? table["generated"].value_or<std::string>("") : "ui";
    if (!Qualified(selection.m_Module, ".") || !Identifier(selection.m_Generated) || selection.m_Generated == "std" ||
        selection.m_Generated == "veyl_models")
    {
        return std::unexpected("expected module = \"app.types\" and a valid generated module name");
    }
    if (const auto* enums = table.get("enums"))
    {
        auto parsedEnums = Names(*enums, true);
        if (!parsedEnums)
        {
            return std::unexpected(parsedEnums.error());
        }
        selection.m_Enums = std::move(*parsedEnums);
        std::sort(selection.m_Enums.begin(), selection.m_Enums.end());
    }
    if (const auto* records = table.get("records"))
    {
        if (!records->is_table())
        {
            return std::unexpected("records must be a table");
        }
        for (const auto& [key, fields] : *records->as_table())
        {
            if (!Qualified(key.str(), "::"))
            {
                return std::unexpected("invalid Agni record name");
            }
            auto parsedFields = Names(fields, false);
            if (!parsedFields)
            {
                return std::unexpected(parsedFields.error());
            }
            selection.m_Records.emplace_back(key.str(), std::move(*parsedFields));
        }
        std::sort(selection.m_Records.begin(), selection.m_Records.end(),
                  [](const auto& a, const auto& b)
                  {
                      return a.first < b.first;
                  });
    }
    if (selection.m_Enums.empty() && selection.m_Records.empty())
    {
        return std::unexpected("select at least one record or enum");
    }
    return result;
}

auto Open(Source& entry, const Fs::path& file) -> std::unique_ptr<ModelSelection>
{
    auto result = TryOpen(entry, file);
    if (!result)
    {
        RecordFailure(entry, Diagnostic{"E0005",
                                        "invalid Veyl selector '" + file.string() + "': " + result.error(),
                                        {},
                                        entry.Locate({})});
        return nullptr;
    }
    return std::move(*result);
}

auto Selection::Load(Source& entry, Module entryModule, const Fs::path& root, const BuildConfig& build) const -> Program
{
    auto loaded = LoadProgramPartial(entry, std::move(entryModule), root, nullptr, build, DiskSources{});
    (void)CheckImports(loaded, *this);
    return loaded;
}

struct Exporter
{
    const Program& m_Program;
    const Selection& m_Selection;
    Source& m_Entry;
    std::string m_Schema;
    std::string m_Imports = "module veyl_models;\n";
    std::string m_Functions;
    std::string m_Origins;
    std::set<std::string> m_Types, m_Helpers;
    std::map<std::string, std::string> m_EnumTypes;
    bool m_NeedsView = false;

    Exporter(const Program& p, const Selection& s)
        : m_Program(p), m_Selection(s), m_Entry(*p.m_Units.front()->m_Source),
          m_Schema("@ui 2\n@module " + s.m_Module + "\n")
    {
    }

    auto Owner(const std::string& path) -> const Unit*
    {
        const auto k_Sep = path.rfind("::");
        if (k_Sep != std::string::npos)
        {
            const auto k_Prefix = path.substr(0, k_Sep);
            for (const auto& unit : m_Program.m_Units)
            {
                if (!unit->m_ShippedStd && DisplayName(unit->m_Module.m_Name) == k_Prefix)
                {
                    return unit.get();
                }
            }
        }
        RecordFailure(m_Entry, Diagnostic{"E0005",
                                          "select a qualified declaration from a checked "
                                          "model module: " +
                                              path,
                                          {},
                                          m_Entry.Locate({})});
        return nullptr;
    }

    template <typename T>
    auto Resolve(const Unit& unit, const std::string& path, const std::vector<T>& decls) -> const T*
    {
        const auto k_Name = path.substr(path.rfind("::") + 2);
        for (const auto& type : decls)
        {
            if (type.m_Name != k_Name)
            {
                continue;
            }
            if (!type.m_PublicSymbol || unit.m_Module.IsPkgOnly(k_Name) || unit.m_Module.IsStdOnly(k_Name))
            {
                Reject(m_Entry, unit, type.m_Span, path + " must be public outside its package");
                return nullptr;
            }
            if (!type.m_Generics.empty() || !type.m_TargetConditions.empty() || type.HasDestructor())
            {
                Reject(m_Entry, unit, type.m_Span,
                       path + " must be unconditional, concrete and have no custom "
                              "destructor");
                return nullptr;
            }
            if (!m_Types.insert(k_Name).second || k_Name == "bool" || k_Name == "f64" || k_Name == "i64" ||
                k_Name == "string" || k_Name == "model" || k_Name == "list")
            {
                Reject(m_Entry, unit, type.m_Span, "duplicate or reserved portable type name " + k_Name);
                return nullptr;
            }
            m_Imports.append("import ").append(path).append(" as Native_").append(k_Name).append(";\n");
            return &type;
        }
        Reject(m_Entry, unit, {}, "no declaration of the requested kind: " + path);
        return nullptr;
    }

    auto Mark(const Unit& unit, const std::string& name, const std::string& kind, Span span, const std::string& line,
              size_t offset, const std::string& details = {}) -> bool
    {
        const auto k_Start = m_Schema.size() + offset;
        const auto k_Dot = name.rfind('.');
        const auto k_Length = k_Dot == std::string::npos ? name.size() : name.size() - k_Dot - 1;
        m_Schema += line;
        if (!m_Origins.empty())
        {
            m_Origins += ",\n";
        }
        const auto k_Path = unit.m_RuntimePath;
        if (k_Path.empty() || Fs::path(k_Path).is_absolute() || k_Path.starts_with("../"))
        {
            Reject(m_Entry, unit, span, "missing relative module path for " + name);
            return false;
        }
        m_Origins += "    {\"id\":" + Agni::Support::JsonString(m_Selection.m_Module + "." + name) +
                     ",\"kind\":" + Agni::Support::JsonString(kind) + ",\"file\":" + Agni::Support::JsonString(k_Path) +
                     ",\"native\":" + Agni::Support::JsonString(DisplayName(unit.m_Module.m_Name) + "::" + name) +
                     ",\"start\":" + std::to_string(span.m_Start) + ",\"end\":" + std::to_string(span.m_End) +
                     ",\"generatedStart\":" + std::to_string(k_Start) +
                     ",\"generatedEnd\":" + std::to_string(k_Start + k_Length) + details + "}";
        return true;
    }

    auto Helper(const Unit& unit, Span span, const std::string& name, const std::string& signature) -> bool
    {
        if (!m_Helpers.insert(name).second)
        {
            Reject(m_Entry, unit, span, "duplicate projection function: " + name);
            return false;
        }
        m_Functions += "\npub fn " + name + signature + "\n";
        return true;
    }

    auto EmitEnum(const std::string& path) -> bool
    {
        const auto* unit = Owner(path);
        if (!unit)
        {
            return false;
        }
        const auto* type = Resolve(*unit, path, unit->m_Module.m_Enumerations);
        if (!type)
        {
            return false;
        }
        if (!type->HasBackingInt() || type->m_ReprType->m_Name != "i32" || type->m_Variants.empty())
        {
            Reject(m_Entry, *unit, type->m_Span, path + " requires a closed native enum with i32 backing");
            return false;
        }
        std::map<int32_t, const Variant*> variants;
        for (const auto& variant : type->m_Variants)
        {
            if (!variant.m_Fields.empty() || !variant.m_Discriminant || !variant.m_HasDiscriminant ||
                variant.m_Inactive || !variant.m_TargetConditions.empty() ||
                variant.m_DiscriminantValue < std::numeric_limits<int32_t>::min() ||
                variant.m_DiscriminantValue > std::numeric_limits<int32_t>::max())
            {
                Reject(m_Entry, *unit, variant.m_Span,
                       path + "." + variant.m_Name + " requires an explicit, unconditional signed 32-bit tag");
                return false;
            }
            variants.emplace(static_cast<int32_t>(variant.m_DiscriminantValue), &variant);
        }
        const auto& name = type->m_Name;
        m_EnumTypes.emplace(type->m_Type.m_Name.Str(), name);
        if (!Mark(*unit, name, "enum", type->m_Span, "\n@enum " + name + " {\n", 7))
        {
            return false;
        }
        std::string mapping = "(value: &Native_" + name + "): i32 {\n    return match value {\n";
        for (const auto& [k_Tag, k_Variant] : variants)
        {
            mapping += "        ." + k_Variant->m_Name + " => " + std::to_string(k_Tag) + ",\n";
            if (!Mark(*unit, name + "." + k_Variant->m_Name, "member", k_Variant->m_Span,
                      "    " + k_Variant->m_Name + " = " + std::to_string(k_Tag) + ",\n", 4,
                      ",\"tag\":" + std::to_string(k_Tag)))
            {
                return false;
            }
        }
        m_Schema += "}\n";
        return Helper(*unit, type->m_Span, name + "_tag", mapping + "    };\n}") &&
               Helper(*unit, type->m_Span, name + "_from_tag",
                      "(tag: i32): Native_" + name + "? { return Native_" + name + ".from_raw(tag); }");
    }

    auto EmitField(const Unit& unit, const Structure& type, const Field& field) -> bool
    {
        const auto k_Label = type.m_Name + "." + field.m_Name;
        if (!field.m_PublicSymbol || field.m_PackageOnly)
        {
            Reject(m_Entry, unit, field.m_Span, k_Label + " must be a public field outside its package");
            return false;
        }
        const bool k_Optional = field.m_Type.m_Form == Type::Form::Optional;
        const auto& base = k_Optional ? *field.m_Type.m_Element : field.m_Type;
        const auto& key = base.m_Name.Str();
        const bool k_Text = is_owned_string_type(base);
        const auto k_Member = m_EnumTypes.find(key);
        if (base.m_Form != Type::Form::Named ||
            (!k_Text && k_Member == m_EnumTypes.end() && key != "i64" && key != "bool" && key != "f64"))
        {
            Reject(m_Entry, unit, field.m_Span,
                   k_Label + " has no lossless portable projection. "
                             "Use bool, i64, f64, owned String or a selected i32 enum, "
                             "optionally nullable");
            return false;
        }
        const std::string k_Suffix = k_Optional ? "?" : "";
        const auto k_Portable = k_Text ? "string" : k_Member != m_EnumTypes.end() ? k_Member->second : key;
        const auto k_QualifiedType =
            k_Member == m_EnumTypes.end() ? k_Portable : m_Selection.m_Module + "." + k_Portable;
        if (!Mark(unit, k_Label, "field", field.m_Span, "    " + field.m_Name + ": " + k_Portable + k_Suffix + ";\n", 4,
                  ",\"type\":" + Agni::Support::JsonString(k_QualifiedType) +
                      ",\"optional\":" + (k_Optional ? "true" : "false")))
        {
            return false;
        }
        m_NeedsView |= k_Text;
        const std::string k_Result = k_Text ? "StringView" : k_Member != m_EnumTypes.end() ? "i32" : key;
        const auto k_FieldAccess = "value." + field.m_Name;
        const bool k_IsEnum = k_Member != m_EnumTypes.end();
        std::string signature = "(value: &Native_" + type.m_Name + "): " + k_Result + k_Suffix;
        if (k_Optional && (k_IsEnum || k_Text))
        {
            const std::string k_Converted = k_Text ? "present.view()" : k_Member->second + "_tag(present)";
            signature +=
                " {\n    if let present = &" + k_FieldAccess + " { return " + k_Converted + "; }\n    return null;\n}";
        }
        else if (k_IsEnum)
        {
            signature += " { return " + k_Member->second + "_tag(&" + k_FieldAccess + "); }";
        }
        else
        {
            signature += " { return " + k_FieldAccess + (k_Text ? ".view()" : "") + "; }";
        }
        return Helper(unit, field.m_Span, type.m_Name + "_" + field.m_Name, signature);
    }

    auto EmitRecord(const std::string& path, const std::vector<std::string>& fields) -> bool
    {
        const auto* unit = Owner(path);
        if (!unit)
        {
            return false;
        }
        const auto* type = Resolve(*unit, path, unit->m_Module.m_Structures);
        if (!type)
        {
            return false;
        }
        if (type->m_CLayout || type->m_CEnum || type->m_COpaque || type->m_RefStruct || type->m_Linear ||
            type->m_Distinct)
        {
            Reject(m_Entry, *unit, type->m_Span, path + " requires an owned native struct");
            return false;
        }
        if (!Mark(*unit, type->m_Name, "record", type->m_Span, "\n@record " + type->m_Name + " {\n", 9,
                  fields.size() == type->m_Fields.size() ? ",\"partial\":false" : ",\"partial\":true"))
        {
            return false;
        }
        for (const auto& name : fields)
        {
            const auto k_Field = std::ranges::find(type->m_Fields, name, &Field::m_Name);
            if (k_Field == type->m_Fields.end())
            {
                Reject(m_Entry, *unit, type->m_Span,
                       std::string("unknown field ").append(path).append(".").append(name));
                return false;
            }
            if (!EmitField(*unit, *type, *k_Field))
            {
                return false;
            }
        }
        m_Schema += "}\n";
        return true;
    }
};
auto Selection::Render(const Program& program) const -> std::map<std::string, std::string>
{
    const auto& selection = *this;
    Exporter output(program, selection);
    for (const auto& path : selection.m_Enums)
    {
        if (!output.EmitEnum(path))
        {
            return {};
        }
    }
    for (const auto& [k_Path, k_Fields] : selection.m_Records)
    {
        if (!output.EmitRecord(k_Path, k_Fields))
        {
            return {};
        }
    }
    if (output.m_NeedsView)
    {
        output.m_Imports += "import std::string::StringView;\n";
    }
    return {{"types.uix", std::move(output.m_Schema)},
            {"types.origin.json", "{\n  \"schema\":1,\n  \"module\":" + Agni::Support::JsonString(selection.m_Module) +
                                      ",\n  \"generated\":\"types.uix\",\n  \"declarations\":[\n" + output.m_Origins +
                                      "\n  ]\n}\n"},
            {"veyl_models.agni", output.m_Imports + output.m_Functions}};
}
} // namespace
const FileExporter k_ModelExporter{Project::k_GeneratedTree,
                                   "--veyl-export",
                                   "--veyl-out",
                                   "use check FILE --module-root DIR --veyl-export SELECTOR --veyl-out DIR "
                                   "for a standalone model export",
                                   "Veyl export conflicts with another file: ",
                                   Open};
} // namespace Agni::Veyl
