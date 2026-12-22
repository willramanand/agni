#include "doc/Check.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "doc/DocComment.hpp"
#include "doc/Model.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"

namespace Agni::Doc
{
namespace
{

constexpr std::array<std::string_view, 8> k_NownTags{"param",   "returns", "fails", "panics",
                                                     "example", "see",     "since", "deprecated"};

auto IsVersion(const std::string& text) -> bool
{
    // Dotted decimal: `0.4`, `1.2.3`.
    if (text.empty() || text.front() == '.' || text.back() == '.')
    {
        return false;
    }
    for (size_t i = 0; i < text.size(); ++i)
    {
        const char k_C = text[i];
        if (k_C == '.' ? text[i + 1] == '.' : (k_C < '0' || k_C > '9'))
        {
            return false;
        }
    }
    return true;
}

// An `@example` runs only through its first ```agni fence (doc_examples): a
// line starting with three backticks whose info string is `agni` or `agni
// attrs`.
auto HasAgniFence(std::string_view text) -> bool
{
    for (size_t pos = 0; pos <= text.size();)
    {
        const size_t k_End = std::min(text.find('\n', pos), text.size());
        const auto k_Line = text.substr(pos, k_End - pos);
        pos = k_End + 1;
        if (AgniInfo(FenceInfo(k_Line)))
        {
            return true;
        }
    }
    return false;
}

struct Checker
{
    Program& m_Program;
    const Source& m_Source;
    std::vector<Diagnostic>& m_Out;

    void Report(std::string code, std::string message, Span span)
    {
        Diagnostic diagnostic{std::move(code), std::move(message), span, m_Source.Locate(span)};
        m_Out.push_back(std::move(diagnostic));
    }

    void Missing(bool isPublic, Span doc, Span at, const std::string& kind, const std::string& name)
    {
        if (isPublic && doc.m_End == 0)
        {
            Report("W0700", "missing docs on pub " + kind + " '" + name + "'", at);
        }
    }

    // Tags every item may carry; returns false for a tag only functions take
    // (handled by the caller), true when handled here.
    auto CommonTag(const DocTag& tag) -> bool
    {
        if (std::ranges::find(k_NownTags, tag.m_Name) == k_NownTags.end())
        {
            Report("W0707", "unknown doc tag '@" + tag.m_Name + "'", tag.m_Span);
            return true;
        }
        if (tag.m_Name == "since")
        {
            const auto k_Version = tag.m_Text.substr(0, tag.m_Text.find_first_of(" \t\n"));
            if (!IsVersion(k_Version))
            {
                Report("W0709", "@since takes a dotted version (like 0.4)", tag.m_Span);
            }
            return true;
        }
        if (tag.m_Name == "example" && !HasAgniFence(tag.m_Text))
        {
            Report("W0711", "@example has no ```agni fence (it is not run)", tag.m_Span);
        }
        return tag.m_Name != "param" && tag.m_Name != "returns" && tag.m_Name != "fails";
    }

    // Non-function items: `@param` / `@returns` / `@fails` name nothing there.
    void Item(Span doc)
    {
        if (doc.m_End == 0)
        {
            return;
        }
        for (const auto& tag : ParseDocComment(m_Source.m_Text, doc).m_Tags)
        {
            if (CommonTag(tag))
            {
                continue;
            }
            if (tag.m_Name == "param")
            {
                Report("E0702", "@param '" + tag.m_Argument + "' on an item without parameters", tag.m_Span);
            }
            else if (tag.m_Name == "returns")
            {
                Report("W0703", "@returns on an item that returns nothing", tag.m_Span);
            }
            else
            {
                Report("E0704", "@fails on an item without 'fails'", tag.m_Span);
            }
        }
    }

