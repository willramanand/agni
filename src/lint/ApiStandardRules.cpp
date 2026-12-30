#include "lint/ApiStandardRules.hpp"

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lint/SourceIndex.hpp"
#include "lint/UnitRules.hpp"
#include "LintPolicy.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{
namespace
{

constexpr size_t k_MaxPublicParameters = 6;

auto IsAsciiUpper(char c) -> bool
{
    return c >= 'A' && c <= 'Z';
}

auto IsAsciiLower(char c) -> bool
{
    return c >= 'a' && c <= 'z';
}

auto IsAsciiDigit(char c) -> bool
{
    return c >= '0' && c <= '9';
}

auto IsPascalCase(std::string_view sv) -> bool
{
    if (sv.empty() || !IsAsciiUpper(sv[0]))
    {
        return false;
    }
    for (size_t i = 1; i < sv.size(); ++i)
    {
        const char k_C = sv[i];
        if (IsAsciiUpper(k_C) || IsAsciiLower(k_C) || IsAsciiDigit(k_C))
        {
            continue;
        }
        if (k_C == '_' && i + 1 < sv.size() && IsAsciiDigit(sv[i + 1]))
        {
            continue;
        }
        return false;
    }
    return true;
}

auto IsLowerSnakeCase(std::string_view sv) -> bool
{
    if (sv.empty() || !IsAsciiLower(sv[0]) || sv.back() == '_')
    {
        return false;
    }
    bool prevUnderscore = false;
    for (const char k_C : sv)
    {
        if (k_C == '_')
        {
            if (prevUnderscore)
            {
                return false;
            }
            prevUnderscore = true;
            continue;
        }
        prevUnderscore = false;
        if (!IsAsciiLower(k_C) && !IsAsciiDigit(k_C))
        {
            return false;
        }
    }
    return true;
}

auto IsScreamingSnakeCase(std::string_view sv) -> bool
{
    if (sv.empty() || !IsAsciiUpper(sv[0]) || sv.back() == '_')
    {
        return false;
    }
    bool prevUnderscore = false;
    for (const char k_C : sv)
    {
        if (k_C == '_')
        {
            if (prevUnderscore)
            {
                return false;
            }
            prevUnderscore = true;
            continue;
        }
        prevUnderscore = false;
        if (!IsAsciiUpper(k_C) && !IsAsciiDigit(k_C))
        {
            return false;
        }
    }
    return true;
}

auto LeafName(std::string_view name) -> std::string_view
{
    const size_t k_Dot = name.rfind('.');
    const size_t k_Colon = name.rfind("::");
    if (k_Dot == std::string_view::npos && k_Colon == std::string_view::npos)
    {
        return name;
    }
    if (k_Colon == std::string_view::npos || (k_Dot != std::string_view::npos && k_Dot > k_Colon + 1))
    {
        return name.substr(k_Dot + 1);
    }
    return name.substr(k_Colon + 2);
}

auto IsSyntheticName(std::string_view name) -> bool
{
    return name.empty() || name.find('$') != std::string_view::npos;
}

auto IsTruePublic(const Module& mod, bool isPub, std::string_view key, bool pkgFlag = false) -> bool
{
    return isPub && !pkgFlag && !mod.IsPkgOnly(key) && !mod.IsStdOnly(key);
}

auto IsNativeStruct(const Structure& s) -> bool
{
    return !s.m_CLayout && !s.m_CUnion && !s.m_CEnum && !s.m_COpaque && !s.m_Tuple && !s.m_Closure && !s.m_AsyncFn &&
           !s.m_InstanceOf && !s.m_Poisoned && !s.m_Placeholder;
}

auto IsNativeEnum(const Enumeration& e) -> bool
{
    return !e.m_InstanceOf && !e.m_Poisoned && !e.m_Placeholder;
}

auto IsCheckedPublicFn(const Module& mod, const Function& f, const std::unordered_set<const Function*>& conformanceFns)
    -> bool
{
    if (!IsTruePublic(mod, f.m_PublicSymbol, f.m_Name, f.m_PackageOnly))
    {
        return false;
    }
    if (f.m_Instance || f.m_Poisoned || f.m_PartialBody || f.m_Placeholder || f.m_Test || f.m_Bench || f.m_Builtin ||
        f.m_Closure || f.m_DefaultBodyTemplate || f.m_HasDefaultBody || f.m_AsyncBody != nullptr ||
        f.m_CAbi != Function::CAbi::None || !f.m_DestructorTarget.empty() || f.m_ConformanceStatement.has_value() ||
        !f.m_AlsoImplements.empty() || f.m_ConformanceQualifier.HasValue() || f.m_BoundInterface != nullptr ||
        f.m_DynInterface != nullptr || conformanceFns.contains(&f) || IsSyntheticName(f.m_Name))
    {
        return false;
    }
    return true;
}

auto IsDiscriminantParamName(std::string_view name) -> bool
{
    return name == "kind" || name == "mode" || name == "state" || name == "status" || name == "format" ||
           name == "backend" || name == "direction";
}

auto IsPlaceholderParamName(std::string_view name) -> bool
{
    return name == "arg0" || name == "arg1" || name == "arg2" || name == "param0" || name == "param1" ||
           name == "param2" || name == "data1" || name == "data2" || name == "idx1" || name == "idx2" ||
           name == "val1" || name == "val2" || name == "tmp" || name == "temp" || name == "foo" || name == "bar" ||
           name == "baz";
}

auto LevelOf(const UnitRules& rules, Idiom id) -> LintLevel
{
    return rules.m_Policy.m_Settings[static_cast<size_t>(id)].m_Level;
}

auto HasDocCommentAbove(const Source& source, Span declSpan) -> bool
{
    const std::string_view k_Text = source.m_Text;
    if (declSpan.m_Start == 0 || declSpan.m_Start > k_Text.size())
    {
        return false;
    }
    size_t pos = LineStartOf(k_Text, declSpan.m_Start);
    while (pos > 0)
    {
        const size_t k_PrevStart = LineStartOf(k_Text, pos - 1);
        const auto k_Line = StripSpace(k_Text.substr(k_PrevStart, pos - 1 - k_PrevStart));
        if (k_Line.empty())
        {
            break;
        }
        if (k_Line.starts_with("///"))
        {
            return true;
        }
        if (IsLintDirective(k_Line) || k_Line.starts_with('@'))
        {
            pos = k_PrevStart;
            continue;
        }
        break;
    }
    return false;
}

auto HasDoc(const Source& source, Span docSpan, Span declSpan) -> bool
{
    return docSpan.m_Start < docSpan.m_End || HasDocCommentAbove(source, declSpan);
}

auto SpanOverlapsInactive(const std::vector<Span>& mergedInactive, Span s) -> bool
{
    if (s.m_Start >= s.m_End || mergedInactive.empty())
    {
        return false;
    }
    const auto k_It = std::upper_bound(mergedInactive.begin(), mergedInactive.end(), s.m_Start,
                                       [](size_t pos, Span span)
                                       {
                                           return pos < span.m_Start;
                                       });
    if (k_It != mergedInactive.begin())
    {
        const Span k_Prev = *(k_It - 1);
        if (k_Prev.m_End > s.m_Start)
        {
            return true;
        }
    }
    return k_It != mergedInactive.end() && k_It->m_Start < s.m_End;
}

auto HasExplanatoryCommentForArm(const Source& source, const SourceIndex& index, Span armSpan) -> bool
{
    const std::string_view k_Text = source.m_Text;
    if (armSpan.m_Start >= armSpan.m_End || armSpan.m_End > k_Text.size())
    {
        return false;
    }
    std::vector<Span> comments;
    const size_t k_LineEnd = LineEndOf(k_Text, armSpan.m_End);
    CollectCommentsOverlapping(index, {armSpan.m_Start, k_LineEnd}, comments);
    const size_t k_LineStart = LineStartOf(k_Text, armSpan.m_Start);
    if (k_LineStart > 0)
    {
        const size_t k_PrevStart = LineStartOf(k_Text, k_LineStart - 1);
        CollectCommentsOverlapping(index, {k_PrevStart, k_LineStart - 1}, comments);
    }
    for (const Span k_Comment : comments)
    {
        if (!IsLintDirective(TextOf(source, k_Comment)))
        {
            return true;
        }
    }
    return false;
}

auto NameSpanOrDecl(const Source& source, Span declSpan, std::string_view name, std::string_view kw) -> Span
{
    const Span k_Found = FindDeclNameSpan(source, declSpan, name, kw);
    return k_Found.m_Start < k_Found.m_End ? k_Found : declSpan;
}

struct ApiStandardChecker
{
    const Program& m_Program;
    const Unit& m_Unit;
    const Source& m_Source;
    const SourceIndex& m_Index;
    UnitRules& m_Rules;
    const std::unordered_set<const Function*>& m_ConformanceFns;
    const std::vector<Span>& m_MergedInactive;

