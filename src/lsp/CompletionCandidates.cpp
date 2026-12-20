#include "lsp/CompletionInternal.hpp"

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "language/LangItems.hpp"
#include "lsp/docs.h"
#include "memory_ops.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::lsp {
namespace {

constexpr std::array<std::string_view, 20> kBodyKeywords = {
    "let",      "var",   "if",      "else", "while", "return", "break",
    "continue", "true",  "false",   "null", "match", "try",    "move",
    "new",      "defer", "discard", "drop", "as",    "unsafe"};
// `unsafe` starts an `unsafe fn` item (D556) as well as a body block.
constexpr std::array<std::string_view, 8> kItemKeywords = {
    "fn", "pub", "const", "type", "struct", "enum", "import", "unsafe"};
constexpr std::array<std::string_view, 19> kBuiltinTypes = {
    "void", "bool", "i8",  "i16",  "i32", "i64", "i128",  "u8",    "u16", "u32",
    "u64",  "u128", "f16", "bf16", "f32", "f64", "isize", "usize", "char"};

// Detail of a module-level binding: a static is never assignable (spec 12 rule
// 8), so it reads `static NAME` (`thread_local static NAME`), never `var` /
// `let`.
std::string GlobalDetail(const GlobalDeclaration& item) {
  if (item.is_static) {
    return (item.per_thread ? "thread_local static " : "static ") + item.name;
  }
  return (item.mutable_binding ? "var " : "let ") + item.name;
}

std::string CallSnippet(const Function& function, const std::string& label,
                        bool receiver) {
  std::string snippet = label + "(";
  size_t number = 0;
  for (size_t i = receiver ? 1 : 0; i < function.parameters.size(); ++i) {
    snippet += number ? ", " : "";
    snippet += "${" + std::to_string(++number) + ":" +
               function.parameters[i].name + "}";
  }
  return snippet + ")$0";
}

class Collector {
  const Program& program_;
  const Unit& root_;
  bool snippets_;
  std::vector<Candidate> items_;
  std::set<std::pair<std::string, int>> seen_;
  std::set<std::string> local_labels_;
  Docs docs_;

  const Unit* UnitOf(const std::string& module_name) const {
    for (const auto& unit : program_.units) {
      if (unit->module.name == module_name) {
        return unit.get();
      }
    }
    return nullptr;
  }
  bool Visible(const Unit& owner, bool public_symbol) const {
    return public_symbol || &owner.module == &root_.module ||
           owner.module.name == root_.module.name;
  }
  static Candidate Entry(std::string label, int kind, Group group,
                         std::string detail = {}) {
    return {std::move(label), kind, group, std::move(detail), {}, {}};
  }
  void Add(Candidate candidate, const Unit* owner = nullptr,
           Span declaration = {}) {
    if (candidate.label == kSlotAlias) {
      return;  // the slot alias of a type-slot probe (D238)
    }
    // A local shadows module items of the same name.
    if (candidate.group != kLocals && local_labels_.contains(candidate.label)) {
      return;
    }
    if (!seen_.insert({candidate.label, candidate.kind}).second) {
      return;
    }
    if (candidate.group == kLocals) {
      local_labels_.insert(candidate.label);
    }
    if (owner && declaration.m_End > declaration.m_Start) {
      candidate.documentation = docs_(owner->source->m_Text, declaration);
    }
    items_.push_back(std::move(candidate));
  }
  // Functions by name, indexed once per module per request (imports may name
  // many).
  std::map<const Module*, std::map<std::string_view, const Function*>>
      function_index_;
  const Function* FunctionNamed(const Module& module, const std::string& name) {
    auto [at, fresh] = function_index_.try_emplace(&module);
    if (fresh) {
      for (const auto& item : module.functions) {
        at->second.emplace(item.name, &item);
      }
    }
    auto found = at->second.find(name);
    return found == at->second.end() ? nullptr : found->second;
  }
  void AddDescribed(const std::string& label, int kind, Group group,
                    const Unit& owner, SymbolReference described,
                    std::string snippet = {}) {
    Add({label,
         kind,
         group,
         ShortDetail(std::move(described.detail)),
         {},
         std::move(snippet)},
        &owner, described.declaration);
  }

