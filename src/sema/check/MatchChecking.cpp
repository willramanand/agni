#include "sema/CheckerInternal.hpp"
#include "sema/check/CallDefaults.hpp"
#include "sema/inference/NumericPolicy.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
auto NormalizeQualifiedPattern(const std::string& raw, bool& outQualified) -> std::string
{
    outQualified = false;
    if (raw.empty() || raw.front() == '.')
    {
        return raw;
    }
    std::string out = raw;
    size_t pos = 0;
    while ((pos = out.find("::", pos)) != std::string::npos)
    {
        out.replace(pos, 2, ".");
        pos += 1;
        outQualified = true;
    }
    if (!outQualified && out.find('.') != std::string::npos)
    {
        outQualified = true;
    }
    return out;
}

auto ExprHasAwait(const Expr& e) -> bool;

auto StmtHasAwait(const Stmt& st) -> bool
{
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
    {
        if (*e && ExprHasAwait(**e))
        {
            return true;
        }
    }
    for (const auto& inner : st.m_Statements)
    {
        if (inner && StmtHasAwait(*inner))
        {
            return true;
        }
    }
    for (const S* inner : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
    {
        if (*inner && StmtHasAwait(**inner))
        {
            return true;
        }
    }
    return false;
}

auto ArmHasAwait(const MatchArm& arm) -> bool
{
    return (arm.m_Guard && ExprHasAwait(*arm.m_Guard)) || (arm.m_Expr && ExprHasAwait(*arm.m_Expr)) ||
           (arm.m_Body && StmtHasAwait(*arm.m_Body));
}

auto ExprHasAwait(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Await)
    {
        return true;
    }
    for (const auto& a : e.m_Args)
    {
        if (a && ExprHasAwait(*a))
        {
            return true;
        }
    }
    if (e.m_UpdateBase && ExprHasAwait(*e.m_UpdateBase))
    {
        return true;
    }
    for (const auto& arm : e.m_Arms)
    {
        if (arm && ArmHasAwait(*arm))
        {
            return true;
        }
    }
    return false;
}
} // namespace