    const LintLevel k_NamingType = LevelOf(m_Rules, Idiom::ApiNamingType);
    const LintLevel k_NamingValue = LevelOf(m_Rules, Idiom::ApiNamingValue);
    const LintLevel k_NamingConst = LevelOf(m_Rules, Idiom::ApiNamingConst);
    const LintLevel k_MissingDoc = LevelOf(m_Rules, Idiom::MissingPublicDoc);
    const LintLevel k_InternalSym = LevelOf(m_Rules, Idiom::PublicInternalSymbol);
    const LintLevel k_PlaceholderParam = LevelOf(m_Rules, Idiom::PublicPlaceholderParameter);
    const LintLevel k_EmptyErrArm = LevelOf(m_Rules, Idiom::UnexplainedEmptyErrorArm);
    const LintLevel k_ExcessParams = LevelOf(m_Rules, Idiom::PublicExcessiveParameters);
    const LintLevel k_RawDiscrim = LevelOf(m_Rules, Idiom::RawIntegerDiscriminant);

    [[nodiscard]]
    auto AnyEnabled() const -> bool
    {
        return k_NamingType != LintLevel::Off || k_NamingValue != LintLevel::Off || k_NamingConst != LintLevel::Off ||
               k_MissingDoc != LintLevel::Off || k_InternalSym != LintLevel::Off ||
               k_PlaceholderParam != LintLevel::Off || k_EmptyErrArm != LintLevel::Off ||
               k_ExcessParams != LintLevel::Off || k_RawDiscrim != LintLevel::Off;
    }

