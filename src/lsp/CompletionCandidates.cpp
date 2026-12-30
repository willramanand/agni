#include "lsp/CompletionInternal.hpp"

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "language/LangItems.hpp"
#include "lsp/Docs.hpp"
#include "lsp/NavigationConformance.hpp"
#include "MemoryOps.hpp"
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

namespace Agni::Lsp
{
namespace
{

constexpr std::array<std::string_view, 20> k_BodyKeywords = {
    "let",  "var",   "if",  "else", "while", "return", "break",   "continue", "true", "false",
    "null", "match", "try", "move", "new",   "defer",  "discard", "drop",     "as",   "unsafe"};
// `unsafe` starts an `unsafe fn` item (D556) as well as a body block.
constexpr std::array<std::string_view, 8> k_ItemKeywords = {"fn",     "pub",  "const",  "type",
                                                            "struct", "enum", "import", "unsafe"};
constexpr std::array<std::string_view, 19> k_BuiltinTypes = {"void", "bool", "i8",    "i16",   "i32",  "i64", "i128",
                                                             "u8",   "u16",  "u32",   "u64",   "u128", "f16", "bf16",
                                                             "f32",  "f64",  "isize", "usize", "char"};

// Detail of a module-level binding: a static is never assignable (spec 12 rule
// 8), so it reads `static NAME` (`thread_local static NAME`), never `var` /
// `let`.
auto GlobalDetail(const GlobalDeclaration& item) -> std::string
{
    if (item.m_IsStatic)
    {
        return (item.m_PerThread ? "thread_local static " : "static ") + item.m_Name;
    }
    return (item.m_MutableBinding ? "var " : "let ") + item.m_Name;
}

auto CallSnippet(const Function& function, const std::string& label, bool receiver) -> std::string
{
    std::string snippet = label + "(";
    const size_t k_Start = receiver || HasSynthesizedSelfParam(function) ? 1 : 0;
    const size_t k_End =
        HasParameterDefaults(function) ? RequiredParameterCount(function) : function.m_Parameters.size();
    size_t number = 0;
    for (size_t i = k_Start; i < k_End; ++i)
    {
        snippet += number ? ", " : "";
        snippet += "${" + std::to_string(++number) + ":" + function.m_Parameters[i].m_Name + "}";
    }
    return snippet + ")$0";
}

auto UnwrapFactoryType(const Type* type) -> const Type*
{
    for (int depth = 0; depth < 8 && type; ++depth)
    {
        if ((type->m_Form == Type::Form::Result || type->m_Form == Type::Form::Optional) && type->m_Element)
        {
            type = type->m_Element.get();
            continue;
        }
        if (type->m_Element && (type->m_Name.Str() == "Future" || type->m_Name.Str().ends_with(".Future")))
        {
            type = type->m_Element.get();
            continue;
        }
        break;
    }
    return type;
}

auto ReturnsExpectedType(const Function& fn, const std::string& key, const std::string& shortName, const Type& expected)
    -> bool
{
    const Type* unwrapped = UnwrapFactoryType(&fn.m_Result);
    if (!unwrapped || unwrapped->m_Name == "void")
    {
        return false;
    }
    if (unwrapped->m_Name == key || unwrapped->m_Name == shortName || unwrapped->m_Name == "Self")
    {
        return true;
    }
    const Type* expectedUnwrapped = UnwrapFactoryType(&expected);
    return expectedUnwrapped && DisplayType(*unwrapped) == DisplayType(*expectedUnwrapped);
}

class Collector
{
    const Program& m_Program;
    const Unit& m_Root;
    bool m_Snippets;
    std::vector<Candidate> m_Items;
    std::set<std::pair<std::string, int>> m_Seen;
    std::set<std::string> m_LocalLabels;
    Docs m_Docs;