void Checker::CheckMatchSubpattern(MatchArm& arm, MatchPattern& pat, const Type& expectedType, bool borrowed,
                                   Type::Form refForm, const std::vector<size_t>& path, bool& refutable,
                                   std::vector<std::string>& outBindings)
{
    switch (pat.m_Kind)
    {
    case MatchPattern::Kind::Wildcard:
        if (!borrowed)
        {
            if (expectedType.ContainsLinear())
            {
                FailUnconsumed(m_Program, m_S, expectedType, "a linear value cannot be bound to `_`", pat.m_Span);
                return;
            }
            if (expectedType.ContainsResult())
            {
                FailNonthrowing(m_S, "E0301", "a nested result must be bound and handled or explicitly discarded",
                                pat.m_Span);
                return;
            }
            if (MayNeedDrop(expectedType))
            {
                arm.m_DropPaths.emplace_back(path, expectedType);
            }
        }
        return;
    case MatchPattern::Kind::Binding:
    {
        if (expectedType.Integer() || expectedType.Character() ||
            (expectedType.m_Form == Type::Form::Named && expectedType.m_Name == "bool"))
        {
            bool isConst = false;
            bool inScope = false;
            for (auto it = m_Scopes.ReverseBegin(); it != m_Scopes.ReverseEnd(); ++it)
            {
                if (const auto k_Found = it->find(pat.m_Name); k_Found != it->end())
                {
                    inScope = true;
                    if (&(*it) == &m_Scopes.ModuleScope() && !k_Found->second.m_Mut && k_Found->second.m_Constant &&
                        !k_Found->second.m_Poisoned)
                    {
                        isConst = true;
                    }
                    break;
                }
            }
            if (!inScope)
            {
                if (const auto* sym = FindImportedSymbol(m_Unit, pat.m_Name);
                    sym && sym->m_Kind == Unit::ImportedSymbol::Kind::Constant)
                {
                    isConst = true;
                }
            }
            if (isConst)
            {
                auto expr = MakeExpr();
                expr->m_Kind = Expr::Kind::Name;
                expr->m_Text = pat.m_Name;
                expr->m_Span = pat.m_Span;
                MatchValuePattern vp;
                vp.m_Span = pat.m_Span;
                vp.m_Low = std::move(expr);
                pat.m_Values.clear();
                pat.m_Values.push_back(std::move(vp));
                refutable = true;
                auto ranges = ValidateSubpatternValues(expectedType, pat.m_Values);
                if (Aborted())
                {
                    return;
                }
                if (expectedType.m_Form == Type::Form::Named && expectedType.m_Name == "bool" && ranges.size() == 1 &&
                    ranges[0].m_Low == ranges[0].m_High)
                {
                    pat.m_Kind = MatchPattern::Kind::Bool;
                    pat.m_BoolVal = ranges[0].m_Low != 0;
                    arm.m_FieldTests.push_back({path, {}, expectedType, true, pat.m_BoolVal, pat.m_Span});
                }
                else
                {
                    pat.m_Kind = MatchPattern::Kind::Value;
                    arm.m_FieldTests.push_back({path, std::move(ranges), expectedType, false, false, pat.m_Span});
                }
                return;
            }
        }
        const Type k_BindingType = borrowed ? Type::Compose(refForm, expectedType) : expectedType;
        ChargeValueResults(m_Program, m_S, k_BindingType, pat.m_Span);
        if (Aborted())
        {
            return;
        }
        outBindings.push_back(pat.m_Name);
        arm.m_FieldPaths.push_back(path);
        arm.m_Types.push_back(k_BindingType);
        arm.m_Symbols.push_back(m_Symbols.Bind(pat.m_Name, k_BindingType, false, pat.m_Span));
        return;
    }
    case MatchPattern::Kind::Bool:
        if (expectedType != Type{"bool"})
        {
            FailNonthrowing(m_S, "E0102", "boolean pattern cannot match a '" + DisplayType(expectedType) + "' value",
                            pat.m_Span);
            return;
        }
        refutable = true;
        arm.m_FieldTests.push_back({path, {}, expectedType, true, pat.m_BoolVal, pat.m_Span});
        return;
    case MatchPattern::Kind::Value:
    {
        refutable = true;
        auto ranges = ValidateSubpatternValues(expectedType, pat.m_Values);
        if (Aborted())
        {
            return;
        }
        arm.m_FieldTests.push_back({path, std::move(ranges), expectedType, false, false, pat.m_Span});
        return;
    }
    case MatchPattern::Kind::Tuple:
    {
        const Structure* tup = TupleStructure(m_Program, expectedType);
        if (!tup)
        {
            FailNonthrowing(m_S, "E0102", "tuple pattern requires a tuple value, found " + DisplayType(expectedType),
                            pat.m_Span);
            return;
        }
        const bool k_ArityOk =
            pat.m_Rest ? (tup->m_Fields.size() >= pat.m_Arity) : (tup->m_Fields.size() == pat.m_Arity);
        if (!k_ArityOk)
        {
            FailNonthrowing(m_S, "E0102",
                            "tuple pattern has " + std::to_string(pat.m_Arity) +
                                (pat.m_Rest ? "+ elements" : " elements") + ", but the tuple has " +
                                std::to_string(tup->m_Fields.size()),
                            pat.m_Span);
            return;
        }
        std::vector<bool> listed(tup->m_Fields.size(), false);
        for (const auto& entry : pat.m_Entries)
        {
            const size_t k_Idx = std::stoul(entry.m_Key);
            listed[k_Idx] = true;
            auto nextPath = path;
            nextPath.push_back(k_Idx);
            CheckMatchSubpattern(arm, *entry.m_Sub, tup->m_Fields[k_Idx].m_Type, borrowed, refForm, nextPath, refutable,
                                 outBindings);
            if (Aborted())
            {
                return;
            }
        }
        for (size_t i = 0; i < tup->m_Fields.size() && !borrowed; ++i)
        {
            if (listed[i])
            {
                continue;
            }
            const auto& f = tup->m_Fields[i];
            if (f.m_Type.ContainsLinear())
            {
                FailUnconsumed(m_Program, m_S, f.m_Type, "`..` cannot drop a linear tuple element; bind it",
                               pat.m_Span);
                return;
            }
            if (f.m_Type.ContainsResult())
            {
                FailNonthrowing(m_S, "E0301", "`..` cannot drop a tuple element holding a result; bind it", pat.m_Span);
                return;
            }
            if (MayNeedDrop(f.m_Type))
            {
                auto dropPath = path;
                dropPath.push_back(i);
                arm.m_DropPaths.emplace_back(std::move(dropPath), f.m_Type);
            }
        }
        return;
    }
    case MatchPattern::Kind::Struct:
    {
        const auto k_Found =
            expectedType.m_Form == Type::Form::Named && expectedType.m_Traits && !expectedType.m_Traits->m_Enumeration
                ? m_Program.m_Structures->find(expectedType.m_Name)
                : m_Program.m_Structures->end();
        if (k_Found == m_Program.m_Structures->end() || k_Found->second->m_Tuple)
        {
            FailNonthrowing(m_S, "E0102", "struct pattern requires a struct value, found " + DisplayType(expectedType),
                            pat.m_Span);
            return;
        }
        const Structure& structure = *k_Found->second;
        if (pat.m_StructType)
        {
            const Structure& base = structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
            if (const auto k_Info = FindDeprecation(base.m_Annotations))
            {
                EmitDeprecationWarning(m_Program, m_Unit, m_S, pat.m_Span, base.m_Name, *k_Info, &base);
            }
        }
        if (pat.m_StructType)
        {
            std::string_view written = pat.m_StructType->m_Name.Str();
            if (const auto k_Cut = written.find_last_of(":."); k_Cut != std::string_view::npos)
            {
                written.remove_prefix(k_Cut + 1);
            }
            bool same = written == structure.m_Name;
            if (same && pat.m_StructType->m_Args)
            {
                const Type k_Resolved = ResolveLocalType(m_Program, m_Unit, m_Scopes, *pat.m_StructType, pat.m_Span);
                if (Aborted())
                {
                    return;
                }
                same = k_Resolved.m_Name == expectedType.m_Name;
            }
            if (!same)
            {
                FailNonthrowing(m_S, "E0102",
                                "this pattern matches '" + pat.m_StructType->m_Name.Str() + "', but the value is " +
                                    DisplayType(expectedType),
                                pat.m_Span);
                return;
            }
        }
        const bool k_Foreign = structure.m_ModuleName != m_Module.m_Name;
        if (!borrowed && k_Foreign && (structure.m_Linear || expectedType.m_Traits->m_LinearRoot))
        {
            FailForeignDestructure(m_Program, m_S, expectedType,
                                   "a linear struct can be destructured only in its defining module", pat.m_Span);
            return;
        }
        if (!borrowed && k_Foreign && structure.HasDestructor())
        {
            FailNonthrowing(m_S, "E0206",
                            "destructuring '" + structure.m_Name +
                                "' would skip its destructor; only its defining module may",
                            pat.m_Span);
            return;
        }
        std::vector<bool> listed(structure.m_Fields.size(), false);
        for (const auto& entry : pat.m_Entries)
        {
            const auto k_It = std::ranges::find_if(structure.m_Fields,
                                                   [&](const Field& f)
                                                   {
                                                       return f.m_Name == entry.m_Key;
                                                   });
            if (k_It == structure.m_Fields.end())
            {
                FailNonthrowing(m_S, "E0102", "struct '" + structure.m_Name + "' has no field '" + entry.m_Key + '\'',
                                entry.m_Span);
                return;
            }
            const size_t k_Idx = static_cast<size_t>(k_It - structure.m_Fields.begin());
            if (k_Foreign && (!k_It->m_PublicSymbol || PackageHidden(m_Program, m_Unit, *k_It, structure.m_ModuleName)))
            {
                FailNonthrowing(m_S, "E0111",
                                "field '" + entry.m_Key + "' is private to module " + structure.m_ModuleName,
                                entry.m_Span);
                return;
            }
            if (listed[k_Idx])
            {
                FailNonthrowing(m_S, "E0102", "field '" + entry.m_Key + "' is listed twice", entry.m_Span);
                return;
            }
            WarnFieldDeprecated(m_Program, m_Unit, m_S, structure, k_Idx, entry.m_Span);
            if (entry.m_Sub->m_Kind != MatchPattern::Kind::Binding || entry.m_Sub->m_Name != entry.m_Key)
            {
                if (const auto* owner = FindUnitByModule(m_Program, structure.m_ModuleName))
                {
                    IndexLink(m_Program, m_S, entry.m_Span, Describe(*owner, structure, *k_It));
                }
            }
            listed[k_Idx] = true;
            auto nextPath = path;
            nextPath.push_back(k_Idx);
            CheckMatchSubpattern(arm, *entry.m_Sub, k_It->m_Type, borrowed, refForm, nextPath, refutable, outBindings);
            if (Aborted())
            {
                return;
            }
        }
        for (size_t i = 0; i < structure.m_Fields.size(); ++i)
        {
            if (listed[i])
            {
                continue;
            }
            const auto& f = structure.m_Fields[i];
            if (!pat.m_Rest)
            {
                FailNonthrowing(m_S, "E0102",
                                "the pattern does not list field '" + f.m_Name + "' of '" + structure.m_Name +
                                    "'; bind it or end with `..`",
                                pat.m_Span);
                return;
            }
            if (!borrowed && f.m_Type.ContainsLinear())
            {
                FailUnconsumed(m_Program, m_S, f.m_Type, "`..` cannot drop the linear field; bind it", pat.m_Span);
                return;
            }
            if (!borrowed && f.m_Type.ContainsResult())
            {
                FailNonthrowing(m_S, "E0301", "`..` cannot drop a field holding a result; bind it", pat.m_Span);
                return;
            }
            if (!borrowed && MayNeedDrop(f.m_Type))
            {
                auto dropPath = path;
                dropPath.push_back(i);
                arm.m_DropPaths.emplace_back(std::move(dropPath), f.m_Type);
            }
        }
        return;
    }
    case MatchPattern::Kind::Variant:
        CheckVariantSubpattern(arm, pat, expectedType, borrowed, refForm, path, refutable, outBindings);
        return;
    }
}
// A variant sub-pattern (`.v`, `.v { f: p }`, `ok(p)`, `err(p)`): a tag test at `path`, then
// its payload fields as sub-patterns below `path + [match_variant_step | v, field]`. The
// rules of a variant arm apply (result form, destructor E0206, omitted payload fields).
void Checker::CheckVariantSubpattern(MatchArm& arm, MatchPattern& pat, const Type& expectedType, bool borrowed,
                                     Type::Form refForm, const std::vector<size_t>& path, bool& refutable,
                                     std::vector<std::string>& outBindings)
{
    bool qualified = false;
    const std::string k_Norm = NormalizeQualifiedPattern(pat.m_Name, qualified);
    if (qualified && m_Module.m_LanguageMode != LanguageMode::Beta2026)
    {
        FailNonthrowing(m_S, "E0102", "result patterns use ok(...) / err(...); enum patterns use .variant", pat.m_Span);
        return;
    }
    const bool k_Positional = !qualified && pat.m_Name.front() != '.';
    const std::string k_Written = k_Positional ? '.' + pat.m_Name : k_Norm;
    const auto k_Tail = [&]() -> std::string
    {
        const auto k_Dot = k_Written.find_last_of('.');
        return k_Dot == std::string::npos ? k_Written : k_Written.substr(k_Dot + 1);
    };
    refutable = true;
    if (const auto* d = DistinctStructure(m_Program, expectedType); d && d->m_CEnum)
    {
        // An open c enum element matches its raw value (a `_` arm stays required: E0310).
        const auto [k_Owner, k_Member] = CEnumMember(k_Written, expectedType);
        if (qualified && k_Owner && k_Owner != d)
        {
            FailNonthrowing(m_S, "E0102",
                            "this pattern matches c enum '" + k_Owner->m_Name + "', but the value is " +
                                DisplayType(expectedType),
                            pat.m_Span);
            return;
        }
        if (!k_Member || k_Positional || !pat.m_Entries.empty())
        {
            FailNonthrowing(m_S, "E0100", "c enum '" + d->m_Name + "' has no constant '" + k_Tail() + "'", pat.m_Span);
            return;
        }
        pat.m_Values.clear();
        MatchValuePattern value;
        value.m_Span = pat.m_Span;
        value.m_Low = CEnumLiteral(*k_Member, pat.m_Span);
        pat.m_Values.push_back(std::move(value));
        auto ranges = ValidateSubpatternValues(d->m_Fields[0].m_Type, pat.m_Values);
        if (Aborted())
        {
            return;
        }
        arm.m_FieldTests.push_back({path, std::move(ranges), d->m_Fields[0].m_Type, false, false, pat.m_Span});
        return;
    }
    if (qualified && pat.m_Entries.empty() &&
        (expectedType.Integer() || expectedType.Character() ||
         (expectedType.m_Form == Type::Form::Named && expectedType.m_Name == "bool")))
    {
        auto expr = MakeExpr();
        expr->m_Kind = Expr::Kind::Name;
        expr->m_Text = k_Norm;
        expr->m_Span = pat.m_Span;
        expr->m_ModuleSegments = static_cast<size_t>(std::ranges::count(k_Norm, '.'));
        expr->m_TypeLevelPath = m_Module.m_LanguageMode == LanguageMode::Beta2026 && expr->m_ModuleSegments > 0;
        pat.m_Values.clear();
        MatchValuePattern value;
        value.m_Span = pat.m_Span;
        value.m_Low = std::move(expr);
        pat.m_Values.push_back(std::move(value));
        auto ranges = ValidateSubpatternValues(expectedType, pat.m_Values);
        if (Aborted())
        {
            return;
        }
        if (expectedType.m_Form == Type::Form::Named && expectedType.m_Name == "bool" && ranges.size() == 1 &&
            ranges[0].m_Low == ranges[0].m_High)
        {
            pat.m_Kind = MatchPattern::Kind::Bool;
            pat.m_BoolVal = ranges[0].m_Low != 0;
            arm.m_FieldTests.push_back({path, {}, expectedType, true, pat.m_BoolVal, pat.m_Span});
        }
        else
        {
            pat.m_Kind = MatchPattern::Kind::Value;
            arm.m_FieldTests.push_back({path, std::move(ranges), expectedType, false, false, pat.m_Span});
        }
        return;
    }
    if (!expectedType.m_Traits || !expectedType.m_Traits->m_Enumeration || expectedType.m_Form == Type::Form::Optional)
    {
        // FR-394/324: disambiguate qualified struct pattern `mod::Struct { x, .. }` parsed as Variant.
        if (qualified && !k_Positional && expectedType.m_Form == Type::Form::Named && m_Program.m_Structures &&
            m_Program.m_Structures->contains(expectedType.m_Name) &&
            (!expectedType.m_Traits || !expectedType.m_Traits->m_Enumeration))
        {
            const auto* st = m_Program.m_Structures->at(expectedType.m_Name);
            if (st && !st->m_Tuple && !st->m_CEnum)
            {
                const Type k_Resolved = ResolveLocalType(m_Program, m_Unit, m_Scopes, Type{k_Norm}, pat.m_Span);
                if (Aborted())
                {
                    return;
                }
                const auto k_ResolvedIt = m_Program.m_Structures->find(k_Resolved.m_Name);
                const bool k_SameStruct =
                    k_ResolvedIt != m_Program.m_Structures->end() &&
                    (k_ResolvedIt->second == st || (st->m_InstanceOf && k_ResolvedIt->second == st->m_InstanceOf));
                if (!k_SameStruct)
                {
                    FailNonthrowing(m_S, "E0102",
                                    "this pattern matches '" + k_Norm + "', but the value is " +
                                        DisplayType(expectedType),
                                    pat.m_Span);
                    return;
                }
                pat.m_Kind = MatchPattern::Kind::Struct;
                pat.m_StructType = k_Resolved;
                pat.m_Name.clear();
                CheckMatchSubpattern(arm, pat, expectedType, borrowed, refForm, path, refutable, outBindings);
                return;
            }
        }
        FailNonthrowing(m_S, "E0102",
                        "variant pattern '" + k_Tail() + "' requires an enum value, found " + DisplayType(expectedType),
                        pat.m_Span);
        return;
    }
    if ((expectedType.m_Form == Type::Form::Result) != k_Positional)
    {
        FailNonthrowing(m_S, "E0102",
                        m_Module.m_LanguageMode == LanguageMode::Beta2026
                            ? "result patterns use ok(...) / err(...); enum patterns use Enum::variant or .variant"
                            : "result patterns use ok(...) / err(...); enum patterns use .variant",
                        pat.m_Span);
        return;
    }
    const auto k_Variant = VariantNamed(k_Written, pat.m_Span, expectedType);
    if (Aborted())
    {
        return;
    }
    if (!k_Variant)
    {
        FailNonthrowing(m_S, "E0100", "unknown enum variant '" + k_Tail() + "'", pat.m_Span);
        return;
    }
    const Enumeration& enumeration = *k_Variant->first;
    if (qualified && m_Program.m_Enumerations->at(expectedType.m_Name) != &enumeration)
    {
        FailNonthrowing(m_S, "E0102",
                        "this pattern matches '" + enumeration.m_Name + "', but the value is " +
                            DisplayType(expectedType),
                        pat.m_Span);
        return;
    }
    const size_t k_Index = k_Variant->second;
    WarnVariantDeprecated(m_Program, m_Unit, m_S, enumeration, k_Index, pat.m_Span);
    m_Links.IndexVariant(k_Written, pat.m_Span, enumeration, k_Index);
    if (qualified)
    {
        pat.m_Name = '.' + k_Tail();
    }
    if (!borrowed && enumeration.HasDestructor())
    {
        FailNonthrowing(m_S, "E0206",
                        "cannot match '" + enumeration.m_Name +
                            "' by value: it has a custom destructor (match a borrow instead)",
                        pat.m_Span);
        return;
    }
    const auto& payload = enumeration.m_Variants[k_Index].m_Fields;
    if (k_Positional && pat.m_Entries.size() != payload.size())
    {
        FailNonthrowing(m_S, "E0102", "result pattern payload count does not match its variant", pat.m_Span);
        return;
    }
    arm.m_FieldTests.push_back({path, {}, expectedType, false, false, pat.m_Span, true, k_Index});
    std::vector<bool> listed(payload.size(), false);
    for (const auto& entry : pat.m_Entries)
    {
        const auto [k_Field, k_At] = VariantField(enumeration, k_Index, entry.m_Key, entry.m_Span);
        if (Aborted() || !k_Field)
        {
            return;
        }
        if (listed[k_At])
        {
            FailNonthrowing(m_S, "E0101", "duplicate payload field in match pattern", entry.m_Span);
            return;
        }
        listed[k_At] = true;
        auto nextPath = path;
        nextPath.push_back(MatchArm::k_MatchVariantStep | k_Index);
        nextPath.push_back(k_At);
        CheckMatchSubpattern(arm, *entry.m_Sub, k_Field->m_Type, borrowed, refForm, nextPath, refutable, outBindings);
        if (Aborted())
        {
            return;
        }
    }
    for (size_t i = 0; i < payload.size() && !borrowed; ++i)
    {
        if (listed[i])
        {
            continue;
        }
        if (payload[i].m_Type.ContainsResult())
        {
            FailNonthrowing(m_S, "E0301", "a result-bearing payload field cannot be omitted from a match pattern",
                            pat.m_Span);
            return;
        }
        if (payload[i].m_Type.ContainsLinear())
        {
            FailUnconsumed(m_Program, m_S, payload[i].m_Type,
                           "a linear payload field cannot be omitted from a match pattern", pat.m_Span);
            return;
        }
        if (MayNeedDrop(payload[i].m_Type))
        {
            auto dropPath = path;
            dropPath.push_back(MatchArm::k_MatchVariantStep | k_Index);
            dropPath.push_back(i);
            arm.m_DropPaths.emplace_back(std::move(dropPath), payload[i].m_Type);
        }
    }
}
namespace
{

template <typename IsNeverFn, typename HintFn>
auto ScanArmPeerType(const std::vector<AstPtr<MatchArm>>& arms, bool skipWithBindings, IsNeverFn&& isNever,
                     HintFn&& hintFn, bool& aborted) -> std::optional<Type>
{
    bool allNumeric = true;
    bool anyFloat = false;
    std::optional<Type> shareCandidate;
    for (const auto& arm : arms)
    {
        if (!arm || arm->m_Terminates || !arm->m_Expr)
        {
            continue;
        }
        if (skipWithBindings && (!arm->m_Bindings.empty() || arm->m_Pattern || !arm->m_PayloadPatterns.empty()))
        {
            allNumeric = false;
            continue;
        }
        if (arm->m_Body && arm->m_Body->m_Kind == Stmt::Kind::Block)
        {
            const bool k_HasLocalBinding = std::ranges::any_of(arm->m_Body->m_Statements,
                                                               [](const auto& st)
                                                               {
                                                                   return st && st->m_Kind == Stmt::Kind::Binding;
                                                               });
            if (k_HasLocalBinding)
            {
                allNumeric = false;
                continue;
            }
        }
        if (const auto k_Cat = LiteralCategory(*arm->m_Expr))
        {
            if (*k_Cat == NumericCategory::Float)
            {
                anyFloat = true;
            }
            continue;
        }
        allNumeric = false;
        if (IsDeferrableInferenceExpr(*arm->m_Expr))
        {
            continue;
        }
        if (isNever(arm->m_Expr))
        {
            if (aborted)
            {
                return std::nullopt;
            }
            continue;
        }
        if (aborted)
        {
            return std::nullopt;
        }
        auto h = hintFn(arm->m_Expr);
        if (aborted)
        {
            return std::nullopt;
        }
        if (h && h->m_Name != "void" && h->m_Name != "never")
        {
            if (shareCandidate)
            {
                if (h->m_Form == Type::Form::SharedReference && h->InterfaceReference() &&
                    !h->ShareQualifiedInterfaceRef() && !h->m_Element->FnInterface() &&
                    h->m_Element->m_Name == shareCandidate->m_Element->m_Name)
                {
                    return h;
                }
                continue;
            }
            if (h->ShareQualifiedInterfaceRef())
            {
                shareCandidate = h;
                continue;
            }
            return h;
        }
    }
    if (shareCandidate)
    {
        return shareCandidate;
    }
    if (allNumeric && anyFloat)
    {
        return DefaultFloatType();
    }
    return std::nullopt;
}

} // namespace

