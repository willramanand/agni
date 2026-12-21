#include "lsp/CompletionInternal.hpp"

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "language/LangItems.hpp"
#include "lsp/Docs.hpp"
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
  if (item.m_IsStatic) {
    return (item.m_PerThread ? "thread_local static " : "static ") + item.m_Name;
  }
  return (item.m_MutableBinding ? "var " : "let ") + item.m_Name;
}

std::string CallSnippet(const Function& function, const std::string& label,
                        bool receiver) {
  std::string snippet = label + "(";
  size_t number = 0;
  for (size_t i = receiver ? 1 : 0; i < function.m_Parameters.size(); ++i) {
    snippet += number ? ", " : "";
    snippet += "${" + std::to_string(++number) + ":" +
               function.m_Parameters[i].m_Name + "}";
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
    for (const auto& unit : program_.m_Units) {
      if (unit->m_Module.m_Name == module_name) {
        return unit.get();
      }
    }
    return nullptr;
  }
  bool Visible(const Unit& owner, bool public_symbol) const {
    return public_symbol || &owner.m_Module == &root_.m_Module ||
           owner.m_Module.m_Name == root_.m_Module.m_Name;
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
      candidate.documentation = docs_(owner->m_Source->m_Text, declaration);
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
      for (const auto& item : module.m_Functions) {
        at->second.emplace(item.m_Name, &item);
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
         ShortDetail(std::move(described.m_Detail)),
         {},
         std::move(snippet)},
        &owner, described.m_Declaration);
  }

 public:
  bool call_snippets_ =
      false;  // the text after the cursor does not already open a call
  Collector(const Program& analyzed, bool snippet_support)
      : program_(analyzed),
        root_(*analyzed.m_Units.front()),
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
      Add(Entry(local.m_Name, kVariableItem, kLocals, local.m_Detail));
    }
  }
  void AddFunction(const Unit& owner, const Function& function,
                   const std::string& label, bool receiver) {
    const bool method = function.m_Name.find('.') != std::string::npos;
    AddDescribed(label, method ? kMethodItem : kFunctionItem, kItems, owner,
                 Describe(owner, function),
                 snippets_ && call_snippets_
                     ? CallSnippet(function, label, receiver)
                     : std::string{});
  }
  // Items of a module: everything when it is the root's own, else pub ones.
  void ModuleItems(const Unit& owner, bool values, bool types) {
    const auto& module = owner.m_Module;
    if (values) {
      for (const auto& item : module.m_Functions) {
        if (item.m_Name.find('.') == std::string::npos &&
            item.m_DestructorTarget.empty() && !item.m_Test &&
            Visible(owner, item.m_PublicSymbol)) {
          AddFunction(owner, item, item.m_Name, false);
        }
      }
      for (const auto& item : module.m_Constants) {
        if (Visible(owner, item.m_PublicSymbol) && !item.m_Name.starts_with('$')) {
          AddDescribed(item.m_Name, kConstantItem, kItems, owner,
                       Describe(owner, item));
        }
      }
      for (const auto& item : module.m_Globals) {
        if (Visible(owner, item.m_PublicSymbol)) {
          Add(Entry(item.m_Name, kVariableItem, kItems, GlobalDetail(item)),
              &owner, IdentifierSpan(owner.m_Source->m_Text, item.m_Span, item.m_Name));
        }
      }
    }
    if (!types && !values) {
      return;
    }
    // Types name initializers, variants and static methods in value positions
    // too.
    for (const auto& item : module.m_Structures) {
      if (Visible(owner, item.m_PublicSymbol)) {
        AddDescribed(item.m_Name, kStructItem, kItems, owner,
                     Describe(owner, item));
      }
    }
    for (const auto& item : module.m_Enumerations) {
      if (Visible(owner, item.m_PublicSymbol)) {
        AddDescribed(item.m_Name, kEnumItem, kItems, owner,
                     Describe(owner, item));
      }
    }
    for (const auto& item : module.m_Aliases) {
      if (Visible(owner, item.m_PublicSymbol)) {
        AddDescribed(item.m_Name, kTypeItem, kItems, owner,
                     Describe(owner, item));
      }
    }
    if (&owner != &root_) {
      ImportedNames(owner, values, true);
    }
  }
  // `import m::{a, b}` names and `import m as x` modules of the root unit.
  void Imports(bool values) {
    ImportedNames(root_, values, false);
    for (const auto& [name, index] : root_.m_Imports) {
      const auto& owner = *program_.m_Units.at(index);
      Add(Entry(name, kModuleItem, kModules, DescribeModule(owner).m_Detail));
    }
  }
  // The names `from` binds by symbol import; `reexported_only` = its `pub
  // import`s (R5.3d slice 2: `memory::` lists the facade's re-exports beside
  // its own items).
  void ImportedNames(const Unit& from, bool values, bool reexported_only) {
    for (const auto& [name, symbol] : from.m_ImportedSymbols) {
      if (reexported_only && !symbol.m_Reexported) {
        continue;
      }
      const auto& owner = *program_.m_Units.at(symbol.m_Unit);
      const auto& module = owner.m_Module;
      using Kind = Unit::ImportedSymbol::Kind;
      const auto key = module.m_Name + '.' + symbol.m_Name;
      switch (symbol.m_Kind) {
        case Kind::Function:
          if (values) {
            if (const auto* item = FunctionNamed(module, symbol.m_Name)) {
              AddFunction(owner, *item, name, false);
            }
          }
          break;
        case Kind::Constant:
          if (values && module.m_ConstantIndex) {
            if (auto at = module.m_ConstantIndex->find(symbol.m_Name);
                at != module.m_ConstantIndex->end()) {
              const auto& item = module.m_Constants.at(at->second);
              AddDescribed(name, kConstantItem, kItems, owner,
                           Describe(owner, item));
            }
          }
          break;
        case Kind::Structure:
          if (auto at = program_.m_Structures->find(key);
              at != program_.m_Structures->end()) {
            AddDescribed(name, kStructItem, kItems, owner,
                         Describe(owner, *at->second));
          }
          break;
        case Kind::Enumeration:
          if (auto at = program_.m_Enumerations->find(key);
              at != program_.m_Enumerations->end()) {
            AddDescribed(name, kEnumItem, kItems, owner,
                         Describe(owner, *at->second));
          }
          break;
        case Kind::Alias:
          if (module.m_AliasIndex) {
            if (auto at = module.m_AliasIndex->find(symbol.m_Name);
                at != module.m_AliasIndex->end()) {
              const auto& item = module.m_Aliases.at(at->second);
              AddDescribed(name, kTypeItem, kItems, owner,
                           Describe(owner, item));
            }
          }
          break;
        case Kind::Interface:  // D733: `import std::ops::Add;`
          Add(Entry(name, kInterfaceItem, kItems, "interface " + symbol.m_Name));
          break;
        case Kind::Static:  // HX1.4 (L13): `import m::COUNTER;`
          if (values) {
            for (const auto& item : module.m_Globals) {
              if (item.m_Name == symbol.m_Name) {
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
    const auto found = program_.m_Structures->find(key);
    if (found == program_.m_Structures->end()) {
      if (program_.m_Enumerations) {
        if (const auto ef = program_.m_Enumerations->find(key);
            ef != program_.m_Enumerations->end()) {
          const auto& enumeration = *ef->second;
          const auto* owner = UnitOf(enumeration.m_ModuleName);
          if (!owner || !Visible(*owner, enumeration.m_PublicSymbol)) {
            return;
          }
          if (enumeration.HasBackingInt()) {
            const auto repr = DisplayType(*enumeration.m_ReprType);
            if (static_only) {
              const auto ename = DisplayType(enumeration.m_Type);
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
          const auto prefix = enumeration.m_Name + '.';
          for (const auto& item : owner->m_Module.m_Functions) {
            if (item.m_Name.starts_with(prefix) && item.m_Receiver != static_only &&
                Visible(*owner, item.m_PublicSymbol)) {
              AddFunction(*owner, item, item.m_Name.substr(prefix.size()),
                          item.m_Receiver);
            }
          }
        }
      }
      return;
    }
    const auto& structure = *found->second;
    if (structure.m_Tuple) {
      if (!static_only) {
        const auto owner_name = DisplayType(structure.m_Type);
        for (const auto& field : structure.m_Fields) {
          Add(Entry(
              field.m_Name, kFieldItem, kItems,
              owner_name + "." + field.m_Name + ": " + DisplayType(field.m_Type)));
        }
      }
      return;
    }
    const auto* owner = UnitOf(structure.m_ModuleName);
    if (!owner || !Visible(*owner, structure.m_PublicSymbol)) {
      return;
    }
    if (!static_only) {
      for (const auto& field : structure.m_Fields) {
        if (Visible(*owner, field.m_PublicSymbol)) {
          AddDescribed(field.m_Name, kFieldItem, kItems, *owner,
                       Describe(*owner, structure, field));
        }
      }
    }
    if (!static_only &&
        (structure.m_Name == "Slice" || structure.m_Name == "SliceMut")) {
      Add({"enumerate",
           kMethodItem,
           kItems,
           "fn enumerate() (for-in head)",
           {},
           snippets_ && call_snippets_ ? "enumerate()$0" : ""});
    }
    const auto prefix = structure.m_Name + '.';
    for (const auto& item : owner->m_Module.m_Functions) {
      if (item.m_Name.starts_with(prefix) && item.m_Receiver != static_only &&
          Visible(*owner, item.m_PublicSymbol)) {
        AddFunction(*owner, item, item.m_Name.substr(prefix.size()),
                    item.m_Receiver);
      }
    }
    if (!static_only &&
        program_.IsLangItem(Agni::LangItem::Atomic, &structure)) {
      AtomicMembers(structure.m_InstanceArgs.size() == 1
                        ? &structure.m_InstanceArgs[0]
                        : nullptr);
    }
  }
  // H4.2b: the compiler-provided Atomic<T> methods (no declaration in
  // std/atomic.agni), from the checker's own table, each also as
  // `<name>_explicit` with its MemoryOrder parameters. Only the ops `value`
  // (the instance's T; null = unknown, all ops) has, by the checker's rule.
  void AtomicMembers(const Type* value) {
    const bool pointer = value && (value->Pointer() || value->NullNiche());
    const bool flag =
        value && value->m_Form == Type::Form::Named && value->m_Name.Str() == "bool";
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
    names.reserve(program_.m_SealedMethods.size());
    for (const auto& [name, candidates] : program_.m_SealedMethods) {
      (void)candidates;
      names.push_back(name);
    }
    std::ranges::sort(names);
    for (const auto name_sv : names) {
      const auto found = program_.m_SealedMethods.find(name_sv);
      if (found == program_.m_SealedMethods.end()) {
        continue;
      }
      const auto& [name, candidates] = *found;
      for (const Function* f : candidates) {
        if (!f->m_MethodType ||
            (array ? f->m_MethodType->m_Form != Type::Form::Array
                   : f->m_MethodType->m_Form == Type::Form::Array ||
                         DisplayType(*f->m_MethodType) != key)) {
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
    for (const auto& unit : program_.m_Units) {
      if (std::ranges::any_of(unit->m_Module.m_Functions,
                              [&](const Function& g) { return &g == &f; })) {
        return unit.get();
      }
    }
    return nullptr;
  }
  void Variants(const std::string& key) {
    const auto found = program_.m_Enumerations->find(key);
    if (found == program_.m_Enumerations->end()) {
      return;
    }
    const auto& enumeration = *found->second;
    const auto* owner = UnitOf(enumeration.m_ModuleName);
    if (!owner) {
      return;
    }
    for (size_t i = 0; i < enumeration.m_Variants.size(); ++i) {
      AddDescribed(enumeration.m_Variants[i].m_Name, kEnumMemberItem, kItems,
                   *owner, Describe(*owner, enumeration, i));
    }
  }
  void InitializerFields(const std::string& key,
                         const std::vector<std::string>& given) {
    const auto found = program_.m_Structures->find(key);
    if (found == program_.m_Structures->end()) {
      return;
    }
    const auto& structure = *found->second;
    const auto* owner = UnitOf(structure.m_ModuleName);
    if (!owner) {
      return;
    }
    for (const auto& field : structure.m_Fields) {
      if (Visible(*owner, field.m_PublicSymbol) &&
          std::find(given.begin(), given.end(), field.m_Name) == given.end()) {
        AddDescribed(field.m_Name, kFieldItem, kItems, *owner,
                     Describe(*owner, structure, field));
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
  switch (probe.m_Kind) {
    case CompletionProbe::Kind::None:
      if (top_level) {
        collect.Keywords(true);
      } else {
        collect.Scope({});
      }
      break;
    case CompletionProbe::Kind::Scope:
      collect.Scope(probe.m_Locals);
      break;
    case CompletionProbe::Kind::Member:
      collect.Members(probe.m_Type, probe.m_Array, false);
      break;
    case CompletionProbe::Kind::TypeMember:
      collect.Members(probe.m_Type, false, true);
      break;
    case CompletionProbe::Kind::Module:
      collect.ModuleMembers(probe.m_Module);
      break;
    case CompletionProbe::Kind::Variant:
      collect.Variants(probe.m_Type);
      break;
    case CompletionProbe::Kind::InitializerField:
      collect.InitializerFields(probe.m_Type, probe.m_Given);
      break;
    case CompletionProbe::Kind::Type:
      collect.Types(probe.m_Module);
      break;
  }
  return collect.Take();
}

}  // namespace Agni::lsp