    [[nodiscard]]
    auto ErrorEnum(const Type& error, const std::string& moduleName) const -> const Enumeration*
    {
        // Keys are `module.Name` (checker.cpp enumeration table): qualified first,
        // so a local enum wins over a same-named one elsewhere; bare = an
        // already-qualified type name.
        for (const auto& name : {moduleName + "." + error.m_Name.Str(), error.m_Name.Str()})
        {
            if (const auto k_Found = m_Program.m_Enumerations->find(name); k_Found != m_Program.m_Enumerations->end())
            {
                return k_Found->second;
            }
        }
        return nullptr;
    }

    // Accept free-text prose `@fails <text>` on enum-backed functions when it is
    // clearly not a case name or comma-separated case list (keeps typo checks on
    // lowercase variant names intact).
    [[nodiscard]]
    static auto IsFreeTextFails(const DocTag& tag, const Enumeration& errors) -> bool
    {
        if (tag.m_Argument.empty() || tag.m_Argument.find(',') != std::string::npos ||
            tag.m_Text.find_first_not_of(" \t\r\n") == std::string::npos)
        {
            return false;
        }
        const bool k_Known = std::any_of(errors.m_Variants.begin(), errors.m_Variants.end(),
                                         [&](const Variant& v)
                                         {
                                             return v.m_Name == tag.m_Argument;
                                         });
        if (k_Known)
        {
            return false;
        }
        const auto k_First = static_cast<unsigned char>(tag.m_Argument.front());
        return (k_First >= 'A' && k_First <= 'Z') || (std::isalnum(k_First) == 0 && k_First != '_');
    }

    // A group is shorthand for one tag per listed case. Account for every member
    // individually so adding a variant still produces a missing-case diagnostic.
    void FailureCases(const DocTag& tag, const Enumeration& errors, std::set<std::string, std::less<>>& covered)
    {
        if (tag.m_Argument.find(',') != std::string::npos &&
            tag.m_Text.find_first_not_of(" \t\r\n") == std::string::npos)
        {
            Report("E0704", "grouped @fails cases require a shared explanation", tag.m_Span);
        }
        size_t start = 0;
        while (true)
        {
            const auto k_Comma = tag.m_Argument.find(',', start);
            const auto k_Name = tag.m_Argument.substr(start, k_Comma - start);
            const bool k_Known = std::any_of(errors.m_Variants.begin(), errors.m_Variants.end(),
                                             [&](const Variant& v)
                                             {
                                                 return v.m_Name == k_Name;
                                             });
            if (!k_Known)
            {
                Report("E0704", "@fails '" + k_Name + "' is not a case of '" + errors.m_Name + "'", tag.m_Span);
            }
            else if (!covered.insert(k_Name).second)
            {
                Report("E0704", "@fails '" + k_Name + "' repeated", tag.m_Span);
            }
            if (k_Comma == std::string::npos)
            {
                break;
            }
            start = k_Comma + 1;
        }
    }

