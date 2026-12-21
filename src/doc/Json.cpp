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
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Unit.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/PackagePlan.hpp"
#include "source/Span.hpp"
#include "syntax/Selection.hpp"

namespace Agni::doc {
namespace {

// Declaration text from `start` to the first `stops` char outside brackets,
// `@target::...(..)` prefixes dropped, whitespace runs folded to one space.
std::string Signature(std::string_view text, size_t start,
                      std::string_view stops) {
  size_t at = start;
  while (at < text.size()) {
    while (at < text.size() && (text[at] == ' ' || text[at] == '\t' ||
                                text[at] == '\r' || text[at] == '\n')) {
      ++at;
    }
    if (at >= text.size() || text[at] != '@') {
      break;
    }
    size_t close = text.find(')', at);
    at = close == std::string_view::npos ? text.size() : close + 1;
  }
  std::string out;
  int depth = 0;
  bool space = false;
  for (; at < text.size(); ++at) {
    char c = text[at];
    if (depth == 0 && stops.find(c) != std::string_view::npos) {
      break;
    }
    depth += c == '(' || c == '[' || c == '{'   ? 1
             : c == ')' || c == ']' || c == '}' ? -1
                                                : 0;
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      space = !out.empty();
      continue;
    }
    if (space) {
      out += ' ';
      space = false;
    }
    out += c;
  }
  return out;
}

std::string Targets(const std::vector<TargetPredicate>& conditions) {
  std::string out = "[";
  for (size_t i = 0; i < conditions.size(); ++i) {
    out += (i ? "," : "") + Agni::Support::JsonString(TargetConditionText(conditions[i]));
  }
  return out + "]";
}

struct Entry {
  size_t start;
  std::string id, kind, summary, json;
};

struct Writer {
  const Program& program;
  size_t index;
  const Unit& unit;
  std::string module_id;
  ContractIndex& contracts;
  std::vector<Entry> entries;

  std::string file;

  // `"doc","summary","tags","links","examples"` members of a block (empty block
  // = empty values). An example carries its own file + fence line, so a
  // doc-test runner needs no other field (history.md#crux-doc "`@example`
  // doc-tests").
  std::string Block(Span doc, std::string& summary) const {
    DocComment comment;
    std::vector<DocLink> links;
    std::vector<DocExample> examples;
    if (doc.m_End != 0) {
      comment = ParseDocComment(unit.m_Source->m_Text, doc);
      links = DocLinks(unit.m_Source->m_Text, doc);
      examples = DocExamples(unit.m_Source->m_Text, doc);
    }
    summary = comment.summary;
    std::ostringstream out;
    out << "\"summary\":" << Agni::Support::JsonString(comment.summary)
        << ",\"doc\":" << Agni::Support::JsonString(comment.body) << ",\"tags\":[";
    for (size_t i = 0; i < comment.tags.size(); ++i) {
      const auto& tag = comment.tags[i];
      out << (i ? "," : "") << "{\"name\":" << Agni::Support::JsonString(tag.name)
          << ",\"argument\":" << Agni::Support::JsonString(tag.argument)
          << ",\"text\":" << Agni::Support::JsonString(tag.text) << '}';
    }
    out << "],\"links\":[";
    for (size_t i = 0; i < links.size(); ++i) {
      auto target = ResolveLink(program, index, links[i].path);
      out << (i ? "," : "") << "{\"path\":" << Agni::Support::JsonString(links[i].path)
          << ",\"label\":" << Agni::Support::JsonString(links[i].label)
          << ",\"target\":" << (target ? Agni::Support::JsonString(*target) : "null") << '}';
    }
    out << "],\"examples\":[";
    for (size_t i = 0; i < examples.size(); ++i) {
      const auto& example = examples[i];
      const auto line =
          unit.m_Source->Locate({example.fence, example.fence}).m_Start.first;
      out << (i ? "," : "") << "{\"file\":" << Agni::Support::JsonString(file)
          << ",\"line\":" << line << ",\"attrs\":" << Agni::Support::JsonString(example.attrs)
          << ",\"code\":" << Agni::Support::JsonString(example.code) << ",\"output\":"
          << (example.output ? Agni::Support::JsonString(*example.output) : "null") << '}';
    }
    out << ']';
    return out.str();
  }

  static std::string ContractJson(const ContractCard& card) {
    return std::string("{\"alloc\":") +
           Agni::Support::JsonString(ContractLevelName(card.alloc)) +
           ",\"panics\":" + Agni::Support::JsonString(ContractLevelName(card.panics)) +
           ",\"blocks\":" + Agni::Support::JsonString(ContractLevelName(card.blocks)) +
           ",\"thread\":" + Agni::Support::JsonString(ThreadContractName(card.thread)) + '}';
  }