    void Emit(Idiom id, LintLevel level, std::string message, Span highlight, Span site, Span owner = {})
    {
        Diagnostic d;
        d.m_Span = highlight;
        d.m_Message = std::move(message);
        m_Rules.Report(std::move(d), IdiomRule(id), level, site, owner);
    }

    void CheckTypeDecl(std::string_view name, std::string_view kind, std::string_view kw, Span span, Span docSpan)
    {
        if (SpanIsInactive(m_MergedInactive, span) || IsSyntheticName(name))
        {
            return;
        }
        const std::string_view k_Leaf = LeafName(name);
        const Span k_NameSpan = NameSpanOrDecl(m_Source, span, k_Leaf, kw);
        if (k_InternalSym != LintLevel::Off && !k_Leaf.empty() && k_Leaf[0] == '_')
        {
            Emit(Idiom::PublicInternalSymbol, k_InternalSym,
                 "public " + std::string(kind) + " `" + std::string(name) +
                     "` exposes an underscore-prefixed internal name; use pub(pkg) or private",
                 k_NameSpan, span);
        }
        if (k_NamingType != LintLevel::Off && !k_Leaf.empty() && k_Leaf[0] != '_' && !IsPascalCase(k_Leaf))
        {
            Emit(Idiom::ApiNamingType, k_NamingType,
                 "public " + std::string(kind) + " `" + std::string(name) + "` must use PascalCase", k_NameSpan, span);
        }
        if (k_MissingDoc != LintLevel::Off && !HasDoc(m_Source, docSpan, span))
        {
            Emit(Idiom::MissingPublicDoc, k_MissingDoc,
                 "public " + std::string(kind) + " `" + std::string(name) + "` must carry a /// documentation comment",
                 k_NameSpan, span);
        }
    }

    void CheckConstDecl(std::string_view name, std::string_view kind, std::string_view kw, Span span, Span docSpan)
    {
        if (SpanIsInactive(m_MergedInactive, span) || IsSyntheticName(name))
        {
            return;
        }
        const std::string_view k_Leaf = LeafName(name);
        const Span k_NameSpan = NameSpanOrDecl(m_Source, span, k_Leaf, kw);
        if (k_InternalSym != LintLevel::Off && !k_Leaf.empty() && k_Leaf[0] == '_')
        {
            Emit(Idiom::PublicInternalSymbol, k_InternalSym,
                 "public " + std::string(kind) + " `" + std::string(name) +
                     "` exposes an underscore-prefixed internal name; use pub(pkg) or private",
                 k_NameSpan, span);
        }
        if (k_NamingConst != LintLevel::Off && !k_Leaf.empty() && k_Leaf[0] != '_' && !IsScreamingSnakeCase(k_Leaf))
        {
            Emit(Idiom::ApiNamingConst, k_NamingConst,
                 "public " + std::string(kind) + " `" + std::string(name) + "` must use SCREAMING_SNAKE_CASE",
                 k_NameSpan, span);
        }
        if (k_MissingDoc != LintLevel::Off && !HasDoc(m_Source, docSpan, span))
        {
            Emit(Idiom::MissingPublicDoc, k_MissingDoc,
                 "public " + std::string(kind) + " `" + std::string(name) + "` must carry a /// documentation comment",
                 k_NameSpan, span);
        }
    }