    void Function(const Function& function, const std::string& moduleName)
    {
        if (function.m_Doc.m_End == 0)
        {
            return;
        }
        const auto k_Comment = ParseDocComment(m_Source.m_Text, function.m_Doc);
        const bool k_Fallible = function.m_Result.m_Form == Type::Form::Result;
        const Type& value =
            k_Fallible && function.m_Result.m_Element ? *function.m_Result.m_Element : function.m_Result;
        const bool k_Unit = value.m_Form == Type::Form::Named && value.m_Name == "void";
        const Enumeration* errors =
            k_Fallible && function.m_Result.m_Error ? ErrorEnum(*function.m_Result.m_Error, moduleName) : nullptr;
        std::set<std::string, std::less<>> params;
        std::set<std::string, std::less<>> variants;
        size_t unnamedFails = 0;
        for (const auto& tag : k_Comment.m_Tags)
        {
            if (CommonTag(tag))
            {
                continue;
            }
            if (tag.m_Name == "param")
            {
                const bool k_Known =
                    tag.m_Argument != "self" && std::any_of(function.m_Parameters.begin(), function.m_Parameters.end(),
                                                            [&](const Parameter& p)
                                                            {
                                                                return p.m_Name == tag.m_Argument;
                                                            });
                if (!k_Known)
                {
                    Report("E0702", "@param '" + tag.m_Argument + "' names no parameter", tag.m_Span);
                }
                else if (!params.insert(tag.m_Argument).second)
                {
                    Report("E0702", "@param '" + tag.m_Argument + "' repeated", tag.m_Span);
                }
            }
            else if (tag.m_Name == "returns")
            {
                if (k_Unit)
                {
                    Report("W0703", "@returns on a function that returns nothing", tag.m_Span);
                }
            }
            else if (!k_Fallible)
            {
                Report("E0704", "@fails on a function without 'fails'", tag.m_Span);
            }
            else if (errors)
            {
                if (IsFreeTextFails(tag, *errors))
                {
                    if (++unnamedFails > 1)
                    {
                        Report("E0704", "@fails repeated (only one free-text @fails is allowed)", tag.m_Span);
                    }
                }
                else
                {
                    FailureCases(tag, *errors, variants);
                }
            }
            else if (++unnamedFails > 1)
            {
                // Non-enum error type: one unnamed `@fails text` (D313, D316).
                Report("E0704", "@fails repeated (the error type is not an enum: one @fails)", tag.m_Span);
            }
        }
        const Span k_At{function.m_Doc.m_Start, function.m_Doc.m_Start + 3};
        if (errors)
        {
            if (unnamedFails == 0)
            {
                for (const auto& variant : errors->m_Variants)
                {
                    if (!variants.contains(variant.m_Name))
                    {
                        Report("W0706", "'fails' case '" + variant.m_Name + "' has no @fails", k_At);
                    }
                }
            }
        }
        else if (k_Fallible && unnamedFails == 0)
        {
            Report("W0706", "'fails' has no @fails", k_At);
        }
    }