  void Item(const std::string& kind, const std::string& name, bool is_public,
            Span span, Span doc, std::string_view stops,
            const std::string& target_json = "[]",
            std::optional<ContractCard> contract = std::nullopt) {
    Entry entry{span.m_Start, module_id + "::" + name, kind, "", ""};
    const auto location = unit.m_Source->Locate(span);
    std::ostringstream out;
    out << "{\"id\":" << Agni::Support::JsonString(entry.id)
        << ",\"kind\":" << Agni::Support::JsonString(kind) << ",\"name\":" << Agni::Support::JsonString(name)
        << ",\"visibility\":" << (is_public ? "\"pub\"" : "\"private\"")
        << ",\"signature\":"
        << Agni::Support::JsonString(Signature(unit.m_Source->m_Text, span.m_Start, stops))
        << ",\"targets\":" << target_json << ",\"file\":" << Agni::Support::JsonString(file)
        << ",\"line\":" << location.m_Start.first;
    if (contract) {
      out << ",\"contract\":" << ContractJson(*contract);
    }
    out << ',' << Block(doc, entry.summary) << '}';
    entry.json = out.str();
    entries.push_back(std::move(entry));
  }

  void Run() {
    const Module& module = unit.m_Module;
    // Keep established links when a method has only one spelling. In a
    // collision the inherent method owns the short name regardless of order.
    std::unordered_set<std::string> values;
    for (const auto& s : module.m_Structures) {
      for (const auto& field : s.m_Fields) {
        values.insert(s.m_Name + "." + field.m_Name);
      }
    }
    for (const auto& e : module.m_Enumerations) {
      for (const auto& variant : e.m_Variants) {
        values.insert(e.m_Name + "." + variant.m_Name);
      }
    }
    std::unordered_map<std::string_view, size_t> methods;
    for (const auto& f : module.m_Functions) {
      if (f.m_DestructorTarget.empty() && !f.m_Test &&
          f.m_Name.find('.') != std::string::npos) {
        ++methods[f.m_Name];
      }
    }
    for (const auto& f : module.m_Functions) {
      if (f.m_DestructorTarget.empty() && !f.m_Test) {
        const auto card = DeriveContract(program, unit, f, &contracts);
        const bool qualify = f.m_ConformanceQualifier && methods[f.m_Name] > 1;
        auto name = qualify ? QualifiedMemberName(f) : f.m_Name;
        if (values.contains(name)) {
          name += "()";
        }
        Item(f.m_Name.find('.') == std::string::npos ? "fn" : "method", name,
             f.m_PublicSymbol, f.m_Span, f.m_Doc, "{;", Targets(f.m_TargetConditions),
             card);
      }
    }
    for (const auto& c : module.m_Constants) {
      Item("const", c.m_Name, c.m_PublicSymbol, c.m_Span, c.m_Doc, "=;",
           Targets(c.m_TargetConditions));
    }
    for (const auto& a : module.m_Aliases) {
      Item("type", a.m_Name, a.m_PublicSymbol, a.m_Span, a.m_Doc, ";",
           Targets(a.m_TargetConditions));
    }
    for (const auto& g : module.m_Globals) {
      Item("global", g.m_Name, g.m_PublicSymbol, g.m_Span, g.m_Doc, "=;",
           Targets(g.m_TargetConditions));
    }
    for (const auto& s : module.m_Structures) {
      Item("struct", s.m_Name, s.m_PublicSymbol, s.m_Span, s.m_Doc, "{;",
           Targets(s.m_TargetConditions));
      for (const auto& field : s.m_Fields) {
        Item("field", s.m_Name + "." + field.m_Name,
             s.m_PublicSymbol && field.m_PublicSymbol, field.m_Span, field.m_Doc,
             ",;}");
      }
    }
    for (const auto& e : module.m_Enumerations) {
      Item("enum", e.m_Name, e.m_PublicSymbol, e.m_Span, e.m_Doc, "{;",
           Targets(e.m_TargetConditions));
      for (const auto& variant : e.m_Variants) {
        Item("variant", e.m_Name + "." + variant.m_Name, e.m_PublicSymbol,
             variant.m_Span, variant.m_Doc, ",;}");
      }
    }
    for (const auto& i : module.m_Interfaces) {
      Item("interface", i.m_Name, i.m_PublicSymbol, i.m_Span, i.m_Doc, "{;",
           Targets(i.m_TargetConditions));
      for (const auto& requirement : i.m_Requirements) {
        auto card = DeriveSignatureContract(program, requirement);
        if (i.m_Name == "Allocator") {
          card.alloc = ContractLevel::kMay;
        } else if (i.m_Name == "Read" || i.m_Name == "Write" || i.m_Name == "Flush" ||
                   i.m_Name == "Seek") {
          card.blocks = ContractLevel::kMay;
          card.panics = ContractLevel::kMay;
        } else if (i.m_Name != "Eq" && i.m_Name != "Order" && i.m_Name != "Hash" &&
                   i.m_Name != "Describe" && i.m_Name != "Copy" &&
                   i.m_Name != "Operation") {
          card.panics = ContractLevel::kMay;
        }
        Item("method", i.m_Name + "." + requirement.m_Name, i.m_PublicSymbol,
             requirement.m_Span, requirement.m_Doc, "{;", "[]", card);
      }
      for (const auto& type : i.m_Types) {
        // The signature starts at `[ref] type`, not the name.
        Span head = type.m_Span;
        head.m_Start = type.m_Head == std::string::npos ? head.m_Start : type.m_Head;
        Item("type", i.m_Name + "." + type.m_Name, i.m_PublicSymbol, head, type.m_Doc,
             ";");
      }
    }
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.start < b.start; });
  }
};

}  // namespace

