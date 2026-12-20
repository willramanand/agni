#include "sema/body/exhaustiveness.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "sema/types/facts.h"

namespace Agni {

namespace exhaustive {
Pat Space::Lower(const MatchPattern& pat, const Type& type) const {
  Pat out;
  switch (pat.kind) {
    case MatchPattern::Kind::Wildcard:
    case MatchPattern::Kind::Binding:
      return out;
    case MatchPattern::Kind::Bool:
      out.kind = Pat::Kind::kCtor;
      out.ctor = pat.bool_val ? 1 : 0;
      return out;
    case MatchPattern::Kind::Value:
      out.kind = Pat::Kind::kRange;
      for (const auto& value : pat.values) {
        out.ranges.emplace_back(Wide(*value.low->constant), value.last());
      }
      return out;
    case MatchPattern::Kind::Tuple:
    case MatchPattern::Kind::Struct: {
      const Structure* product = LookupStructure(type);
      if (!product) {
        return out;
      }
      out.kind = Pat::Kind::kCtor;
      out.subs.resize(product->fields.size());
      for (const auto& entry : pat.entries) {
        size_t index = 0;
        if (pat.kind == MatchPattern::Kind::Tuple) {
          index = std::stoul(entry.key);
        } else {
          index = static_cast<size_t>(std::ranges::find_if(product->fields,
                                                           [&](const Field& f) {
                                                             return f.name ==
                                                                    entry.key;
                                                           }) -
                                      product->fields.begin());
        }
        if (index < out.subs.size()) {
          out.subs[index] = Lower(*entry.sub, product->fields[index].type);
        }
      }
      return out;
    }
    case MatchPattern::Kind::Variant: {
      if (!pat.values.empty()) {  // a c enum constant: its raw value (an opaque
                                  // column)
        out.kind = Pat::Kind::kRange;
        const Wide value = Wide(*pat.values.front().low->constant);
        out.ranges.emplace_back(value, value);
        return out;
      }
      const Enumeration* sum = LookupEnumeration(type);
      if (!sum) {
        return out;
      }
      const std::string_view name =
          std::string_view(pat.name).substr(pat.name.starts_with('.') ? 1 : 0);
      const auto variant = std::ranges::find_if(
          sum->variants, [&](const Variant& v) { return v.name == name; });
      if (variant == sum->variants.end()) {
        return out;
      }
      out.kind = Pat::Kind::kCtor;
      out.ctor = static_cast<size_t>(variant - sum->variants.begin());
      out.subs.resize(variant->fields.size());
      for (const auto& entry : pat.entries) {
        const auto field = std::ranges::find_if(
            variant->fields,
            [&](const Field& f) { return f.name == entry.key; });
        if (field != variant->fields.end()) {
          out.subs[static_cast<size_t>(field - variant->fields.begin())] =
              Lower(*entry.sub, field->type);
        }
      }
      return out;
    }
  }
  return out;
}
// A witness value no row matches (one rendered pattern per column), or nullopt
// when the rows cover every value of `columns`.
std::optional<std::vector<std::string>> Space::Missing(
    const std::vector<Row>& rows, std::span<const Type> columns) const {
  if (columns.empty()) {
    return rows.empty() ? std::optional<std::vector<std::string>>(std::in_place)
                        : std::nullopt;
  }
  const Type& head = columns.front();
  const auto rest = columns.subspan(1);
  std::vector<Ctor> present, absent;
  const bool named = Constructors(head, rows, present, absent);
  if (!absent.empty()) {
    std::vector<Row> defaults;
    for (const auto& row : rows) {
      if (row.front().kind == Pat::Kind::kWild) {
        defaults.emplace_back(row.begin() + 1, row.end());
      }
    }
    auto witness = Missing(defaults, rest);
    if (witness) {
      const auto arity = Fields(head, absent.front()).size();
      witness->insert(witness->begin(),
                      named ? Render(head, absent.front(),
                                     std::vector<std::string>(arity, "_"))
                            : "_");
    }
    return witness;
  }
  for (const auto& ctor : present) {
    const auto sub_types = Fields(head, ctor);
    std::vector<Row> specialized;
    for (const auto& row : rows) {
      const Pat& first = row.front();
      Row next;
      if (first.kind == Pat::Kind::kWild) {
        next.resize(sub_types.size());
      } else if (!Covers(first, ctor)) {
        continue;
      } else {
        next = first.subs;
      }
      next.insert(next.end(), row.begin() + 1, row.end());
      specialized.push_back(std::move(next));
    }
    std::vector<Type> next_columns = sub_types;
    next_columns.insert(next_columns.end(), rest.begin(), rest.end());
    auto witness = Missing(specialized, next_columns);
    if (witness) {
      std::vector<std::string> parts(
          witness->begin(),
          witness->begin() + static_cast<ptrdiff_t>(sub_types.size()));
      witness->erase(
          witness->begin(),
          witness->begin() + static_cast<ptrdiff_t>(sub_types.size()));
      witness->insert(witness->begin(), Render(head, ctor, parts));
      return witness;
    }
  }
  return std::nullopt;
}

const Structure* Space::LookupStructure(const Type& type) const {
  if (const Structure* tuple = TupleStructure(program_, type)) {
    return tuple;
  }
  if (type.form != Type::Named || !type.traits || type.traits->enumeration ||
      !program_.structures) {
    return nullptr;
  }
  const auto found = program_.structures->find(type.name.str());
  return found != program_.structures->end() ? found->second : nullptr;
}
const Enumeration* Space::LookupEnumeration(const Type& type) const {
  if (!type.traits || !type.traits->enumeration || !program_.enumerations) {
    return nullptr;
  }
  const auto found = program_.enumerations->find(type.name.str());
  return found != program_.enumerations->end() ? found->second : nullptr;
}
bool Space::Covers(const Pat& pat, const Ctor& ctor) {
  if (pat.kind == Pat::Kind::kRange) {
    return std::ranges::any_of(pat.ranges, [&](const auto& r) {
      return r.first <= ctor.value && ctor.value <= r.second;
    });
  }
  return pat.ctor == ctor.index;
}
// The constructors of `type`, split by whether a row's first pattern names
// them. With only
// `_` heads nothing is enumerated: one absent placeholder sends the caller to
// the defaults (and the result is false: the witness there is `_`).
bool Space::Constructors(const Type& type, const std::vector<Row>& rows,
                         std::vector<Ctor>& present,
                         std::vector<Ctor>& absent) const {
  std::vector<Ctor> all;
  std::vector<const Pat*> heads;
  for (const auto& row : rows) {
    if (row.front().kind != Pat::Kind::kWild) {
      heads.push_back(&row.front());
    }
  }
  if (heads.empty()) {
    absent.push_back({});
    return false;
  }
  if (type == Type{"bool"}) {
    all = {{0, 0}, {1, 0}};
  } else if (type.integer() || type.character()) {
    const bool character = type.character();
    const Wide low = character ? Wide{0} : minimum(type);
    const Wide high = character ? Wide{0x10FFFF} : maximum(type);
    std::vector<Wide> cuts{low};
    if (character) {
      cuts.insert(cuts.end(), {Wide{0xD800}, Wide{0xE000}});
    }
    for (const Pat* pat : heads) {
      for (const auto& [first, last] : pat->ranges) {
        cuts.push_back(first);
        cuts.push_back(last + 1);
      }
    }
    std::ranges::sort(cuts);
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    for (const Wide cut : cuts) {
      const bool hole = character && cut >= 0xD800 && cut <= 0xDFFF;
      if (cut >= low && cut <= high && !hole) {
        all.push_back({0, cut});
      }
    }
  } else if (LookupStructure(type)) {
    all = {{0, 0}};
  } else if (const Enumeration* sum = LookupEnumeration(type)) {
    for (size_t v = 0; v < sum->variants.size(); ++v) {
      if (!sum->variants[v].inactive) {
        all.push_back({v, 0});
      }
    }
  }
  if (all.empty()) {  // opaque type: only `_` rows count (conservative)
    absent.push_back({});
    return false;
  }
  for (const auto& ctor : all) {
    const bool named = std::ranges::any_of(
        heads, [&](const Pat* pat) { return Covers(*pat, ctor); });
    (named ? present : absent).push_back(ctor);
  }
  return true;
}
std::vector<Type> Space::Fields(const Type& type, const Ctor& ctor) const {
  std::vector<Type> out;
  const std::vector<Field>* list = nullptr;
  if (const Structure* product = LookupStructure(type)) {
    list = &product->fields;
  } else if (const Enumeration* sum = LookupEnumeration(type);
             sum && ctor.index < sum->variants.size()) {
    list = &sum->variants[ctor.index].fields;
  }
  if (list) {
    for (const auto& field : *list) {
      out.push_back(field.type);
    }
  }
  return out;
}
std::string Space::CharacterText(Wide value) {
  if (value >= 0x20 && value < 0x7F && value != '\'' && value != '\\') {
    return std::string{'\'', static_cast<char>(value), '\''};
  }
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string hex;
  for (auto v = static_cast<uint32_t>(value); hex.empty() || v != 0; v >>= 4) {
    hex.insert(hex.begin(), kDigits[v & 0xF]);
  }
  return "'\\u{" + hex + "}'";
}
// `{ a: x, b: y }` naming only the non-`_` fields (`{ .. }` when none).
std::string Space::FieldList(const std::vector<Field>& list,
                             const std::vector<std::string>& parts, bool rest) {
  std::string text;
  bool omitted = false;
  for (size_t i = 0; i < parts.size() && i < list.size(); ++i) {
    if (parts[i] == "_") {
      omitted = true;
      continue;
    }
    text += (text.empty() ? "" : ", ") + list[i].name + ": " + parts[i];
  }
  if (omitted && rest) {
    text += text.empty() ? ".." : ", ..";
  }
  return "{ " + text + " }";
}
std::string Space::Render(const Type& type, const Ctor& ctor,
                          const std::vector<std::string>& parts) const {
  if (type == Type{"bool"}) {
    return ctor.index ? "true" : "false";
  }
  if (type.character()) {
    return CharacterText(ctor.value);
  }
  if (type.integer()) {
    return WideDecimal(ctor.value);
  }
  if (const Structure* product = LookupStructure(type)) {
    if (product->tuple) {
      std::string text = "(";
      for (size_t i = 0; i < parts.size(); ++i) {
        text += (i ? ", " : "") + parts[i];
      }
      return text + ")";
    }
    return product->name + ' ' + FieldList(product->fields, parts, true);
  }
  if (const Enumeration* sum = LookupEnumeration(type);
      sum && ctor.index < sum->variants.size()) {
    const Variant& variant = sum->variants[ctor.index];
    if (type.form == Type::Result) {
      return variant.name + '(' + (parts.empty() ? "" : parts.front()) + ')';
    }
    if (std::ranges::all_of(parts,
                            [](const std::string& p) { return p == "_"; })) {
      return '.' + variant.name;
    }
    return '.' + variant.name + ' ' + FieldList(variant.fields, parts, false);
  }
  return "_";
}

}  // namespace exhaustive

}  // namespace Agni