    void Unit(Unit& unit)
    {
        const auto& module = unit.m_Module;
        for (const auto& function : module.m_Functions)
        {
            if (function.m_Test)
            {
                continue; // L3: tests are not API
            }
            if (function.m_DestructorTarget.empty())
            {
                Missing(function.m_PublicSymbol, function.m_Doc, function.m_Span, "fn", function.m_Name);
            }
            this->Function(function, module.m_Name);
        }
        for (const auto& constant : module.m_Constants)
        {
            Missing(constant.m_PublicSymbol, constant.m_Doc, constant.m_Span, "const", constant.m_Name);
            Item(constant.m_Doc);
        }
        for (const auto& alias : module.m_Aliases)
        {
            Missing(alias.m_PublicSymbol, alias.m_Doc, alias.m_Span, "type", alias.m_Name);
            Item(alias.m_Doc);
        }
        for (const auto& global : module.m_Globals)
        {
            Missing(global.m_PublicSymbol, global.m_Doc, global.m_Span, "global", global.m_Name);
            Item(global.m_Doc);
        }
        for (const auto& structure : module.m_Structures)
        {
            Missing(structure.m_PublicSymbol, structure.m_Doc, structure.m_Span, "struct", structure.m_Name);
            Item(structure.m_Doc);
            for (const auto& field : structure.m_Fields)
            {
                Missing(structure.m_PublicSymbol && field.m_PublicSymbol, field.m_Doc, field.m_Span, "field",
                        structure.m_Name + "." + field.m_Name);
                Item(field.m_Doc);
            }
        }
        for (const auto& enumeration : module.m_Enumerations)
        {
            Missing(enumeration.m_PublicSymbol, enumeration.m_Doc, enumeration.m_Span, "enum", enumeration.m_Name);
            Item(enumeration.m_Doc);
            for (const auto& variant : enumeration.m_Variants)
            {
                Item(variant.m_Doc); // variants: no W0700 (D317)
                for (const auto& field : variant.m_Fields)
                {
                    Item(field.m_Doc);
                }
            }
        }
        for (const auto& interface : module.m_Interfaces)
        {
            Item(interface.m_Doc); // no W0700 yet: std has undocumented pub interfaces
            for (const auto& requirement : interface.m_Requirements)
            {
                Function(requirement, module.m_Name);
            }
            for (const auto& type : interface.m_Types)
            {
                Item(type.m_Doc);
            }
        }
    }
};

auto Inactive(const Unit& unit, Span block) -> bool
{
    const std::string& text = unit.m_Source->m_Text;
    return std::any_of(unit.m_InactiveSpans.begin(), unit.m_InactiveSpans.end(),
                       [&](Span span)
                       {
                           const bool k_Inside = block.m_Start >= span.m_Start && block.m_End <= span.m_End;
                           if (k_Inside || block.m_End > span.m_Start || span.m_Start > text.size())
                           {
                               return k_Inside;
                           }
                           // Directly above: only blanks and at most one newline before the (maybe
                           // indented) item.
                           const auto k_Gap = std::string_view(text).substr(block.m_End, span.m_Start - block.m_End);
                           return k_Gap.find_first_not_of(" \t\r\n") == std::string_view::npos &&
                                  std::count(k_Gap.begin(), k_Gap.end(), '\n') <= 1;
                       });
}

// E0705 (D308: all code): every `{@link}` / `@see` of the unit's blocks
// resolves in its module.
void Links(const Program& program, size_t index, std::vector<Diagnostic>& out)
{
    const Unit& unit = *program.m_Units[index];
    const Module& module = unit.m_Module;
    std::vector<Span> docs{module.m_Doc};
    const auto k_Add = [&](const auto& items)
    {
        for (const auto& item : items)
        {
            docs.push_back(item.m_Doc);
        }
    };
    k_Add(module.m_Functions);
    k_Add(module.m_Constants);
    k_Add(module.m_Aliases);
    k_Add(module.m_Globals);
    k_Add(module.m_Structures);
    k_Add(module.m_Enumerations);
    for (const auto& structure : module.m_Structures)
    {
        k_Add(structure.m_Fields);
    }
    for (const auto& enumeration : module.m_Enumerations)
    {
        k_Add(enumeration.m_Variants);
        for (const auto& variant : enumeration.m_Variants)
        {
            k_Add(variant.m_Fields);
        }
    }
    for (const Span k_Doc : docs)
    {
        if (k_Doc.m_End == 0)
        {
            continue;
        }
        for (const auto& link : DocLinks(unit.m_Source->m_Text, k_Doc))
        {
            if (!ResolveLink(program, index, link.m_Path))
            {
                out.push_back({"E0705",
                               link.m_Path.empty() ? std::string("empty doc link")
                                                   : "doc link '" + link.m_Path + "' names nothing in module scope",
                               link.m_Span, unit.m_Source->Locate(link.m_Span)});
            }
        }
    }
}

// A unit of the std tree (history.md#crux-doc "Tags": missing docs, unknown
// tags, raw HTML are errors there). D332: keyed on where the source lives
// (inside `root`, the real std tree), never on the module name, so a package
// naming its own module `std::x` keeps plain warnings.
auto IsStd(const std::filesystem::path& root, const std::string& sourcePath) -> bool
{
    if (root.empty())
    {
        return false;
    }
    std::error_code error;
    const auto k_Base = std::filesystem::weakly_canonical(root, error);
    if (error)
    {
        return false;
    }
    const auto k_File = std::filesystem::weakly_canonical(sourcePath, error);
    if (error)
    {
        return false;
    }
    const auto k_Relative = k_File.lexically_relative(k_Base);
    return !k_Relative.empty() && *k_Relative.begin() != "..";
}

// D331: a promoted check keeps its number and takes the `E` letter (`W0700` ->
// `E0700`), so the error channel, exit code and `checks.docs` follow the
// existing code-letter rule.
void PromoteStd(std::vector<Diagnostic>& out, size_t first)
{
    for (size_t i = first; i < out.size(); ++i)
    {
        // The raw HTML / image check joins once it is reported
        // (history.md#hardening-debt).
        auto& code = out[i].m_Code;
        if (code == "W0700" || code == "W0707")
        {
            code = code == "W0700" ? "E0700" : "E0707";
            out[i].m_Message += " (an error in std)";
        }
    }
}

} // namespace

auto CheckDocs(Program& program, const std::filesystem::path& stdRoot, const Source* only) -> std::vector<Diagnostic>
{
    std::vector<Diagnostic> out;
    if (program.m_Units.empty())
    {
        return out;
    }
    const auto& package = program.m_Units[0]->m_PackageId;
    for (auto& unit : program.m_Units)
    {
        if (unit->m_PackageId != package || (only && unit->m_Source != only))
        {
            continue;
        }
        const size_t k_First = out.size();
        std::vector<Trivia> trivia;
        std::vector<Token> tokens;
        if (!TryLex(*unit->m_Source, tokens, &trivia))
        {
            continue;
        }
        for (auto& orphan : AttachDocComments(*unit->m_Source, tokens, trivia, unit->m_Module))
        {
            // A block above an item `@target` dropped is not an orphan.
            if (!Inactive(*unit, orphan.m_Span))
            {
                out.push_back(std::move(orphan));
            }
        }
        Checker{program, *unit->m_Source, out}.Unit(*unit);
        Links(program, static_cast<size_t>(&unit - program.m_Units.data()), out);
        // Source order within the unit (orphans, item checks and links are found in
        // separate passes).
        std::stable_sort(out.begin() + static_cast<std::ptrdiff_t>(k_First), out.end(),
                         [](const Diagnostic& a, const Diagnostic& b)
                         {
                             return a.m_Span.m_Start < b.m_Span.m_Start;
                         });
        if (IsStd(stdRoot, unit->m_Source->m_Path))
        {
            PromoteStd(out, k_First);
        }
    }
    return out;
}

namespace
{

auto IsAllocatorBoundName(std::string_view text) -> bool
{
    size_t pos = 0;
    while (pos <= text.size())
    {
        size_t next = text.find('+', pos);
        if (next == std::string_view::npos)
        {
            next = text.size();
        }
        auto part = text.substr(pos, next - pos);
        while (!part.empty() && std::isspace(static_cast<unsigned char>(part.front())))
        {
            part.remove_prefix(1);
        }
        while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back())))
        {
            part.remove_suffix(1);
        }
        if (part == "Allocator" || part == "std::memory::Allocator" || part == "std.memory.Allocator" ||
            part.ends_with("::Allocator") || part.ends_with(".Allocator"))
        {
            return true;
        }
        pos = next + 1;
    }
    return false;
}