    void CheckFunctionDecl(const Function& f)
    {
        const Module& mod = m_Unit.m_Module;
        if (SpanIsInactive(m_MergedInactive, f.m_Span) || !IsCheckedPublicFn(mod, f, m_ConformanceFns))
        {
            return;
        }
        const std::string_view k_Leaf = LeafName(f.m_Name);
        const Span k_NameSpan = NameSpanOrDecl(m_Source, f.m_Span, k_Leaf, "fn");
        if (k_InternalSym != LintLevel::Off && !k_Leaf.empty() && k_Leaf[0] == '_')
        {
            Emit(Idiom::PublicInternalSymbol, k_InternalSym,
                 "public function `" + f.m_Name +
                     "` exposes an underscore-prefixed internal name; use pub(pkg) or private",
                 k_NameSpan, f.m_Span);
        }
        if (k_NamingValue != LintLevel::Off)
        {
            if (!k_Leaf.empty() && k_Leaf[0] != '_' && !IsLowerSnakeCase(k_Leaf))
            {
                Emit(Idiom::ApiNamingValue, k_NamingValue,
                     "public function `" + f.m_Name + "` must use lower_snake_case", k_NameSpan, f.m_Span);
            }
            for (const auto& p : f.m_Parameters)
            {
                if (p.m_Name.empty() || p.m_Name == "self" || p.m_Name[0] == '_' || p.m_Name[0] == '$')
                {
                    continue;
                }
                if (!IsLowerSnakeCase(p.m_Name))
                {
                    const Span k_ParamSpan = FindIdentSpan(m_Source, p.m_Span, p.m_Name);
                    Emit(Idiom::ApiNamingValue, k_NamingValue,
                         "public parameter `" + p.m_Name + "` in `" + f.m_Name + "` must use lower_snake_case",
                         k_ParamSpan.m_Start < k_ParamSpan.m_End ? k_ParamSpan : k_NameSpan, p.m_Span, f.m_Span);
                }
            }
        }
        if (k_MissingDoc != LintLevel::Off && !HasDoc(m_Source, f.m_Doc, f.m_Span))
        {
            Emit(Idiom::MissingPublicDoc, k_MissingDoc,
                 "public function `" + f.m_Name + "` must carry a /// documentation comment", k_NameSpan, f.m_Span);
        }
        if (k_ExcessParams != LintLevel::Off)
        {
            size_t paramCount = 0;
            for (const auto& p : f.m_Parameters)
            {
                if (p.m_Name != "self")
                {
                    ++paramCount;
                }
            }
            if (paramCount > k_MaxPublicParameters)
            {
                Emit(Idiom::PublicExcessiveParameters, k_ExcessParams,
                     "public function `" + f.m_Name + "` has " + std::to_string(paramCount) +
                         " parameters; group related inputs into an options struct",
                     k_NameSpan, f.m_Span);
            }
        }
        if (k_PlaceholderParam != LintLevel::Off)
        {
            for (const auto& p : f.m_Parameters)
            {
                if (p.m_Name == "self" || !IsPlaceholderParamName(p.m_Name))
                {
                    continue;
                }
                const Span k_ParamSpan = FindIdentSpan(m_Source, p.m_Span, p.m_Name);
                Emit(Idiom::PublicPlaceholderParameter, k_PlaceholderParam,
                     "public parameter `" + p.m_Name + "` in `" + f.m_Name +
                         "` uses an opaque placeholder name; name parameters by meaning",
                     k_ParamSpan.m_Start < k_ParamSpan.m_End ? k_ParamSpan : k_NameSpan, p.m_Span, f.m_Span);
            }
        }
        if (k_RawDiscrim != LintLevel::Off)
        {
            for (const auto& p : f.m_Parameters)
            {
                if (p.m_Name == "self" || !p.m_Type.Integer() || !IsDiscriminantParamName(p.m_Name))
                {
                    continue;
                }
                const Span k_ParamSpan = p.m_Span.m_Start < p.m_Span.m_End ? p.m_Span : k_NameSpan;
                Emit(Idiom::RawIntegerDiscriminant, k_RawDiscrim,
                     "public parameter `" + p.m_Name + "` in `" + f.m_Name + "` uses raw integer type `" +
                         DisplayDiagnosticType(m_Program, p.m_Type) + "`; use a typed enum",
                     k_ParamSpan, p.m_Span, f.m_Span);
            }
        }
    }

