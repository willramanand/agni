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

#include "doc/doc_comment.h"
#include "doc/model.h"
#include "doc/source_texts.h"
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
      comment = ParseDocComment(unit.source->m_Text, doc);
      links = DocLinks(unit.source->m_Text, doc);
      examples = DocExamples(unit.source->m_Text, doc);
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
          unit.source->Locate({example.fence, example.fence}).m_Start.first;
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
    const auto location = unit.source->Locate(span);
    std::ostringstream out;
    out << "{\"id\":" << Agni::Support::JsonString(entry.id)
        << ",\"kind\":" << Agni::Support::JsonString(kind) << ",\"name\":" << Agni::Support::JsonString(name)
        << ",\"visibility\":" << (is_public ? "\"pub\"" : "\"private\"")
        << ",\"signature\":"
        << Agni::Support::JsonString(Signature(unit.source->m_Text, span.m_Start, stops))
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
    const Module& module = unit.module;
    // Keep established links when a method has only one spelling. In a
    // collision the inherent method owns the short name regardless of order.
    std::unordered_set<std::string> values;
    for (const auto& s : module.structures) {
      for (const auto& field : s.fields) {
        values.insert(s.name + "." + field.name);
      }
    }
    for (const auto& e : module.enumerations) {
      for (const auto& variant : e.variants) {
        values.insert(e.name + "." + variant.name);
      }
    }
    std::unordered_map<std::string_view, size_t> methods;
    for (const auto& f : module.functions) {
      if (f.destructor_target.empty() && !f.test &&
          f.name.find('.') != std::string::npos) {
        ++methods[f.name];
      }
    }
    for (const auto& f : module.functions) {
      if (f.destructor_target.empty() && !f.test) {
        const auto card = DeriveContract(program, unit, f, &contracts);
        const bool qualify = f.conformance_qualifier && methods[f.name] > 1;
        auto name = qualify ? qualified_member_name(f) : f.name;
        if (values.contains(name)) {
          name += "()";
        }
        Item(f.name.find('.') == std::string::npos ? "fn" : "method", name,
             f.public_symbol, f.span, f.doc, "{;", Targets(f.target_conditions),
             card);
      }
    }
    for (const auto& c : module.constants) {
      Item("const", c.name, c.public_symbol, c.span, c.doc, "=;",
           Targets(c.target_conditions));
    }
    for (const auto& a : module.aliases) {
      Item("type", a.name, a.public_symbol, a.span, a.doc, ";",
           Targets(a.target_conditions));
    }
    for (const auto& g : module.globals) {
      Item("global", g.name, g.public_symbol, g.span, g.doc, "=;",
           Targets(g.target_conditions));
    }
    for (const auto& s : module.structures) {
      Item("struct", s.name, s.public_symbol, s.span, s.doc, "{;",
           Targets(s.target_conditions));
      for (const auto& field : s.fields) {
        Item("field", s.name + "." + field.name,
             s.public_symbol && field.public_symbol, field.span, field.doc,
             ",;}");
      }
    }
    for (const auto& e : module.enumerations) {
      Item("enum", e.name, e.public_symbol, e.span, e.doc, "{;",
           Targets(e.target_conditions));
      for (const auto& variant : e.variants) {
        Item("variant", e.name + "." + variant.name, e.public_symbol,
             variant.span, variant.doc, ",;}");
      }
    }
    for (const auto& i : module.interfaces) {
      Item("interface", i.name, i.public_symbol, i.span, i.doc, "{;",
           Targets(i.target_conditions));
      for (const auto& requirement : i.requirements) {
        auto card = DeriveSignatureContract(program, requirement);
        if (i.name == "Allocator") {
          card.alloc = ContractLevel::kMay;
        } else if (i.name == "Read" || i.name == "Write" || i.name == "Flush" ||
                   i.name == "Seek") {
          card.blocks = ContractLevel::kMay;
          card.panics = ContractLevel::kMay;
        } else if (i.name != "Eq" && i.name != "Order" && i.name != "Hash" &&
                   i.name != "Describe" && i.name != "Copy" &&
                   i.name != "Operation") {
          card.panics = ContractLevel::kMay;
        }
        Item("method", i.name + "." + requirement.name, i.public_symbol,
             requirement.span, requirement.doc, "{;", "[]", card);
      }
      for (const auto& type : i.types) {
        // The signature starts at `[ref] type`, not the name.
        Span head = type.span;
        head.m_Start = type.head == std::string::npos ? head.m_Start : type.head;
        Item("type", i.name + "." + type.name, i.public_symbol, head, type.doc,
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
  if (program.units.empty()) {
    return "{}";
  }
  const auto& package = program.units[0]->package_id;
  std::string name =
      package.empty() ? SpellModule(program.units[0]->module.name) : package;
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
  const bool entry_is_std = program.units[0]->shipped_std;
  for (size_t i = 0; i < program.units.size(); ++i) {
    const Unit& unit = *program.units[i];
    // Package sites document the package's own units; single-file `--std-root`
    // doc builds (such as `doc-examples-std`, where `plan == nullptr`) still
    // emit imported `std` units.
    if (unit.package_id != package ||
        (plan != nullptr && unit.shipped_std && !entry_is_std)) {
      continue;
    }
    auto file =
        unit.runtime_path.empty() ? unit.source->m_Path : unit.runtime_path;
    if (unit.shipped_std && !entry_is_std) {
      // Runtime paths outside a standalone file's root collapse to a basename.
      // Keep, for example, error.agni distinct from std/io/error.agni.
      file = unit.module.name;
      std::replace(file.begin(), file.end(), '.', '/');
      file += ".agni";
    }
    if (sources) {
      sources->emplace(file, unit.source->m_Text);
    }
    Writer writer{program,   i,  unit,           SpellModule(unit.module.name),
                  contracts, {}, std::move(file)};
    writer.Run();
    std::string summary;
    out << (first ? "" : ",") << "{\"path\":" << Agni::Support::JsonString(writer.module_id)
        << ',' << writer.Block(unit.module.doc, summary) << ",\"items\":[";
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