auto GenericParamIsAllocator(const GenericParam& gp) -> bool
{
    for (const auto& iface : gp.m_Interfaces)
    {
        if (iface.second && (iface.second->m_Name == "Allocator" || iface.second->m_Name.ends_with(".Allocator") ||
                             iface.second->m_Name.ends_with("::Allocator")))
        {
            return true;
        }
    }
    for (const auto& bound : gp.m_Bounds)
    {
        if (IsAllocatorBoundName(bound))
        {
            return true;
        }
    }
    return false;
}

auto IsAllocatorType(const Function& fn, const Type& raw) -> bool
{
    const Type* cur = &raw;
    while (cur && (cur->Reference() || cur->m_Form == Type::Form::Optional || cur->m_Form == Type::Form::Owner))
    {
        cur = cur->m_Element.get();
    }
    if (!cur)
    {
        return false;
    }
    if (cur->m_Form == Type::Form::Named)
    {
        const auto k_Name = cur->m_Name.Str();
        if (k_Name == "AllocRef" || k_Name == "std.memory.alloc_ref.AllocRef" || k_Name == "Allocator" ||
            k_Name == "std.memory.Allocator" || k_Name.ends_with("Allocator"))
        {
            return true;
        }
    }
    if (cur->m_Form == Type::Form::Parameter || cur->m_Form == Type::Form::Named)
    {
        const auto k_ParamName = cur->m_Name.Str();
        for (const auto& gp : fn.m_Generics)
        {
            if (gp.m_Name == k_ParamName && GenericParamIsAllocator(gp))
            {
                return true;
            }
        }
        for (const auto& gp : fn.m_OwnerBounds)
        {
            if (gp.m_Name == k_ParamName && GenericParamIsAllocator(gp))
            {
                return true;
            }
        }
    }
    if (cur->m_Args)
    {
        for (const auto& arg : *cur->m_Args)
        {
            if (!arg.m_Value && IsAllocatorType(fn, arg.m_Type))
            {
                return true;
            }
        }
    }
    return false;
}