auto Checker::IsNeverArmCall(const E& expr, bool& aborted) -> bool
{
    if (!expr || expr->m_Kind != Expr::Kind::Call || expr->m_Text.empty() || expr->m_ContextualCall ||
        m_Scopes.HasLocalRoot(expr->m_Text))
    {
        return false;
    }
    if (FindVendorRow(*expr) || FindFastMathRole(*expr) || CharFromU32(*expr) || IntStatic(*expr) ||
        SimdStatic(*expr) || DistinctConversionType(*expr) || MemoryIntrinsicName(expr->m_Text) ||
        RetypePrimitive(*expr) || RawViewCall(*expr) || PayloadlessVariantReceiver(*expr) ||
        ImportedConstantReceiver(*expr) || ConstantReceiver(expr->m_Text) || StaticEqCandidate(expr))
    {
        aborted = Aborted();
        return false;
    }
    if (Aborted())
    {
        aborted = true;
        return false;
    }
    const Function* callee = FindFunction(expr->m_Text, expr->m_Span);
    aborted = Aborted();
    return !aborted && callee && callee->m_NeverResult;
}

void Checker::CheckStructMatch(Expr& e, const Type& type, bool borrowed, const std::optional<Type>& expected,
                               bool statementContext)
{
    bool covered = false; // an irrefutable arm seen: later arms are unreachable (E0311)
    bool allReturn = true;
    std::optional<Type> common = expected;
    if (!common && !statementContext && m_Module.m_LanguageMode == LanguageMode::Beta2026)
    {
        bool aborted = false;
        common = ScanArmPeerType(
            e.m_Arms, true,
            [&](const E& expr)
            {
                return IsNeverArmCall(expr, aborted);
            },
            [&](const E& expr)
            {
                const PeerHintScope k_Scope(m_InferHint);
                auto h = Hint(expr);
                aborted = Aborted();
                return h;
            },
            aborted);
        if (aborted)
        {
            return;
        }
    }
    const Type::Form k_RefForm = e.m_Args[0]->m_Type.m_Form;
    const Exhaustive::Space k_Space(m_Program);
    std::vector<Exhaustive::Row> rows; // unguarded arms, for E0310
    for (auto& arm : e.m_Arms)
    {
        if (covered)
        {
            FailNonthrowing(m_S, "E0311", "a match arm after an exhaustive pattern is unreachable", arm->m_Span);
            return;
        }
        m_Scopes.Push();
        const struct ScopePop
        {
            decltype(m_Scopes)& m_S;
            ~ScopePop()
            {
                m_S.Pop();
            }
        } k_ArmScope{m_Scopes};
        arm->m_FieldPaths.clear();
        arm->m_FieldTests.clear();
        arm->m_DropPaths.clear();
        arm->m_Symbols.clear();
        arm->m_Types.clear();
        if (arm->m_Wildcard)
        {
            if (!borrowed)
            {
                if (type.ContainsResult())
                {
                    FailNonthrowing(m_S, "E0301", "a catch-all cannot silently discard a result; bind and handle it",
                                    arm->m_Span);
                    return;
                }
                else if (type.ContainsLinear())
                {
                    FailUnconsumed(m_Program, m_S, type, "a catch-all cannot drop a linear value; bind it",
                                   arm->m_Span);
                    return;
                }
            }
            if (!arm->m_Guard)
            {
                covered = true;
                rows.push_back({Exhaustive::Pat{}});
            }
        }
        else if (arm->m_IsStructPattern && arm->m_Pattern)
        {
            bool refutable = false;
            std::vector<std::string> leafBindings;
            CheckMatchSubpattern(*arm, *arm->m_Pattern, type, borrowed, k_RefForm, {}, refutable, leafBindings);
            if (Aborted())
            {
                return;
            }
            arm->m_Bindings = std::move(leafBindings);
            if (!arm->m_Guard)
            {
                covered = covered || !refutable;
                rows.push_back({k_Space.Lower(*arm->m_Pattern, type)});
            }
        }
        else if (!arm->m_Variant.empty() && !arm->m_Positional && !arm->m_Variant.starts_with('.') &&
                 (arm->m_Variant.find('.') != std::string::npos || arm->m_Variant.find("::") != std::string::npos) &&
                 arm->m_Span.m_Start < arm->m_Span.m_End && arm->m_Span.m_End <= m_S.m_Text.size() &&
                 [&]
                 {
                     const std::string_view k_Src(m_S.m_Text.data() + arm->m_Span.m_Start,
                                                  arm->m_Span.m_End - arm->m_Span.m_Start);
                     const size_t k_Arrow = k_Src.find("=>");
                     const size_t k_Brace = k_Src.find('{');
                     return k_Brace != std::string_view::npos &&
                            (k_Arrow == std::string_view::npos || k_Brace < k_Arrow);
                 }())
        {
            // FR-394/324: qualified struct pattern `mod::Struct { x, .. }` parsed as a variant arm.
            bool qualified = false;
            const std::string k_Norm = NormalizeQualifiedPattern(arm->m_Variant, qualified);
            const Type k_Resolved = ResolveLocalType(m_Program, m_Unit, m_Scopes, Type{k_Norm}, arm->m_Span);
            if (Aborted())
            {
                return;
            }
            const auto k_ExpectedIt = m_Program.m_Structures->find(type.m_Name);
            const auto k_ResolvedIt = m_Program.m_Structures->find(k_Resolved.m_Name);
            if (k_ExpectedIt == m_Program.m_Structures->end() || k_ResolvedIt == m_Program.m_Structures->end() ||
                (k_ResolvedIt->second != k_ExpectedIt->second &&
                 (!k_ExpectedIt->second->m_InstanceOf || k_ResolvedIt->second != k_ExpectedIt->second->m_InstanceOf)))
            {
                FailNonthrowing(m_S, "E0102",
                                "this pattern matches '" + k_Norm + "', but the value is " + DisplayType(type),
                                arm->m_Span);
                return;
            }
            auto pat = std::make_shared<MatchPattern>();
            pat->m_Kind = MatchPattern::Kind::Struct;
            pat->m_Span = arm->m_Span;
            pat->m_StructType = k_Resolved;
            for (size_t i = 0; i < arm->m_Fields.size(); ++i)
            {
                MatchPattern::Entry entry;
                entry.m_Key = arm->m_Fields[i];
                entry.m_Span = arm->m_Span;
                if (i < arm->m_PayloadPatterns.size() && arm->m_PayloadPatterns[i])
                {
                    entry.m_Sub = arm->m_PayloadPatterns[i];
                }
                else
                {
                    auto sub = std::make_shared<MatchPattern>();
                    const std::string k_Bound =
                        (i < arm->m_Bindings.size() && !arm->m_Bindings[i].empty()) ? arm->m_Bindings[i] : entry.m_Key;
                    if (k_Bound == "_")
                    {
                        sub->m_Kind = MatchPattern::Kind::Wildcard;
                    }
                    else
                    {
                        sub->m_Kind = MatchPattern::Kind::Binding;
                        sub->m_Name = k_Bound;
                    }
                    sub->m_Span = arm->m_Span;
                    entry.m_Sub = std::move(sub);
                }
                pat->m_Entries.push_back(std::move(entry));
            }
            if (arm->m_Span.m_Start < arm->m_Span.m_End && arm->m_Span.m_End <= m_S.m_Text.size())
            {
                const std::string_view k_Src(m_S.m_Text.data() + arm->m_Span.m_Start,
                                             arm->m_Span.m_End - arm->m_Span.m_Start);
                const size_t k_Open = k_Src.find('{');
                if (k_Open != std::string_view::npos)
                {
                    size_t depth = 1;
                    for (size_t j = k_Open + 1; j < k_Src.size(); ++j)
                    {
                        const char k_Ch = k_Src[j];
                        if (k_Ch == '"' || k_Ch == '\'')
                        {
                            const char k_Quote = k_Ch;
                            for (++j; j < k_Src.size(); ++j)
                            {
                                if (k_Src[j] == '\\' && j + 1 < k_Src.size())
                                {
                                    ++j;
                                }
                                else if (k_Src[j] == k_Quote)
                                {
                                    break;
                                }
                            }
                            continue;
                        }
                        if (depth == 1 && k_Ch == '.' && j + 1 < k_Src.size() && k_Src[j + 1] == '.' &&
                            (j + 2 >= k_Src.size() || (k_Src[j + 2] != '.' && k_Src[j + 2] != '=')))
                        {
                            pat->m_Rest = true;
                            break;
                        }
                        if (k_Ch == '{' || k_Ch == '(' || k_Ch == '[')
                        {
                            ++depth;
                        }
                        else if (k_Ch == '}' || k_Ch == ')' || k_Ch == ']')
                        {
                            if (--depth == 0)
                            {
                                break;
                            }
                        }
                    }
                }
            }
            arm->m_Variant.clear();
            arm->m_IsStructPattern = true;
            arm->m_Pattern = std::move(pat);
            bool refutable = false;
            std::vector<std::string> leafBindings;
            CheckMatchSubpattern(*arm, *arm->m_Pattern, type, borrowed, k_RefForm, {}, refutable, leafBindings);
            if (Aborted())
            {
                return;
            }
            arm->m_Bindings = std::move(leafBindings);
            if (!arm->m_Guard)
            {
                covered = covered || !refutable;
                rows.push_back({k_Space.Lower(*arm->m_Pattern, type)});
            }
        }
        else
        {
            FailNonthrowing(m_S, "E0102", "a " + DisplayType(type) + " match expects a tuple, struct, or `_` pattern",
                            arm->m_Span);
            return;
        }
        MatchGuard(*arm);
        if (Aborted())
        {
            return;
        }
        MatchArmBody(*arm, common, statementContext, allReturn, e.m_Text == "if let");
        if (Aborted())
        {
            return;
        }
    }
    if (!covered)
    {
        if (const auto k_Witness = k_Space.Missing(rows, std::span(&type, 1)))
        {
            FailNonthrowing(m_S, "E0310",
                            "match on '" + DisplayType(type) + "' is not exhaustive (missing `" + k_Witness->front() +
                                "`); add the missing arm or a `_` arm",
                            e.m_Span);
            return;
        }
    }
    e.m_Type = common.value_or(Type{"void"});
    e.m_Terminates = allReturn;
}
// D1107: `if c { a } else { b }` (parser if_expression, text "if") is a value match on the
// bool c: the then arm matches 1 (true), the else arm is the catch-all. Arms follow the value
// match rules (match_arm_body): one common type, `never` / leaving arms join any type.
void Checker::CheckIfExpression(Expr& e, const std::optional<Type>& expected)
{
    e.m_StatementMatch = false;
    Expression(e.m_Args[0], Type{"bool"});
    if (Aborted())
    {
        return;
    }
    if (e.m_Args[0]->m_Type != Type{"bool"})
    {
        FailNonthrowing(m_S, "E0102",
                        "an `if` condition must be 'bool', found '" + DisplayType(e.m_Args[0]->m_Type) + "'",
                        e.m_Args[0]->m_Span);
        return;
    }
    auto& then = *e.m_Arms[0];
    then.m_Values.clear(); // a generic instance re-checks a clone that has it
    {
        MatchArm::ValuePattern truth;
        truth.m_Span = then.m_Span;
        truth.m_Low = MakeExpr();
        truth.m_Low->m_Kind = Expr::Kind::Integer;
        truth.m_Low->m_Text = "1";
        truth.m_Low->m_Span = then.m_Span;
        truth.m_Low->m_Type = Type{"bool"};
        truth.m_Low->m_Constant = Wide{1};
        then.m_Values.push_back(std::move(truth));
    }
    bool allReturn = true;
    std::optional<Type> common = expected;
    if (!common && m_Module.m_LanguageMode == LanguageMode::Beta2026)
    {
        bool aborted = false;
        common = ScanArmPeerType(
            e.m_Arms, false,
            [&](const E& expr)
            {
                return IsNeverArmCall(expr, aborted);
            },
            [&](const E& expr)
            {
                const PeerHintScope k_Scope(m_InferHint);
                auto h = Hint(expr);
                aborted = Aborted();
                return h;
            },
            aborted);
        if (aborted)
        {
            return;
        }
    }
    const bool k_OuterForm = std::exchange(m_IfStatementFormNeeded, false);
    const size_t k_Forms = m_StatementForms.size();
    for (auto& arm : e.m_Arms)
    {
        m_Scopes.Push();
        MatchArmBody(*arm, common, false, allReturn, true);
        m_Scopes.Pop();
        if (Aborted())
        {
            m_IfStatementFormNeeded = k_OuterForm;
            return;
        }
    }
    // An arm whose value is a statement-form `if` (`else if ..`), or an `if` whose arms all
    // leave (`else if b { return 1; } else { return 2; }`), makes this one take it too.
    const bool k_Nested = std::ranges::any_of(
        e.m_Arms,
        [&](const auto& arm)
        {
            return arm->m_Expr && ((IfForm(*arm->m_Expr) && arm->m_Expr->m_Terminates) ||
                                   std::find(m_StatementForms.begin() + static_cast<std::ptrdiff_t>(k_Forms),
                                             m_StatementForms.end(), arm->m_Expr.Get()) != m_StatementForms.end());
        });
    IfArmsDone(e, common, allReturn, std::exchange(m_IfStatementFormNeeded, k_OuterForm) || k_Nested);
}
// The end of an `if` expression's check: its type, and its statement form if it needs one.
void Checker::IfArmsDone(Expr& e, const std::optional<Type>& common, bool allReturn, bool form)
{
    if (allReturn && !common)
    {
        // D1119: no arm gives a value and none is expected, so the `if` has no type.
        FailNonthrowing(m_S, "E0102",
                        "every arm of this `if` expression leaves (`return` / `break` / a panic), so "
                        "it has no value; write it as an `if (..) { .. } else { .. }` statement",
                        e.m_Span);
        return;
    }
    e.m_Type = common.value_or(Type{"void"});
    e.m_Terminates = allReturn;
    if (form)
    {
        m_StatementForms.push_back(&e);
    }
}
// D1120: `if let name = optional { a } else { b }` (parser if_expression: text "if let",
// the then arm's one binding and no pattern) binds the payload like the `if let`
// statement (spec l.263: a borrowed scrutinee binds `&T` / `&mut T`). Inline unless an arm
// needs statement form (or it is a `$guard` binding).
auto Checker::IfLetName(const Expr& e) -> bool
{
    if (e.m_Kind != Expr::Kind::Match || e.m_Text != "if let" || e.m_Arms.size() != 2)
    {
        return false;
    }
    const auto& then = *e.m_Arms[0];
    return then.m_Bindings.size() == 1 && !then.m_Pattern && !then.m_IsStructPattern && then.m_Variant.empty() &&
           then.m_Values.empty() && !then.m_Wildcard;
}
void Checker::CheckIfLetName(Expr& e, const std::optional<Type>& expected)
{
    e.m_StatementMatch = false;
    const bool k_IsGuard = e.m_Arms[0]->m_Bindings[0] == "$guard";
    if (k_IsGuard && expected)
    {
        auto hint = Hint(e.m_Args[0]);
        if (Aborted())
        {
            return;
        }
        const bool k_NeedsContext = !hint || e.m_Args[0]->m_Kind == Expr::Kind::Null || TypeMentionsParameter(*hint);
        if (k_NeedsContext)
        {
            const std::optional<Type> k_ExpectedScrutinee = Type::Compose(Type::Form::Optional, *expected);
            Expression(e.m_Args[0], k_ExpectedScrutinee);
        }
        else
        {
            Expression(e.m_Args[0]);
        }
    }
    else
    {
        Expression(e.m_Args[0]);
    }
    if (Aborted())
    {
        return;
    }
    if (k_IsGuard && e.m_Args[0]->m_Kind == Expr::Kind::Present && !e.m_Args[0]->m_Args.empty())
    {
        FailNonthrowing(m_S, "E0102",
                        "null-default guard left operand must be optional, found '" +
                            DisplayType(e.m_Args[0]->m_Args[0]->m_Type) + "'",
                        e.m_Args[0]->m_Span);
        return;
    }
    const auto& scrutinee = e.m_Args[0]->m_Type;
    const bool k_Borrowed = !k_IsGuard && scrutinee.Reference() && scrutinee.m_Element->m_Form == Type::Form::Optional;
    if (scrutinee.m_Form != Type::Form::Optional && !k_Borrowed)
    {
        FailNonthrowing(m_S, "E0102",
                        k_IsGuard
                            ? "null-default guard left operand must be optional, found '" + DisplayType(scrutinee) + "'"
                            : "`if let " + e.m_Arms[0]->m_Bindings[0] +
                                  " = ..` requires an optional scrutinee, found '" + DisplayType(scrutinee) + "'",
                        e.m_Args[0]->m_Span);
        return;
    }
    const Type k_Payload =
        k_Borrowed ? Type::Compose(scrutinee.m_Form, *scrutinee.m_Element->m_Element) : *scrutinee.m_Element;
    ChargeValueResults(m_Program, m_S, k_Payload, e.m_Span);
    if (Aborted())
    {
        return;
    }
    bool allReturn = true;
    std::optional<Type> common = expected;
    if (k_IsGuard && !common)
    {
        common = k_Payload;
    }
    if (!common && m_Module.m_LanguageMode == LanguageMode::Beta2026)
    {
        // Pre-scan the `else` arm (no extra binding). Also inspect `then` when it is a
        // pure numeric literal so `if let x = opt { 1 } else { 1.5 }` and its swap agree.
        const auto& thenArm = e.m_Arms[0];
        const auto& elseArm = e.m_Arms[1];
        bool allNumeric = true;
        bool anyFloat = false;
        const bool k_ThenNoLocal = thenArm && !thenArm->m_Terminates && thenArm->m_Expr &&
                                   !(thenArm->m_Body && thenArm->m_Body->m_Kind == Stmt::Kind::Block &&
                                     std::ranges::any_of(thenArm->m_Body->m_Statements,
                                                         [](const auto& st)
                                                         {
                                                             return st && st->m_Kind == Stmt::Kind::Binding;
                                                         }));
        if (k_ThenNoLocal)
        {
            if (const auto k_Cat = LiteralCategory(*thenArm->m_Expr))
            {
                if (*k_Cat == NumericCategory::Float)
                {
                    anyFloat = true;
                }
            }
            else
            {
                allNumeric = false;
            }
        }
        else if (thenArm && !thenArm->m_Terminates)
        {
            allNumeric = false;
        }
        if (elseArm && !elseArm->m_Terminates && elseArm->m_Expr)
        {
            const bool k_HasLocal = elseArm->m_Body && elseArm->m_Body->m_Kind == Stmt::Kind::Block &&
                                    std::ranges::any_of(elseArm->m_Body->m_Statements,
                                                        [](const auto& st)
                                                        {
                                                            return st && st->m_Kind == Stmt::Kind::Binding;
                                                        });
            const auto k_ElseCat = k_HasLocal ? std::nullopt : LiteralCategory(*elseArm->m_Expr);
            if (k_HasLocal || (!k_ElseCat && IsDeferrableInferenceExpr(*elseArm->m_Expr)))
            {
                allNumeric = false;
            }
            else if (k_ElseCat)
            {
                if (*k_ElseCat == NumericCategory::Float)
                {
                    anyFloat = true;
                }
            }
            else
            {
                bool aborted = false;
                const bool k_IsNever = IsNeverArmCall(elseArm->m_Expr, aborted);
                if (aborted)
                {
                    return;
                }
                if (!k_IsNever)
                {
                    allNumeric = false;
                    std::optional<Type> h;
                    {
                        const PeerHintScope k_Scope(m_InferHint);
                        h = Hint(elseArm->m_Expr);
                    }
                    if (Aborted())
                    {
                        return;
                    }
                    if (h && h->m_Name != "void" && h->m_Name != "never")
                    {
                        common = std::move(h);
                    }
                }
            }
        }
        if (!common && allNumeric && anyFloat)
        {
            common = DefaultFloatType();
        }
    }
    const bool k_OuterForm = std::exchange(m_IfStatementFormNeeded, false);
    const size_t k_Forms = m_StatementForms.size();
    auto& then = *e.m_Arms[0];
    m_Scopes.Push();
    then.m_Symbols = {m_Symbols.Bind(then.m_Bindings[0], k_Payload, false, then.m_Span)};
    then.m_Types = {k_Payload};
    if (k_IsGuard && !k_Payload.Copyable() && then.m_Expr && then.m_Expr->m_Kind == Expr::Kind::Name &&
        then.m_Expr->m_Text == "$guard")
    {
        auto move = MakeExpr();
        move->m_Kind = Expr::Kind::Move;
        move->m_Text = "move";
        move->m_Span = then.m_Expr->m_Span;
        move->m_Args.push_back(std::move(then.m_Expr));
        then.m_Expr = std::move(move);
    }
    MatchArmBody(then, common, false, allReturn, true);
    m_Scopes.Pop();
    if (Aborted())
    {
        m_IfStatementFormNeeded = k_OuterForm;
        return;
    }
    m_Scopes.Push();
    MatchArmBody(*e.m_Arms[1], common, false, allReturn, true);
    m_Scopes.Pop();
    const bool k_ArmForm = std::exchange(m_IfStatementFormNeeded, k_OuterForm);
    if (Aborted())
    {
        return;
    }
    const bool k_Nested = std::ranges::any_of(
        e.m_Arms,
        [&](const auto& arm)
        {
            return arm->m_Expr && ((IfForm(*arm->m_Expr) && arm->m_Expr->m_Terminates) ||
                                   std::find(m_StatementForms.begin() + static_cast<std::ptrdiff_t>(k_Forms),
                                             m_StatementForms.end(), arm->m_Expr.Get()) != m_StatementForms.end());
        });
    const bool k_ArmAwaits = std::ranges::any_of(e.m_Arms,
                                                 [](const auto& arm)
                                                 {
                                                     return arm && ArmHasAwait(*arm);
                                                 });
    IfArmsDone(e, common, allReturn, k_IsGuard || k_ArmForm || k_Nested || k_ArmAwaits);
}
auto Checker::LocalName(const std::string& name, int symbol, const Type& type, Span span) const -> E
{
    auto e = MakeExpr();
    e->m_Kind = Expr::Kind::Name;
    e->m_Text = name;
    e->m_Symbol = symbol;
    e->m_Type = type;
    e->m_Span = span;
    e->m_IsPlace = true;
    e->m_MutablePlace = true;
    return e;
}
auto Checker::IfForm(const Expr& e) -> bool
{
    return e.m_Kind == Expr::Kind::Match && (e.m_Text == "if" || e.m_Text == "if let") && e.m_Arms.size() == 2;
}
// An arm's statements followed by what it does with its value (a never call stays a call).
auto Checker::ArmBlock(MatchArm& arm, const ArmTarget& target) -> S
{
    auto block = MakeStmt();
    block->m_Kind = Stmt::Kind::Block;
    block->m_Span = arm.m_Span;
    if (arm.m_Body)
    {
        for (auto& st : arm.m_Body->m_Statements)
        {
            block->m_Statements.push_back(std::move(st));
        }
    }
    if (arm.m_Expr)
    {
        E value = std::move(arm.m_Expr);
        const Span k_Span = value->m_Span;
        if (IfForm(*value))
        {
            block->m_Statements.push_back(IfStatement(*value, target));
        }
        else if (arm.m_Terminates || target.m_Kind == ArmTarget::Kind::Discard)
        {
            auto st = MakeStmt();
            st->m_Kind = arm.m_Terminates ? Stmt::Kind::Expression : Stmt::Kind::Discard;
            st->m_Span = k_Span;
            st->m_Expr = std::move(value);
            block->m_Statements.push_back(std::move(st));
        }
        else
        {
            auto st = MakeStmt();
            st->m_Kind = Stmt::Kind::Assign;
            st->m_Op = "=";
            st->m_Span = k_Span;
            st->m_Type = target.m_Type;
            st->m_Place = LocalName(target.m_Name, target.m_Symbol, target.m_Type, k_Span);
            st->m_Expr = std::move(value);
            block->m_Statements.push_back(std::move(st));
        }
    }
    return block;
}
// D1121: the statement form of the checked `if` expression `e`: an `if` / `if let`
// statement (a `match` statement for an `if let` pattern) whose arms run their statements
// and then assign or discard their value; an `else if` value nests the same way.
auto Checker::IfStatement(Expr& e, const ArmTarget& target) -> S
{
    std::erase(m_StatementForms, &e);
    auto st = MakeStmt();
    st->m_Span = e.m_Span;
    auto& then = *e.m_Arms[0];
    auto& otherwise = *e.m_Arms[1];
    if (e.m_Text == "if")
    {
        st->m_Kind = Stmt::Kind::If;
        st->m_Condition = std::move(e.m_Args[0]);
        st->m_Body = ArmBlock(then, target);
        st->m_Otherwise = ArmBlock(otherwise, target);
        return st;
    }
    if (IfLetName(e))
    {
        st->m_Kind = Stmt::Kind::IfLet;
        st->m_Name = then.m_Bindings[0];
        st->m_Symbol = then.m_Symbols[0];
        st->m_Type = then.m_Types[0];
        st->m_Condition = std::move(e.m_Args[0]);
        st->m_Body = ArmBlock(then, target);
        st->m_Otherwise = ArmBlock(otherwise, target);
        return st;
    }
    auto match = MakeExpr();
    match->m_Kind = Expr::Kind::Match;
    match->m_Span = e.m_Span;
    match->m_Type = Type{"void"};
    match->m_StatementMatch = true;
    match->m_Args = std::move(e.m_Args);
    for (auto& arm : e.m_Arms)
    {
        arm->m_Body = ArmBlock(*arm, target);
        arm->m_Terminates = false;
    }
    match->m_Arms = std::move(e.m_Arms);
    st->m_Kind = Stmt::Kind::Match;
    st->m_IfLetPattern = true;
    st->m_Expr = std::move(match);
    return st;
}
// D1125: what the statement evaluates before a hoisted `if` must not observe its arms or
// be observed by them: constants, reads of immutable locals (not through a `&mut` or a raw
// pointer), member paths of those, and borrows of a local path (an address only).
auto Checker::InertPath(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Name)
    {
        return true;
    }
    return e.m_Kind == Expr::Kind::Member && !e.m_Args.empty() &&
           e.m_Args[0]->m_Type.m_Form != Type::Form::MutableReference && !e.m_Args[0]->m_Type.Pointer() &&
           InertPath(*e.m_Args[0]);
}
auto Checker::InertOperand(const Expr& e) -> bool
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Null:
        return true;
    case Expr::Kind::Name:
        return !e.m_IsPlace || !e.m_MutablePlace;
    case Expr::Kind::Member:
        return InertPath(e) && InertOperand(*e.m_Args[0]);
    case Expr::Kind::Borrow:
        return !e.m_Args.empty() && InertPath(*e.m_Args[0]);
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Dereference:
    case Expr::Kind::Move:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return static_cast<bool>(e.m_Constant);
    }
}
// D1121: the block statement at `i` holds a statement-form `if` (registered past `mark`)
// as its whole value: `let x = if ..;` becomes `let x;` (no initializer: the lowering and
// the borrow check take it as moved out) then the `if` statement assigning x; `return if
// ..;` assigns a fresh `$if` local first; `discard if ..;` discards in each arm; `x = if
// ..;` assigns x. Returns the index of the last statement it made. Any other place stays
// E0901.
auto Checker::IfStatementForm(Stmt& block, size_t i, size_t mark) -> size_t
{
    Stmt& child = *block.m_Statements[i];
    const auto k_Registered = [&](const Expr* e)
    {
        return e && std::find(m_StatementForms.begin() + static_cast<std::ptrdiff_t>(mark), m_StatementForms.end(),
                              e) != m_StatementForms.end();
    };
    const auto k_At = [&](size_t k)
    {
        return block.m_Statements.begin() + static_cast<std::ptrdiff_t>(k);
    };
    const Expr* top = child.m_Expr.Get();
    if (k_Registered(top))
    {
        if (child.m_Kind == Stmt::Kind::Binding && !child.m_Destructure && !child.m_DestructurePart)
        {
            const ArmTarget k_Target{ArmTarget::Kind::Assign, child.m_Name, child.m_Symbol, child.m_Type};
            auto form = IfStatement(*child.m_Expr, k_Target);
            child.m_Expr = nullptr;
            child.m_Annotation = child.m_Type;
            child.m_MutableBinding = true;
            block.m_Statements.insert(k_At(i + 1), std::move(form));
            ++i;
        }
        else if (child.m_Kind == Stmt::Kind::Return)
        {
            const Type k_Type = top->m_Type;
            const std::string k_Name = "$if" + std::to_string(++m_IfFormLocals);
            auto local = MakeStmt();
            local->m_Kind = Stmt::Kind::Binding;
            local->m_Span = top->m_Span;
            local->m_Name = k_Name;
            local->m_Type = k_Type;
            local->m_Annotation = k_Type;
            local->m_MutableBinding = true;
            local->m_Symbol = m_Symbols.Bind(k_Name, k_Type, true, top->m_Span);
            const ArmTarget k_Target{ArmTarget::Kind::Assign, k_Name, local->m_Symbol, k_Type};
            auto form = IfStatement(*child.m_Expr, k_Target);
            E read = LocalName(k_Name, local->m_Symbol, k_Type, top->m_Span);
            if (k_Type.NeedsCleanup() || !k_Type.Copyable())
            {
                auto moved = MakeExpr();
                moved->m_Kind = Expr::Kind::Move;
                moved->m_Text = "move";
                moved->m_Type = k_Type;
                moved->m_Span = read->m_Span;
                moved->m_Args.push_back(std::move(read));
                read = std::move(moved);
            }
            child.m_Expr = std::move(read);
            block.m_Statements.insert(k_At(i), std::move(form));
            block.m_Statements.insert(k_At(i), std::move(local));
            i += 2;
        }
        else if (child.m_Kind == Stmt::Kind::Discard || child.m_Kind == Stmt::Kind::Expression)
        {
            const ArmTarget k_Target{ArmTarget::Kind::Discard, "", -1, top->m_Type};
            block.m_Statements[i] = IfStatement(*child.m_Expr, k_Target);
        }
        else if (child.m_Kind == Stmt::Kind::Assign && child.m_Op == "=" && child.m_Place &&
                 child.m_Place->m_Kind == Expr::Kind::Name && child.m_Place->m_Symbol >= 0 &&
                 child.m_Place->m_LinkName.Empty())
        {
            const ArmTarget k_Target{ArmTarget::Kind::Assign, child.m_Place->m_Text, child.m_Place->m_Symbol,
                                     child.m_Place->m_Type};
            block.m_Statements[i] = IfStatement(*child.m_Expr, k_Target);
        }
    }
    if (m_StatementForms.size() > mark)
    {
        i = HoistStatementForms(block, i, k_Registered);
        if (Aborted())
        {
            return i;
        }
    }
    if (m_StatementForms.size() > mark)
    {
        FailNonthrowing(m_S, "E0901",
                        "an `if` expression with nested control flow, `break` / `continue` or `if "
                        "let name = ..` in an arm runs before its statement, so the statement may "
                        "evaluate only constants and immutable locals before it, and not in a `match` "
                        "arm or after `&&` / `||` / `??`; bind it with `let` first",
                        m_StatementForms.back()->m_Span);
        return i;
    }
    return i;
}
void Checker::CheckMatch(Expr& e, const std::optional<Type>& expected, bool statementContext)
{
    if (e.m_Text == "if")
    {
        CheckIfExpression(e, expected);
        return;
    }
    if (IfLetName(e))
    {
        CheckIfLetName(e, expected);
        return;
    }
    e.m_StatementMatch = statementContext;
    Expression(e.m_Args[0]);
    if (Aborted())
    {
        return;
    }
    const bool k_Borrowed = e.m_Args[0]->m_Type.Reference();
    const auto& type = k_Borrowed ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    if (std::ranges::any_of(e.m_Arms,
                            [](const auto& a)
                            {
                                return a && !a->m_Alternatives.empty();
                            }))
    {
        std::vector<AstPtr<MatchArm>> expanded;
        expanded.reserve(e.m_Arms.size() * 2);
        uint32_t nextOrGroup = 1;
        for (auto& arm : e.m_Arms)
        {
            if (!arm || arm->m_Alternatives.empty())
            {
                expanded.push_back(std::move(arm));
                continue;
            }
            const uint32_t k_Gid = nextOrGroup++;
            const auto k_Alts = std::move(arm->m_Alternatives);
            arm->m_Alternatives.clear();
            arm->m_OrGroup = k_Gid;
            std::vector<AstPtr<MatchArm>> clonedAlts;
            clonedAlts.reserve(k_Alts.size());
            for (const auto& alt : k_Alts)
            {
                auto copy = MakeMatchArm();
                copy->m_Span = alt.m_Span;
                copy->m_Variant = alt.m_Variant;
                copy->m_Fields = alt.m_Fields;
                copy->m_Bindings = alt.m_Bindings;
                copy->m_PayloadPatterns = alt.m_PayloadPatterns;
                copy->m_Positional = alt.m_Positional;
                copy->m_OrGroup = k_Gid;
                copy->m_TargetConditions = arm->m_TargetConditions;
                if (arm->m_Guard)
                {
                    copy->m_Guard = CloneAstExpr(*arm->m_Guard);
                }
                if (arm->m_Expr)
                {
                    copy->m_Expr = CloneAstExpr(*arm->m_Expr);
                }
                if (arm->m_Body)
                {
                    copy->m_Body = CloneAstStmt(*arm->m_Body);
                }
                clonedAlts.push_back(std::move(copy));
            }
            expanded.push_back(std::move(arm));
            for (auto& copy : clonedAlts)
            {
                expanded.push_back(std::move(copy));
            }
        }
        e.m_Arms = std::move(expanded);
    }
    const bool k_HasTextPattern =
        std::ranges::any_of(e.m_Arms,
                            [](const auto& arm)
                            {
                                return arm && std::ranges::any_of(arm->m_Values,
                                                                  [](const auto& v)
                                                                  {
                                                                      return v.m_Low &&
                                                                             v.m_Low->m_Kind == Expr::Kind::Integer &&
                                                                             v.m_Low->m_Literal == Expr::Literal::Text;
                                                                  });
                            });
    if (e.m_Args[0]->m_Type.StringView())
    {
        CheckTextMatch(e, e.m_Args[0]->m_Type, expected, statementContext);
        return;
    }
    if (k_HasTextPattern)
    {
        const Type& subjectType = e.m_Args[0]->m_Type;
        std::string msg = "text literal match patterns require an exact StringView scrutinee, found '" +
                          DisplayType(subjectType) + "'";
        if (subjectType.Reference() && subjectType.m_Element && subjectType.m_Element->StringView())
        {
            msg += "; dereference it with `*`";
        }
        else if (subjectType.m_Form == Type::Form::Named &&
                 (subjectType.m_Name == "String" || subjectType.m_Name.Str().ends_with(".String")))
        {
            msg += "; call `.view()` first";
        }
        FailNonthrowing(m_S, "E0102", std::move(msg), e.m_Args[0]->m_Span);
        return;
    }
    if (type.Integer() || type.Character() || (type.m_Form == Type::Form::Named && type.m_Name == "bool"))
    {
        CheckValueMatch(e, type, expected, statementContext);
        return;
    }
    const auto* d = DistinctStructure(m_Program, type);
    if (d && d->m_CEnum)
    {
        // R6a.7 slice 3 (spec 14): an open c enum matches its raw value; `.name` arms are
        // its constants, and `_` is required even when every constant is listed (E0604).
        const bool k_Fallback = std::ranges::any_of(e.m_Arms,
                                                    [](const auto& arm)
                                                    {
                                                        return arm->m_Wildcard && !arm->m_Guard;
                                                    });
        if (!k_Fallback)
        {
            FailNonthrowing(m_S, "E0604",
                            "a match on c enum '" + d->m_Name + "' needs a `_` arm: any " +
                                DisplayType(d->m_Fields[0].m_Type) + " value is a valid '" + d->m_Name + "'",
                            e.m_Span);
            return;
        }
        const Type k_Repr = d->m_Fields[0].m_Type;
        const Type k_EnumType = type; // `type` views e.args[0], rewrapped below
        Dereference(e.m_Args[0]);
        if (Aborted())
        {
            return;
        }
        auto wrapped = MakeExpr();
        wrapped->m_Kind = Expr::Kind::PointerMethod;
        wrapped->m_Text = "distinct_repr";
        wrapped->m_Span = e.m_Args[0]->m_Span;
        wrapped->m_Type = k_Repr;
        wrapped->m_Args.push_back(std::move(e.m_Args[0]));
        e.m_Args[0] = std::move(wrapped);
        for (auto& arm : e.m_Arms)
        {
            if (arm->m_Variant.empty())
            {
                continue;
            }
            bool qualified = false;
            const std::string k_Written = NormalizeQualifiedPattern(arm->m_Variant, qualified);
            if (qualified && m_Module.m_LanguageMode != LanguageMode::Beta2026)
            {
                FailNonthrowing(m_S, "E0102", "c enum patterns use .constant", arm->m_Span);
                return;
            }
            const auto [k_Owner, k_Member] = CEnumMember(k_Written, k_EnumType);
            if (qualified && k_Owner && k_Owner != d)
            {
                FailNonthrowing(m_S, "E0102",
                                "this pattern matches c enum '" + k_Owner->m_Name + "', but the value is " +
                                    DisplayType(k_EnumType),
                                arm->m_Span);
                return;
            }
            if (!k_Member || !arm->m_Fields.empty())
            {
                const auto k_Dot = k_Written.find_last_of('.');
                const auto k_Tail = k_Dot == std::string::npos ? k_Written : k_Written.substr(k_Dot + 1);
                FailNonthrowing(m_S, "E0100", "c enum '" + d->m_Name + "' has no constant '" + k_Tail + "'",
                                arm->m_Span);
                return;
            }
            MatchArm::ValuePattern pattern;
            pattern.m_Span = arm->m_Span;
            pattern.m_Low = CEnumLiteral(*k_Member, arm->m_Span);
            arm->m_Values.push_back(std::move(pattern));
            arm->m_Variant.clear();
        }
        CheckValueMatch(e, k_Repr, expected, statementContext);
        return;
    }
    if (TupleStructure(m_Program, type) ||
        (type.m_Form == Type::Form::Named && (!type.m_Traits || !type.m_Traits->m_Enumeration) && (!d || !d->m_CEnum) &&
         m_Program.m_Structures && m_Program.m_Structures->contains(type.m_Name)))
    {
        CheckStructMatch(e, type, k_Borrowed, expected, statementContext);
        return;
    }
    if (type.m_Form == Type::Form::Optional)
    {
        // RF2.d.6 (D1100): `if let _ = opt` is the match `{ _ => A, _ => B }` (spec 7,
        // D-C221): `_` matches always, so it never tests presence. Say what does.
        const bool k_IfLetWildcard = e.m_Arms.size() == 2 && e.m_Arms[0]->m_Wildcard && e.m_Arms[1]->m_Wildcard;
        FailNonthrowing(m_S, "E0102",
                        k_IfLetWildcard ? "`if let _` / `while let _` on an optional never tests presence (`_` is the "
                                          "catch-all pattern); write `if (value != null) { .. }`, or bind the "
                                          "payload with `if let x = value { .. }`"
                                        : "match requires a tagged enum scrutinee; unwrap an optional with `if "
                                          "let x = value { .. } else { .. }` or `value ?? fallback`",
                        e.m_Span);
        return;
    }
    if (!type.m_Traits || !type.m_Traits->m_Enumeration)
    {
        FailNonthrowing(m_S, "E0102", "match requires a tagged enum, tuple, or struct scrutinee", e.m_Span);
        return;
    }
    const auto& enumeration = *m_Program.m_Enumerations->at(type.m_Name);
    std::set<size_t> covered;
    const Exhaustive::Space k_Space(m_Program);
    std::vector<Exhaustive::Row> rows; // unguarded arms, for E0310
    bool wildcard = false;
    bool allReturn = true;
    std::optional<Type> common = expected;
    if (!common && !statementContext && m_Module.m_LanguageMode == LanguageMode::Beta2026)
    {
        bool aborted = false;
        common = ScanArmPeerType(
            e.m_Arms, true,
            [&](const E& expr)
            {
                return IsNeverArmCall(expr, aborted);
            },
            [&](const E& expr)
            {
                const PeerHintScope k_Scope(m_InferHint);
                auto h = Hint(expr);
                aborted = Aborted();
                return h;
            },
            aborted);
        if (aborted)
        {
            return;
        }
    }
    std::unordered_map<uint32_t, std::map<std::string, Type>> orGroupBindings;
    for (auto& arm : e.m_Arms)
    {
        if (wildcard)
        {
            FailNonthrowing(m_S, "E0311", "a match arm after the catch-all is unreachable", arm->m_Span);
            return;
        }
        m_Scopes.Push();
        const struct ScopePop
        {
            decltype(m_Scopes)& m_S;
            ~ScopePop()
            {
                m_S.Pop();
            }
        } k_ArmScope{m_Scopes};
        // A borrowed scrutinee leaves nested results with their owner (R4a.7, D148): an
        // ignored or omitted payload discards nothing.
        if (arm->m_Wildcard)
        {
            for (size_t v = 0; v < enumeration.m_Variants.size() && !k_Borrowed; ++v)
            {
                if (!covered.contains(v))
                {
                    for (const auto& field : enumeration.m_Variants[v].m_Fields)
                    {
                        if (field.m_Type.ContainsResult())
                        {
                            FailNonthrowing(m_S, "E0301",
                                            "a catch-all cannot silently discard a nested result; bind "
                                            "and handle it or explicitly discard the scrutinee",
                                            arm->m_Span);
                            return;
                        }
                        else if (field.m_Type.ContainsLinear())
                        {
                            FailUnconsumed(m_Program, m_S, field.m_Type,
                                           "a catch-all cannot drop a linear payload; bind it", arm->m_Span);
                            return;
                        }
                    }
                }
            }
            wildcard = !arm->m_Guard;
            if (wildcard)
            {
                rows.push_back({Exhaustive::Pat{}});
            }
        }
        else
        {
            if (!arm->m_Values.empty() || arm->m_IsStructPattern)
            {
                FailNonthrowing(m_S, "E0102", "expected enum variant pattern for '" + DisplayType(type) + "'",
                                arm->m_Span);
                return;
            }
            // D486: a variant arm of an owned match takes the value apart (payload moved
            // out or dropped field by field), which would skip the enum's destructor.
            if (!k_Borrowed && enumeration.HasDestructor())
            {
                FailNonthrowing(m_S, "E0206",
                                "cannot match '" + enumeration.m_Name +
                                    "' by value: it has a custom destructor (match a borrow instead)",
                                arm->m_Span);
                return;
            }
            bool qualified = false;
            const std::string k_Written = NormalizeQualifiedPattern(arm->m_Variant, qualified);
            if (qualified && m_Module.m_LanguageMode != LanguageMode::Beta2026)
            {
                FailNonthrowing(m_S, "E0102", "result patterns use ok(...) / err(...); enum patterns use .variant",
                                arm->m_Span);
                return;
            }
            if ((type.m_Form == Type::Form::Result) != arm->m_Positional)
            {
                FailNonthrowing(m_S, "E0102",
                                m_Module.m_LanguageMode == LanguageMode::Beta2026
                                    ? "result patterns use ok(...) / err(...); enum patterns use Enum::variant or "
                                      ".variant"
                                    : "result patterns use ok(...) / err(...); enum patterns use .variant",
                                arm->m_Span);
                return;
            }
            auto variant = VariantNamed(k_Written, arm->m_Span, type);
            if (Aborted())
            {
                return;
            }
            if (!variant)
            {
                const auto k_Dot = k_Written.find_last_of('.');
                const auto k_Tail = k_Dot == std::string::npos ? k_Written : k_Written.substr(k_Dot + 1);
                FailNonthrowing(m_S, "E0100", "unknown enum variant '" + k_Tail + "'", arm->m_Span);
                return;
            }
            if (qualified && variant->first != &enumeration)
            {
                FailNonthrowing(m_S, "E0102",
                                "this pattern matches '" + variant->first->m_Name + "', but the value is " +
                                    DisplayType(type),
                                arm->m_Span);
                return;
            }
            arm->m_VariantIndex = variant->second;
            WarnVariantDeprecated(m_Program, m_Unit, m_S, enumeration, arm->m_VariantIndex, arm->m_Span);
            CheckVariantGate(m_S, *arm, enumeration.m_Variants[arm->m_VariantIndex]);
            if (Aborted())
            {
                return;
            }
            m_Links.IndexVariant(k_Written, arm->m_Span, enumeration, arm->m_VariantIndex);
            if (type.m_Form == Type::Form::Result &&
                arm->m_Fields.size() != enumeration.m_Variants[arm->m_VariantIndex].m_Fields.size())
            {
                FailNonthrowing(m_S, "E0102", "result pattern payload count does not match its variant", arm->m_Span);
                return;
            }
            const bool k_HasSubpatterns = !arm->m_PayloadPatterns.empty();
            Exhaustive::Pat armPattern{Exhaustive::Pat::Kind::Ctor, arm->m_VariantIndex, {}, {}};
            armPattern.m_Subs.resize(enumeration.m_Variants[arm->m_VariantIndex].m_Fields.size());
            if (k_HasSubpatterns)
            {
                arm->m_FieldPaths.clear();
                arm->m_FieldTests.clear();
                arm->m_DropPaths.clear();
                arm->m_Symbols.clear();
                arm->m_Types.clear();
                std::set<size_t> fields;
                bool refutable = false;
                std::vector<std::string> leafBindings;
                for (size_t i = 0; i < arm->m_Fields.size(); ++i)
                {
                    auto [field, index] = VariantField(enumeration, arm->m_VariantIndex, arm->m_Fields[i], arm->m_Span);
                    if (Aborted() || !field)
                    {
                        return;
                    }
                    if (!fields.insert(index).second)
                    {
                        FailNonthrowing(m_S, "E0101", "duplicate payload field in match pattern", arm->m_Span);
                        return;
                    }
                    arm->m_FieldIndices.push_back(index);
                    CheckMatchSubpattern(*arm, *arm->m_PayloadPatterns[i], field->m_Type, k_Borrowed,
                                         e.m_Args[0]->m_Type.m_Form, {index}, refutable, leafBindings);
                    if (Aborted())
                    {
                        return;
                    }
                    armPattern.m_Subs[index] = k_Space.Lower(*arm->m_PayloadPatterns[i], field->m_Type);
                }
                arm->m_Bindings = std::move(leafBindings);
                const auto& payload = enumeration.m_Variants[arm->m_VariantIndex].m_Fields;
                for (size_t i = 0; i < payload.size(); ++i)
                {
                    if (!k_Borrowed && !fields.contains(i))
                    {
                        if (payload[i].m_Type.ContainsResult())
                        {
                            FailNonthrowing(m_S, "E0301",
                                            "a result-bearing payload field cannot be omitted from a "
                                            "match pattern",
                                            arm->m_Span);
                            return;
                        }
                        else if (payload[i].m_Type.ContainsLinear())
                        {
                            FailUnconsumed(m_Program, m_S, payload[i].m_Type,
                                           "a linear payload field cannot be omitted from a "
                                           "match pattern",
                                           arm->m_Span);
                            return;
                        }
                        else if (MayNeedDrop(payload[i].m_Type))
                        {
                            arm->m_DropPaths.push_back({{i}, payload[i].m_Type});
                        }
                    }
                }
                if (arm->m_Guard || refutable ? covered.contains(arm->m_VariantIndex)
                                              : !covered.insert(arm->m_VariantIndex).second)
                {
                    FailNonthrowing(m_S, "E0311", "duplicate enum match arm", arm->m_Span);
                    return;
                }
            }
            else
            {
                // D649: a guarded arm covers nothing; after an unguarded arm of its variant it
                // is unreachable.
                if (arm->m_Guard ? covered.contains(arm->m_VariantIndex) : !covered.insert(arm->m_VariantIndex).second)
                {
                    FailNonthrowing(m_S, "E0311", "duplicate enum match arm", arm->m_Span);
                    return;
                }
                std::set<size_t> fields;
                for (size_t i = 0; i < arm->m_Fields.size(); ++i)
                {
                    auto [field, index] = VariantField(enumeration, arm->m_VariantIndex, arm->m_Fields[i], arm->m_Span);
                    if (Aborted() || !field)
                    {
                        return;
                    }
                    if (!fields.insert(index).second)
                    {
                        FailNonthrowing(m_S, "E0101", "duplicate payload field in match pattern", arm->m_Span);
                        return;
                    }
                    arm->m_FieldIndices.push_back(index);
                    const bool k_Discard = arm->m_Bindings[i] == "_";
                    const auto k_BindingType = k_Borrowed && !k_Discard
                                                   ? Type::Compose(e.m_Args[0]->m_Type.m_Form, field->m_Type)
                                                   : field->m_Type;
                    arm->m_Types.push_back(k_BindingType);
                    if (!k_Discard)
                    {
                        ChargeValueResults(m_Program, m_S, k_BindingType, arm->m_Span);
                        if (Aborted())
                        {
                            return;
                        }
                    }
                    arm->m_Symbols.push_back(
                        k_Discard ? -1 : m_Symbols.Bind(arm->m_Bindings[i], k_BindingType, false, arm->m_Span));
                    if (!k_Borrowed && k_Discard && field->m_Type.ContainsResult())
                    {
                        FailNonthrowing(m_S, "E0301",
                                        "a nested result payload must be bound and handled or explicitly "
                                        "discarded",
                                        arm->m_Span);
                        return;
                    }
                    else if (!k_Borrowed && k_Discard && field->m_Type.ContainsLinear())
                    {
                        FailUnconsumed(m_Program, m_S, field->m_Type, "a linear payload cannot be bound to `_`",
                                       arm->m_Span);
                        return;
                    }
                }
                const auto& payload = enumeration.m_Variants[arm->m_VariantIndex].m_Fields;
                for (size_t i = 0; i < payload.size(); ++i)
                {
                    if (!k_Borrowed && !fields.contains(i) && payload[i].m_Type.ContainsResult())
                    {
                        FailNonthrowing(m_S, "E0301",
                                        "a result-bearing payload field cannot be omitted from a match "
                                        "pattern",
                                        arm->m_Span);
                        return;
                    }
                    else if (!k_Borrowed && !fields.contains(i) && payload[i].m_Type.ContainsLinear())
                    {
                        FailUnconsumed(m_Program, m_S, payload[i].m_Type,
                                       "a linear payload field cannot be omitted from a match "
                                       "pattern",
                                       arm->m_Span);
                        return;
                    }
                }
            }
            if (!arm->m_Guard)
            {
                rows.push_back({std::move(armPattern)});
            }
            if (arm->m_OrGroup != 0)
            {
                std::map<std::string, Type> curBindings;
                for (size_t i = 0; i < arm->m_Bindings.size() && i < arm->m_Symbols.size() && i < arm->m_Types.size();
                     ++i)
                {
                    if (arm->m_Symbols[i] >= 0 && arm->m_Bindings[i] != "_")
                    {
                        curBindings.emplace(arm->m_Bindings[i], arm->m_Types[i]);
                    }
                }
                auto [git, inserted] = orGroupBindings.emplace(arm->m_OrGroup, curBindings);
                if (!inserted)
                {
                    if (git->second.size() != curBindings.size())
                    {
                        FailNonthrowing(m_S, "E0102", "alternative patterns in `|` must bind the same names",
                                        arm->m_Span);
                        return;
                    }
                    for (const auto& [k_Bname, k_Bty] : curBindings)
                    {
                        const auto k_Fit = git->second.find(k_Bname);
                        if (k_Fit == git->second.end())
                        {
                            FailNonthrowing(m_S, "E0102",
                                            "alternative patterns in `|` bind mismatched name '" + k_Bname + "'",
                                            arm->m_Span);
                            return;
                        }
                        if (k_Fit->second != k_Bty)
                        {
                            FailNonthrowing(m_S, "E0102",
                                            "alternative patterns in `|` bind '" + k_Bname +
                                                "' with mismatched types (`" + DisplayType(k_Fit->second) + "` vs `" +
                                                DisplayType(k_Bty) + "`)",
                                            arm->m_Span);
                            return;
                        }
                    }
                }
            }
        }
        MatchGuard(*arm);
        if (Aborted())
        {
            return;
        }
        MatchArmBody(*arm, common, statementContext, allReturn, e.m_Text == "if let");
        if (Aborted())
        {
            return;
        }
    }
    // H5.4b: exhaustive per configuration: inactive variants need no arm. Payload
    // sub-patterns cover a variant together (`.f { on: true }` + `.f { on: false }`).
    if (!wildcard)
    {
        if (const auto k_Witness = k_Space.Missing(rows, std::span(&type, 1)))
        {
            FailNonthrowing(m_S, "E0310",
                            "enum match must cover every variant or include a catch-all (missing `" +
                                k_Witness->front() + "`)",
                            e.m_Span);
            return;
        }
    }
    e.m_Type = common.value_or(Type{"void"});
    e.m_Terminates = allReturn;
}
// L8 (D649): the guard runs with the arm's bindings in scope and must not move anything
// (a failed guard re-dispatches to later arms, which still see the scrutinee whole).
auto Checker::GuardMove(const Expr& e) -> const Expr*
{
    if (e.m_Kind == Expr::Kind::Move)
    {
        return &e;
    }
    for (const auto& arg : e.m_Args)
    {
        if (const Expr* found = arg ? GuardMove(*arg) : nullptr)
        {
            return found;
        }
    }
    if (e.m_UpdateBase)
    {
        if (const Expr* found = GuardMove(*e.m_UpdateBase))
        {
            return found;
        }
    }
    return nullptr;
}
void Checker::MatchGuard(MatchArm& arm)
{
    if (!arm.m_Guard)
    {
        return;
    }
    Expression(arm.m_Guard, Type{"bool"});
    if (Aborted())
    {
        return;
    }
    if (arm.m_Guard->m_Type != Type{"bool"})
    {
        FailNonthrowing(m_S, "E0102", "a match guard must be 'bool', found '" + DisplayType(arm.m_Guard->m_Type) + "'",
                        arm.m_Guard->m_Span);
        return;
    }
    if (const Expr* moved = GuardMove(*arm.m_Guard))
    {
        FailNonthrowing(m_S, "E0313", "a match guard cannot move a value; borrow it or test a copy instead",
                        moved->m_Span);
        return;
    }
}
// RF2.d.2 (P-011, D1068): a block yields no value (no implicit tail, explicit `return`), so
// a block arm of a value-producing match must leave: it ends in `return` or a `never` call
// (panic) on its one straight-line path. `break` / `continue` and nested control flow in
// such an arm stay E0901 for now (the borrow checker walks the arm inside the expression).
// D1107: an `if` expression arm `{ statements.. value }` (arm.expr after arm.body) takes the
// same straight-line statements, and none may leave (the value would be unreachable).
// D1121: an `if` expression arm may hold any statements: nested control flow, `break` /
// `continue`, or `return` after it. Such an `if` takes its statement form once checked
// (if_statement_form), so lowering and the borrow check see an `if` statement assigning
// the value; `if_statement_form_needed` (member, beside allow_meta_receiver) tells
// check_if_expression to register it.
void Checker::ValueMatchBlockArm(MatchArm& arm, bool ifArm)
{
    const Stmt& body = *arm.m_Body;
    bool straight = body.m_Kind == Stmt::Kind::Block;
    bool loopExit = false;
    const auto k_CheckBlock = [&](const auto& self, const Stmt& blk) -> void
    {
        for (const auto& st : blk.m_Statements)
        {
            if (!st)
            {
                continue;
            }
            switch (st->m_Kind)
            {
            case Stmt::Kind::Binding:
            case Stmt::Kind::Assign:
            case Stmt::Kind::Expression:
            case Stmt::Kind::Discard:
            case Stmt::Kind::Return:
                break;
            case Stmt::Kind::Block:
                self(self, *st);
                break;
            case Stmt::Kind::Break:
            case Stmt::Kind::Continue:
                loopExit = true;
                straight = false;
                break;
            case Stmt::Kind::If:
            case Stmt::Kind::IfLet:
            case Stmt::Kind::While:
            case Stmt::Kind::For:
            case Stmt::Kind::Defer:
            case Stmt::Kind::Match:
            case Stmt::Kind::ConstFor:
                straight = false;
                break;
            }
        }
    };
    if (straight)
    {
        k_CheckBlock(k_CheckBlock, body);
    }
    if (arm.m_Expr)
    { // D1107: statements before an `if` arm's value
        if (arm.m_Terminates || loopExit)
        {
            FailNonthrowing(m_S, "E0102",
                            "this `if` expression arm always leaves (`return` / `break` / a panic) "
                            "before its value, so the value is never reached; remove the value or "
                            "the leaving statement",
                            arm.m_Span);
            return;
        }
        m_IfStatementFormNeeded = m_IfStatementFormNeeded || !straight;
        return;
    }
    if (arm.m_Terminates && straight)
    {
        return;
    }
    if (ifArm)
    {
        if (!arm.m_Terminates && !loopExit)
        {
            FailNonthrowing(m_S, "E0102",
                            "an `if` expression arm must end in its value (an expression without "
                            "`;`: `{ a }`) or leave with `return`, `break` or a panic",
                            arm.m_Span);
            return;
        }
        // D1121: it leaves after nested control flow, or with `break` / `continue`.
        arm.m_Terminates = true;
        m_IfStatementFormNeeded = true;
        return;
    }
    if (!arm.m_Terminates && !loopExit)
    {
        FailNonthrowing(m_S, "E0102",
                        ifArm ? "an `if` expression arm must end in its value (an expression without "
                                "`;`: `{ a }`) or leave with `return` or a panic"
                              : "a block arm of a value-producing match must leave with `return` or "
                                "a panic (blocks yield no value); give the value as an expression "
                                "arm `pattern => value,`",
                        arm.m_Span);
        return;
    }
    FailNonthrowing(m_S, "E0901",
                    std::string(ifArm ? "an `if` expression arm"
                                      : "a block arm of a value-producing "
                                        "match") +
                        " supports only straight-line statements ending in `return` or a panic for "
                        "now (`break` / `continue` / nested control flow: use " +
                        (ifArm ? "an `if`" : "a match") + " statement)",
                    arm.m_Span);
}
// D1107: an expression arm (or an `if` arm's value) that calls a `never` fn (a panic,
// `process::exit`) leaves: it joins any arm type, like a leaving block arm. Such a call's
// natural type is void (Function::never_result), so a void call is checked without the
// arms' expected type and leaves when the checked call terminates.
auto Checker::VoidCallValue(const E& value) -> bool
{
    if (value->m_Kind != Expr::Kind::Call && value->m_Kind != Expr::Kind::MethodCall)
    {
        return false;
    }
    const auto k_Natural = Hint(value);
    if (Aborted())
    {
        return false;
    }
    return k_Natural && *k_Natural == Type{"void"};
}
void Checker::MatchArmBody(MatchArm& arm, std::optional<Type>& common, bool statementContext, bool& allReturn,
                           bool ifArm)
{
    Type armType;
    if (arm.m_Body)
    {
        arm.m_Terminates = Statement(*arm.m_Body, false);
        if (Aborted())
        {
            return;
        }
        if (!statementContext)
        {
            ValueMatchBlockArm(arm, ifArm);
            if (Aborted())
            {
                return;
            }
        }
    }
    if (arm.m_Expr)
    {
        const bool k_IsVoidCall = !statementContext && VoidCallValue(arm.m_Expr);
        if (Aborted())
        {
            return;
        }
        if (k_IsVoidCall)
        {
            Expression(arm.m_Expr);
            if (Aborted())
            {
                return;
            }
            arm.m_Terminates = arm.m_Expr->m_Terminates;
            armType = arm.m_Expr->m_Type;
        }
        else
        {
            Expression(arm.m_Expr, common);
            if (Aborted())
            {
                return;
            }
            armType = arm.m_Expr->m_Type;
        }
    }
    if (!arm.m_Terminates)
    {
        if (!common)
        {
            common = armType;
        }
        else if (*common != armType)
        {
            FailNonthrowing(m_S, "E0102",
                            ifArm ? "`if` expression arms must have a common type: found '" + DisplayType(*common) +
                                        "' and '" + DisplayType(armType) + "'"
                                  : "match arms must have a common result type",
                            arm.m_Span);
            return;
        }
    }
    allReturn = allReturn && arm.m_Terminates;
}
// Integer / char match (R2.2, D539-D543): literal, inclusive-range and or-patterns. Patterns
// never overlap (E0311), so lowering may test them in any order; without `_` the patterns
// must cover the whole domain (E0310).
void Checker::CheckValueMatch(Expr& e, const Type& type, const std::optional<Type>& expected, bool statementContext)
{
    if (e.m_Args[0]->m_Type.Reference())
    {
        FailNonthrowing(m_S, "E0102", "integer and char matches take a value; dereference the scrutinee",
                        e.m_Args[0]->m_Span);
        return;
    }
    MatchIntervals matches;
    bool wildcard = false;
    bool allReturn = true;
    std::optional<Type> common = expected;
    if (!common && !statementContext && m_Module.m_LanguageMode == LanguageMode::Beta2026)
    {
        bool aborted = false;
        common = ScanArmPeerType(
            e.m_Arms, true,
            [&](const E& expr)
            {
                return IsNeverArmCall(expr, aborted);
            },
            [&](const E& expr)
            {
                const PeerHintScope k_Scope(m_InferHint);
                auto h = Hint(expr);
                aborted = Aborted();
                return h;
            },
            aborted);
        if (aborted)
        {
            return;
        }
    }
    size_t armIndex = 0;
    for (auto& arm : e.m_Arms)
    {
        ++armIndex;
        if (wildcard)
        {
            FailNonthrowing(m_S, "E0311", "a match arm after the catch-all is unreachable", arm->m_Span);
            return;
        }
        if (arm->m_Wildcard)
        {
            wildcard = !arm->m_Guard;
        }
        else if (arm->m_Values.empty() && !arm->m_Variant.empty() && !arm->m_Positional && arm->m_Fields.empty() &&
                 arm->m_Variant.front() != '.')
        {
            bool qualified = false;
            const std::string k_Written = NormalizeQualifiedPattern(arm->m_Variant, qualified);
            if (qualified && m_Module.m_LanguageMode != LanguageMode::Beta2026)
            {
                FailNonthrowing(m_S, "E0102",
                                "a " + DisplayType(type) + " match takes literal, `a..=b` range or `_` patterns",
                                arm->m_Span);
                return;
            }
            auto expr = MakeExpr();
            expr->m_Kind = Expr::Kind::Name;
            expr->m_Text = k_Written;
            expr->m_Span = arm->m_Span;
            expr->m_ModuleSegments = static_cast<size_t>(std::ranges::count(k_Written, '.'));
            expr->m_TypeLevelPath = m_Module.m_LanguageMode == LanguageMode::Beta2026 && expr->m_ModuleSegments > 0;
            MatchArm::ValuePattern pattern;
            pattern.m_Span = arm->m_Span;
            pattern.m_Low = std::move(expr);
            arm->m_Values.push_back(std::move(pattern));
            arm->m_Variant.clear();
        }
        else if (arm->m_Values.empty())
        {
            FailNonthrowing(m_S, "E0102",
                            "a " + DisplayType(type) + " match takes literal, `a..=b` range or `_` patterns",
                            arm->m_Span);
            return;
        }
        for (auto& pattern : arm->m_Values)
        {
            const auto k_Bound = [&](E& value) -> Wide
            {
                Expression(value, type);
                if (Aborted())
                {
                    return Wide{0};
                }
                const Wide k_C = PatternConstant(m_Program, m_S, type, *value);
                if (Aborted())
                {
                    return Wide{0};
                }
                return k_C;
            };
            const Wide k_Low = k_Bound(pattern.m_Low);
            if (Aborted())
            {
                return;
            }
            const Wide k_High = pattern.m_High ? k_Bound(pattern.m_High) : k_Low;
            if (Aborted())
            {
                return;
            }
            matches.Add(m_S, pattern, k_Low, k_High, armIndex, arm->m_Guard != nullptr);
            if (Aborted())
            {
                return;
            }
        }
        m_Scopes.Push();
        const struct ScopePop
        {
            decltype(m_Scopes)& m_S;
            ~ScopePop()
            {
                m_S.Pop();
            }
        } k_ArmScope{m_Scopes};
        MatchGuard(*arm);
        if (Aborted())
        {
            return;
        }
        MatchArmBody(*arm, common, statementContext, allReturn, e.m_Text == "if let");
        if (Aborted())
        {
            return;
        }
    }
    matches.Check(m_Program, m_S, type, wildcard, e.m_Span);
    if (Aborted())
    {
        return;
    }
    e.m_Type = common.value_or(Type{"void"});
    e.m_Terminates = allReturn;
}