    void WalkStmtForEmptyErrorArm(const Stmt* st, Span ownerSpan)
    {
        if (!st)
        {
            return;
        }
        for (const auto& sub : st->m_Statements)
        {
            WalkStmtForEmptyErrorArm(sub.Get(), ownerSpan);
        }
        WalkStmtForEmptyErrorArm(st->m_Body.Get(), ownerSpan);
        WalkStmtForEmptyErrorArm(st->m_Otherwise.Get(), ownerSpan);
        WalkStmtForEmptyErrorArm(st->m_Init.Get(), ownerSpan);
        WalkStmtForEmptyErrorArm(st->m_Increment.Get(), ownerSpan);
        WalkExprForEmptyErrorArm(st->m_Expr.Get(), ownerSpan);
        WalkExprForEmptyErrorArm(st->m_Condition.Get(), ownerSpan);
        WalkExprForEmptyErrorArm(st->m_Place.Get(), ownerSpan);
    }

    void WalkExprForEmptyErrorArm(const Expr* e, Span ownerSpan)
    {
        if (!e)
        {
            return;
        }
        if (e->m_Kind == Expr::Kind::Match && !SpanIsInactive(m_MergedInactive, e->m_Span))
        {
            for (const auto& arm : e->m_Arms)
            {
                if (!arm || SpanIsInactive(m_MergedInactive, arm->m_Span))
                {
                    continue;
                }
                const bool k_IsErrArm = arm->m_Positional && (arm->m_Variant == ".err" || arm->m_Variant == "err");
                const bool k_EmptyBlock = !arm->m_Expr && arm->m_Body && arm->m_Body->m_Kind == Stmt::Kind::Block &&
                                          arm->m_Body->m_Statements.empty() &&
                                          !SpanOverlapsInactive(m_MergedInactive, arm->m_Body->m_Span);
                if (k_IsErrArm && k_EmptyBlock && !HasExplanatoryCommentForArm(m_Source, m_Index, arm->m_Span))
                {
                    Emit(Idiom::UnexplainedEmptyErrorArm, k_EmptyErrArm,
                         "empty `err(...)` match arm requires an explanatory comment", arm->m_Span, arm->m_Span,
                         ownerSpan);
                }
            }
        }
        if (e->m_Count)
        {
            WalkExprForEmptyErrorArm(e->m_Count.get(), ownerSpan);
        }
        if (e->m_UpdateBase)
        {
            WalkExprForEmptyErrorArm(e->m_UpdateBase.Get(), ownerSpan);
        }
        for (const auto& arm : e->m_Arms)
        {
            if (!arm)
            {
                continue;
            }
            WalkExprForEmptyErrorArm(arm->m_Guard.Get(), ownerSpan);
            WalkExprForEmptyErrorArm(arm->m_Expr.Get(), ownerSpan);
            WalkStmtForEmptyErrorArm(arm->m_Body.Get(), ownerSpan);
        }
        for (const auto& arg : e->m_Args)
        {
            WalkExprForEmptyErrorArm(arg.Get(), ownerSpan);
        }
    }