    [[nodiscard]]
    auto UnitOf(const std::string& moduleName) const -> const Unit*
    {
        for (const auto& unit : m_Program.m_Units)
        {
            if (unit->m_Module.m_Name == moduleName)
            {
                return unit.get();
            }
        }
        return nullptr;
    }
    [[nodiscard]]
    auto Visible(const Unit& owner, bool publicSymbol) const -> bool
    {
        return publicSymbol || &owner.m_Module == &m_Root.m_Module || owner.m_Module.m_Name == m_Root.m_Module.m_Name;
    }
    static auto Entry(std::string label, int kind, Group group, std::string detail = {}) -> Candidate
    {
        return {std::move(label), kind, group, std::move(detail), {}, {}, {}, 0, {}};
    }
    void Add(Candidate candidate, const Unit* owner = nullptr, Span declaration = {})
    {
        if (candidate.m_Label == k_SlotAlias)
        {
            return; // the slot alias of a type-slot probe (D238)
        }
        // A local shadows module items of the same name.
        if (candidate.m_Group != Group::Locals && m_LocalLabels.contains(candidate.m_Label))
        {
            return;
        }
        if (!m_Seen.insert({candidate.m_Label, candidate.m_Kind}).second)
        {
            return;
        }
        if (candidate.m_Group == Group::Locals)
        {
            m_LocalLabels.insert(candidate.m_Label);
        }
        if (owner && declaration.m_End > declaration.m_Start)
        {
            candidate.m_Documentation = m_Docs(owner->m_Source->m_Text, declaration);
        }
        m_Items.push_back(std::move(candidate));
    }
    // Functions by name, indexed once per module per request (imports may name
    // many).
    std::map<const Module*, std::map<std::string_view, const Function*>> m_FunctionIndex;
    auto FunctionNamed(const Module& module, const std::string& name) -> const Function*
    {
        auto [at, fresh] = m_FunctionIndex.try_emplace(&module);
        if (fresh)
        {
            for (const auto& item : module.m_Functions)
            {
                at->second.emplace(item.m_Name, &item);
            }
        }
        const auto k_Found = at->second.find(name);
        return k_Found == at->second.end() ? nullptr : k_Found->second;
    }
    void AddDescribed(const std::string& label, int kind, Group group, const Unit& owner, SymbolReference described,
                      std::string snippet = {})
    {
        Add({label, kind, group, ShortDetail(std::move(described.m_Detail)), {}, std::move(snippet), {}, 0, {}}, &owner,
            described.m_Declaration);
    }

public:
    bool m_CallSnippets = false; // the text after the cursor does not already open a call
    Collector(const Program& analyzed, bool snippetSupport)
        : m_Program(analyzed), m_Root(*analyzed.m_Units.front()), m_Snippets(snippetSupport)
    {
    }
    auto Take() -> std::vector<Candidate>
    {
        return std::move(m_Items);
    }
    void Keywords(bool itemsOnly)
    {
        if (itemsOnly)
        {
            for (const auto k_Keyword : k_ItemKeywords)
            {
                Add(Entry(std::string(k_Keyword), static_cast<int>(ItemKind::KeywordItem), Group::Keywords));
            }
            return;
        }
        for (const auto k_Keyword : k_BodyKeywords)
        {
            Add(Entry(std::string(k_Keyword), static_cast<int>(ItemKind::KeywordItem), Group::Keywords));
        }
        if (m_Snippets)
        {
            // c-unsafe-ed (manual ch. 14 convention): the block with its `// SAFETY:`
            // comment.
            Add({"unsafe { }",
                 static_cast<int>(ItemKind::SnippetItem),
                 Group::Keywords,
                 "unsafe block with a // SAFETY: comment",
                 {},
                 "// SAFETY: ${1:why the contracts hold}\nunsafe {\n\t$0\n}",
                 {},
                 0,
                 {}});
        }
    }
    void Locals(const std::vector<CompletionProbe::Local>& bindings)
    {
        for (const auto& local : bindings)
        {
            Add(Entry(local.m_Name, static_cast<int>(ItemKind::VariableItem), Group::Locals, local.m_Detail));
        }
    }
    void AddFunction(const Unit& owner, const Function& function, const std::string& label, bool receiver)
    {
        const bool k_Method = function.m_Name.find('.') != std::string::npos;
        auto described = Describe(owner, function);
        if (owner.m_Module.m_LanguageMode == LanguageMode::Beta2026 ||
            function.m_WrittenReceiverMode != Function::WrittenReceiverMode::None || function.m_AssociatedSyntax ||
            HasParameterDefaults(function))
        {
            const std::string_view k_OwnerText =
                owner.m_Source ? std::string_view(owner.m_Source->m_Text) : std::string_view{};
            described.m_Detail = DisplayFunction(function, k_OwnerText);
        }
        Add({label,
             k_Method ? static_cast<int>(ItemKind::MethodItem) : static_cast<int>(ItemKind::FunctionItem),
             Group::Items,
             ShortDetail(std::move(described.m_Detail)),
             {},
             m_Snippets && m_CallSnippets ? CallSnippet(function, label, receiver) : std::string{},
             {},
             0,
             {}},
            &owner, described.m_Declaration);
    }
    void AddDelegatedMembers(const Unit& owner, const std::string& ownerName)
    {
        for (const auto& df : owner.m_Module.m_DelegatedForwarders)
        {
            if (!df.m_Method || df.m_OwnerType != ownerName || !df.m_Method->m_Receiver ||
                !Visible(owner, df.m_Method->m_PublicSymbol))
            {
                continue;
            }
            const auto k_Dot = df.m_Method->m_Name.rfind('.');
            const std::string k_Label =
                k_Dot == std::string::npos ? df.m_Method->m_Name : df.m_Method->m_Name.substr(k_Dot + 1);
            std::string doc = "delegated via field '" + df.m_FieldName + "'";
            if (df.m_Interface)
            {
                doc += " (" + df.m_Interface->m_Name + ")";
            }
            Add({k_Label,
                 static_cast<int>(ItemKind::MethodItem),
                 Group::Items,
                 ShortDetail(DisplayFunction(*df.m_Method, owner.m_Source ? std::string_view(owner.m_Source->m_Text)
                                                                          : std::string_view{})),
                 std::move(doc),
                 m_Snippets && m_CallSnippets ? CallSnippet(*df.m_Method, k_Label, df.m_Method->m_Receiver)
                                              : std::string{},
                 {},
                 0,
                 {}});
        }
    }
    void AddSynthesizedMembers(const Unit& owner, const std::string& prefix, bool staticOnly)
    {
        for (const auto& item : owner.m_Module.m_SynthesizedMethods)
        {
            if (item && item->m_Name.starts_with(prefix) &&
                (staticOnly ? (!item->m_Receiver || item->m_AssociatedSyntax) : item->m_Receiver) &&
                Visible(owner, item->m_PublicSymbol))
            {
                AddFunction(owner, *item, item->m_Name.substr(prefix.size()), item->m_Receiver);
            }
        }
    }
    void AddTypeAssociatedItems(const Unit& owner, const std::string& ownerName, const std::string& prefix)
    {
        for (const auto& def : owner.m_Module.m_AssociatedDefinitions)
        {
            const auto& defOwner = def.m_Owner.m_Name.Str();
            if (defOwner == ownerName || defOwner.ends_with("." + ownerName))
            {
                const auto k_Resolved = def.m_Resolved ? def.m_Resolved : def.m_Type;
                Add(Entry(def.m_Name, static_cast<int>(ItemKind::TypeItem), Group::Items,
                          "type " + ownerName + "::" + def.m_Name + " = " + DisplayType(*k_Resolved)));
            }
        }
        for (const auto& c : owner.m_Module.m_Constants)
        {
            if (c.m_Name.starts_with(prefix) && Visible(owner, c.m_PublicSymbol))
            {
                AddDescribed(c.m_Name.substr(prefix.size()), static_cast<int>(ItemKind::ConstantItem), Group::Items,
                             owner, Describe(owner, c));
            }
        }
    }
    // Group::Items of a module: everything when it is the root's own, else pub ones.
    void ModuleItems(const Unit& owner, bool values, bool types)
    {
        const auto& module = owner.m_Module;
        if (values)
        {
            for (const auto& item : module.m_Functions)
            {
                if (item.m_Name.find('.') == std::string::npos && item.m_DestructorTarget.empty() && !item.m_Test &&
                    Visible(owner, item.m_PublicSymbol))
                {
                    AddFunction(owner, item, item.m_Name, false);
                }
            }
            for (const auto& item : module.m_Constants)
            {
                if (Visible(owner, item.m_PublicSymbol) && !item.m_Name.starts_with('$'))
                {
                    AddDescribed(item.m_Name, static_cast<int>(ItemKind::ConstantItem), Group::Items, owner,
                                 Describe(owner, item));
                }
            }
            for (const auto& item : module.m_Globals)
            {
                if (Visible(owner, item.m_PublicSymbol))
                {
                    Add(Entry(item.m_Name, static_cast<int>(ItemKind::VariableItem), Group::Items, GlobalDetail(item)),
                        &owner, IdentifierSpan(owner.m_Source->m_Text, item.m_Span, item.m_Name));
                }
            }
        }
        if (!types && !values)
        {
            return;
        }
        // Types name initializers, variants and static methods in value positions
        // too.
        for (const auto& item : module.m_Structures)
        {
            if (Visible(owner, item.m_PublicSymbol))
            {
                AddDescribed(item.m_Name, static_cast<int>(ItemKind::StructItem), Group::Items, owner,
                             Describe(owner, item));
            }
        }
        for (const auto& item : module.m_Enumerations)
        {
            if (Visible(owner, item.m_PublicSymbol))
            {
                AddDescribed(item.m_Name, static_cast<int>(ItemKind::EnumItem), Group::Items, owner,
                             Describe(owner, item));
            }
        }
        for (const auto& item : module.m_Aliases)
        {
            if (Visible(owner, item.m_PublicSymbol))
            {
                AddDescribed(item.m_Name, static_cast<int>(ItemKind::TypeItem), Group::Items, owner,
                             Describe(owner, item));
            }
        }
        if (&owner != &m_Root)
        {
            ImportedNames(owner, values, true);
        }
    }
    // `import m::{a, b}` names and `import m as x` modules of the root unit.
    void Imports(bool values)
    {
        ImportedNames(m_Root, values, false);
        for (const auto& [k_Name, k_Index] : m_Root.m_Imports)
        {
            const auto& owner = *m_Program.m_Units.at(k_Index);
            Add(Entry(k_Name, static_cast<int>(ItemKind::ModuleItem), Group::Modules, DescribeModule(owner).m_Detail));
        }
    }
    // The names `from` binds by symbol import; `reexported_only` = its `pub
    // import`s (R5.3d slice 2: `memory::` lists the facade's re-exports beside
    // its own items).
    void ImportedNames(const Unit& from, bool values, bool reexportedOnly)
    {
        for (const auto& [k_Name, k_Symbol] : from.m_ImportedSymbols)
        {
            if (reexportedOnly && !k_Symbol.m_Reexported)
            {
                continue;
            }
            const auto& owner = *m_Program.m_Units.at(k_Symbol.m_Unit);
            const auto& module = owner.m_Module;
            using Kind = Unit::ImportedSymbol::Kind;
            const auto k_Key = module.m_Name + '.' + k_Symbol.m_Name;
            switch (k_Symbol.m_Kind)
            {
            case Kind::Function:
                if (values)
                {
                    if (const auto* item = FunctionNamed(module, k_Symbol.m_Name))
                    {
                        AddFunction(owner, *item, k_Name, false);
                    }
                }
                break;
            case Kind::Constant:
                if (values && module.m_ConstantIndex)
                {
                    if (const auto k_At = module.m_ConstantIndex->find(k_Symbol.m_Name);
                        k_At != module.m_ConstantIndex->end())
                    {
                        const auto& item = module.m_Constants.at(k_At->second);
                        AddDescribed(k_Name, static_cast<int>(ItemKind::ConstantItem), Group::Items, owner,
                                     Describe(owner, item));
                    }
                }
                break;
            case Kind::Structure:
                if (const auto k_At = m_Program.m_Structures->find(k_Key); k_At != m_Program.m_Structures->end())
                {
                    AddDescribed(k_Name, static_cast<int>(ItemKind::StructItem), Group::Items, owner,
                                 Describe(owner, *k_At->second));
                }
                break;
            case Kind::Enumeration:
                if (const auto k_At = m_Program.m_Enumerations->find(k_Key); k_At != m_Program.m_Enumerations->end())
                {
                    AddDescribed(k_Name, static_cast<int>(ItemKind::EnumItem), Group::Items, owner,
                                 Describe(owner, *k_At->second));
                }
                break;
            case Kind::Alias:
                if (module.m_AliasIndex)
                {
                    if (const auto k_At = module.m_AliasIndex->find(k_Symbol.m_Name);
                        k_At != module.m_AliasIndex->end())
                    {
                        const auto& item = module.m_Aliases.at(k_At->second);
                        AddDescribed(k_Name, static_cast<int>(ItemKind::TypeItem), Group::Items, owner,
                                     Describe(owner, item));
                    }
                }
                break;
            case Kind::Interface: // D733: `import std::ops::Add;`
                Add(Entry(k_Name, static_cast<int>(ItemKind::InterfaceItem), Group::Items,
                          "interface " + k_Symbol.m_Name));
                break;
            case Kind::Static: // HX1.4 (L13): `import m::COUNTER;`
                if (values)
                {
                    for (const auto& item : module.m_Globals)
                    {
                        if (item.m_Name == k_Symbol.m_Name)
                        {
                            Add(Entry(k_Name, static_cast<int>(ItemKind::VariableItem), Group::Items,
                                      GlobalDetail(item)));
                            break;
                        }
                    }
                }
                break;
            }
        }
    }
    void Scope(const std::vector<CompletionProbe::Local>& bindings)
    {
        Locals(bindings);
        ModuleItems(m_Root, true, true);
        Imports(true);
        Keywords(false);
    }
    void Types(const std::string& qualifiedModule)
    {
        if (!qualifiedModule.empty())
        {
            if (const auto* owner = UnitOf(qualifiedModule))
            {
                ModuleItems(*owner, false, true);
            }
            return;
        }
        ModuleItems(m_Root, false, true);
        Imports(false);
        for (const auto k_Type : k_BuiltinTypes)
        {
            Add(Entry(std::string(k_Type), static_cast<int>(ItemKind::KeywordItem), Group::Keywords));
        }
    }
    void Members(const std::string& key, bool array, bool staticOnly)
    {
        if (array && !staticOnly)
        {
            Add({"len",
                 static_cast<int>(ItemKind::MethodItem),
                 Group::Items,
                 "fn len(): usize",
                 {},
                 m_Snippets && m_CallSnippets ? "len()$0" : "",
                 {},
                 0,
                 {}});
            Add({"enumerate",
                 static_cast<int>(ItemKind::MethodItem),
                 Group::Items,
                 "fn enumerate() (for-in head)",
                 {},
                 m_Snippets && m_CallSnippets ? "enumerate()$0" : "",
                 {},
                 0,
                 {}});
        } // L1 (D-C205): no `slice` method; `xs[a..b]` slices
        if (!staticOnly)
        {
            SealedMembers(key, array);
        }
        const auto k_Found = m_Program.m_Structures->find(key);
        if (k_Found == m_Program.m_Structures->end())
        {
            if (m_Program.m_Enumerations)
            {
                if (const auto k_Ef = m_Program.m_Enumerations->find(key); k_Ef != m_Program.m_Enumerations->end())
                {
                    const auto& enumeration = *k_Ef->second;
                    const auto* owner = UnitOf(enumeration.m_ModuleName);
                    if (!owner || !Visible(*owner, enumeration.m_PublicSymbol))
                    {
                        return;
                    }
                    if (enumeration.HasBackingInt())
                    {
                        const auto k_Repr = DisplayType(*enumeration.m_ReprType);
                        if (staticOnly)
                        {
                            const auto k_Ename = DisplayType(enumeration.m_Type);
                            Add({"from_raw",
                                 static_cast<int>(ItemKind::MethodItem),
                                 Group::Items,
                                 "fn from_raw(raw: " + k_Repr + "): " + k_Ename + '?',
                                 {},
                                 m_Snippets && m_CallSnippets ? "from_raw($1)$0" : "",
                                 {},
                                 0,
                                 {}});
                        }
                        else
                        {
                            Add({"raw",
                                 static_cast<int>(ItemKind::MethodItem),
                                 Group::Items,
                                 "fn raw(): " + k_Repr,
                                 {},
                                 m_Snippets && m_CallSnippets ? "raw()$0" : "",
                                 {},
                                 0,
                                 {}});
                        }
                    }
                    if (staticOnly && m_Root.m_Module.m_LanguageMode == LanguageMode::Beta2026)
                    {
                        Variants(key);
                    }
                    const auto k_Prefix = enumeration.m_Name + '.';
                    for (const auto& item : owner->m_Module.m_Functions)
                    {
                        if (item.m_Name.starts_with(k_Prefix) &&
                            (staticOnly ? (!item.m_Receiver || item.m_AssociatedSyntax) : item.m_Receiver) &&
                            Visible(*owner, item.m_PublicSymbol))
                        {
                            AddFunction(*owner, item, item.m_Name.substr(k_Prefix.size()), item.m_Receiver);
                        }
                    }
                    if (!staticOnly)
                    {
                        AddDelegatedMembers(*owner, enumeration.m_Name);
                    }
                    AddSynthesizedMembers(*owner, k_Prefix, staticOnly);
                    if (staticOnly && m_Root.m_Module.m_LanguageMode == LanguageMode::Beta2026)
                    {
                        AddTypeAssociatedItems(*owner, enumeration.m_Name, k_Prefix);
                    }
                }
            }
            return;
        }
        const auto& structure = *k_Found->second;
        if (structure.m_Tuple)
        {
            if (!staticOnly)
            {
                const auto k_OwnerName = DisplayType(structure.m_Type);
                for (const auto& field : structure.m_Fields)
                {
                    Add(Entry(field.m_Name, static_cast<int>(ItemKind::FieldItem), Group::Items,
                              k_OwnerName + "." + field.m_Name + ": " + DisplayType(field.m_Type)));
                }
            }
            return;
        }
        const auto* owner = UnitOf(structure.m_ModuleName);
        if (!owner || !Visible(*owner, structure.m_PublicSymbol))
        {
            return;
        }
        if (!staticOnly)
        {
            for (const auto& field : structure.m_Fields)
            {
                if (Visible(*owner, field.m_PublicSymbol))
                {
                    AddDescribed(field.m_Name, static_cast<int>(ItemKind::FieldItem), Group::Items, *owner,
                                 Describe(*owner, structure, field));
                }
            }
        }
        if (!staticOnly && (structure.m_Name == "Slice" || structure.m_Name == "SliceMut"))
        {
            Add({"enumerate",
                 static_cast<int>(ItemKind::MethodItem),
                 Group::Items,
                 "fn enumerate() (for-in head)",
                 {},
                 m_Snippets && m_CallSnippets ? "enumerate()$0" : "",
                 {},
                 0,
                 {}});
        }
        const auto k_Prefix = structure.m_Name + '.';
        for (const auto& item : owner->m_Module.m_Functions)
        {
            if (item.m_Name.starts_with(k_Prefix) &&
                (staticOnly ? (!item.m_Receiver || item.m_AssociatedSyntax) : item.m_Receiver) &&
                Visible(*owner, item.m_PublicSymbol))
            {
                AddFunction(*owner, item, item.m_Name.substr(k_Prefix.size()), item.m_Receiver);
            }
        }
        if (!staticOnly)
        {
            AddDelegatedMembers(*owner, structure.m_Name);
        }
        AddSynthesizedMembers(*owner, k_Prefix, staticOnly);
        if (staticOnly && m_Root.m_Module.m_LanguageMode == LanguageMode::Beta2026)
        {
            AddTypeAssociatedItems(*owner, structure.m_Name, k_Prefix);
        }
        if (!staticOnly && m_Program.IsLangItem(Agni::LangItem::Atomic, &structure))
        {
            AtomicMembers(structure.m_InstanceArgs.size() == 1 ? structure.m_InstanceArgs.data() : nullptr);
        }
    }
    // H4.2b: the compiler-provided Atomic<T> methods (no declaration in
    // std/atomic.agni), from the checker's own table, each also as
    // `<name>_explicit` with its MemoryOrder parameters. Only the ops `value`
    // (the instance's T; null = unknown, all ops) has, by the checker's rule.
    void AtomicMembers(const Type* value)
    {
        const bool k_Pointer = value && (value->Pointer() || value->NullNiche());
        const bool k_Flag = value && value->m_Form == Type::Form::Named && value->m_Name.Str() == "bool";
        for (const auto& op : Agni::k_AtomicMethods)
        {
            if (!Agni::AtomicMethodAllowed(op, k_Pointer, k_Flag))
            {
                continue;
            }
            const std::string_view k_Orders =
                op.m_Orders == 2 ? ", success: MemoryOrder, failure: MemoryOrder" : ", order: MemoryOrder";
            for (const bool k_IsExplicit : {false, true})
            {
                std::string name(op.m_Name);
                if (k_IsExplicit)
                {
                    name += "_explicit";
                }
                std::string detail = "fn ";
                detail.append(name).append("(").append(op.m_Parameters);
                if (k_IsExplicit)
                {
                    detail.append(k_Orders);
                }
                detail.append(")").append(op.m_Result);
                Add({std::move(name),
                     static_cast<int>(ItemKind::MethodItem),
                     Group::Items,
                     std::move(detail),
                     {},
                     {},
                     {},
                     0,
                     {}});
            }
        }
    }
    // R5c.1 slice 3: the sealed std methods on built-in types (`fn Slice.first`,
    // bounded `fn Slice<T: ops::Eq>.contains`, scalar owners): any array / view
    // receiver lists the Slice / SliceMut ones (one entry per name, as
    // Checker::sealed_method answers), a scalar its own.
    void SealedMembers(const std::string& key, bool array)
    {
        std::vector<std::string_view> names;
        names.reserve(m_Program.m_SealedMethods.size());
        for (const auto& [k_Name, k_Candidates] : m_Program.m_SealedMethods)
        {
            (void)k_Candidates;
            names.push_back(k_Name);
        }
        std::ranges::sort(names);
        for (const auto k_NameSv : names)
        {
            const auto k_Found = m_Program.m_SealedMethods.find(k_NameSv);
            if (k_Found == m_Program.m_SealedMethods.end())
            {
                continue;
            }
            const auto& [k_Name, k_Candidates] = *k_Found;
            for (const Function* f : k_Candidates)
            {
                if (!f->m_MethodType ||
                    (array ? f->m_MethodType->m_Form != Type::Form::Array
                           : f->m_MethodType->m_Form == Type::Form::Array || DisplayType(*f->m_MethodType) != key))
                {
                    continue;
                }
                if (const auto* owner = UnitHolding(*f))
                {
                    AddFunction(*owner, *f, k_Name, true);
                    break;
                }
            }
        }
    }
    [[nodiscard]]
    auto UnitHolding(const Function& f) const -> const Unit*
    {
        for (const auto& unit : m_Program.m_Units)
        {
            if (std::ranges::any_of(unit->m_Module.m_Functions,
                                    [&](const Function& g)
                                    {
                                        return &g == &f;
                                    }))
            {
                return unit.get();
            }
        }
        return nullptr;
    }
    void Variants(const std::string& key)
    {
        if (m_Program.m_Enumerations)
        {
            if (const auto k_Found = m_Program.m_Enumerations->find(key); k_Found != m_Program.m_Enumerations->end())
            {
                const auto& enumeration = *k_Found->second;
                const auto* owner = UnitOf(enumeration.m_ModuleName);
                if (!owner)
                {
                    return;
                }
                for (size_t i = 0; i < enumeration.m_Variants.size(); ++i)
                {
                    AddDescribed(enumeration.m_Variants[i].m_Name, static_cast<int>(ItemKind::EnumMemberItem),
                                 Group::Items, *owner, Describe(*owner, enumeration, i));
                }
                if (m_Root.m_Module.m_LanguageMode == LanguageMode::Beta2026)
                {
                    const auto k_Prefix = enumeration.m_Name + '.';
                    if (enumeration.HasBackingInt())
                    {
                        const auto k_Repr = DisplayType(*enumeration.m_ReprType);
                        const auto k_Ename = DisplayType(enumeration.m_Type);
                        Add({"from_raw",
                             static_cast<int>(ItemKind::MethodItem),
                             Group::Items,
                             "fn from_raw(raw: " + k_Repr + "): " + k_Ename + '?',
                             {},
                             m_Snippets && m_CallSnippets ? "from_raw($1)$0" : "",
                             {},
                             0,
                             {}});
                    }
                    for (const auto& item : owner->m_Module.m_Functions)
                    {
                        if (item.m_Name.starts_with(k_Prefix) && (!item.m_Receiver || item.m_AssociatedSyntax) &&
                            Visible(*owner, item.m_PublicSymbol))
                        {
                            AddFunction(*owner, item, item.m_Name.substr(k_Prefix.size()), false);
                        }
                    }
                    AddSynthesizedMembers(*owner, k_Prefix, true);
                    AddTypeAssociatedItems(*owner, enumeration.m_Name, k_Prefix);
                }
                return;
            }
        }
        if (m_Root.m_Module.m_LanguageMode == LanguageMode::Beta2026 && m_Program.m_Structures)
        {
            if (const auto k_Found = m_Program.m_Structures->find(key); k_Found != m_Program.m_Structures->end())
            {
                const auto& structure = *k_Found->second;
                const auto* owner = UnitOf(structure.m_ModuleName);
                if (!owner || !Visible(*owner, structure.m_PublicSymbol))
                {
                    return;
                }
                const auto k_Prefix = structure.m_Name + '.';
                for (const auto& item : owner->m_Module.m_Functions)
                {
                    if (item.m_Name.starts_with(k_Prefix) && (!item.m_Receiver || item.m_AssociatedSyntax) &&
                        Visible(*owner, item.m_PublicSymbol) &&
                        ReturnsExpectedType(item, key, structure.m_Name, structure.m_Type))
                    {
                        AddFunction(*owner, item, item.m_Name.substr(k_Prefix.size()), false);
                    }
                }
            }
        }
    }
    void InitializerFields(const std::string& key, const std::vector<std::string>& given)
    {
        const auto k_Found = m_Program.m_Structures->find(key);
        if (k_Found == m_Program.m_Structures->end())
        {
            return;
        }
        const auto& structure = *k_Found->second;
        const auto* owner = UnitOf(structure.m_ModuleName);
        if (!owner)
        {
            return;
        }
        for (const auto& field : structure.m_Fields)
        {
            if (Visible(*owner, field.m_PublicSymbol) &&
                std::find(given.begin(), given.end(), field.m_Name) == given.end())
            {
                AddDescribed(field.m_Name, static_cast<int>(ItemKind::FieldItem), Group::Items, *owner,
                             Describe(*owner, structure, field));
            }
        }
    }
    void ModuleMembers(const std::string& name)
    {
        if (const auto* owner = UnitOf(name))
        {
            ModuleItems(*owner, true, true);
        }
    }
};

} // namespace

auto CollectCandidates(const Program& program, const CompletionProbe& probe, bool snippetSupport, bool callSnippets,
                       bool topLevel) -> std::vector<Candidate>
{
    Collector collect(program, snippetSupport);
    collect.m_CallSnippets = callSnippets;
    switch (probe.m_Kind)
    {
    case CompletionProbe::Kind::None:
        if (topLevel)
        {
            collect.Keywords(true);
        }
        else
        {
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

} // namespace Agni::Lsp