std::string DocJson(const Program& program, const SourcePlan* plan,
                    SourceTexts* sources) {
  std::ostringstream out;
  if (program.m_Units.empty()) {
    return "{}";
  }
  const auto& package = program.m_Units[0]->m_PackageId;
  std::string name =
      package.empty() ? SpellModule(program.m_Units[0]->m_Module.m_Name) : package;
  std::optional<std::string> version;
  if (plan) {
    if (auto entry = plan->m_Packages.find(plan->m_EntryPackage);
        entry != plan->m_Packages.end()) {
      name = entry->second.m_Name.empty() ? name : entry->second.m_Name;
      if (!entry->second.m_Version.empty()) {
        version = entry->second.m_Version;
      }
    }
  }
  // Versioned only from a project source plan (agni.toml), else null (D319).
  // 1.1 (additive): `examples[]` on every block.
  out << "{\"schema_version\":\"1.1\",\"package\":{\"name\":"
      << Agni::Support::JsonString(name) << ",\"version\":"
      << (version ? Agni::Support::JsonString(*version) : std::string("null"))
      << "},\"modules\":[";
  ContractIndex contracts = BuildContractIndex(program);
  std::vector<std::tuple<std::string, std::string, std::string>> index;
  bool first = true;
  const bool entry_is_std = program.m_Units[0]->m_ShippedStd;
  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    const Unit& unit = *program.m_Units[i];
    // Package sites document the package's own units; single-file `--std-root`
    // doc builds (such as `doc-examples-std`, where `plan == nullptr`) still
    // emit imported `std` units.
    if (unit.m_PackageId != package ||
        (plan != nullptr && unit.m_ShippedStd && !entry_is_std)) {
      continue;
    }
    auto file =
        unit.m_RuntimePath.empty() ? unit.m_Source->m_Path : unit.m_RuntimePath;
    if (unit.m_ShippedStd && !entry_is_std) {
      // Runtime paths outside a standalone file's root collapse to a basename.
      // Keep, for example, error.agni distinct from std/io/error.agni.
      file = unit.m_Module.m_Name;
      std::replace(file.begin(), file.end(), '.', '/');
      file += ".agni";
    }
    if (sources) {
      sources->emplace(file, unit.m_Source->m_Text);
    }
    Writer writer{program,   i,  unit,           SpellModule(unit.m_Module.m_Name),
                  contracts, {}, std::move(file)};
    writer.Run();
    std::string summary;
    out << (first ? "" : ",") << "{\"path\":" << Agni::Support::JsonString(writer.module_id)
        << ',' << writer.Block(unit.m_Module.m_Doc, summary) << ",\"items\":[";
    first = false;
    index.emplace_back(writer.module_id, "module", summary);
    for (size_t j = 0; j < writer.entries.size(); ++j) {
      const auto& entry = writer.entries[j];
      out << (j ? "," : "") << entry.json;
      index.emplace_back(entry.id, entry.kind, entry.summary);
    }
    out << "]}";
  }
  std::sort(index.begin(), index.end());
  out << "],\"index\":[";
  for (size_t i = 0; i < index.size(); ++i) {
    const auto& [id, kind, summary] = index[i];
    out << (i ? "," : "") << "{\"path\":" << Agni::Support::JsonString(id)
        << ",\"kind\":" << Agni::Support::JsonString(kind)
        << ",\"summary\":" << Agni::Support::JsonString(summary) << '}';
  }
  out << "]}\n";
  return out.str();
}

}  // namespace Agni::doc