    void Run()
    {
        const Module& mod = m_Unit.m_Module;

        for (const auto& s : mod.m_Structures)
        {
            if (!IsTruePublic(mod, s.m_PublicSymbol, s.m_Name) || !IsNativeStruct(s))
            {
                continue;
            }
            const std::string_view k_Kind = s.m_MetaAnnotationTargets != 0 ? "annotation" : "struct";
            CheckTypeDecl(s.m_Name, k_Kind, "struct", s.m_Span, s.m_Doc);
            if (k_NamingValue != LintLevel::Off && !SpanIsInactive(m_MergedInactive, s.m_Span))
            {
                for (const auto& field : s.m_Fields)
                {
                    if (!field.m_PublicSymbol || field.m_PackageOnly || field.m_Name.empty() ||
                        field.m_Name[0] == '_' || field.m_Name[0] == '$')
                    {
                        continue;
                    }
                    if (!IsLowerSnakeCase(field.m_Name))
                    {
                        const Span k_FieldSpan = FindIdentSpan(m_Source, field.m_Span, field.m_Name);
                        Emit(Idiom::ApiNamingValue, k_NamingValue,
                             "public field `" + s.m_Name + "." + field.m_Name + "` must use lower_snake_case",
                             k_FieldSpan.m_Start < k_FieldSpan.m_End ? k_FieldSpan : field.m_Span, field.m_Span,
                             s.m_Span);
                    }
                }
            }
        }

        for (const auto& e : mod.m_Enumerations)
        {
            if (!IsTruePublic(mod, e.m_PublicSymbol, e.m_Name) || !IsNativeEnum(e))
            {
                continue;
            }
            CheckTypeDecl(e.m_Name, "enum", "enum", e.m_Span, e.m_Doc);
            if (k_NamingValue != LintLevel::Off && !SpanIsInactive(m_MergedInactive, e.m_Span))
            {
                for (const auto& v : e.m_Variants)
                {
                    if (v.m_Inactive || v.m_Name.empty() || v.m_Name[0] == '_' || v.m_Name[0] == '$')
                    {
                        continue;
                    }
                    if (!IsLowerSnakeCase(v.m_Name))
                    {
                        const Span k_VarSpan = FindIdentSpan(m_Source, v.m_Span, v.m_Name);
                        Emit(Idiom::ApiNamingValue, k_NamingValue,
                             "public enum variant `" + e.m_Name + "." + v.m_Name + "` must use lower_snake_case",
                             k_VarSpan.m_Start < k_VarSpan.m_End ? k_VarSpan : v.m_Span, v.m_Span, e.m_Span);
                    }
                }
            }
        }

        for (const auto& iface : mod.m_Interfaces)
        {
            if (!IsTruePublic(mod, iface.m_PublicSymbol, iface.m_Name) || iface.m_Poisoned || iface.m_Placeholder)
            {
                continue;
            }
            CheckTypeDecl(iface.m_Name, "interface", "interface", iface.m_Span, iface.m_Doc);
        }

        for (const auto& alias : mod.m_Aliases)
        {
            if (!IsTruePublic(mod, alias.m_PublicSymbol, alias.m_Name) || alias.m_Poisoned || alias.m_Placeholder)
            {
                continue;
            }
            CheckTypeDecl(alias.m_Name, "type alias", "type", alias.m_Span, alias.m_Doc);
        }

        for (const auto& c : mod.m_Constants)
        {
            if (c.m_Poisoned || c.m_Placeholder)
            {
                continue;
            }
            if (IsTruePublic(mod, c.m_PublicSymbol, c.m_Name))
            {
                CheckConstDecl(c.m_Name, "constant", "const", c.m_Span, c.m_Doc);
            }
            if (k_EmptyErrArm != LintLevel::Off && !SpanIsInactive(m_MergedInactive, c.m_Span))
            {
                WalkExprForEmptyErrorArm(c.m_Expr.Get(), c.m_Span);
            }
        }

        for (const auto& g : mod.m_Globals)
        {
            if (g.m_CExtern || g.m_Poisoned)
            {
                continue;
            }
            if (IsTruePublic(mod, g.m_PublicSymbol, g.m_Name))
            {
                CheckConstDecl(g.m_Name, g.m_IsStatic ? "static" : "global", g.m_IsStatic ? "static" : "", g.m_Span,
                               g.m_Doc);
            }
            if (k_EmptyErrArm != LintLevel::Off && !SpanIsInactive(m_MergedInactive, g.m_Span))
            {
                WalkExprForEmptyErrorArm(g.m_Initializer.Get(), g.m_Span);
            }
        }

        for (const auto& f : mod.m_Functions)
        {
            CheckFunctionDecl(f);
            if (k_EmptyErrArm != LintLevel::Off && !f.m_Instance && !f.m_Poisoned && !f.m_PartialBody &&
                !f.m_Placeholder && !SpanIsInactive(m_MergedInactive, f.m_Span))
            {
                WalkStmtForEmptyErrorArm(f.m_Body.Get(), f.m_Span);
            }
        }
    }
};

} // namespace

void CheckApiStandardUnit(const Program& program, const Unit& unit, UnitRules& rules, const SourceIndex& index,
                          const std::unordered_set<const Function*>& conformanceFns,
                          const std::vector<Span>& mergedInactive)
{
    if (rules.m_Policy.m_Generated || !unit.m_Source)
    {
        return;
    }
    ApiStandardChecker checker{program, unit, *unit.m_Source, index, rules, conformanceFns, mergedInactive};
    if (!checker.AnyEnabled())
    {
        return;
    }
    checker.Run();
}

} // namespace Agni
