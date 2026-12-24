#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
// Spill slot and drop flags for an owned scrutinee, one set per match expression. The spill slot
// is a pooled statement slot: arms copy bindings out of it, and every drop that reads it (the
// wildcard's whole value, unbound fields) runs on the arm's exits, inside the statement.
auto Backend::AllocateMatchSlot(const Expr& e, const Enumeration& enumeration) -> const Backend::MatchSlot&
{
    // Each match is lowered once; a second lowering could find its pooled slot handed back.
    if (m_Matches.count(&e) != 0)
    {
        FailInternal("internal error: match lowered twice");
        static const struct MatchSlot k_Empty{};
        return k_Empty;
    }
    const auto k_Name = "%match" + std::to_string(m_Matches.size());
    struct MatchSlot storage{StatementSlot(enumeration.m_Type), m_Fn.Flag(k_Name + ".live"), {}};
    for (size_t v = 0; v < enumeration.m_Variants.size(); ++v)
    {
        std::vector<Addr> flags;
        for (size_t f = 0; f < enumeration.m_Variants[v].m_Fields.size(); ++f)
        {
            // Only a field that needs cleanup gets a flag; the others are never read.
            if (enumeration.m_Variants[v].m_Fields[f].m_Type.NeedsCleanup())
            {
                flags.push_back(m_Fn.Flag(k_Name + ".field" + std::to_string(v) + "." + std::to_string(f)));
            }
            else
            {
                flags.emplace_back();
            }
        }
        storage.m_Fields.push_back(std::move(flags));
    }
    return m_Matches.emplace(&e, std::move(storage)).first->second;
}
// Integer / char match (R2.2): literals -> one `switch`, ranges -> `v - low <=u high - low`
// tests on the default edge. The checker rejects overlaps, so test order is free.
// D1107: an `if` expression arm `{ statements.. value }` runs its statements in the arm's
// scope (the caller's scopes.back()), so the value sees their bindings and they drop with the
// arm after the value is taken; a body without a value is a leaving block arm (D1068).
void Backend::ArmStatements(const MatchArm& arm)
{
    auto savedPending = std::move(m_PendingTemporaries);
    m_PendingTemporaries.clear();
    const size_t k_Base = m_Scopes.back().size();
    const size_t k_SavedCount = savedPending.size();
    for (const auto& resource : savedPending)
    {
        m_Scopes.back().emplace_back(resource);
    }
    if (!arm.m_Expr)
    {
        Statement(*arm.m_Body);
    }
    else
    {
        for (const auto& inner : arm.m_Body->m_Statements)
        {
            if (m_Fn.Ended())
            {
                break;
            }
            Statement(*inner);
        }
    }
    if (m_Scopes.back().size() >= k_Base + k_SavedCount)
    {
        const auto k_First = m_Scopes.back().begin() + static_cast<std::ptrdiff_t>(k_Base);
        m_Scopes.back().erase(k_First, k_First + static_cast<std::ptrdiff_t>(k_SavedCount));
    }
    m_PendingTemporaries = std::move(savedPending);
}
// D1107: a value arm that calls a `never` fn (a panic) leaves like the `never` call statement.
void Backend::NeverArm(const Expr& value)
{
    Discard(value);
    m_PendingTemporaries.clear();
    m_Fn.Unreachable();
    m_Fn.SetEnded(true);
}
auto Backend::MatchingValues(const Expr& e, const Addr& dest) -> Value
{
    const auto& type = e.m_Args[0]->m_Type;
    auto value = Expression(*e.m_Args[0]);
    Consume(*e.m_Args[0]);
    const auto k_Width = Ir(type);
    const auto k_End = Label();
    auto invalid = Label();
    std::vector<std::string> arms;
    auto fallback = invalid;
    for (const auto& arm : e.m_Arms)
    {
        arms.push_back(Label());
        if (arm->m_Wildcard)
        {
            fallback = arms.back();
        }
    }
    const bool k_Guarded = std::any_of(e.m_Arms.begin(), e.m_Arms.end(),
                                       [](const auto& arm)
                                       {
                                           return !!arm->m_Guard;
                                       });
    auto inside = [&](const MatchArm::ValuePattern& pattern)
    {
        const Wide k_Low = *pattern.m_Low->m_Constant;
        if (pattern.Last() == k_Low)
        {
            return m_Fn.Icmp(Pred::Eq, value, m_Fn.Integer(k_Width, WideDecimal(k_Low)));
        }
        const auto k_Offset = m_Fn.Binary(BinOp::Sub, value, m_Fn.Integer(k_Width, WideDecimal(k_Low)));
        return m_Fn.Icmp(Pred::Ule, k_Offset, m_Fn.Integer(k_Width, WideDecimal(pattern.Last() - k_Low)));
    };
    // L8 (D649): with a guard, arms test in source order from `from` (a false guard of arm i
    // re-dispatches from i + 1); guard-free matches keep the one switch + range tests.
    const auto k_Ordered = [&](size_t from)
    {
        for (size_t j = from; j < e.m_Arms.size(); ++j)
        {
            if (e.m_Arms[j]->m_Wildcard)
            {
                Jump(arms[j]);
                return;
            }
            for (const auto& pattern : e.m_Arms[j]->m_Values)
            {
                const auto k_Next = Label();
                m_Fn.Br(inside(pattern), arms[j], k_Next);
                Begin(k_Next);
            }
        }
        Jump(invalid);
    };
    if (k_Guarded)
    {
        k_Ordered(0);
    }
    else
    {
        std::vector<std::pair<Value, std::string>> cases;
        std::vector<std::pair<const MatchArm::ValuePattern*, size_t>> ranges;
        for (size_t i = 0; i < e.m_Arms.size(); ++i)
        {
            for (const auto& pattern : e.m_Arms[i]->m_Values)
            {
                if (pattern.Last() != *pattern.m_Low->m_Constant)
                {
                    ranges.emplace_back(&pattern, i);
                }
                else
                {
                    cases.emplace_back(m_Fn.Integer(k_Width, WideDecimal(*pattern.m_Low->m_Constant)), arms[i]);
                }
            }
        }
        auto otherwise = ranges.empty() ? fallback : Label();
        m_Fn.Switch(value, otherwise, cases);
        for (size_t r = 0; r < ranges.size(); ++r)
        {
            Begin(otherwise);
            const auto& [k_Pattern, k_Arm] = ranges[r];
            otherwise = r + 1 < ranges.size() ? Label() : fallback;
            m_Fn.Br(inside(*k_Pattern), arms[k_Arm], otherwise);
        }
    }
    std::map<size_t, std::string> retries;
    Begin(invalid);
    m_Fn.Unreachable();
    auto outerTemporaries = m_PendingTemporaries;
    if (e.m_StatementMatch)
    {
        m_Scopes.emplace_back();
        for (const auto& resource : m_PendingTemporaries)
        {
            m_Scopes.back().emplace_back(resource);
        }
        m_PendingTemporaries.clear();
        outerTemporaries.clear();
    }
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t armIndex = 0; armIndex < e.m_Arms.size(); ++armIndex)
    {
        const auto& arm = *e.m_Arms[armIndex];
        Begin(arms[armIndex]);
        m_PendingTemporaries = outerTemporaries;
        m_Scopes.emplace_back();
        if (arm.m_Guard)
        {
            MatchGuard(arm, armIndex, outerTemporaries, retries);
        }
        Value result;
        if (arm.m_Body)
        {
            ArmStatements(arm);
        }
        if (arm.m_Expr && !m_Fn.Ended())
        {
            if (arm.m_Terminates)
            {
                NeverArm(*arm.m_Expr);
            }
            else if (dest)
            {
                Into(*arm.m_Expr, dest);
                Consume(*arm.m_Expr);
            }
            else
            {
                result = Expression(*arm.m_Expr);
                Consume(*arm.m_Expr);
            }
        }
        if (!m_Fn.Ended())
        {
            while (m_PendingTemporaries.size() > outerTemporaries.size())
            {
                GuardedDrop(m_PendingTemporaries.back());
                m_PendingTemporaries.pop_back();
            }
            CleanupFrom(m_Scopes.size() - 1);
            incoming.emplace_back(result, m_Fn.Current());
            normal = true;
            Jump(k_End);
        }
        m_Scopes.pop_back();
    }
    for (const auto& [k_From, k_At] : retries)
    {
        Begin(k_At);
        k_Ordered(k_From);
    }
    m_PendingTemporaries = std::move(outerTemporaries);
    if (!normal)
    {
        if (e.m_StatementMatch)
        {
            m_Scopes.pop_back();
        }
        m_Fn.SetEnded(true);
        return {};
    }
    Begin(k_End);
    Value result;
    if (!dest && e.m_Type.m_Name != "void")
    {
        result = m_Fn.Phi(Ir(e.m_Type), incoming);
    }
    if (e.m_StatementMatch)
    {
        CleanupFrom(m_Scopes.size() - 1);
        m_Scopes.pop_back();
    }
    return result;
}
// Ordered literal match on StringView: evaluates scrutinee once, compares byte length and
// (for non-empty literals) inline-compares bytes against immutable NUL-preserving constants in arm order.
auto Backend::TextMatch(const Expr& e, const Addr& dest) -> Value
{
    const Value k_Slice = m_Fn.Load(m_Fn.Field(View(*e.m_Args[0]), 0));
    Consume(*e.m_Args[0]);
    if (HasFailure())
    {
        return {};
    }
    const Value k_SubjPtr = m_Fn.Extract(k_Slice, 0);
    const Value k_SubjLen = m_Fn.Extract(k_Slice, 1);
    const auto k_I8 = m_Types.I8();
    const auto k_I64 = m_Types.I64();
    const auto k_Zero64 = m_Fn.Integer(k_I64, "0");
    const auto k_One64 = m_Fn.Integer(k_I64, "1");
    const auto k_End = Label();
    std::vector<std::string> arms(e.m_Arms.size());
    for (auto& armLabel : arms)
    {
        armLabel = Label();
    }
    Addr idxSlot;
    bool hasWildcard = false;
    for (size_t i = 0; i < e.m_Arms.size(); ++i)
    {
        const auto& arm = *e.m_Arms[i];
        if (arm.m_Guard)
        {
            FailInternal("internal error: guarded StringView match arm");
            return {};
        }
        if (arm.m_Wildcard)
        {
            hasWildcard = true;
            Jump(arms[i]);
            break;
        }
        if (arm.m_Values.size() != 1 || !arm.m_Values[0].m_Low ||
            arm.m_Values[0].m_Low->m_Kind != Expr::Kind::Integer ||
            arm.m_Values[0].m_Low->m_Literal != Expr::Literal::Text)
        {
            FailInternal("internal error: invalid StringView match pattern");
            return {};
        }
        const std::string& litBytes = arm.m_Values[0].m_Low->m_Text;
        const auto k_Next = Label();
        const auto k_LitLen = m_Fn.Integer(k_I64, std::to_string(litBytes.size()));
        const auto k_LenEq = m_Fn.Icmp(Pred::Eq, k_SubjLen, k_LitLen);
        if (litBytes.empty())
        {
            m_Fn.Br(k_LenEq, arms[i], k_Next);
        }
        else
        {
            if (!idxSlot.m_Ptr)
            {
                idxSlot = m_Fn.StackSlot("%tm.idx." + k_End, k_I64);
            }
            const auto k_Pre = Label();
            const auto k_Loop = Label();
            const auto k_Step = Label();
            m_Fn.Br(k_LenEq, k_Pre, k_Next);
            Begin(k_Pre);
            (void)TextGlobalName(litBytes);
            const auto k_LitPtr = m_TextConstants.at(litBytes).first.Value(m_Types);
            m_Fn.Store(k_Zero64, idxSlot);
            Jump(k_Loop);
            Begin(k_Loop);
            const auto k_Idx = m_Fn.Load(idxSlot);
            const auto k_SPtr = m_Fn.PointerOffset(k_SubjPtr, k_I8, k_Idx, true);
            const auto k_LPtr = m_Fn.PointerOffset(k_LitPtr, k_I8, k_Idx, true);
            const auto k_SByte = m_Fn.RawLoad(k_I8, k_SPtr, 1, false);
            const auto k_LByte = m_Fn.RawLoad(k_I8, k_LPtr, 1, false);
            m_Fn.Br(m_Fn.Icmp(Pred::Eq, k_SByte, k_LByte), k_Step, k_Next);
            Begin(k_Step);
            const auto k_NextIdx = m_Fn.Binary(BinOp::Add, k_Idx, k_One64);
            const auto k_Done = m_Fn.Icmp(Pred::Eq, k_NextIdx, k_LitLen);
            m_Fn.Store(k_NextIdx, idxSlot);
            m_Fn.Br(k_Done, arms[i], k_Loop);
        }
        Begin(k_Next);
    }
    if (!hasWildcard)
    {
        const auto k_Invalid = Label();
        Jump(k_Invalid);
        Begin(k_Invalid);
        m_Fn.Unreachable();
    }
    auto outerTemporaries = m_PendingTemporaries;
    if (e.m_StatementMatch)
    {
        m_Scopes.emplace_back();
        for (const auto& resource : m_PendingTemporaries)
        {
            m_Scopes.back().emplace_back(resource);
        }
        m_PendingTemporaries.clear();
        outerTemporaries.clear();
    }
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t armIndex = 0; armIndex < e.m_Arms.size(); ++armIndex)
    {
        const auto& arm = *e.m_Arms[armIndex];
        Begin(arms[armIndex]);
        m_PendingTemporaries = outerTemporaries;
        m_Scopes.emplace_back();
        Value result;
        if (arm.m_Body)
        {
            ArmStatements(arm);
        }
        if (arm.m_Expr && !m_Fn.Ended())
        {
            if (arm.m_Terminates)
            {
                NeverArm(*arm.m_Expr);
            }
            else if (dest)
            {
                Into(*arm.m_Expr, dest);
                Consume(*arm.m_Expr);
            }
            else
            {
                result = Expression(*arm.m_Expr);
                Consume(*arm.m_Expr);
            }
        }
        if (!m_Fn.Ended())
        {
            while (m_PendingTemporaries.size() > outerTemporaries.size())
            {
                GuardedDrop(m_PendingTemporaries.back());
                m_PendingTemporaries.pop_back();
            }
            CleanupFrom(m_Scopes.size() - 1);
            incoming.emplace_back(result, m_Fn.Current());
            normal = true;
            Jump(k_End);
        }
        m_Scopes.pop_back();
    }
    m_PendingTemporaries = std::move(outerTemporaries);
    if (!normal)
    {
        if (e.m_StatementMatch)
        {
            m_Scopes.pop_back();
        }
        m_Fn.SetEnded(true);
        return {};
    }
    Begin(k_End);
    Value result;
    if (!dest && e.m_Type.m_Name != "void")
    {
        result = m_Fn.Phi(Ir(e.m_Type), incoming);
    }
    if (e.m_StatementMatch)
    {
        CleanupFrom(m_Scopes.size() - 1);
        m_Scopes.pop_back();
    }
    return result;
}
auto Backend::MatchFieldPath(Addr base, const std::vector<size_t>& path, size_t from) -> Addr
{
    for (size_t i = from; i < path.size(); ++i)
    {
        if ((path[i] & MatchArm::k_MatchVariantStep) != 0 && i + 1 < path.size())
        {
            // A nested variant pattern: payload field path[i + 1] of variant v.
            const size_t k_Variant = path[i] & ~MatchArm::k_MatchVariantStep;
            base = m_Fn.Field(base, k_Variant + 1, path[i + 1]);
            ++i;
        }
        else
        {
            base = m_Fn.Field(base, path[i]);
        }
    }
    return base;
}
void Backend::TestMatchFields(const MatchArm& arm, const Addr& base, bool variantPayload, const std::string& passLabel,
                              const std::string& failLabel)
{
    if (arm.m_FieldTests.empty())
    {
        Jump(passLabel);
        return;
    }
    for (size_t t = 0; t < arm.m_FieldTests.size(); ++t)
    {
        const auto& ft = arm.m_FieldTests[t];
        const Addr k_FieldAddr =
            variantPayload ? MatchFieldPath(m_Fn.Field(base, arm.m_VariantIndex + 1, ft.m_Path[0]), ft.m_Path, 1)
                           : MatchFieldPath(base, ft.m_Path, 0);
        const Enumeration* tagEnum = nullptr;
        if (ft.m_IsTag && ft.m_Type.m_Form == Type::Form::Named && m_Program.m_Enumerations)
        {
            if (const auto k_En = m_Program.m_Enumerations->find(ft.m_Type.m_Name);
                k_En != m_Program.m_Enumerations->end() && k_En->second->HasBackingInt())
            {
                tagEnum = k_En->second;
            }
        }
        const Value k_Val = m_Fn.Load((ft.m_IsTag && !tagEnum) ? m_Fn.Field(k_FieldAddr, 0) : k_FieldAddr);
        const std::string k_NextTest = t + 1 < arm.m_FieldTests.size() ? Label() : passLabel;
        if (ft.m_IsTag)
        {
            const std::string k_TagStr =
                tagEnum ? WideDecimal(tagEnum->m_Variants.at(ft.m_Tag).m_DiscriminantValue) : std::to_string(ft.m_Tag);
            const Value k_Eq = m_Fn.Icmp(Pred::Eq, k_Val, m_Fn.Integer(k_Val.m_Type, k_TagStr));
            m_Fn.Br(k_Eq, k_NextTest, failLabel);
        }
        else if (ft.m_IsBool)
        {
            const Value k_Eq = m_Fn.Icmp(Pred::Eq, k_Val, m_Fn.Integer(k_Val.m_Type, ft.m_BoolVal ? "1" : "0"));
            m_Fn.Br(k_Eq, k_NextTest, failLabel);
        }
        else
        {
            const auto k_Width = k_Val.m_Type;
            for (size_t v = 0; v < ft.m_Ranges.size(); ++v)
            {
                const auto& r = ft.m_Ranges[v];
                Value cond;
                if (r.m_High == r.m_Low)
                {
                    cond = m_Fn.Icmp(Pred::Eq, k_Val, m_Fn.Integer(k_Width, WideDecimal(r.m_Low)));
                }
                else
                {
                    const Value k_Off = m_Fn.Binary(BinOp::Sub, k_Val, m_Fn.Integer(k_Width, WideDecimal(r.m_Low)));
                    cond = m_Fn.Icmp(Pred::Ule, k_Off, m_Fn.Integer(k_Width, WideDecimal(r.m_High - r.m_Low)));
                }
                const std::string k_AltFail = v + 1 < ft.m_Ranges.size() ? Label() : failLabel;
                m_Fn.Br(cond, k_NextTest, k_AltFail);
                if (v + 1 < ft.m_Ranges.size())
                {
                    Begin(k_AltFail);
                }
            }
        }
        if (t + 1 < arm.m_FieldTests.size())
        {
            Begin(k_NextTest);
        }
    }
}
auto Backend::MatchingStruct(const Expr& e, const Addr& dest) -> Value
{
    const bool k_Borrowed = e.m_Args[0]->m_Type.Reference();
    const auto& type = k_Borrowed ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    Addr scrutinee;
    if (k_Borrowed)
    {
        scrutinee = Referent(*e.m_Args[0], type);
    }
    else
    {
        scrutinee = StatementSlot(type);
        Into(*e.m_Args[0], scrutinee);
        Consume(*e.m_Args[0]);
    }
    const auto k_End = Label();
    const auto k_Invalid = Label();
    // Nested struct matches need distinct drop flags. Only enum matches allocate a MatchSlot.
    const std::string k_MatchId = "%sm." + k_End;
    std::vector<std::string> arms(e.m_Arms.size());
    for (auto& armLabel : arms)
    {
        armLabel = Label();
    }
    Jump(e.m_Arms.empty() ? k_Invalid : arms[0]);
    Begin(k_Invalid);
    m_Fn.Unreachable();
    auto outerTemporaries = m_PendingTemporaries;
    if (e.m_StatementMatch)
    {
        m_Scopes.emplace_back();
        for (const auto& resource : m_PendingTemporaries)
        {
            m_Scopes.back().emplace_back(resource);
        }
        m_PendingTemporaries.clear();
        outerTemporaries.clear();
    }
    std::map<size_t, std::string> retries;
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t armIndex = 0; armIndex < e.m_Arms.size(); ++armIndex)
    {
        const auto& arm = *e.m_Arms[armIndex];
        Begin(arms[armIndex]);
        if (!arm.m_FieldTests.empty())
        {
            auto [retry, fresh] = retries.try_emplace(armIndex + 1);
            if (fresh)
            {
                retry->second = Label();
            }
            const auto k_Pass = Label();
            TestMatchFields(arm, scrutinee, false, k_Pass, retry->second);
            Begin(k_Pass);
        }
        m_PendingTemporaries = outerTemporaries;
        m_Scopes.emplace_back();
        for (size_t i = 0; i < arm.m_Symbols.size(); ++i)
        {
            if (arm.m_Symbols[i] >= 0)
            {
                StatementLocal(arm.m_Symbols[i], arm.m_Types[i]);
                if (Debug() && i < arm.m_Bindings.size())
                {
                    DebugVariable(arm.m_Bindings[i], arm.m_Span.m_Start, arm.m_Types[i],
                                  m_Locals.at(arm.m_Symbols[i]).m_Slot.m_Ptr, 0);
                }
            }
        }
        if (arm.m_Wildcard)
        {
            if (!k_Borrowed && type.NeedsCleanup())
            {
                const auto k_Wf = m_Fn.Flag(k_MatchId + ".w" + std::to_string(armIndex));
                m_Fn.Store(m_Fn.Boolean(true), k_Wf);
                m_Scopes.back().emplace_back(ResourceSlot{scrutinee, k_Wf, type});
            }
        }
        else
        {
            for (size_t i = 0; i < arm.m_Symbols.size(); ++i)
            {
                const int k_Symbol = arm.m_Symbols[i];
                if (k_Symbol < 0)
                {
                    continue;
                }
                const Type& bindingType =
                    k_Borrowed && arm.m_Types[i].Reference() ? *arm.m_Types[i].m_Element : arm.m_Types[i];
                if (bindingType.m_Form == Type::Form::Named && bindingType.m_Name == "void")
                {
                    if (k_Borrowed)
                    {
                        m_Fn.Store(scrutinee.Value(m_Types), Place(k_Symbol));
                    }
                    continue;
                }
                const Addr k_Ptr = MatchFieldPath(scrutinee, arm.m_FieldPaths[i]);
                if (k_Borrowed)
                {
                    m_Fn.Store(k_Ptr.Value(m_Types), Place(k_Symbol));
                }
                else
                {
                    Transfer(Place(k_Symbol), k_Ptr, arm.m_Types[i]);
                    if (arm.m_Types[i].NeedsCleanup())
                    {
                        m_Fn.Store(m_Fn.Boolean(true), m_Locals.at(k_Symbol).m_Live);
                        ResetMoved(k_Symbol);
                        m_Scopes.back().emplace_back(LocalResource(k_Symbol, arm.m_Types[i]));
                    }
                }
            }
            if (!k_Borrowed)
            {
                for (size_t d = 0; d < arm.m_DropPaths.size(); ++d)
                {
                    const auto& [k_Dpath, k_Dty] = arm.m_DropPaths[d];
                    if (!k_Dty.NeedsCleanup())
                    {
                        continue; // generic path; this instance's type needs no drop
                    }
                    const auto k_Df = m_Fn.Flag(k_MatchId + ".d" + std::to_string(armIndex) + "." + std::to_string(d));
                    m_Fn.Store(m_Fn.Boolean(true), k_Df);
                    const Addr k_Ptr = MatchFieldPath(scrutinee, k_Dpath);
                    m_Scopes.back().emplace_back(ResourceSlot{k_Ptr, k_Df, k_Dty});
                }
            }
        }
        if (arm.m_Guard)
        {
            MatchGuard(arm, armIndex, outerTemporaries, retries);
        }
        Value result;
        if (arm.m_Body)
        {
            ArmStatements(arm);
        }
        if (arm.m_Expr && !m_Fn.Ended())
        {
            if (arm.m_Terminates)
            {
                NeverArm(*arm.m_Expr);
            }
            else if (dest)
            {
                Into(*arm.m_Expr, dest);
                Consume(*arm.m_Expr);
            }
            else
            {
                result = Expression(*arm.m_Expr);
                Consume(*arm.m_Expr);
            }
        }
        if (!m_Fn.Ended())
        {
            while (m_PendingTemporaries.size() > outerTemporaries.size())
            {
                GuardedDrop(m_PendingTemporaries.back());
                m_PendingTemporaries.pop_back();
            }
            CleanupFrom(m_Scopes.size() - 1);
            incoming.emplace_back(result, m_Fn.Current());
            normal = true;
            Jump(k_End);
        }
        m_Scopes.pop_back();
    }
    for (const auto& [k_From, k_At] : retries)
    {
        Begin(k_At);
        Jump(k_From < arms.size() ? arms[k_From] : k_Invalid);
    }
    m_PendingTemporaries = std::move(outerTemporaries);
    if (!normal)
    {
        if (e.m_StatementMatch)
        {
            m_Scopes.pop_back();
        }
        m_Fn.SetEnded(true);
        return {};
    }
    Begin(k_End);
    Value result;
    if (!dest && e.m_Type.m_Name != "void")
    {
        result = m_Fn.Phi(Ir(e.m_Type), incoming);
    }
    if (e.m_StatementMatch)
    {
        CleanupFrom(m_Scopes.size() - 1);
        m_Scopes.pop_back();
    }
    return result;
}
auto Backend::MatchExpression(const Expr& e, const Addr& dest) -> Value
{
    const auto k_Result = Matching(e, dest);
    if (e.m_StatementMatch || !e.m_Terminates)
    {
        return k_Result;
    }
    if (!m_Fn.Ended() && !HasFailure())
    {
        FailInternal("internal error: terminating match expression fell through");
        return {};
    }
    // All arms left. Lower the rest of the enclosing expression in a block
    // with no incoming edges. Only this dead path sees the placeholder value.
    // Other paths (e.g. a short-circuit edge) can still reach their own join.
    Begin(Label());
    if (!dest && e.m_Type.m_Name != "void")
    {
        return m_Fn.Poison(Ir(e.m_Type));
    }
    return {};
}
auto Backend::Matching(const Expr& e, const Addr& dest) -> Value
{
    // D1107: an `if` expression is a value match on its bool condition.
    if (e.m_Args[0]->m_Type.Integer() || e.m_Args[0]->m_Type.Character() || e.m_Args[0]->m_Type == Type{"bool"})
    {
        return MatchingValues(e, dest);
    }
    if (e.m_Args[0]->m_Type.StringView())
    {
        return TextMatch(e, dest);
    }
    const bool k_Borrowed = e.m_Args[0]->m_Type.Reference();
    const auto& type = k_Borrowed ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    // Inline `if let name = optional { a } else { b }` expression.
    if (type.m_Form == Type::Form::Optional)
    {
        const auto& thenArm = *e.m_Arms[0];
        const auto& elseArm = *e.m_Arms[1];
        const int k_Symbol = thenArm.m_Symbols.empty() ? -1 : thenArm.m_Symbols[0];
        const Type k_PayloadType = thenArm.m_Types.empty() ? Type{"void"} : thenArm.m_Types[0];
        const auto k_End = Label();
        const auto k_Yes = Label();
        const auto k_No = Label();
        const bool k_AlwaysNull = !k_Borrowed && e.m_Args[0]->m_Kind == Expr::Kind::Null;
        const bool k_AlwaysPresent = !k_Borrowed && e.m_Args[0]->m_Kind == Expr::Kind::Present &&
                                     e.m_Args[0]->m_Args.size() == 1 && e.m_Args[0]->m_Args[0] &&
                                     !(e.m_Args[0]->m_Args[0]->m_Kind == Expr::Kind::PointerMethod &&
                                       (e.m_Args[0]->m_Args[0]->m_Text == "with_exposed_provenance" ||
                                        e.m_Args[0]->m_Args[0]->m_Text == "without_provenance"));
        const size_t k_OuterTempCount = m_PendingTemporaries.size();
        const bool k_PayloadBorrows = k_Borrowed || k_PayloadType.ContainsBorrow();
        const bool k_ResultBorrows = e.m_Type.ContainsBorrow();
        const auto k_DropScrutineeTemps = [&]()
        {
            while (m_PendingTemporaries.size() > k_OuterTempCount)
            {
                GuardedDrop(m_PendingTemporaries.back());
                m_PendingTemporaries.pop_back();
            }
        };
        if (k_AlwaysNull)
        {
            Jump(k_No);
        }
        else if (k_AlwaysPresent)
        {
            if (k_Symbol >= 0)
            {
                StatementLocal(k_Symbol, k_PayloadType);
            }
            if (k_Symbol >= 0 && k_PayloadType.m_Name != "void")
            {
                if (Memory(k_PayloadType))
                {
                    Into(*e.m_Args[0]->m_Args[0], Place(k_Symbol));
                }
                else
                {
                    m_Fn.Store(Expression(*e.m_Args[0]->m_Args[0]), Place(k_Symbol));
                }
                Consume(*e.m_Args[0]->m_Args[0]);
            }
            else
            {
                Discard(*e.m_Args[0]->m_Args[0]);
            }
            if (!k_PayloadBorrows)
            {
                k_DropScrutineeTemps();
            }
            Jump(k_Yes);
        }
        else
        {
            if (k_Symbol >= 0)
            {
                StatementLocal(k_Symbol, k_PayloadType);
            }
            Value cond;
            if (k_Borrowed)
            {
                const auto k_Optional = Referent(*e.m_Args[0], type);
                cond = OptionalPresent(k_Optional, type);
                if (k_Symbol >= 0 && k_PayloadType.m_Name != "void")
                {
                    m_Fn.Store(OptionalPayload(k_Optional, type).Value(m_Types), Place(k_Symbol));
                }
            }
            else
            {
                const auto k_Optional = View(*e.m_Args[0]);
                cond = OptionalPresent(k_Optional, type);
                if (k_Symbol >= 0 && k_PayloadType.m_Name != "void")
                {
                    Transfer(Place(k_Symbol), OptionalPayload(k_Optional, type), k_PayloadType);
                }
                Consume(*e.m_Args[0]);
            }
            if (!k_PayloadBorrows)
            {
                k_DropScrutineeTemps();
            }
            m_Fn.Br(cond, k_Yes, k_No);
        }
        auto armBaseTemporaries = m_PendingTemporaries;
        std::vector<std::pair<Value, std::string>> incoming;
        bool normal = false;
        const auto k_LowerArm = [&](const MatchArm& arm, const std::string& label, bool bindPayload)
        {
            Begin(label);
            m_PendingTemporaries = armBaseTemporaries;
            bool hasScrutineeScope = false;
            if (k_PayloadBorrows && m_PendingTemporaries.size() > k_OuterTempCount)
            {
                if (!bindPayload)
                {
                    k_DropScrutineeTemps();
                }
                else
                {
                    // Place scrutinee temporaries in a scope strictly below the arm's binding scope
                    // so both normal exit and `try` early-return drop `k_Symbol` before them (LIFO).
                    m_Scopes.emplace_back();
                    for (size_t idx = k_OuterTempCount; idx < m_PendingTemporaries.size(); ++idx)
                    {
                        m_Scopes.back().emplace_back(m_PendingTemporaries[idx]);
                    }
                    m_PendingTemporaries.resize(k_OuterTempCount);
                    hasScrutineeScope = true;
                }
            }
            const size_t k_ArmTempBase = m_PendingTemporaries.size();
            m_Scopes.emplace_back();
            if (bindPayload && k_Symbol >= 0)
            {
                if (Debug() && !arm.m_Bindings.empty())
                {
                    DebugVariable(arm.m_Bindings[0], arm.m_Span.m_Start, k_PayloadType,
                                  m_Locals.at(k_Symbol).m_Slot.m_Ptr, 0);
                }
                if (!k_Borrowed && k_PayloadType.NeedsCleanup())
                {
                    auto resource = LocalResource(k_Symbol, k_PayloadType);
                    m_Fn.Store(m_Fn.Boolean(true), resource.m_Flag);
                    ResetMoved(k_Symbol);
                    m_Scopes.back().emplace_back(std::move(resource));
                }
            }
            Value result;
            if (arm.m_Body)
            {
                ArmStatements(arm);
            }
            if (arm.m_Expr && !m_Fn.Ended())
            {
                if (arm.m_Terminates)
                {
                    NeverArm(*arm.m_Expr);
                }
                else if (dest)
                {
                    Into(*arm.m_Expr, dest);
                    Consume(*arm.m_Expr);
                }
                else
                {
                    result = Expression(*arm.m_Expr);
                    Consume(*arm.m_Expr);
                }
            }
            if (!m_Fn.Ended())
            {
                while (m_PendingTemporaries.size() > k_ArmTempBase)
                {
                    GuardedDrop(m_PendingTemporaries.back());
                    m_PendingTemporaries.pop_back();
                }
                CleanupFrom(m_Scopes.size() - (hasScrutineeScope && !k_ResultBorrows ? 2 : 1));
                incoming.emplace_back(result, m_Fn.Current());
                normal = true;
                Jump(k_End);
            }
            m_Scopes.pop_back();
            if (hasScrutineeScope)
            {
                m_Scopes.pop_back();
            }
        };
        if (!k_AlwaysNull)
        {
            k_LowerArm(thenArm, k_Yes, true);
        }
        if (!k_AlwaysPresent)
        {
            k_LowerArm(elseArm, k_No, false);
        }
        if (!(k_PayloadBorrows && k_ResultBorrows))
        {
            armBaseTemporaries.resize(k_OuterTempCount);
        }
        m_PendingTemporaries = std::move(armBaseTemporaries);
        if (!normal)
        {
            if (e.m_Terminates)
            {
                m_Fn.SetEnded(true);
                return {};
            }
            Begin(k_End);
            if (!dest && e.m_Type.m_Name != "void")
            {
                return m_Fn.Poison(Ir(e.m_Type));
            }
            return {};
        }
        Begin(k_End);
        if (!dest && e.m_Type.m_Name != "void")
        {
            return m_Fn.Phi(Ir(e.m_Type), incoming);
        }
        return {};
    }
    // A struct or tuple may have only catch-all arms, with no destructuring pattern.
    if (!type.m_Traits || !type.m_Traits->m_Enumeration)
    {
        return MatchingStruct(e, dest);
    }
    const auto& enumeration = *m_Program.m_Enumerations->at(type.m_Name);
    const auto* storage = k_Borrowed ? nullptr : &AllocateMatchSlot(e, enumeration);
    // An owned scrutinee is snapshotted into its match slot; bindings copy out of that slot.
    Addr scrutinee;
    if (k_Borrowed)
    {
        // A reference erases its referent's type in the IR.
        scrutinee = Referent(*e.m_Args[0], enumeration.m_Type);
    }
    else
    {
        scrutinee = storage->m_Pointer;
        Into(*e.m_Args[0], scrutinee);
        Consume(*e.m_Args[0]);
    }
    const bool k_Backed = enumeration.HasBackingInt();
    auto tag = k_Backed ? m_Fn.Load(scrutinee) : m_Fn.Load(m_Fn.Field(scrutinee, 0));
    const auto k_End = Label();
    auto invalid = Label();
    std::vector<std::string> arms(e.m_Arms.size());
    for (auto& armLabel : arms)
    {
        armLabel = Label();
    }
    // Each variant goes to the first arm from `from` on that names it or catches all; the guard
    // of arm i failing re-dispatches from i + 1 (L8, D649). Without guards = one switch.
    const auto k_Dispatch = [&](size_t from)
    {
        auto otherwise = invalid;
        size_t wild = e.m_Arms.size();
        for (size_t j = from; j < e.m_Arms.size(); ++j)
        {
            if (e.m_Arms[j]->m_Wildcard)
            {
                otherwise = arms[j];
                wild = j;
                break;
            }
        }
        std::vector<std::pair<Value, std::string>> cases;
        std::set<size_t> seen;
        const auto k_TagIr = tag.m_Type;
        for (size_t j = from; j < wild; ++j)
        {
            if (seen.insert(e.m_Arms[j]->m_VariantIndex).second)
            {
                const auto k_Variant =
                    k_Backed ? WideDecimal(enumeration.m_Variants.at(e.m_Arms[j]->m_VariantIndex).m_DiscriminantValue)
                             : std::to_string(e.m_Arms[j]->m_VariantIndex);
                cases.emplace_back(m_Fn.Integer(k_TagIr, k_Variant), arms[j]);
            }
        }
        m_Fn.Switch(tag, otherwise, cases);
    };
    k_Dispatch(0);
    std::map<size_t, std::string> retries;
    Begin(invalid);
    m_Fn.Unreachable();
    auto outerTemporaries = m_PendingTemporaries;
    if (e.m_StatementMatch)
    {
        m_Scopes.emplace_back();
        for (const auto& resource : m_PendingTemporaries)
        {
            m_Scopes.back().emplace_back(resource);
        }
        m_PendingTemporaries.clear();
        outerTemporaries.clear();
    }
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t armIndex = 0; armIndex < e.m_Arms.size(); ++armIndex)
    {
        const auto& arm = *e.m_Arms[armIndex];
        Begin(arms[armIndex]);
        if (!arm.m_FieldTests.empty())
        {
            auto [retry, fresh] = retries.try_emplace(armIndex + 1);
            if (fresh)
            {
                retry->second = Label();
            }
            const auto k_Pass = Label();
            TestMatchFields(arm, scrutinee, true, k_Pass, retry->second);
            Begin(k_Pass);
        }
        m_PendingTemporaries = outerTemporaries;
        m_Scopes.emplace_back();
        for (size_t i = 0; i < arm.m_Symbols.size(); ++i)
        {
            if (arm.m_Symbols[i] >= 0)
            {
                StatementLocal(arm.m_Symbols[i], arm.m_Types[i]);
                if (Debug() && i < arm.m_Bindings.size())
                {
                    DebugVariable(arm.m_Bindings[i], arm.m_Span.m_Start, arm.m_Types[i],
                                  m_Locals.at(arm.m_Symbols[i]).m_Slot.m_Ptr, 0);
                }
            }
        }
        if (arm.m_Wildcard)
        {
            if (!k_Borrowed && enumeration.m_Type.NeedsCleanup())
            {
                m_Fn.Store(m_Fn.Boolean(true), storage->m_Flag);
                m_Scopes.back().emplace_back(ResourceSlot{storage->m_Pointer, storage->m_Flag, enumeration.m_Type});
            }
        }
        else if (!arm.m_PayloadPatterns.empty())
        {
            for (size_t i = 0; i < arm.m_Symbols.size(); ++i)
            {
                const int k_Symbol = arm.m_Symbols[i];
                if (k_Symbol < 0)
                {
                    continue;
                }
                const Type& bindingType =
                    k_Borrowed && arm.m_Types[i].Reference() ? *arm.m_Types[i].m_Element : arm.m_Types[i];
                if (bindingType.m_Form == Type::Form::Named && bindingType.m_Name == "void")
                {
                    if (k_Borrowed)
                    {
                        m_Fn.Store(m_Fn.Field(scrutinee, arm.m_VariantIndex + 1).Value(m_Types), Place(k_Symbol));
                    }
                    continue;
                }
                const auto& p = arm.m_FieldPaths[i];
                const Addr k_Pointer = MatchFieldPath(m_Fn.Field(scrutinee, arm.m_VariantIndex + 1, p[0]), p, 1);
                if (k_Borrowed)
                {
                    m_Fn.Store(k_Pointer.Value(m_Types), Place(k_Symbol));
                }
                else
                {
                    Transfer(Place(k_Symbol), k_Pointer, arm.m_Types[i]);
                    if (arm.m_Types[i].NeedsCleanup())
                    {
                        m_Fn.Store(m_Fn.Boolean(true), m_Locals.at(k_Symbol).m_Live);
                        ResetMoved(k_Symbol);
                        m_Scopes.back().emplace_back(LocalResource(k_Symbol, arm.m_Types[i]));
                    }
                }
            }
            if (!k_Borrowed)
            {
                for (size_t d = 0; d < arm.m_DropPaths.size(); ++d)
                {
                    const auto& [k_Dpath, k_Dty] = arm.m_DropPaths[d];
                    if (!k_Dty.NeedsCleanup())
                    {
                        continue; // generic path; this instance's type needs no drop
                    }
                    const auto k_Df = m_Fn.Flag("%md" + std::to_string(armIndex) + "." + std::to_string(d));
                    m_Fn.Store(m_Fn.Boolean(true), k_Df);
                    const Addr k_Ptr =
                        MatchFieldPath(m_Fn.Field(storage->m_Pointer, arm.m_VariantIndex + 1, k_Dpath[0]), k_Dpath, 1);
                    m_Scopes.back().emplace_back(ResourceSlot{k_Ptr, k_Df, k_Dty});
                }
            }
        }
        else
        {
            const auto& fields = enumeration.m_Variants[arm.m_VariantIndex].m_Fields;
            for (size_t i = 0; i < fields.size(); ++i)
            {
                const auto k_Found = std::find(arm.m_FieldIndices.begin(), arm.m_FieldIndices.end(), i);
                const auto k_Binding = static_cast<size_t>(k_Found - arm.m_FieldIndices.begin());
                if (k_Found != arm.m_FieldIndices.end() && arm.m_Symbols[k_Binding] >= 0)
                {
                    const auto k_Pointer = m_Fn.Field(scrutinee, arm.m_VariantIndex + 1, i);
                    const auto k_Symbol = arm.m_Symbols[k_Binding];
                    if (k_Borrowed)
                    {
                        m_Fn.Store(k_Pointer.Value(m_Types), Place(k_Symbol));
                    }
                    else
                    {
                        Transfer(Place(k_Symbol), k_Pointer, arm.m_Types[k_Binding]);
                    }
                    if (!k_Borrowed && fields[i].m_Type.NeedsCleanup())
                    {
                        m_Fn.Store(m_Fn.Boolean(true), m_Locals.at(k_Symbol).m_Live);
                        ResetMoved(k_Symbol);
                        m_Scopes.back().emplace_back(LocalResource(k_Symbol, fields[i].m_Type));
                    }
                }
                else if (!k_Borrowed && fields[i].m_Type.NeedsCleanup())
                {
                    const auto k_Pointer = m_Fn.Field(storage->m_Pointer, arm.m_VariantIndex + 1, i);
                    const auto& flag = storage->m_Fields[arm.m_VariantIndex][i];
                    m_Fn.Store(m_Fn.Boolean(true), flag);
                    m_Scopes.back().emplace_back(ResourceSlot{k_Pointer, flag, fields[i].m_Type});
                }
            }
        }
        if (arm.m_Guard)
        {
            MatchGuard(arm, armIndex, outerTemporaries, retries);
        }
        Value result;
        if (arm.m_Body)
        {
            ArmStatements(arm);
        }
        if (arm.m_Expr && !m_Fn.Ended())
        {
            if (arm.m_Terminates)
            {
                NeverArm(*arm.m_Expr);
            }
            else if (dest)
            {
                Into(*arm.m_Expr, dest);
                Consume(*arm.m_Expr);
            }
            else
            {
                result = Expression(*arm.m_Expr);
                Consume(*arm.m_Expr);
            }
        }
        if (!m_Fn.Ended())
        {
            while (m_PendingTemporaries.size() > outerTemporaries.size())
            {
                GuardedDrop(m_PendingTemporaries.back());
                m_PendingTemporaries.pop_back();
            }
            CleanupFrom(m_Scopes.size() - 1);
            incoming.emplace_back(result, m_Fn.Current());
            normal = true;
            Jump(k_End);
        }
        m_Scopes.pop_back();
    }
    for (const auto& [k_From, k_At] : retries)
    {
        Begin(k_At);
        // A guard may have run code that changed the scrutinee: dispatch on the tag it holds now.
        tag = k_Backed ? m_Fn.Load(scrutinee) : m_Fn.Load(m_Fn.Field(scrutinee, 0));
        k_Dispatch(k_From);
    }
    m_PendingTemporaries = std::move(outerTemporaries);
    if (!normal)
    {
        if (e.m_StatementMatch)
        {
            m_Scopes.pop_back();
        }
        m_Fn.SetEnded(true);
        return {};
    }
    Begin(k_End);
    Value result;
    if (!dest && e.m_Type.m_Name != "void")
    {
        result = m_Fn.Phi(Ir(e.m_Type), incoming);
    }
    if (e.m_StatementMatch)
    {
        CleanupFrom(m_Scopes.size() - 1);
        m_Scopes.pop_back();
    }
    return result;
}
// L8 (D649): the arm's bindings are set up; a false guard un-owns them (their flags drop to
// false, the scrutinee slot still holds the bits: the guard cannot move, E0313) and
// re-dispatches from the next arm.
void Backend::MatchGuard(const MatchArm& arm, size_t armIndex, const std::vector<ResourceSlot>& outerTemporaries,
                         std::map<size_t, std::string>& retries)
{
    const auto k_Passed = Expression(*arm.m_Guard);
    while (m_PendingTemporaries.size() > outerTemporaries.size())
    {
        GuardedDrop(m_PendingTemporaries.back());
        m_PendingTemporaries.pop_back();
    }
    const auto k_Pass = Label();
    const auto k_Reject = Label();
    m_Fn.Br(k_Passed, k_Pass, k_Reject);
    Begin(k_Reject);
    for (const auto& action : m_Scopes.back())
    {
        if (!action.m_Deferred)
        {
            m_Fn.Store(m_Fn.Boolean(false), action.m_Resource.m_Flag);
        }
    }
    auto [retry, fresh] = retries.try_emplace(armIndex + 1);
    if (fresh)
    {
        retry->second = Label();
    }
    Jump(retry->second);
    Begin(k_Pass);
}
} // namespace Agni::Lowering