auto HasAllocatorParam(const Function& fn) -> bool
{
    if (std::any_of(fn.m_Parameters.begin(), fn.m_Parameters.end(),
                    [&](const Parameter& p)
                    {
                        return IsAllocatorType(fn, p.m_Type);
                    }))
    {
        return true;
    }
    for (size_t i = fn.m_OwnerGenerics; i < fn.m_Generics.size(); ++i)
    {
        if (GenericParamIsAllocator(fn.m_Generics[i]))
        {
            return true;
        }
    }
    return false;
}

auto IsConstructorName(std::string_view fullName) -> bool
{
    const size_t k_Dot = fullName.rfind('.');
    if (k_Dot == std::string_view::npos)
    {
        return false;
    }
    const auto k_Member = fullName.substr(k_Dot + 1);
    if (k_Member == "new" || k_Member == "default" || k_Member == "empty" || k_Member == "create" ||
        k_Member == "make" || k_Member == "build" || k_Member == "init")
    {
        return true;
    }
    return (k_Member == "from" || k_Member.starts_with("from_")) && k_Member.find("_in") == std::string_view::npos;
}

} // namespace

auto CheckConventions(const Program& program, const std::filesystem::path& /*std_root*/) -> std::vector<Diagnostic>
{
    std::vector<Diagnostic> out;
    if (program.m_Units.empty())
    {
        return out;
    }
    ContractIndex contracts = BuildContractIndex(program);
    const auto& package = program.m_Units[0]->m_PackageId;
    const bool k_EntryIsStd = program.m_Units[0]->m_ShippedStd;
    for (const auto& unit : program.m_Units)
    {
        if (!unit || unit->m_PackageId != package || (unit->m_ShippedStd && !k_EntryIsStd))
        {
            continue;
        }
        for (const auto& fn : unit->m_Module.m_Functions)
        {
            if (fn.m_Test || !fn.m_DestructorTarget.empty() || fn.m_Closure || fn.m_Instance || fn.m_Placeholder ||
                fn.m_Receiver)
            {
                continue;
            }
            if (!IsConstructorName(fn.m_Name) || HasAllocatorParam(fn))
            {
                continue;
            }
            const auto k_Card = DeriveContract(program, *unit, fn, &contracts);
            if (k_Card.m_Alloc != ContractLevel::No)
            {
                const auto k_Loc = unit->m_Source->Locate(fn.m_Span);
                out.push_back(Diagnostic{"LD040",
                                         unit->m_Source->m_Path + ":" + std::to_string(k_Loc.m_Start.first) + ":" +
                                             std::to_string(k_Loc.m_Start.second) +
                                             ": hidden heap allocation in constructor '" + fn.m_Name +
                                             "' (alloc=" + std::string(ContractLevelName(k_Card.m_Alloc)) +
                                             "): `T.new()` should not hide allocation; use explicit `new "
                                             "T`, pass an "
                                             "`AllocRef`/`Allocator` parameter (`_in`), or initialize "
                                             "without "
                                             "allocating",
                                         fn.m_Span, k_Loc});
            }
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const Diagnostic& a, const Diagnostic& b)
                     {
                         const size_t k_La = a.m_Location ? a.m_Location->m_Start.first : 0;
                         const size_t k_Lb = b.m_Location ? b.m_Location->m_Start.first : 0;
                         if (k_La != k_Lb)
                         {
                             return k_La < k_Lb;
                         }
                         return a.m_Span.m_Start < b.m_Span.m_Start;
                     });
    return out;
}

} // namespace Agni::Doc