void Checker::CheckTextMatch(Expr& e, const Type& type, const std::optional<Type>& expected, bool statementContext)
{
    bool allReturn = true;
    std::optional<Type> common = expected;
    if (!common && !statementContext && m_Module.m_LanguageMode == LanguageMode::Beta2026)
    {
        bool aborted = false;
        common = ScanArmPeerType(
            e.m_Arms, true,
            [&](const E& expr)
            {
                return IsNeverArmCall(expr, aborted);
            },
            [&](const E& expr)
            {
                const PeerHintScope k_Scope(m_InferHint);
                auto h = Hint(expr);
                aborted = Aborted();
                return h;
            },
            aborted);
        if (aborted)
        {
            return;
        }
    }
    bool wildcardSeen = false;
    Span wildcardSpan{};
    std::map<std::string, Span> seen;
    for (auto& arm : e.m_Arms)
    {
        if (wildcardSeen)
        {
            Diagnostic diag{"E0311", "unreachable match arm", arm->m_Span, m_S.Locate(arm->m_Span)};
            diag.m_Related.emplace_back(m_S.Locate(wildcardSpan), "wildcard already matched here");
            RecordStop(m_S, std::move(diag));
            return;
        }
        if (arm->m_Wildcard)
        {
            if (arm->m_Guard)
            {
                FailNonthrowing(m_S, "E0102", "guards are not supported on text match arms", arm->m_Guard->m_Span);
                return;
            }
            wildcardSeen = true;
            wildcardSpan = arm->m_Span;
        }
        else
        {
            if (arm->m_Guard)
            {
                FailNonthrowing(m_S, "E0102", "guards are not supported on text match arms", arm->m_Guard->m_Span);
                return;
            }
            if (!arm->m_Bindings.empty() || arm->m_Pattern || !arm->m_Variant.empty() || arm->m_IsStructPattern ||
                !arm->m_Alternatives.empty() || arm->m_Values.empty())
            {
                FailNonthrowing(m_S, "E0102",
                                "a StringView match takes non-interpolated string literal arms or a final `_`",
                                arm->m_Span);
                return;
            }
            for (auto& pat : arm->m_Values)
            {
                if (pat.m_High || !pat.m_Low || pat.m_Low->m_Kind != Expr::Kind::Integer ||
                    pat.m_Low->m_Literal != Expr::Literal::Text)
                {
                    FailNonthrowing(m_S, "E0102",
                                    "a StringView match takes non-interpolated string literal arms or a final `_`",
                                    pat.m_Span.m_End > pat.m_Span.m_Start ? pat.m_Span : arm->m_Span);
                    return;
                }
                pat.m_Low->m_Type = type;
                const auto [k_It, k_Inserted] = seen.emplace(pat.m_Low->m_Text, pat.m_Span);
                if (!k_Inserted)
                {
                    Diagnostic diag{"E0311", "this text value already has an arm", pat.m_Span, m_S.Locate(pat.m_Span)};
                    diag.m_Related.emplace_back(m_S.Locate(k_It->second), "first matched here");
                    RecordStop(m_S, std::move(diag));
                    return;
                }
            }
        }
        m_Scopes.Push();
        const struct ScopePop
        {
            decltype(m_Scopes)& m_S;
            ~ScopePop()
            {
                m_S.Pop();
            }
        } k_ArmScope{m_Scopes};
        MatchArmBody(*arm, common, statementContext, allReturn, e.m_Text == "if let");
        if (Aborted())
        {
            return;
        }
    }
    if (!wildcardSeen)
    {
        FailNonthrowing(m_S, "E0310", "a text match needs a final wildcard", e.m_Span);
        return;
    }
    e.m_Type = common.value_or(Type{"void"});
    e.m_Terminates = allReturn;
}

} // namespace Agni
