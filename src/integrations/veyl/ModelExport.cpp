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
#include "driver/file_export.h"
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

namespace Agni::veyl {
namespace fs = std::filesystem;
namespace {
struct Selection final : ModelSelection {
  std::string module, generated;
  std::vector<std::string> enums;
  std::vector<std::pair<std::string, std::vector<std::string>>> records;
  Program Load(Source& entry, Module module, const fs::path& root,
               const BuildConfig& build) const override;
  std::map<std::string, std::string> Render(
      const Program& program) const override;
};

bool Identifier(std::string_view s) {
  auto alpha = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  };
  return !s.empty() && alpha(s.front()) && std::ranges::all_of(s, [&](char c) {
    return alpha(c) || (c >= '0' && c <= '9');
  });
}

bool Qualified(std::string_view name, std::string_view separator) {
  for (;;) {
    auto pos = name.find(separator);
    if (!Identifier(name.substr(0, pos))) {
      return false;
    }
    if (pos == std::string_view::npos) {
      return true;
    }
    name.remove_prefix(pos + separator.size());
  }
}

std::expected<std::vector<std::string>, std::string> Names(
    const toml::node& value, bool types) {
  const auto* list = value.as_array();
  if (!list || list->empty()) {
    return std::unexpected("expected a nonempty array of names");
  }
  std::vector<std::string> selected;
  std::set<std::string> seen;
  for (const auto& item : *list) {
    const auto* text = item.as_string();
    if (!text ||
        (types ? !Qualified(text->get(), "::") : !Identifier(text->get()))) {
      return std::unexpected(types ? "invalid Agni enum name"
                                   : "invalid field name");
    }
    if (!seen.insert(text->get()).second) {
      return std::unexpected("duplicate selection: " + text->get());
    }
    selected.push_back(text->get());
  }
  return selected;
}

void Reject(Source& entry, const Unit& unit, Span span,
            const std::string& message) {
  RecordFailure(entry, Diagnostic{"E0005", "Veyl model: " + message, span,
                                  unit.m_Source->Locate(span)});
}

struct DiskSources final : SourceProvider {
  const std::string* Text(const fs::path&) const override { return nullptr; }
};

bool CheckImports(Program& program, const Selection& selection) {
  // Follow both module and selected-symbol imports. Retain predecessor indices,
  // not a copy of the entire chain per module.
  std::vector<size_t> parent(program.m_Units.size(), SIZE_MAX);
  std::vector<size_t> queue{0};
  parent[0] = 0;
  for (size_t i = 0; i < queue.size(); ++i) {
    const auto& unit = *program.m_Units[queue[i]];
    for (const auto& edge : unit.m_Module.m_Imports) {
      const auto top = edge.m_Path.substr(0, edge.m_Path.find('.'));
      if (top == selection.generated || top == "veyl_models") {
        std::string chain;
        std::vector<size_t> path;
        for (auto at = queue[i];; at = parent[at]) {
          path.push_back(at);
          if (!at) {
            break;
          }
        }
        for (auto it = path.rbegin(); it != path.rend(); ++it) {
          chain += DisplayName(program.m_Units[*it]->m_Module.m_Name) + " -> ";
        }
        Reject(*program.m_Units[0]->m_Source, unit, edge.m_Span,
               "generated import cycle: " + chain + DisplayName(edge.m_Path) +
                   " -> " + DisplayName(program.m_Units[0]->m_Module.m_Name));
        return false;
      }
      size_t next = SIZE_MAX;
      if (auto found = unit.m_ImportPaths.find(edge.m_Path);
          found != unit.m_ImportPaths.end()) {
        next = found->second;
      } else if (auto sym = unit.m_SymbolPaths.find(edge.m_Path);
                 sym != unit.m_SymbolPaths.end()) {
        next = sym->second.m_Unit;
      }
      if (next < parent.size() && !program.m_Units[next]->m_ShippedStd &&
          parent[next] == SIZE_MAX) {
        parent[next] = queue[i];
        queue.push_back(next);
      }
    }
  }
  return true;
}

std::expected<std::unique_ptr<ModelSelection>, std::string> TryOpen(
    const Source& entry, const fs::path& file) {
  const auto read = ReadBounded(file, size_t{1024} * 1024);
  if (read.m_Status != BoundedRead::Status::Ok) {
    return std::unexpected("cannot read file: " + file.string());
  }
  auto table_res = TryParseToml(read.m_Text, file.string());
  if (!table_res) {
    return std::unexpected(table_res.error().description);
  }
  const auto& table = *table_res;
  for (const auto& [key, _] : table) {
    if (key.str() != "module" && key.str() != "generated" &&
        key.str() != "source" && key.str() != "records" &&
        key.str() != "enums") {
      return std::unexpected("unknown key: " + std::string(key.str()));
    }
  }
  const auto source = table["source"].value_or<std::string>("");
  if (source.empty() || source.find('\0') != std::string::npos ||
      fs::path(source).is_absolute() ||
      !SamePath(file.parent_path() / source, entry.m_Path)) {
    return std::unexpected(
        "source must be a relative path to the checked model file");
  }
  auto result = std::make_unique<Selection>();
  auto& selection = *result;
  selection.module = table["module"].value_or<std::string>("");
  selection.generated = table.contains("generated")
                            ? table["generated"].value_or<std::string>("")
                            : "ui";
  if (!Qualified(selection.module, ".") || !Identifier(selection.generated) ||
      selection.generated == "std" || selection.generated == "veyl_models") {
    return std::unexpected(
        "expected module = \"app.types\" and a valid generated module name");
  }
  if (const auto* enums = table.get("enums")) {
    auto parsed_enums = Names(*enums, true);
    if (!parsed_enums) return std::unexpected(parsed_enums.error());
    selection.enums = std::move(*parsed_enums);
    std::sort(selection.enums.begin(), selection.enums.end());
  }
  if (const auto* records = table.get("records")) {
    if (!records->is_table()) {
      return std::unexpected("records must be a table");
    }
    for (const auto& [key, fields] : *records->as_table()) {
      if (!Qualified(key.str(), "::")) {
        return std::unexpected("invalid Agni record name");
      }
      auto parsed_fields = Names(fields, false);
      if (!parsed_fields) return std::unexpected(parsed_fields.error());
      selection.records.emplace_back(key.str(), std::move(*parsed_fields));
    }
    std::sort(selection.records.begin(), selection.records.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
  }
  if (selection.enums.empty() && selection.records.empty()) {
    return std::unexpected("select at least one record or enum");
  }
  return result;
}

std::unique_ptr<ModelSelection> Open(Source& entry, const fs::path& file) {
  auto result = TryOpen(entry, file);
  if (!result) {
    RecordFailure(entry,
                  Diagnostic{"E0005",
                             "invalid Veyl selector '" + file.string() +
                                 "': " + result.error(),
                             {},
                             entry.Locate({})});
    return nullptr;
  }
  return std::move(*result);
}

Program Selection::Load(Source& entry, Module entry_module,
                        const fs::path& root, const BuildConfig& build) const {
  auto loaded = LoadProgramPartial(entry, std::move(entry_module), root,
                                   nullptr, build, DiskSources{});
  (void)CheckImports(loaded, *this);
  return loaded;
}

struct Exporter {
  const Program& program;
  const Selection& selection;
  Source& entry;
  std::string schema;
  std::string imports = "module veyl_models;\n";
  std::string functions;
  std::string origins;
  std::set<std::string> types, helpers;
  std::map<std::string, std::string> enum_types;
  bool needs_view = false;

  Exporter(const Program& p, const Selection& s)
      : program(p),
        selection(s),
        entry(*p.m_Units.front()->m_Source),
        schema("@ui 2\n@module " + s.module + "\n") {}

  const Unit* Owner(const std::string& path) {
    const auto sep = path.rfind("::");
    if (sep != std::string::npos) {
      const auto prefix = path.substr(0, sep);
      for (const auto& unit : program.m_Units) {
        if (!unit->m_ShippedStd && DisplayName(unit->m_Module.m_Name) == prefix) {
          return unit.get();
        }
      }
    }
    RecordFailure(entry,
                  Diagnostic{"E0005",
                             "select a qualified declaration from a checked "
                             "model module: " +
                                 path,
                             {},
                             entry.Locate({})});
    return nullptr;
  }

  template <typename T>
  const T* Resolve(const Unit& unit, const std::string& path,
                   const std::vector<T>& decls) {
    const auto name = path.substr(path.rfind("::") + 2);
    for (const auto& type : decls) {
      if (type.m_Name != name) {
        continue;
      }
      if (!type.m_PublicSymbol || unit.m_Module.IsPkgOnly(name) ||
          unit.m_Module.IsStdOnly(name)) {
        Reject(entry, unit, type.m_Span,
               path + " must be public outside its package");
        return nullptr;
      }
      if (!type.m_Generics.empty() || !type.m_TargetConditions.empty() ||
          type.HasDestructor()) {
        Reject(entry, unit, type.m_Span,
               path +
                   " must be unconditional, concrete and have no custom "
                   "destructor");
        return nullptr;
      }
      if (!types.insert(name).second || name == "bool" || name == "f64" ||
          name == "i64" || name == "string" || name == "model" ||
          name == "list") {
        Reject(entry, unit, type.m_Span,
               "duplicate or reserved portable type name " + name);
        return nullptr;
      }
      imports.append("import ")
          .append(path)
          .append(" as Native_")
          .append(name)
          .append(";\n");
      return &type;
    }
    Reject(entry, unit, {}, "no declaration of the requested kind: " + path);
    return nullptr;
  }

  bool Mark(const Unit& unit, const std::string& name, const std::string& kind,
            Span span, const std::string& line, size_t offset,
            const std::string& details = {}) {
    const auto start = schema.size() + offset;
    const auto dot = name.rfind('.');
    const auto length =
        dot == std::string::npos ? name.size() : name.size() - dot - 1;
    schema += line;
    if (!origins.empty()) {
      origins += ",\n";
    }
    const auto path = unit.m_RuntimePath;
    if (path.empty() || fs::path(path).is_absolute() ||
        path.starts_with("../")) {
      Reject(entry, unit, span, "missing relative module path for " + name);
      return false;
    }
    origins += "    {\"id\":" + Agni::Support::JsonString(selection.module + "." + name) +
               ",\"kind\":" + Agni::Support::JsonString(kind) +
               ",\"file\":" + Agni::Support::JsonString(path) + ",\"native\":" +
               Agni::Support::JsonString(DisplayName(unit.m_Module.m_Name) + "::" + name) +
               ",\"start\":" + std::to_string(span.m_Start) +
               ",\"end\":" + std::to_string(span.m_End) +
               ",\"generatedStart\":" + std::to_string(start) +
               ",\"generatedEnd\":" + std::to_string(start + length) + details +
               "}";
    return true;
  }

  bool Helper(const Unit& unit, Span span, const std::string& name,
              const std::string& signature) {
    if (!helpers.insert(name).second) {
      Reject(entry, unit, span, "duplicate projection function: " + name);
      return false;
    }
    functions += "\npub fn " + name + signature + "\n";
    return true;
  }

  bool EmitEnum(const std::string& path) {
    const auto* unit = Owner(path);
    if (!unit) {
      return false;
    }
    const auto* type = Resolve(*unit, path, unit->m_Module.m_Enumerations);
    if (!type) {
      return false;
    }
    if (!type->HasBackingInt() || type->m_ReprType->m_Name != "i32" ||
        type->m_Variants.empty()) {
      Reject(entry, *unit, type->m_Span,
             path + " requires a closed native enum with i32 backing");
      return false;
    }
    std::map<int32_t, const Variant*> variants;
    for (const auto& variant : type->m_Variants) {
      if (!variant.m_Fields.empty() || !variant.m_Discriminant ||
          !variant.m_HasDiscriminant || variant.m_Inactive ||
          !variant.m_TargetConditions.empty() ||
          variant.m_DiscriminantValue < std::numeric_limits<int32_t>::min() ||
          variant.m_DiscriminantValue > std::numeric_limits<int32_t>::max()) {
        Reject(entry, *unit, variant.m_Span,
               path + "." + variant.m_Name +
                   " requires an explicit, unconditional signed 32-bit tag");
        return false;
      }
      variants.emplace(static_cast<int32_t>(variant.m_DiscriminantValue),
                       &variant);
    }
    const auto& name = type->m_Name;
    enum_types.emplace(type->m_Type.m_Name.Str(), name);
    if (!Mark(*unit, name, "enum", type->m_Span, "\n@enum " + name + " {\n", 7)) {
      return false;
    }
    std::string mapping =
        "(value: &Native_" + name + "): i32 {\n    return match value {\n";
    for (const auto& [tag, variant] : variants) {
      mapping +=
          "        ." + variant->m_Name + " => " + std::to_string(tag) + ",\n";
      if (!Mark(*unit, name + "." + variant->m_Name, "member", variant->m_Span,
                "    " + variant->m_Name + " = " + std::to_string(tag) + ",\n", 4,
                ",\"tag\":" + std::to_string(tag))) {
        return false;
      }
    }
    schema += "}\n";
    return Helper(*unit, type->m_Span, name + "_tag", mapping + "    };\n}") &&
           Helper(*unit, type->m_Span, name + "_from_tag",
                  "(tag: i32): Native_" + name + "? { return Native_" + name +
                      ".from_raw(tag); }");
  }

  bool EmitField(const Unit& unit, const Structure& type, const Field& field) {
    const auto label = type.m_Name + "." + field.m_Name;
    if (!field.m_PublicSymbol || field.m_PackageOnly) {
      Reject(entry, unit, field.m_Span,
             label + " must be a public field outside its package");
      return false;
    }
    const bool optional = field.m_Type.m_Form == Type::Form::Optional;
    const auto& base = optional ? *field.m_Type.m_Element : field.m_Type;
    const auto& key = base.m_Name.Str();
    const bool text = is_owned_string_type(base);
    const auto member = enum_types.find(key);
    if (base.m_Form != Type::Form::Named ||
        (!text && member == enum_types.end() && key != "i64" && key != "bool" &&
         key != "f64")) {
      Reject(entry, unit, field.m_Span,
             label +
                 " has no lossless portable projection. "
                 "Use bool, i64, f64, owned String or a selected i32 enum, "
                 "optionally nullable");
      return false;
    }
    const std::string suffix = optional ? "?" : "";
    const auto portable = text                         ? "string"
                          : member != enum_types.end() ? member->second
                                                       : key;
    const auto qualified_type = member == enum_types.end()
                                    ? portable
                                    : selection.module + "." + portable;
    if (!Mark(unit, label, "field", field.m_Span,
              "    " + field.m_Name + ": " + portable + suffix + ";\n", 4,
              ",\"type\":" + Agni::Support::JsonString(qualified_type) +
                  ",\"optional\":" + (optional ? "true" : "false"))) {
      return false;
    }
    needs_view |= text;
    const std::string result = text                         ? "StringView"
                               : member != enum_types.end() ? "i32"
                                                            : key;
    const auto field_access = "value." + field.m_Name;
    const bool is_enum = member != enum_types.end();
    std::string signature =
        "(value: &Native_" + type.m_Name + "): " + result + suffix;
    if (optional && (is_enum || text)) {
      const std::string converted =
          text ? "present.view()" : member->second + "_tag(present)";
      signature += " {\n    if let present = &" + field_access + " { return " +
                   converted + "; }\n    return null;\n}";
    } else if (is_enum) {
      signature +=
          " { return " + member->second + "_tag(&" + field_access + "); }";
    } else {
      signature +=
          " { return " + field_access + (text ? ".view()" : "") + "; }";
    }
    return Helper(unit, field.m_Span, type.m_Name + "_" + field.m_Name, signature);
  }

  bool EmitRecord(const std::string& path,
                  const std::vector<std::string>& fields) {
    const auto* unit = Owner(path);
    if (!unit) {
      return false;
    }
    const auto* type = Resolve(*unit, path, unit->m_Module.m_Structures);
    if (!type) {
      return false;
    }
    if (type->m_CLayout || type->m_CEnum || type->m_COpaque || type->m_RefStruct ||
        type->m_Linear || type->m_Distinct) {
      Reject(entry, *unit, type->m_Span,
             path + " requires an owned native struct");
      return false;
    }
    if (!Mark(*unit, type->m_Name, "record", type->m_Span,
              "\n@record " + type->m_Name + " {\n", 9,
              fields.size() == type->m_Fields.size() ? ",\"partial\":false"
                                                   : ",\"partial\":true")) {
      return false;
    }
    for (const auto& name : fields) {
      auto field = std::ranges::find(type->m_Fields, name, &Field::m_Name);
      if (field == type->m_Fields.end()) {
        Reject(entry, *unit, type->m_Span,
               std::string("unknown field ")
                   .append(path)
                   .append(".")
                   .append(name));
        return false;
      }
      if (!EmitField(*unit, *type, *field)) {
        return false;
      }
    }
    schema += "}\n";
    return true;
  }
};
std::map<std::string, std::string> Selection::Render(
    const Program& program) const {
  const auto& selection = *this;
  Exporter output(program, selection);
  for (const auto& path : selection.enums) {
    if (!output.EmitEnum(path)) {
      return {};
    }
  }
  for (const auto& [path, fields] : selection.records) {
    if (!output.EmitRecord(path, fields)) {
      return {};
    }
  }
  if (output.needs_view) {
    output.imports += "import std::string::StringView;\n";
  }
  return {{"types.uix", std::move(output.schema)},
          {"types.origin.json",
           "{\n  \"schema\":1,\n  \"module\":" + Agni::Support::JsonString(selection.module) +
               ",\n  \"generated\":\"types.uix\",\n  \"declarations\":[\n" +
               output.origins + "\n  ]\n}\n"},
          {"veyl_models.agni", output.imports + output.functions}};
}
}  // namespace
const FileExporter kModelExporter{
    project::kGeneratedTree,
    "--veyl-export",
    "--veyl-out",
    "use check FILE --module-root DIR --veyl-export SELECTOR --veyl-out DIR "
    "for a standalone model export",
    "Veyl export conflicts with another file: ",
    Open};
}  // namespace Agni::veyl