 public:
  bool call_snippets_ =
      false;  // the text after the cursor does not already open a call
  Collector(const Program& analyzed, bool snippet_support)
      : program_(analyzed),
        root_(*analyzed.units.front()),
        snippets_(snippet_support) {}
  std::vector<Candidate> Take() { return std::move(items_); }
  void Keywords(bool items_only) {
    if (items_only) {
      for (const auto keyword : kItemKeywords) {
        Add(Entry(std::string(keyword), kKeywordItem, kKeywords));
      }
      return;
    }
    for (const auto keyword : kBodyKeywords) {
      Add(Entry(std::string(keyword), kKeywordItem, kKeywords));
    }
    if (snippets_) {
      // c-unsafe-ed (manual ch. 14 convention): the block with its `// SAFETY:`
      // comment.
      Add({"unsafe { }",
           kSnippetItem,
           kKeywords,
           "unsafe block with a // SAFETY: comment",
           {},
           "// SAFETY: ${1:why the contracts hold}\nunsafe {\n\t$0\n}"});
    }
  }
  void Locals(const std::vector<CompletionProbe::Local>& bindings) {
    for (const auto& local : bindings) {
      Add(Entry(local.name, kVariableItem, kLocals, local.detail));
    }
  }
  void AddFunction(const Unit& owner, const Function& function,
                   const std::string& label, bool receiver) {
    const bool method = function.name.find('.') != std::string::npos;
    AddDescribed(label, method ? kMethodItem : kFunctionItem, kItems, owner,
                 describe(owner, function),
                 snippets_ && call_snippets_
                     ? CallSnippet(function, label, receiver)
                     : std::string{});
  }
  // Items of a module: everything when it is the root's own, else pub ones.
  void ModuleItems(const Unit& owner, bool values, bool types) {
    const auto& module = owner.module;
    if (values) {
      for (const auto& item : module.functions) {
        if (item.name.find('.') == std::string::npos &&
            item.destructor_target.empty() && !item.test &&
            Visible(owner, item.public_symbol)) {
          AddFunction(owner, item, item.name, false);
        }
      }
      for (const auto& item : module.constants) {
        if (Visible(owner, item.public_symbol) && !item.name.starts_with('$')) {
          AddDescribed(item.name, kConstantItem, kItems, owner,
                       describe(owner, item));
        }
      }
      for (const auto& item : module.globals) {
        if (Visible(owner, item.public_symbol)) {
          Add(Entry(item.name, kVariableItem, kItems, GlobalDetail(item)),
              &owner, IdentifierSpan(owner.source->m_Text, item.span, item.name));
        }
      }
    }
    if (!types && !values) {
      return;
    }
    // Types name initializers, variants and static methods in value positions
    // too.
    for (const auto& item : module.structures) {
      if (Visible(owner, item.public_symbol)) {
        AddDescribed(item.name, kStructItem, kItems, owner,
                     describe(owner, item));
      }
    }
    for (const auto& item : module.enumerations) {
      if (Visible(owner, item.public_symbol)) {
        AddDescribed(item.name, kEnumItem, kItems, owner,
                     describe(owner, item));
      }
    }
    for (const auto& item : module.aliases) {
      if (Visible(owner, item.public_symbol)) {
        AddDescribed(item.name, kTypeItem, kItems, owner,
                     describe(owner, item));
      }
    }
    if (&owner != &root_) {
      ImportedNames(owner, values, true);
    }
  }
  // `import m::{a, b}` names and `import m as x` modules of the root unit.
  void Imports(bool values) {
    ImportedNames(root_, values, false);
    for (const auto& [name, index] : root_.imports) {
      const auto& owner = *program_.units.at(index);
      Add(Entry(name, kModuleItem, kModules, describe_module(owner).detail));
    }
  }
  // The names `from` binds by symbol import; `reexported_only` = its `pub
  // import`s (R5.3d slice 2: `memory::` lists the facade's re-exports beside
  // its own items).
  void ImportedNames(const Unit& from, bool values, bool reexported_only) {
    for (const auto& [name, symbol] : from.imported_symbols) {
      if (reexported_only && !symbol.reexported) {
        continue;
      }
      const auto& owner = *program_.units.at(symbol.unit);
      const auto& module = owner.module;
      using Kind = Unit::ImportedSymbol::Kind;
      const auto key = module.name + '.' + symbol.name;
      switch (symbol.kind) {
        case Kind::Function:
          if (values) {
            if (const auto* item = FunctionNamed(module, symbol.name)) {
              AddFunction(owner, *item, name, false);
            }
          }
          break;
        case Kind::Constant:
          if (values && module.constant_index) {
            if (auto at = module.constant_index->find(symbol.name);
                at != module.constant_index->end()) {
              const auto& item = module.constants.at(at->second);
              AddDescribed(name, kConstantItem, kItems, owner,
                           describe(owner, item));
            }
          }
          break;
        case Kind::Structure:
          if (auto at = program_.structures->find(key);
              at != program_.structures->end()) {
            AddDescribed(name, kStructItem, kItems, owner,
                         describe(owner, *at->second));
          }
          break;
        case Kind::Enumeration:
          if (auto at = program_.enumerations->find(key);
              at != program_.enumerations->end()) {
            AddDescribed(name, kEnumItem, kItems, owner,
                         describe(owner, *at->second));
          }
          break;
        case Kind::Alias:
          if (module.alias_index) {
            if (auto at = module.alias_index->find(symbol.name);
                at != module.alias_index->end()) {
              const auto& item = module.aliases.at(at->second);
              AddDescribed(name, kTypeItem, kItems, owner,
                           describe(owner, item));
            }
          }
          break;
        case Kind::Interface:  // D733: `import std::ops::Add;`
          Add(Entry(name, kInterfaceItem, kItems, "interface " + symbol.name));
          break;
        case Kind::Static:  // HX1.4 (L13): `import m::COUNTER;`
          if (values) {
            for (const auto& item : module.globals) {
              if (item.name == symbol.name) {
                Add(Entry(name, kVariableItem, kItems, GlobalDetail(item)));
                break;
              }
            }
          }
          break;
      }
    }
  }
  void Scope(const std::vector<CompletionProbe::Local>& bindings) {
    Locals(bindings);
    ModuleItems(root_, true, true);
    Imports(true);
    Keywords(false);
  }
  void Types(const std::string& qualified_module) {
    if (!qualified_module.empty()) {
      if (const auto* owner = UnitOf(qualified_module)) {
        ModuleItems(*owner, false, true);
      }
      return;
    }
    ModuleItems(root_, false, true);
    Imports(false);
    for (const auto type : kBuiltinTypes) {
      Add(Entry(std::string(type), kKeywordItem, kKeywords));
    }
  }
  void Members(const std::string& key, bool array, bool static_only) {
    if (array && !static_only) {
      Add({"len",
           kMethodItem,
           kItems,
           "fn len(): usize",
           {},
           snippets_ && call_snippets_ ? "len()$0" : ""});
      Add({"enumerate",
           kMethodItem,
           kItems,
           "fn enumerate() (for-in head)",
           {},
           snippets_ && call_snippets_ ? "enumerate()$0" : ""});
    }  // L1 (D-C205): no `slice` method; `xs[a..b]` slices
    if (!static_only) {
      SealedMembers(key, array);
    }
    const auto found = program_.structures->find(key);
    if (found == program_.structures->end()) {
      if (program_.enumerations) {
        if (const auto ef = program_.enumerations->find(key);
            ef != program_.enumerations->end()) {
          const auto& enumeration = *ef->second;
          const auto* owner = UnitOf(enumeration.module_name);
          if (!owner || !Visible(*owner, enumeration.public_symbol)) {
            return;
          }
          if (enumeration.has_backing_int()) {
            const auto repr = display_type(*enumeration.repr_type);
            if (static_only) {
              const auto ename = display_type(enumeration.type);
              Add({"from_raw",
                   kMethodItem,
                   kItems,
                   "fn from_raw(raw: " + repr + "): " + ename + '?',
                   {},
                   snippets_ && call_snippets_ ? "from_raw($1)$0" : ""});
            } else {
              Add({"raw",
                   kMethodItem,
                   kItems,
                   "fn raw(): " + repr,
                   {},
                   snippets_ && call_snippets_ ? "raw()$0" : ""});
            }
          }
          const auto prefix = enumeration.name + '.';
          for (const auto& item : owner->module.functions) {
            if (item.name.starts_with(prefix) && item.receiver != static_only &&
                Visible(*owner, item.public_symbol)) {
              AddFunction(*owner, item, item.name.substr(prefix.size()),
                          item.receiver);
            }
          }
        }
      }
      return;
    }
    const auto& structure = *found->second;
    if (structure.tuple) {
      if (!static_only) {
        const auto owner_name = display_type(structure.type);
        for (const auto& field : structure.fields) {
          Add(Entry(
              field.name, kFieldItem, kItems,
              owner_name + "." + field.name + ": " + display_type(field.type)));
        }
      }
      return;
    }
    const auto* owner = UnitOf(structure.module_name);
    if (!owner || !Visible(*owner, structure.public_symbol)) {
      return;
    }
    if (!static_only) {
      for (const auto& field : structure.fields) {
        if (Visible(*owner, field.public_symbol)) {
          AddDescribed(field.name, kFieldItem, kItems, *owner,
                       describe(*owner, structure, field));
        }
      }
    }
    if (!static_only &&
        (structure.name == "Slice" || structure.name == "SliceMut")) {
      Add({"enumerate",
           kMethodItem,
           kItems,
           "fn enumerate() (for-in head)",
           {},
           snippets_ && call_snippets_ ? "enumerate()$0" : ""});
    }
    const auto prefix = structure.name + '.';
    for (const auto& item : owner->module.functions) {
      if (item.name.starts_with(prefix) && item.receiver != static_only &&
          Visible(*owner, item.public_symbol)) {
        AddFunction(*owner, item, item.name.substr(prefix.size()),
                    item.receiver);
      }
    }
    if (!static_only &&
        program_.is_lang_item(Agni::LangItem::Atomic, &structure)) {
      AtomicMembers(structure.instance_args.size() == 1
                        ? &structure.instance_args[0]
                        : nullptr);
    }
  }
  // H4.2b: the compiler-provided Atomic<T> methods (no declaration in
  // std/atomic.agni), from the checker's own table, each also as
  // `<name>_explicit` with its MemoryOrder parameters. Only the ops `value`
  // (the instance's T; null = unknown, all ops) has, by the checker's rule.
  void AtomicMembers(const Type* value) {
    const bool pointer = value && (value->pointer() || value->null_niche());
    const bool flag =
        value && value->form == Type::Named && value->name.str() == "bool";
    for (const auto& op : Agni::atomic_methods) {
      if (!Agni::atomic_method_allowed(op, pointer, flag)) {
        continue;
      }
      const std::string_view orders =
          op.orders == 2 ? ", success: MemoryOrder, failure: MemoryOrder"
                         : ", order: MemoryOrder";
      for (const bool is_explicit : {false, true}) {
        std::string name(op.name);
        if (is_explicit) {
          name += "_explicit";
        }
        std::string detail = "fn ";
        detail.append(name).append("(").append(op.parameters);
        if (is_explicit) {
          detail.append(orders);
        }
        detail.append(")").append(op.result);
        Add({std::move(name), kMethodItem, kItems, std::move(detail), {}, {}});
      }
    }
  }
  // R5c.1 slice 3: the sealed std methods on built-in types (`fn Slice.first`,
  // bounded `fn Slice<T: ops::Eq>.contains`, scalar owners): any array / view
  // receiver lists the Slice / SliceMut ones (one entry per name, as
  // Checker::sealed_method answers), a scalar its own.
  void SealedMembers(const std::string& key, bool array) {
    std::vector<std::string_view> names;
    names.reserve(program_.sealed_methods.size());
    for (const auto& [name, candidates] : program_.sealed_methods) {
      (void)candidates;
      names.push_back(name);
    }
    std::ranges::sort(names);
    for (const auto name_sv : names) {
      const auto found = program_.sealed_methods.find(name_sv);
      if (found == program_.sealed_methods.end()) {
        continue;
      }
      const auto& [name, candidates] = *found;
      for (const Function* f : candidates) {
        if (!f->method_type ||
            (array ? f->method_type->form != Type::Array
                   : f->method_type->form == Type::Array ||
                         display_type(*f->method_type) != key)) {
          continue;
        }
        if (const auto* owner = UnitHolding(*f)) {
          AddFunction(*owner, *f, name, true);
          break;
        }
      }
    }
  }
  const Unit* UnitHolding(const Function& f) const {
    for (const auto& unit : program_.units) {
      if (std::ranges::any_of(unit->module.functions,
                              [&](const Function& g) { return &g == &f; })) {
        return unit.get();
      }
    }
    return nullptr;
  }
  void Variants(const std::string& key) {
    const auto found = program_.enumerations->find(key);
    if (found == program_.enumerations->end()) {
      return;
    }
    const auto& enumeration = *found->second;
    const auto* owner = UnitOf(enumeration.module_name);
    if (!owner) {
      return;
    }
    for (size_t i = 0; i < enumeration.variants.size(); ++i) {
      AddDescribed(enumeration.variants[i].name, kEnumMemberItem, kItems,
                   *owner, describe(*owner, enumeration, i));
    }
  }
  void InitializerFields(const std::string& key,
                         const std::vector<std::string>& given) {
    const auto found = program_.structures->find(key);
    if (found == program_.structures->end()) {
      return;
    }
    const auto& structure = *found->second;
    const auto* owner = UnitOf(structure.module_name);
    if (!owner) {
      return;
    }
    for (const auto& field : structure.fields) {
      if (Visible(*owner, field.public_symbol) &&
          std::find(given.begin(), given.end(), field.name) == given.end()) {
        AddDescribed(field.name, kFieldItem, kItems, *owner,
                     describe(*owner, structure, field));
      }
    }
  }
  void ModuleMembers(const std::string& name) {
    if (const auto* owner = UnitOf(name)) {
      ModuleItems(*owner, true, true);
    }
  }
};

}  // namespace

std::vector<Candidate> CollectCandidates(const Program& program,
                                         const CompletionProbe& probe,
                                         bool snippet_support,
                                         bool call_snippets, bool top_level) {
  Collector collect(program, snippet_support);
  collect.call_snippets_ = call_snippets;
  switch (probe.kind) {
    case CompletionProbe::None:
      if (top_level) {
        collect.Keywords(true);
      } else {
        collect.Scope({});
      }
      break;
    case CompletionProbe::Scope:
      collect.Scope(probe.locals);
      break;
    case CompletionProbe::Member:
      collect.Members(probe.type, probe.array, false);
      break;
    case CompletionProbe::TypeMember:
      collect.Members(probe.type, false, true);
      break;
    case CompletionProbe::Module:
      collect.ModuleMembers(probe.module);
      break;
    case CompletionProbe::Variant:
      collect.Variants(probe.type);
      break;
    case CompletionProbe::InitializerField:
      collect.InitializerFields(probe.type, probe.given);
      break;
    case CompletionProbe::Type:
      collect.Types(probe.module);
      break;
  }
  return collect.Take();
}

}  // namespace Agni::lsp
