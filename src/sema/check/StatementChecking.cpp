#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
void RecordRuleFailure(Checker& checker, Source& source, DiagnosticRules::Rule rule, Span span, std::string message,
                       std::string operation, std::string note, std::string place = {},
                       std::initializer_list<DiagnosticRules::LocalOrigin> origins = {})
{
    auto diagnostic =
        DiagnosticRules::Error(source, rule, span, std::move(message), std::move(operation), std::move(note));
    if (diagnostic.m_Facts)
    {
        auto& facts = *diagnostic.m_Facts;
        facts.m_Place = std::move(place);
        for (const auto& item : origins)
        {
            if (item.m_Span.m_Start < item.m_Span.m_End && item.m_Span.m_End <= source.m_Text.size())
            {
                facts.m_Origin.push_back({item.m_Role, source.Locate(item.m_Span), item.m_Message});
            }
        }
    }
    checker.RecordStop(source, std::move(diagnostic));
}
} // namespace

// SA.6 slice 2 (D-C295): the stream kind fn `leaf` of `home` declares by
// `@runtime::print("kind")` (the choice's index), none when it carries no such annotation.
auto Checker::PrintStream(const Module& home, const std::string& leaf) -> std::optional<uint64_t>
{
    const auto* entry = Annotations::Find("runtime", "print");
    for (const auto& f : home.m_Functions)
    {
        if (f.m_Name != leaf)
        {
            continue;
        }
        for (const auto& a : f.m_Annotations)
        {
            if (a.m_Space != "runtime" || a.m_Name != "print" || !a.m_Text || !entry)
            {
                continue;
            }
            const auto k_At = std::ranges::find(entry->m_Choices, std::string_view(*a.m_Text));
            if (k_At != entry->m_Choices.end())
            {
                return static_cast<uint64_t>(k_At - entry->m_Choices.begin());
            }
        }
    }
    return std::nullopt;
}
// SA.6 slice 2 (D-C295): the one type of `home` conforming to `fmt::Handler` (its leaf
// name), empty when there is none or more than one.
auto Checker::PrintHandlerType(const Module& home) const -> std::string
{
    const auto* marker = HandlerMarker();
    std::string found;
    size_t count = 0;
    const auto k_Prefix = home.m_Name + '.';
    for (const auto& [k_Interface, k_Key] : m_Program.m_Conformances)
    {
        if (k_Interface != marker || !k_Key.starts_with(k_Prefix) ||
            k_Key.find('.', k_Prefix.size()) != std::string::npos)
        {
            continue;
        }
        found = k_Key.substr(k_Prefix.size());
        ++count;
    }
    return count == 1 ? found : std::string{};
}
auto Checker::PrintStatement(Stmt& st) -> bool
{
    if ((st.m_Kind != Stmt::Kind::Expression && st.m_Kind != Stmt::Kind::Discard && st.m_Kind != Stmt::Kind::Return &&
         st.m_Kind != Stmt::Kind::Match) ||
        !st.m_Expr)
    {
        return false;
    }
    E* slot = &st.m_Expr;
    if (st.m_Kind == Stmt::Kind::Match)
    {
        if (st.m_Expr->m_Kind != Expr::Kind::Match || st.m_Expr->m_Args.empty())
        {
            return false;
        }
        slot = &st.m_Expr->m_Args[0];
    }
    if ((*slot)->m_Kind == Expr::Kind::Try && (*slot)->m_Args.size() == 1)
    {
        slot = &(*slot)->m_Args[0];
    }
    Expr& call = **slot;
    if (call.m_Kind != Expr::Kind::Call || call.m_Args.size() != 1 || !TextOperand(*call.m_Args[0]) ||
        m_Scopes.HasLocalRoot(call.m_Text))
    {
        return false;
    }
    // SA.6 slice 2 (D-C295): the callee declares the rewrite: `@runtime::print("kind")` on a
    // shipped-std fn; its module's `fmt::Handler` type is the hidden local.
    const auto k_Member = FindModuleMember(m_Program, m_Unit, call.m_Text);
    if (!k_Member)
    {
        return false;
    }
    const auto k_Stream = PrintStream(*k_Member->first, k_Member->second);
    const auto k_Handler = k_Stream ? PrintHandlerType(*k_Member->first) : std::string{};
    if (k_Handler.empty())
    {
        return false;
    }
    std::string home;
    for (size_t i = 0; i < m_Program.m_Units.size(); ++i)
    {
        if (&m_Program.m_Units[i]->m_Module == k_Member->first && m_Program.m_Units[i]->m_ShippedStd)
        {
            home = "$print_home" + std::to_string(i);
            if (!m_Unit.m_Imports.contains(home))
            {
                if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
                {
                    DeferNonInstanceTask();
                    return false;
                }
                m_Unit.m_Imports.try_emplace(home, i);
            }
        }
    }
    if (home.empty() || !k_Stream)
    {
        return false;
    }
    const auto k_Kind = *k_Stream;
    const Span k_Span = call.m_Span;
    const auto k_Name = "$print" + std::to_string(m_PrintHandlers++);
    auto init = MakeExpr();
    init->m_Kind = Expr::Kind::Call;
    init->m_Text = home + '.' + k_Handler + ".to";
    init->m_ModuleSegments = m_Module.m_LanguageMode == LanguageMode::Beta2026 ? 2 : 1;
    init->m_TypeLevelPath = m_Module.m_LanguageMode == LanguageMode::Beta2026;
    init->m_Span = k_Span;
    init->m_Args.push_back(HandlerNumber(k_Kind, k_Span));
    auto binding = MakeStmt();
    binding->m_Kind = Stmt::Kind::Binding;
    binding->m_Span = k_Span;
    binding->m_Name = k_Name;
    binding->m_MutableBinding = true;
    binding->m_Expr = std::move(init);
    auto write = MakeExpr();
    write->m_Kind = Expr::Kind::Call;
    write->m_Text = k_Name + ".try_write";
    write->m_Span = k_Span;
    write->m_Args.push_back(std::move(call.m_Args[0]));
    *slot = std::move(write);
    Stmt block;
    block.m_Kind = Stmt::Kind::Block;
    block.m_Span = st.m_Span;
    block.m_Statements.push_back(std::move(binding));
    const bool k_IsInferredReturn = m_InferredReturn.m_Site == &st;
    block.m_Statements.push_back(MakeStmt(std::move(st)));
    if (k_IsInferredReturn)
    {
        m_InferredReturn.m_Site = block.m_Statements.back().Get();
    }
    st = std::move(block);
    return true;
}
// L1 slice 2: whether a struct type (an instance answers by its template) declares method
// `name`, without the lookup's diagnostics.
auto Checker::HasMethod(Type type, const std::string& name) -> bool
{
    while (type.Reference() || type.m_Form == Type::Form::Owner)
    {
        type = *type.m_Element;
    }
    const auto k_Structure = m_Program.m_Structures->find(type.m_Name);
    if (k_Structure == m_Program.m_Structures->end())
    {
        return false;
    }
    const auto* named = k_Structure->second->m_InstanceOf ? k_Structure->second->m_InstanceOf : k_Structure->second;
    const auto k_Qualified = named->m_Name + '.' + name;
    for (const auto& target : m_Program.m_Units)
    {
        if (target->m_Module.m_Name != k_Structure->second->m_ModuleName)
        {
            continue;
        }
        for (const auto& f : target->m_Module.m_Functions)
        {
            if (f.m_Name == k_Qualified)
            {
                return true;
            }
        }
    }
    const auto* methods = k_Structure->second->m_InterfaceMethods.get();
    return methods && methods->contains(name);
}
auto Checker::MethodCall(E receiver, const std::string& method, Span span) const -> E
{
    auto call = MakeExpr();
    call->m_Span = span;
    if (receiver->m_Kind == Expr::Kind::Name)
    {
        call->m_Kind = Expr::Kind::Call;
        call->m_Text = receiver->m_Text + "." + method;
    }
    else
    {
        call->m_Kind = Expr::Kind::MethodCall;
        call->m_Text = method;
        call->m_Args.push_back(std::move(receiver));
    }
    return call;
}
// L1 slice 2 (D631, D-C265): the parser wrote `for (x in xs)` as the view index loop
// `{ [let $aN = v;] let $sN = &xs[..]; var $iN: usize = 0; for (; $iN < $sN.len(); $iN += 1)
// { let x = &$sN[$iN]; body } }`. `told` = the iterable's type. Arrays / views keep it. A
// container with `as_slice()` (`as_mut_slice()` for `&mut xs`) keeps the index loop over
// that view. Anything with `next()` (std::iter::Iterator), or with `iter()` / `iter_mut()`
// giving one, becomes `{ .. var $sN = it; for (; true;) { if let x = $sN.next() { body }
// else { break; } } }`, so labels / `continue` still target the loop.
// L1 slice 5 (D631, D-C268): `for (x in r)` over a std::ops::Range / RangeInclusive value
// counts a copy: `{ var $sN = r; for (; $sN.start < $sN.end; $sN.start += 1) { let x =
// $sN.start; body } }` (`<=` for RangeInclusive), the same counting loop as `a..b`.
void Checker::RangeValueForm(Stmt& st, size_t at, bool inclusive, bool borrowed)
{
    auto& view = *st.m_Statements[at];
    const Span k_Head = view.m_Span;
    const std::string k_Counter = view.m_Name;
    const auto k_RangeField = [&](const char* name, Span span)
    {
        auto base = MakeExpr();
        base->m_Kind = Expr::Kind::Name;
        base->m_Text = k_Counter;
        base->m_Span = span;
        auto member = MakeExpr();
        member->m_Kind = Expr::Kind::Member;
        member->m_Text = name;
        member->m_Span = span;
        member->m_Args.push_back(std::move(base));
        return member;
    };
    view.m_MutableBinding = true;
    view.m_Expr = std::move(view.m_Expr->m_Args[0]->m_Args[0]);
    // `for (i in &r)` / a `&Range<T>` value: the counter is a copy of the range itself, so
    // `start` steps in the copy, never through the reference (E0104 otherwise).
    if (view.m_Expr->m_Kind == Expr::Kind::Borrow && view.m_Expr->m_Text == "&")
    {
        view.m_Expr = std::move(view.m_Expr->m_Args[0]);
    }
    else if (borrowed)
    {
        auto dereference = MakeExpr();
        dereference->m_Kind = Expr::Kind::Dereference;
        dereference->m_Span = view.m_Expr->m_Span;
        dereference->m_Args.push_back(std::move(view.m_Expr));
        view.m_Expr = std::move(dereference);
    }
    const std::string k_IndexName = st.m_Statements[at + 1]->m_Name;
    if (!st.m_ForEnumerate)
    {
        st.m_Statements.erase(st.m_Statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
    }
    auto& loop = *st.m_Statements.back();
    auto compare = MakeExpr();
    compare->m_Kind = Expr::Kind::Binary;
    compare->m_Text = inclusive ? "<=" : "<";
    compare->m_Span = k_Head;
    compare->m_Args.push_back(k_RangeField("start", k_Head));
    compare->m_Args.push_back(k_RangeField("end", k_Head));
    loop.m_Condition = std::move(compare);
    loop.m_Increment->m_Place = k_RangeField("start", k_Head);
    auto& element = *loop.m_Body->m_Statements[0];
    if (st.m_ForEnumerate)
    {
        auto idx = MakeExpr();
        idx->m_Kind = Expr::Kind::Name;
        idx->m_Text = k_IndexName;
        idx->m_Span = element.m_Span;
        auto pair = MakeExpr();
        pair->m_Kind = Expr::Kind::Initializer;
        pair->m_Text = "$tuple";
        pair->m_Span = element.m_Span;
        pair->m_FieldNames = {"0", "1"};
        pair->m_Args.push_back(std::move(idx));
        pair->m_Args.push_back(k_RangeField("start", element.m_Span));
        element.m_Expr = std::move(pair);
        auto bump = MakeStmt();
        bump->m_Kind = Stmt::Kind::Assign;
        bump->m_Op = "+=";
        bump->m_Span = k_Head;
        bump->m_Place = MakeExpr();
        bump->m_Place->m_Kind = Expr::Kind::Name;
        bump->m_Place->m_Text = k_IndexName;
        bump->m_Place->m_Span = k_Head;
        bump->m_Expr = MakeExpr();
        bump->m_Expr->m_Kind = Expr::Kind::Integer;
        bump->m_Expr->m_Text = "1";
        bump->m_Expr->m_Span = k_Head;
        loop.m_Body->m_Statements.insert(loop.m_Body->m_Statements.begin() + 1, std::move(bump));
    }
    else
    {
        element.m_Expr = k_RangeField("start", element.m_Span);
    }
    if (inclusive)
    {
        // HX1.4 (L627, L1636): a RangeInclusive value ending at the type max stops there.
        auto flag = InclusiveRangeStep(
            loop,
            [&](Span span)
            {
                return k_RangeField("start", span);
            },
            [&](Span span)
            {
                return k_RangeField("end", span);
            },
            k_Counter + "$g", k_Head);
        st.m_Statements.insert(st.m_Statements.end() - 1, std::move(flag));
    }
}
void Checker::PromoteLoopElementBorrowMut(Stmt& st)
{
    if (st.m_Statements.empty() || !st.m_Statements.back() || !st.m_Statements.back()->m_Body)
    {
        return;
    }
    auto& loopBody = *st.m_Statements.back()->m_Body;
    if (!loopBody.m_Statements.empty() && loopBody.m_Statements[0] && loopBody.m_Statements[0]->m_Expr)
    {
        Expr* elem = loopBody.m_Statements[0]->m_Expr.Get();
        if (st.m_ForEnumerate && elem->m_Kind == Expr::Kind::Initializer && elem->m_Args.size() == 2)
        {
            elem = elem->m_Args[1].Get();
        }
        if (elem && elem->m_Kind == Expr::Kind::Borrow && elem->m_Text == "&")
        {
            elem->m_Text = "&mut";
        }
    }
}
void Checker::ForInForm(Stmt& st, size_t at, const std::optional<Type>& told)
{
    st.m_ForIn = false;
    if (!told)
    {
        return;
    }
    const bool k_ToldMut = told->m_Form == Type::Form::MutableReference;
    Type base = *told;
    while (base.Reference() || base.m_Form == Type::Form::Owner)
    {
        base = *base.m_Element;
    }
    if (base.m_Form == Type::Form::Array)
    {
        if (!st.m_ForExclusive && k_ToldMut && st.m_Statements[at] && st.m_Statements[at]->m_Expr &&
            st.m_Statements[at]->m_Expr->m_Kind == Expr::Kind::Borrow && st.m_Statements[at]->m_Expr->m_Text == "&")
        {
            st.m_ForExclusive = true;
            st.m_Statements[at]->m_Expr->m_Text = "&mut";
            PromoteLoopElementBorrowMut(st);
        }
        if (at == 0 && !told->Reference() && st.m_Statements[at] && st.m_Statements[at]->m_Expr &&
            st.m_Statements[at]->m_Expr->m_Kind == Expr::Kind::Borrow && !st.m_Statements[at]->m_Expr->m_Args.empty() &&
            st.m_Statements[at]->m_Expr->m_Args[0] &&
            st.m_Statements[at]->m_Expr->m_Args[0]->m_Kind == Expr::Kind::Index &&
            st.m_Statements[at]->m_Expr->m_Args[0]->m_RangeIndex &&
            !st.m_Statements[at]->m_Expr->m_Args[0]->m_Args.empty() &&
            st.m_Statements[at]->m_Expr->m_Args[0]->m_Args[0])
        {
            auto& receiver = st.m_Statements[at]->m_Expr->m_Args[0]->m_Args[0];
            const auto k_IsCompositeConst = [&](const auto& self, const Expr& expr) -> bool
            {
                if (expr.m_Kind == Expr::Kind::Member || expr.m_Kind == Expr::Kind::Index)
                {
                    return !expr.m_Args.empty() && expr.m_Args[0] && self(self, *expr.m_Args[0]);
                }
                if (expr.m_Kind == Expr::Kind::Name)
                {
                    const auto k_Dot = expr.m_Text.find('.');
                    const auto k_Root = k_Dot == std::string::npos ? expr.m_Text : expr.m_Text.substr(0, k_Dot);
                    bool foundInScope = false;
                    for (auto scope = m_Scopes.ReverseBegin(); scope != m_Scopes.ReverseEnd(); ++scope)
                    {
                        if (const auto k_Found = scope->find(k_Root); k_Found != scope->end())
                        {
                            if (k_Found->second.m_Composite != nullptr)
                            {
                                return true;
                            }
                            foundInScope = true;
                            break;
                        }
                    }
                    if (!foundInScope)
                    {
                        if (const auto* sym = FindImportedSymbol(m_Unit, k_Root);
                            sym && sym->m_Kind == Unit::ImportedSymbol::Kind::Constant &&
                            sym->m_Unit < m_Program.m_Units.size() &&
                            m_Program.m_Units[sym->m_Unit]->m_Module.m_ConstantIndex)
                        {
                            const Constant* found =
                                LookupConstantOrAbort(m_Program.m_Units[sym->m_Unit]->m_Module, sym->m_Name);
                            return found && CompositeConstant(*found);
                        }
                    }
                    if (!foundInScope && k_Dot != std::string::npos)
                    {
                        if (const auto k_Selected = FindModuleMember(m_Program, m_Unit, expr.m_Text);
                            k_Selected && k_Selected->first && k_Selected->first->m_ConstantIndex)
                        {
                            const Constant* found = LookupConstantOrAbort(*k_Selected->first, k_Selected->second);
                            return found && CompositeConstant(*found);
                        }
                    }
                    return false;
                }
                return expr.m_Kind == Expr::Kind::Binary || expr.m_Kind == Expr::Kind::Unary ||
                       expr.m_Kind == Expr::Kind::Cast || expr.m_Kind == Expr::Kind::ArrayLiteral ||
                       expr.m_Kind == Expr::Kind::ArrayRepeat || expr.m_Kind == Expr::Kind::Call ||
                       expr.m_Kind == Expr::Kind::MethodCall || expr.m_Kind == Expr::Kind::Try ||
                       expr.m_Kind == Expr::Kind::Match || expr.m_Kind == Expr::Kind::Initializer;
            };
            const bool k_NeedsHoist = k_IsCompositeConst(k_IsCompositeConst, *receiver);
            if (Aborted())
            {
                return;
            }
            if (k_NeedsHoist)
            {
                const Span k_Head = st.m_Statements[at]->m_Span;
                const std::string k_ViewName = st.m_Statements[at]->m_Name;
                const std::string k_Tag = k_ViewName.size() > 2 ? k_ViewName.substr(2) : "0";
                const std::string k_Owner = "$a" + k_Tag;
                auto bind = MakeStmt();
                bind->m_Kind = Stmt::Kind::Binding;
                bind->m_Span = k_Head;
                bind->m_Name = k_Owner;
                bind->m_MutableBinding = st.m_ForExclusive;
                bind->m_Expr = std::move(receiver);
                auto ref = MakeExpr();
                ref->m_Kind = Expr::Kind::Name;
                ref->m_Text = k_Owner;
                ref->m_Span = k_Head;
                receiver = std::move(ref);
                st.m_Statements.insert(st.m_Statements.begin() + static_cast<std::ptrdiff_t>(at), std::move(bind));
            }
        }
        return;
    }
    if (base.m_Form == Type::Form::Parameter || !m_Program.m_Structures->contains(base.m_Name))
    {
        return; // views, arrays and anything else keep the index form (its errors)
    }
    const auto* rangeType = m_Program.m_Structures->at(base.m_Name);
    const bool k_Inclusive = m_Program.IsLangItem(LangItem::RangeInclusive, rangeType);
    if (k_Inclusive || m_Program.IsLangItem(LangItem::Range, rangeType))
    {
        if (rangeType->m_InstanceArgs.size() != 1 || !rangeType->m_InstanceArgs[0].Integer())
        {
            FailNonthrowing(m_S, "E0102", "a `for` over a range needs integer bounds, found " + DisplayType(*told),
                            st.m_Statements[at]->m_Span);
            return;
        }
        RangeValueForm(st, at, k_Inclusive, told->Reference());
        return;
    }
    auto& view = *st.m_Statements[at];
    auto& receiver = view.m_Expr->m_Args[0]->m_Args[0];
    const Span k_Head = view.m_Span;
    const bool k_Exclusive = st.m_ForExclusive || k_ToldMut;
    if (k_Exclusive && !st.m_ForExclusive)
    {
        st.m_ForExclusive = true;
        PromoteLoopElementBorrowMut(st);
    }
    E iterator;
    E place; // `&mut w` over a ref-struct iterator: `w.next()` runs on the place itself
    if (HasMethod(base, "next"))
    {
        if (k_Exclusive && base.RefStruct())
        {
            // A reference to a ref struct cannot be bound (E0902), so no `$sN = &mut w`;
            // each step borrows `w` for its `next()` call only.
            place = std::move(receiver);
        }
        else
        {
            iterator = std::move(receiver);
            if (!k_Exclusive && iterator->m_Kind == Expr::Kind::Name && iterator->m_Text.starts_with("$a"))
            {
                // `for (v in make())`: the call result lives in the hidden `$aN`; the loop's
                // iterator takes it over (a noncopyable iterator would otherwise be E0205).
                auto moved = MakeExpr();
                moved->m_Kind = Expr::Kind::Move;
                moved->m_Text = "move";
                moved->m_Span = iterator->m_Span;
                moved->m_Args.push_back(std::move(iterator));
                iterator = std::move(moved);
            }
            if (k_Exclusive && !k_ToldMut)
            {
                auto borrow = MakeExpr();
                borrow->m_Kind = Expr::Kind::Borrow;
                borrow->m_Text = "&mut";
                borrow->m_Span = k_Head;
                borrow->m_Args.push_back(std::move(iterator));
                iterator = std::move(borrow);
            }
        }
    }
    else if (const char* slice = k_Exclusive ? "as_mut_slice" : "as_slice"; HasMethod(base, slice))
    {
        view.m_Expr = MethodCall(std::move(receiver), slice, k_Head);
        return;
    }
    else if (const char* iter = k_Exclusive ? "iter_mut" : "iter"; HasMethod(base, iter))
    {
        iterator = MethodCall(std::move(receiver), iter, k_Head);
    }
    else
    {
        FailNonthrowing(m_S, "E0102",
                        "cannot iterate over " + DisplayType(*told) +
                            ": a `for` takes a range, an array, a view, a container with `" +
                            (k_Exclusive ? "as_mut_slice" : "as_slice") +
                            "()` or a std::iter::Iterator (`next(self: &mut Self): Self.Item?`)",
                        k_Head);
        return;
    }
    const std::string k_ViewName = view.m_Name;
    const std::string k_IndexName = st.m_Statements[at + 1]->m_Name;
    const bool k_Enumerating = st.m_ForEnumerate;
    if (place)
    {
        // Drop the view (and index unless enumerating); the loop statement slides into `at`.
        const auto k_First = st.m_Statements.begin() + static_cast<std::ptrdiff_t>(at);
        st.m_Statements.erase(k_First, k_First + (k_Enumerating ? 1 : 2));
    }
    else
    {
        view.m_MutableBinding = true;
        view.m_Expr = std::move(iterator);
        if (!k_Enumerating)
        {
            st.m_Statements.erase(st.m_Statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
        }
    }
    auto& loop = *st.m_Statements.back();
    auto truth = MakeExpr();
    truth->m_Kind = Expr::Kind::Boolean;
    truth->m_Text = "true";
    truth->m_Span = k_Head;
    loop.m_Condition = std::move(truth);
    loop.m_Increment = nullptr;
    auto& body = *loop.m_Body;
    auto element = std::move(body.m_Statements[0]);
    std::vector<S> tailParts;
    for (size_t k = 1; k + 1 < body.m_Statements.size(); ++k)
    {
        tailParts.push_back(std::move(body.m_Statements[k]));
    }
    auto user = std::move(body.m_Statements.back());
    auto step = MakeStmt();
    step->m_Kind = Stmt::Kind::IfLet;
    const bool k_WrapBody = k_Enumerating || element->m_Destructure || !tailParts.empty();
    const std::string k_IterItem = k_WrapBody ? (k_ViewName + "$it") : element->m_Name.Str();
    step->m_Name = k_IterItem;
    step->m_Span = {element->m_Span.m_Start, user->m_Span.m_End};
    auto name = MakeExpr();
    name->m_Kind = Expr::Kind::Name;
    name->m_Text = k_ViewName;
    name->m_Span = element->m_Span;
    step->m_Condition = MethodCall(place ? std::move(place) : std::move(name), "next", element->m_Span);
    if (k_WrapBody)
    {
        auto wrapped = MakeStmt();
        wrapped->m_Kind = Stmt::Kind::Block;
        wrapped->m_Span = user->m_Span;
        auto itemName = MakeExpr();
        itemName->m_Kind = Expr::Kind::Name;
        itemName->m_Text = k_IterItem;
        itemName->m_Span = element->m_Span;
        auto movedItem = MakeExpr();
        movedItem->m_Kind = Expr::Kind::Move;
        movedItem->m_Text = "move";
        movedItem->m_Span = element->m_Span;
        movedItem->m_Args.push_back(std::move(itemName));
        if (k_Enumerating)
        {
            auto idx = MakeExpr();
            idx->m_Kind = Expr::Kind::Name;
            idx->m_Text = k_IndexName;
            idx->m_Span = element->m_Span;
            auto pair = MakeExpr();
            pair->m_Kind = Expr::Kind::Initializer;
            pair->m_Text = "$tuple";
            pair->m_Span = element->m_Span;
            pair->m_FieldNames = {"0", "1"};
            pair->m_Args.push_back(std::move(idx));
            pair->m_Args.push_back(std::move(movedItem));
            element->m_Expr = std::move(pair);
        }
        else
        {
            element->m_Expr = std::move(movedItem);
        }
        wrapped->m_Statements.push_back(std::move(element));
        for (auto& part : tailParts)
        {
            wrapped->m_Statements.push_back(std::move(part));
        }
        if (k_Enumerating)
        {
            auto bump = MakeStmt();
            bump->m_Kind = Stmt::Kind::Assign;
            bump->m_Op = "+=";
            bump->m_Span = k_Head;
            bump->m_Place = MakeExpr();
            bump->m_Place->m_Kind = Expr::Kind::Name;
            bump->m_Place->m_Text = k_IndexName;
            bump->m_Place->m_Span = k_Head;
            bump->m_Expr = MakeExpr();
            bump->m_Expr->m_Kind = Expr::Kind::Integer;
            bump->m_Expr->m_Text = "1";
            bump->m_Expr->m_Span = k_Head;
            wrapped->m_Statements.push_back(std::move(bump));
        }
        wrapped->m_Statements.push_back(std::move(user));
        step->m_Body = std::move(wrapped);
    }
    else
    {
        step->m_Body = std::move(user);
    }
    auto brk = MakeStmt();
    brk->m_Kind = Stmt::Kind::Break;
    brk->m_Span = k_Head;
    auto stop = MakeStmt();
    stop->m_Kind = Stmt::Kind::Block;
    stop->m_Span = k_Head;
    stop->m_Statements.push_back(std::move(brk));
    step->m_Otherwise = std::move(stop);
    body.m_Statements.clear();
    body.m_Statements.push_back(std::move(step));
}
void Checker::RejectIgnoredResult(const Stmt& st, std::optional<size_t> tryGroupEnd)
{
    const bool k_Match = st.m_Kind == Stmt::Kind::Match;
    const auto k_Span = st.m_Span;
    auto diagnostic = DiagnosticRules::Error(
        m_S, k_Match ? DiagnosticRules::k_IgnoredMatch : DiagnosticRules::k_IgnoredResult, k_Span,
        k_Match ? "the result of this match must be handled or explicitly discarded"
                : "a result must be handled, propagated, returned, or explicitly discarded",
        k_Match ? "ignore-match" : "ignore",
        "Handle the failure locally, or review whether it should leave this function or be "
        "ignored.");
    const auto& type = st.m_Expr->m_Type;
    // Only written statements accept prefixes. Do not discard a Linear payload
    // or turn a synthetic match, yield or expression body into a statement.
    if (diagnostic.m_Facts && m_CurrentFunction && !m_CurrentFunction->m_ExpressionBody && !st.m_IfLetPattern &&
        k_Span.m_Start < k_Span.m_End && k_Span.m_End <= m_S.m_Text.size() &&
        (k_Match || m_S.m_Text[k_Span.m_End - 1] == ';'))
    {
        const auto k_Hash = m_Program.m_CheckIndex ? m_Program.m_CheckIndex->EditHash(m_S) : Sha256Hex(m_S.m_Text);
        const auto k_Offer = [&](const std::string& title, std::string prefix, std::optional<size_t> close = {})
        {
            if (close)
            {
                if (*close <= k_Span.m_Start || *close >= k_Span.m_End)
                {
                    return;
                }
                prefix += '(';
            }
            auto& fix = diagnostic.m_Facts->m_Reviews.emplace_back(title, m_S.m_Path, k_Hash);
            fix.m_Edits.push_back({{k_Span.m_Start, k_Span.m_Start}, prefix});
            if (close)
            {
                fix.m_Edits.push_back({{*close, *close}, ")"});
            }
            else if (k_Match && m_S.m_Text[k_Span.m_End - 1] != ';')
            {
                fix.m_Edits.push_back({{k_Span.m_End, k_Span.m_End}, ";"});
            }
        };
        // Consult the same direct wraps as try, without emitting a second
        // diagnostic for a hypothetical two-step propagation.
        if (m_Result.m_Form == Type::Form::Result && m_Result.m_Error && type.m_Form == Type::Form::Result &&
            type.m_Error && !type.m_Element->ContainsResult() && !type.m_Element->ContainsLinear() &&
            (*m_Result.m_Error == *type.m_Error || DirectWrap(WrappingEnum(*m_Result.m_Error), *type.m_Error) >= 0))
        {
            k_Offer("Propagate error with 'try'", "try ", tryGroupEnd);
        }
        if (!type.ContainsLinear())
        {
            k_Offer("Discard the result", "discard ");
        }
    }
    RecordStop(m_S, std::move(diagnostic));
}
auto Checker::Statement(Stmt& st, bool ownScope) -> bool
{
    if (PrintStatement(st))
    {
        if (Aborted())
        {
            return false;
        }
        return Statement(st, ownScope);
    }
    if (Aborted())
    {
        return false;
    }
    switch (st.m_Kind)
    {
    case Stmt::Kind::Block:
    {
        struct ScopePop
        {
            decltype(m_Scopes)& m_S;
            bool m_Active;
            ~ScopePop()
            {
                if (m_Active)
                {
                    m_S.Pop();
                }
            }
        };
        if (ownScope)
        {
            m_Scopes.Push();
        }
        const ScopePop k_BlockScope{m_Scopes, ownScope};
        // Restored on every exit, a failed check (Stop) included (R2.5 debt row).
        const DepthRestore k_Depth(m_UnsafeDepth, m_UnsafeDepth + (st.m_UnsafeBlock ? 1 : 0));
        // H7.4 slice 2: an early-exit guard (`if (!arch::has_feature("x")) { return ..; }`)
        // enables x for the rest of this block; dropped at its end, a failed check included.
        const struct GuardRestore
        {
            std::vector<std::vector<std::string>>& m_Guards;
            size_t m_Size;
            ~GuardRestore()
            {
                while (m_Guards.size() > m_Size)
                {
                    m_Guards.pop_back();
                }
            }
        } k_GuardRestore{m_FeatureGuards, m_FeatureGuards.size()};
        bool returned = false;
        if (st.m_RangeFor && st.m_Statements.size() >= 3 && st.m_Statements[0]->m_Kind == Stmt::Kind::Binding &&
            st.m_Statements[1]->m_Kind == Stmt::Kind::Binding && !st.m_Statements[0]->m_Annotation &&
            !st.m_Statements[1]->m_Annotation && st.m_Statements.back()->m_Kind == Stmt::Kind::For &&
            st.m_Statements.back()->m_Body && st.m_Statements.back()->m_Body->m_Statements.size() >= 2 &&
            st.m_Statements.back()->m_Body->m_Statements[0]->m_Kind == Stmt::Kind::Binding)
        {
            const auto k_IsNonnegUntypedLit = [](const Expr* ex)
            {
                return ex && ex->m_Kind == Expr::Kind::Integer && ex->m_Literal == Expr::Literal::Number &&
                       !ex->m_Constant;
            };
            if (k_IsNonnegUntypedLit(st.m_Statements[0]->m_Expr.Get()) &&
                k_IsNonnegUntypedLit(st.m_Statements[1]->m_Expr.Get()))
            {
                const std::string& loopVar = st.m_Statements.back()->m_Body->m_Statements[0]->m_Name;
                const auto k_ExprHasVar = [&](auto& self, const Expr* ex) -> bool
                {
                    if (!ex || ex->m_Kind == Expr::Kind::Cast)
                    {
                        return false;
                    }
                    if (ex->m_Kind == Expr::Kind::Name && ex->m_Text == loopVar)
                    {
                        return true;
                    }
                    if (ex->m_Kind == Expr::Kind::Unary &&
                        (ex->m_Text == "-" || ex->m_Text == "+" || ex->m_Text == "~"))
                    {
                        return !ex->m_Args.empty() && self(self, ex->m_Args[0].Get());
                    }
                    if (ex->m_Kind == Expr::Kind::Binary &&
                        (ex->m_Text == "+" || ex->m_Text == "-" || ex->m_Text == "*" || ex->m_Text == "/" ||
                         ex->m_Text == "%" || ex->m_Text == "&" || ex->m_Text == "|" || ex->m_Text == "^" ||
                         ex->m_Text == "<<" || ex->m_Text == ">>"))
                    {
                        return ex->m_Args.size() >= 2 &&
                               (self(self, ex->m_Args[0].Get()) || self(self, ex->m_Args[1].Get()));
                    }
                    return false;
                };
                // This scan precedes checking the body. A receiver that depends on a
                // body binding cannot be resolved or cached in the enclosing scope.
                std::vector<std::string_view> locals;
                const auto k_UsesLocal = [&](auto& self, const Expr* e) -> bool
                {
                    if (!e)
                    {
                        return false;
                    }
                    if (e->m_Kind == Expr::Kind::Name || e->m_Kind == Expr::Kind::Call)
                    {
                        const auto k_Root = std::string_view(e->m_Text).substr(0, e->m_Text.find('.'));
                        if (k_Root == loopVar || std::ranges::find(locals, k_Root) != locals.end())
                        {
                            return true;
                        }
                    }
                    return std::ranges::any_of(e->m_Args,
                                               [&](const auto& arg)
                                               {
                                                   return self(self, arg.Get());
                                               });
                };
                std::function<bool(const Expr*)> exprUsesIdx;
                std::function<bool(const Stmt*)> stmtUsesIdx;
                exprUsesIdx = [&](const Expr* ex) -> bool
                {
                    if (!ex || Aborted())
                    {
                        return false;
                    }
                    if (ex->m_Kind == Expr::Kind::Index && ex->m_Args.size() >= 2 &&
                        std::any_of(ex->m_Args.begin() + 1, ex->m_Args.end(),
                                    [&](const auto& arg)
                                    {
                                        return k_ExprHasVar(k_ExprHasVar, arg.Get());
                                    }))
                    {
                        if (k_UsesLocal(k_UsesLocal, ex->m_Args[0].Get()))
                        {
                            return true;
                        }
                        bool idxTypeUsize = true;
                        const auto k_BaseHint = Hint(ex->m_Args[0]);
                        if (Aborted())
                        {
                            return false;
                        }
                        if (k_BaseHint)
                        {
                            Type base = *k_BaseHint;
                            while (base.Reference() || base.m_Form == Type::Form::Owner)
                            {
                                base = *base.m_Element;
                            }
                            if (UserOperand(base) && !DistinctStructure(m_Program, base))
                            {
                                idxTypeUsize = false;
                                if (const Interface* iface = m_Program.LangInterface(LangItem::Index))
                                {
                                    const auto k_Key = ConformanceKey(m_Program, base);
                                    for (auto it = m_Program.m_ConformanceMethods.lower_bound({iface, k_Key, "", ""});
                                         it != m_Program.m_ConformanceMethods.end() &&
                                         std::get<0>(it->first) == iface && std::get<1>(it->first) == k_Key;
                                         ++it)
                                    {
                                        if (std::get<3>(it->first) == "index" && it->second.first &&
                                            it->second.first->m_Parameters.size() >= 2 &&
                                            it->second.first->m_Parameters[1].m_Type == Type{"usize"})
                                        {
                                            idxTypeUsize = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        if (idxTypeUsize)
                        {
                            return true;
                        }
                    }
                    for (const auto& a : ex->m_Args)
                    {
                        if (exprUsesIdx(a.Get()))
                        {
                            return true;
                        }
                    }
                    if (ex->m_UpdateBase && exprUsesIdx(ex->m_UpdateBase.Get()))
                    {
                        return true;
                    }
                    for (const auto& arm : ex->m_Arms)
                    {
                        if (!arm)
                        {
                            continue;
                        }
                        if (std::ranges::find(arm->m_Bindings, loopVar) != arm->m_Bindings.end())
                        {
                            continue;
                        }
                        const auto k_Mark = locals.size();
                        locals.insert(locals.end(), arm->m_Bindings.begin(), arm->m_Bindings.end());
                        if (exprUsesIdx(arm->m_Guard.Get()) || exprUsesIdx(arm->m_Expr.Get()) ||
                            stmtUsesIdx(arm->m_Body.Get()))
                        {
                            return true;
                        }
                        locals.resize(k_Mark);
                    }
                    return false;
                };
                stmtUsesIdx = [&](const Stmt* snode) -> bool
                {
                    if (!snode || Aborted())
                    {
                        return false;
                    }
                    if (snode->m_Kind == Stmt::Kind::Block)
                    {
                        const auto k_Mark = locals.size();
                        for (const auto& sub : snode->m_Statements)
                        {
                            if (!sub)
                            {
                                continue;
                            }
                            if (sub->m_Kind == Stmt::Kind::Binding)
                            {
                                if (exprUsesIdx(sub->m_Expr.Get()))
                                {
                                    return true;
                                }
                                if (sub->m_Name == loopVar)
                                {
                                    break;
                                }
                                locals.push_back(sub->m_Name);
                                continue;
                            }
                            if (stmtUsesIdx(sub.Get()))
                            {
                                return true;
                            }
                        }
                        locals.resize(k_Mark);
                        return false;
                    }
                    if (exprUsesIdx(snode->m_Expr.Get()) || exprUsesIdx(snode->m_Condition.Get()) ||
                        exprUsesIdx(snode->m_Place.Get()))
                    {
                        return true;
                    }
                    if (snode->m_Kind == Stmt::Kind::IfLet)
                    {
                        if (snode->m_Name != loopVar)
                        {
                            locals.push_back(snode->m_Name);
                            if (stmtUsesIdx(snode->m_Body.Get()))
                            {
                                return true;
                            }
                            locals.pop_back();
                        }
                        return stmtUsesIdx(snode->m_Otherwise.Get());
                    }
                    return stmtUsesIdx(snode->m_Init.Get()) || stmtUsesIdx(snode->m_Body.Get()) ||
                           stmtUsesIdx(snode->m_Otherwise.Get()) || stmtUsesIdx(snode->m_Increment.Get());
                };
                const bool k_UsesIdx = stmtUsesIdx(st.m_Statements.back()->m_Body->m_Statements[1].Get());
                if (Aborted())
                {
                    return false;
                }
                if (k_UsesIdx)
                {
                    st.m_Statements[0]->m_Annotation = Type{"usize"};
                    st.m_Statements[1]->m_Annotation = Type{"usize"};
                }
            }
        }
        for (size_t i = 0; i < st.m_Statements.size(); ++i)
        {
            if (st.m_ForIn && i == 0 && !st.m_Statements[0]->m_Name.StartsWith("$a"))
            {
                const auto k_IterHint = Hint(st.m_Statements[0]->m_Expr->m_Args[0]->m_Args[0]);
                if (Aborted())
                {
                    return false;
                }
                ForInForm(st, 0, k_IterHint);
                if (Aborted())
                {
                    return false;
                }
            }
            else if (st.m_ForIn && i == 1)
            {
                ForInForm(st, 1, st.m_Statements[0]->m_Type);
                if (Aborted())
                {
                    return false;
                }
            }
            auto& child = st.m_Statements[i];
            m_ExitGuard.clear();
            const size_t k_FormMark = m_StatementForms.size();
            const bool k_R = Statement(*child);
            if (Aborted())
            {
                return false;
            }
            returned = returned || k_R;
            if (child->m_Destructure && child->m_Destructure->m_AllowRef && child->m_Type.Reference())
            {
                const std::string k_RefOp = child->m_Type.m_Form == Type::Form::MutableReference ? "&mut" : "&";
                int nestDepth = 1;
                for (size_t j = i + 1; j < st.m_Statements.size() && nestDepth > 0; ++j)
                {
                    auto& part = *st.m_Statements[j];
                    if (part.m_Destructure)
                    {
                        ++nestDepth;
                    }
                    if (part.m_DestructureEnd)
                    {
                        --nestDepth;
                        continue;
                    }
                    if (part.m_Kind == Stmt::Kind::Binding && part.m_Expr && part.m_Expr->m_Kind == Expr::Kind::Move &&
                        !part.m_Expr->m_Args.empty() && part.m_Expr->m_Args[0]->m_Kind == Expr::Kind::Member &&
                        part.m_Expr->m_Args[0]->m_Args[0]->m_Kind == Expr::Kind::Name &&
                        part.m_Expr->m_Args[0]->m_Args[0]->m_Text == child->m_Name)
                    {
                        auto borrow = MakeExpr();
                        borrow->m_Kind = Expr::Kind::Borrow;
                        borrow->m_Text = k_RefOp;
                        borrow->m_Span = part.m_Expr->m_Span;
                        borrow->m_Args.push_back(std::move(part.m_Expr->m_Args[0]));
                        part.m_Expr = std::move(borrow);
                    }
                }
            }
            if (child->m_Kind == Stmt::Kind::If && !m_ExitGuard.empty())
            {
                m_FeatureGuards.push_back(std::move(m_ExitGuard));
                m_ExitGuard.clear();
            }
            if (st.m_RangeFor && i == 0 && st.m_Statements[1]->m_Kind == Stmt::Kind::Binding)
            {
                // L1 (D-C264): a range `for` counts in one integer type; the second bound
                // takes the first one's (the parser puts a literal bound second).
                if (!child->m_Type.Integer())
                {
                    FailNonthrowing(m_S, "E0102",
                                    "a range `for` needs integer bounds, found " + DisplayType(child->m_Type),
                                    child->m_Span);
                    return false;
                }
                if (!st.m_Statements[1]->m_Annotation)
                {
                    st.m_Statements[1]->m_Annotation = child->m_Type;
                }
            }
            if (m_StatementForms.size() > k_FormMark)
            {
                i = IfStatementForm(st, i, k_FormMark);
                if (Aborted())
                {
                    return false;
                }
            }
        }
        return returned;
    }
    case Stmt::Kind::Binding:
        if (st.m_AsyncLet)
        {
            if (!m_CurrentFunction || !m_CurrentFunction->m_AsyncFunction)
            {
                FailNonthrowing(m_S, "E0920", "`async let` is allowed only in an `async fn`", st.m_Span);
                return false;
            }
            if (m_DeferDepth > 0)
            {
                FailNonthrowing(m_S, "E0901", "`async let` is not allowed inside `defer`", st.m_Span);
                return false;
            }
        }
        if (st.m_Annotation)
        {
            st.m_Annotation = ResolveLocalType(m_Program, m_Unit, m_Scopes, *st.m_Annotation, st.m_Span);
            if (Aborted())
            {
                return false;
            }
        }
        if (!st.m_Expr)
        {
            // D1121: a `let` set by the statement form of its `if` initializer (an
            // instance recheck sees it again).
            st.m_Type = *st.m_Annotation;
            st.m_Symbol = m_Symbols.Bind(st.m_Name, st.m_Type, true, st.m_Span);
            break;
        }
        Expression(st.m_Expr, st.m_AsyncLet ? std::nullopt : st.m_Annotation);
        if (Aborted())
        {
            return false;
        }
        st.m_Type = st.m_Expr->m_Type;
        if (st.m_Destructure)
        {
            CheckDestructure(m_Program, m_Unit, m_S, m_Scopes, st);
            if (Aborted())
            {
                return false;
            }
        }
        // DF.3b slice 7 (D769): a local may hold a reference to a borrow-carrying value
        // (`let rr = &r`); each use of rr reads r's loans (borrow_cfg referents). Nested
        // forms (`(&R)?`, `&R[2]`, `& &R`) stay E0902 (D745: two-level loans at the top).
        if (ReferencesBorrowing(st.m_Type) &&
            !(st.m_Type.Reference() && st.m_Type.m_Element && !ReferencesBorrowing(*st.m_Type.m_Element)))
        {
            RecordRuleFailure(
                *this, m_S, DiagnosticRules::k_NestedBinding, st.m_Span,
                "a reference to a ref struct can only be held at the top level", "bind",
                "The checker cannot track the inner loans of a nested reference. Keep "
                "the reference in a top-level local (for example, `let r = &v;`) and "
                "use that binding directly.",
                st.m_Name,
                {{"expression", st.m_Expr->m_Span, "this initializer nests a reference to a value carrying borrows"}});
            return false;
        }
        if (st.m_AsyncLet)
        {
            Type outType;
            InternedString outLink;
            std::shared_ptr<const InstanceCall> outCall;
            ResolveOperation(st.m_Type, st.m_Span, st.m_Expr->m_Span, "async let", outType, outLink, outCall);
            if (Aborted())
            {
                return false;
            }
            if (outType.ContainsLinear() || HoldsLinearParameter(m_Program, outType))
            {
                FailUnconsumed(m_Program, m_S, outType,
                               "`async let` cannot bind an operation whose output is linear; `await` it "
                               "directly",
                               st.m_Expr->m_Span, st.m_Expr.Get(), "async let");
                return false;
            }
            if (st.m_Annotation && outType != *st.m_Annotation)
            {
                FailNonthrowing(m_S, "E0102",
                                "expected " + DisplayType(*st.m_Annotation) + ", found " + DisplayType(outType),
                                st.m_Expr->m_Span);
                return false;
            }
            st.m_Symbol = m_Symbols.Bind(st.m_Name, st.m_Type, st.m_MutableBinding, st.m_Span);
            m_AsyncLetPolls[st.m_Symbol] = outLink;
            st.m_Condition = MakeAsyncLetCondition(std::move(outType), outLink, std::move(outCall), st.m_Span);
            if (Aborted())
            {
                return false;
            }
            break;
        }
        st.m_Symbol = m_Symbols.Bind(st.m_Name, st.m_Type, st.m_MutableBinding, st.m_Span);
        break;
    case Stmt::Kind::Expression:
    {
        // A prefix binds more tightly than a binary operator or cast. Save
        // the written operand limit before checking can lower an operator
        // to a call. The closing parenthesis precedes trailing comments.
        std::optional<size_t> tryGroupEnd;
        if (!st.m_Expr->m_Parenthesized &&
            (st.m_Expr->m_Kind == Expr::Kind::Binary || st.m_Expr->m_Kind == Expr::Kind::Cast))
        {
            tryGroupEnd = st.m_Expr->m_Span.m_End;
        }
        m_AssertStatement = st.m_Expr.Get();
        Expression(st.m_Expr);
        m_AssertStatement = nullptr;
        if (Aborted())
        {
            return false;
        }
        if (m_InferredReturn.m_Site == &st && st.m_Expr->m_Type.m_Name != "void")
        {
            if (m_InferredReturn.m_VoidReturn)
            {
                FailNonthrowing(m_S, "E0102", "return requires a " + DisplayType(st.m_Expr->m_Type) + " value",
                                *m_InferredReturn.m_VoidReturn);
                return false;
            }
            if (st.m_Expr->m_Type.ContainsBorrow())
            {
                RecordRuleFailure(*this, m_S, DiagnosticRules::k_BorrowClosureResult, st.m_Span,
                                  "a closure returning a borrow needs an explicit result type "
                                  "and a source for the returned borrow",
                                  "return",
                                  "Declare a borrowed result type and its input source, or return an owned "
                                  "value.",
                                  {}, {{"loan", st.m_Expr->m_Span, "this expression produces the borrowed result"}});
                return false;
            }
            m_CurrentFunction->m_Result = st.m_Expr->m_Type;
            MoveReturnValue(st.m_Expr);
            if (Aborted())
            {
                return false;
            }
            st.m_Kind = Stmt::Kind::Return;
            return true;
        }
        if (st.m_Expr->m_Type.ContainsResult())
        {
            RejectIgnoredResult(st, tryGroupEnd);
            return false;
        }
        if (st.m_Expr->m_Type.ContainsLinear())
        {
            FailUnconsumed(m_Program, m_S, st.m_Expr->m_Type, "a linear value is never consumed", st.m_Span,
                           st.m_Expr.Get(), "ignore");
            return false;
        }
        // H2.1d: a statement call to a `never` fn ends the path, like `while (true)`.
        return st.m_Expr->m_Kind == Expr::Kind::Call && st.m_Expr->m_Terminates;
    }
    case Stmt::Kind::Discard:
        Expression(st.m_Expr);
        if (Aborted())
        {
            return false;
        }
        if (st.m_ConsumeSelf)
        {
            if (m_CurrentFunction && m_CurrentFunction->m_AsyncFunction)
            {
                FailNonthrowing(m_S, "E0901", "'consume self;' is not supported inside an async function", st.m_Span);
                return false;
            }
            if (!m_CurrentFunction || !m_CurrentFunction->m_Receiver || st.m_Expr->m_Kind != Expr::Kind::Name ||
                st.m_Expr->m_Text != "self")
            {
                FailNonthrowing(m_S, "E0102", "'consume self;' requires a by-value 'self' receiver", st.m_Span);
                return false;
            }
            const Type& selfType = st.m_Expr->m_Type;
            if (selfType.Reference() || selfType.m_Form != Type::Form::Named || selfType.m_Form == Type::Form::Owner)
            {
                FailNonthrowing(m_S, "E0102", "'consume self;' requires an owned by-value 'self' receiver", st.m_Span);
                return false;
            }
            const auto k_Found = m_Program.m_Structures->find(selfType.m_Name.Str());
            if (k_Found == m_Program.m_Structures->end() || k_Found->second->m_Tuple)
            {
                FailNonthrowing(m_S, "E0102", "'consume self;' requires a struct receiver", st.m_Span);
                return false;
            }
            const Structure& structure = *k_Found->second;
            if (structure.m_ModuleName != m_Module.m_Name)
            {
                if (structure.m_Linear || (selfType.m_Traits && selfType.m_Traits->m_LinearRoot))
                {
                    FailForeignDestructure(m_Program, m_S, selfType,
                                           "'consume self;' is only allowed in the type's defining module", st.m_Span);
                    return false;
                }
                FailNonthrowing(m_S, "E0206",
                                "'consume self;' on '" + structure.m_Name +
                                    "' would skip its destructor; only its defining module may",
                                st.m_Span);
                return false;
            }
            break;
        }
        // R4-4: a destructuring `let` end marker ends its value (fields moved out).
        if (!st.m_DestructureEnd && st.m_Expr->m_Type.ContainsLinear())
        {
            // DF.4a (spec 9 Linear): only a move ends a linear value.
            FailUnconsumed(m_Program, m_S, st.m_Expr->m_Type, "`discard` cannot end a linear value", st.m_Span,
                           st.m_Expr.Get(), "discard");
            return false;
        }
        break;
    case Stmt::Kind::Match:
        // FR-527: `if let (x, z) = optional_pair { ... }` (irrefutable tuple/struct pattern on optional).
        if (st.m_IfLetPattern && st.m_Expr && st.m_Expr->m_Arms.size() == 2 &&
            st.m_Expr->m_Arms[0]->m_IsStructPattern && st.m_Expr->m_Arms[0]->m_Pattern &&
            !st.m_Expr->m_Arms[0]->m_Guard && st.m_Expr->m_Arms[1]->m_Wildcard)
        {
            const auto k_IsIrrefutable = [](const auto& self, const MatchPattern& p) -> bool
            {
                switch (p.m_Kind)
                {
                case MatchPattern::Kind::Wildcard:
                case MatchPattern::Kind::Binding:
                    return true;
                case MatchPattern::Kind::Tuple:
                case MatchPattern::Kind::Struct:
                    return std::ranges::all_of(p.m_Entries,
                                               [&](const auto& entry)
                                               {
                                                   return entry.m_Sub && self(self, *entry.m_Sub);
                                               });
                case MatchPattern::Kind::Bool:
                case MatchPattern::Kind::Value:
                case MatchPattern::Kind::Variant:
                    return false;
                }
                return false;
            };
            if (k_IsIrrefutable(k_IsIrrefutable, *st.m_Expr->m_Arms[0]->m_Pattern))
            {
                Expression(st.m_Expr->m_Args[0]);
                if (Aborted())
                {
                    return false;
                }
                const Type& scrutType = st.m_Expr->m_Args[0]->m_Type;
                const bool k_Borrowed =
                    scrutType.Reference() && scrutType.m_Element && scrutType.m_Element->m_Form == Type::Form::Optional;
                if (scrutType.m_Form == Type::Form::Optional || k_Borrowed)
                {
                    const std::string k_Tmp = "$iflet" + std::to_string(m_PrintHandlers++);
                    const Span k_Span = st.m_Span;
                    auto scrutExpr = std::move(st.m_Expr->m_Args[0]);
                    scrutExpr->m_Prechecked = true;
                    auto thenArm = std::move(st.m_Expr->m_Arms[0]);
                    auto elseArm = std::move(st.m_Expr->m_Arms[1]);
                    auto tmpName = MakeExpr();
                    tmpName->m_Kind = Expr::Kind::Name;
                    tmpName->m_Text = k_Tmp;
                    tmpName->m_Span = k_Span;
                    E innerScrut = std::move(tmpName);
                    if (!k_Borrowed)
                    {
                        auto moved = MakeExpr();
                        moved->m_Kind = Expr::Kind::Move;
                        moved->m_Text = "move";
                        moved->m_Span = k_Span;
                        moved->m_Args.push_back(std::move(innerScrut));
                        innerScrut = std::move(moved);
                    }
                    auto innerMatch = MakeExpr();
                    innerMatch->m_Kind = Expr::Kind::Match;
                    innerMatch->m_Span = k_Span;
                    innerMatch->m_Args.push_back(std::move(innerScrut));
                    innerMatch->m_Arms.push_back(std::move(thenArm));
                    auto innerStmt = MakeStmt();
                    innerStmt->m_Kind = Stmt::Kind::Match;
                    innerStmt->m_Span = k_Span;
                    innerStmt->m_IfLetPattern = true;
                    innerStmt->m_Expr = std::move(innerMatch);
                    auto thenBlock = MakeStmt();
                    thenBlock->m_Kind = Stmt::Kind::Block;
                    thenBlock->m_Span = k_Span;
                    thenBlock->m_Statements.push_back(std::move(innerStmt));
                    S elseBlock;
                    if (elseArm->m_Body)
                    {
                        elseBlock = std::move(elseArm->m_Body);
                    }
                    else if (elseArm->m_Expr)
                    {
                        auto es = MakeStmt();
                        es->m_Kind = Stmt::Kind::Expression;
                        es->m_Span = elseArm->m_Span;
                        es->m_Expr = std::move(elseArm->m_Expr);
                        elseBlock = MakeStmt();
                        elseBlock->m_Kind = Stmt::Kind::Block;
                        elseBlock->m_Span = elseArm->m_Span;
                        elseBlock->m_Statements.push_back(std::move(es));
                    }
                    st.m_Kind = Stmt::Kind::IfLet;
                    st.m_IfLetPattern = false;
                    st.m_Name = k_Tmp;
                    st.m_Condition = std::move(scrutExpr);
                    st.m_Body = std::move(thenBlock);
                    st.m_Otherwise = std::move(elseBlock);
                    st.m_Expr = nullptr;
                    return Statement(st);
                }
                st.m_Expr->m_Args[0]->m_Prechecked = true;
            }
        }
        CheckMatch(*st.m_Expr, {}, true);
        if (Aborted())
        {
            return false;
        }
        if (st.m_Expr->m_Type.ContainsResult())
        {
            RejectIgnoredResult(st);
            return false;
        }
        if (st.m_Expr->m_Type.ContainsLinear())
        {
            FailUnconsumed(m_Program, m_S, st.m_Expr->m_Type, "the linear value of this match is never consumed",
                           st.m_Span, st.m_Expr.Get(), "ignore-match");
            return false;
        }
        return st.m_Expr->m_Terminates;
    case Stmt::Kind::Defer:
    {
        if (!st.m_Body)
        {
            return false;
        }
        const struct DeferRestore
        {
            size_t& m_Depth;
            size_t m_SavedDepth;
            size_t& m_LoopFloor;
            size_t m_SavedFloor;
            ~DeferRestore()
            {
                m_Depth = m_SavedDepth;
                m_LoopFloor = m_SavedFloor;
            }
        } k_DeferRestore{m_DeferDepth, m_DeferDepth, m_DeferLoopFloor, m_DeferLoopFloor};
        m_DeferDepth = k_DeferRestore.m_SavedDepth + 1;
        m_DeferLoopFloor = m_LoopBreaks.size();
        const size_t k_FormMark = m_StatementForms.size();
        Statement(*st.m_Body);
        if (Aborted())
        {
            return false;
        }
        if (m_StatementForms.size() > k_FormMark)
        {
            if (st.m_Body->m_Kind != Stmt::Kind::Block)
            {
                auto wrapper = MakeStmt();
                wrapper->m_Kind = Stmt::Kind::Block;
                wrapper->m_Span = st.m_Body->m_Span;
                wrapper->m_Statements.push_back(std::move(st.m_Body));
                st.m_Body = std::move(wrapper);
            }
            IfStatementForm(*st.m_Body, 0, k_FormMark);
            if (Aborted())
            {
                return false;
            }
        }
        break;
    }
    case Stmt::Kind::Assign:
    {
        {
            const PlaceMark k_Target{m_PlaceOperands, st.m_Place.Get()};
            Expression(st.m_Place);
        }
        if (Aborted())
        {
            return false;
        }
        if (!st.m_Place->m_IsPlace)
        {
            FailNonthrowing(m_S, "E0106", "assignment requires an addressable place", st.m_Place->m_Span);
            return false;
        }
        // c7 slice 4: `a[i] = v` / `a[i] op= v` write through `a.index_mut(i)`.
        if (!st.m_Place->m_MutablePlace)
        {
            const bool k_IsMutIndex = MutableIndex(*st.m_Place);
            if (Aborted())
            {
                return false;
            }
            if (!k_IsMutIndex)
            {
                const Expr* root = st.m_Place.Get();
                while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
                       !root->m_Args[0]->m_Type.Reference())
                {
                    root = root->m_Args[0].Get();
                }
                if (root->m_Kind == Expr::Kind::Dereference &&
                    root->m_Args[0]->m_Type.m_Form == Type::Form::ConstPointer)
                {
                    FailNonthrowing(m_S, "E0104", "cannot write through a `const T*`; use a `T*`", st.m_Place->m_Span);
                    return false;
                }
                if (ForeignRoot(*st.m_Place) >= 0)
                {
                    FailNonthrowing(m_S, "E0602",
                                    "cannot assign to read-only C storage (`extern C let`); declare it "
                                    "`extern C var`",
                                    st.m_Place->m_Span);
                    return false;
                }
                if (root->m_Kind == Expr::Kind::Name && root->m_LinkName.StartsWith("agni_static_"))
                {
                    // H4.3 (spec 4): no `static mut`; T's own API mutates it.
                    FailNonthrowing(m_S, "E0862",
                                    "a static is never assigned; mutate it through its type's API "
                                    "(`Atomic`, `Mutex`, ..)",
                                    st.m_Place->m_Span);
                    return false;
                }
                const bool k_SharedSelf = [&]()
                {
                    if (m_Module.m_LanguageMode != LanguageMode::Beta2026 || !m_CurrentFunction ||
                        m_CurrentFunction->m_WrittenReceiverMode != Function::WrittenReceiverMode::Shared)
                    {
                        return false;
                    }
                    const Expr* cur = st.m_Place.Get();
                    while (cur &&
                           (cur->m_Kind == Expr::Kind::Member || cur->m_Kind == Expr::Kind::Index ||
                            cur->m_Kind == Expr::Kind::Dereference) &&
                           !cur->m_Args.empty())
                    {
                        cur = cur->m_Args[0].Get();
                    }
                    return cur && cur->m_Kind == Expr::Kind::Name &&
                           (cur->m_Text == "self" || cur->m_Text.starts_with("self."));
                }();
                FailNonthrowing(m_S, "E0104",
                                k_SharedSelf
                                    ? "cannot assign through an immutable place; declare this method 'mut fn' to "
                                      "mutate 'self'"
                                    : "cannot assign through an immutable place",
                                st.m_Place->m_Span);
                return false;
            }
        }
        st.m_Type = st.m_Place->m_Type;
        // DF.2 (D128): a borrow stored through a reference to a ref struct may carry only
        // the loans the referent already holds there; src/borrow checks it (E0204).
        st.m_ValueFirst = ThroughIndexMut(st.m_Place.Get());
        if (st.m_Op != "=")
        {
            auto bin = MakeExpr();
            bin->m_Kind = Expr::Kind::Binary;
            bin->m_Text = st.m_Op.Substr(0, st.m_Op.Size() - 1);
            bin->m_Span = st.m_Span;
            auto name = MakeExpr();
            name->m_Kind = Expr::Kind::PlaceValue;
            name->m_Type = st.m_Type;
            name->m_Span = st.m_Span;
            bin->m_Args.push_back(std::move(name));
            bin->m_Args.push_back(std::move(st.m_Expr));
            st.m_Expr = std::move(bin);
        }
        Expression(st.m_Expr, st.m_Type);
        if (Aborted())
        {
            return false;
        }
        // `f |= x` on a c enum: distinct_compare wrapped the Binary back into the enum type
        // (checked above). The compound statement (borrowing, lowering) reads args[1] of a
        // Binary and the old value from the place, so it keeps the repr-typed Binary: the
        // same IR integer as the enum.
        if (st.m_Op != "=" && st.m_Expr->m_Kind == Expr::Kind::PointerMethod && st.m_Expr->m_Text == "distinct_repr" &&
            st.m_Expr->m_Args[0]->m_Kind == Expr::Kind::Binary)
        {
            st.m_Expr = std::move(st.m_Expr->m_Args[0]);
        }
        if (st.m_ValueFirst && st.m_Op != "=" && st.m_Expr->m_Kind == Expr::Kind::Call)
        {
            st.m_Expr->m_OperandsFirst = true; // `a[i] op= v` on a user type: v before the place
        }
        BitConstant(st.m_Place->m_BitWidth, st.m_Type, *st.m_Expr);
        if (Aborted())
        {
            return false;
        }
        break;
    }
    case Stmt::Kind::Return:
        if (m_DeferDepth > 0)
        {
            FailNonthrowing(m_S, "E0106", "`return` cannot leave a `defer`", st.m_Span);
            return false;
        }
        if (m_CurrentFunction && m_CurrentFunction->m_NeverResult)
        {
            FailNonthrowing(m_S, "E0815", "a `never` function cannot return", st.m_Span);
            return false;
        }
        if (m_InferredReturn.m_Site && !m_InferredReturn.m_VoidReturn)
        {
            m_InferredReturn.m_VoidReturn = st.m_Span;
        }
        if (WrapReturn(st))
        {
            if (Aborted())
            {
                return false;
            }
            return Statement(st);
        }
        if (Aborted())
        {
            return false;
        }
        if (st.m_Expr)
        {
            SiteExpression(st.m_Expr, m_Result);
            if (Aborted())
            {
                return false;
            }
            MoveReturnValue(st.m_Expr);
            if (Aborted())
            {
                return false;
            }
        }
        else if (m_Result.m_Name != "void")
        {
            FailNonthrowing(m_S, "E0102", "return requires a " + m_Result.m_Name + " value", st.m_Span);
            return false;
        }
        return true;
    case Stmt::Kind::If:
    {
        Expression(st.m_Condition, Type{"bool"});
        if (Aborted())
        {
            return false;
        }
        // H7.4: `if (arch::has_feature("x") && ..)` enables x in its then-block only.
        std::vector<std::string> guard;
        FeatureGuardNames(*st.m_Condition, guard);
        const bool k_Guarded = !guard.empty();
        if (k_Guarded)
        {
            m_FeatureGuards.push_back(std::move(guard));
        }
        struct FeatureGuard
        {
            std::vector<std::vector<std::string>>& m_Guards;
            bool m_Active;
            ~FeatureGuard()
            {
                if (m_Active)
                {
                    m_Guards.pop_back();
                }
            }
        } fg{m_FeatureGuards, k_Guarded};
        const bool k_A = Statement(*st.m_Body);
        if (Aborted())
        {
            return false;
        }
        if (k_Guarded)
        {
            m_FeatureGuards.pop_back();
            fg.m_Active = false;
        }
        const bool k_B = st.m_Otherwise ? Statement(*st.m_Otherwise) : false;
        if (Aborted())
        {
            return false;
        }
        // H7.4 slice 2: the then-block never falls through, so the rest of the enclosing
        // block runs only with the condition false (read by Stmt::Kind::Block).
        m_ExitGuard.clear();
        if (k_A && !st.m_Otherwise)
        {
            FeatureExitNames(*st.m_Condition, m_ExitGuard);
        }
        return k_A && k_B;
    }
    case Stmt::Kind::IfLet:
    {
        Expression(st.m_Condition);
        if (Aborted())
        {
            return false;
        }
        const auto& scrutinee = st.m_Condition->m_Type;
        // Spec l.263: a borrowed scrutinee (`&opt`, `&mut opt`, or any `&T?` / `&mut T?`
        // value) binds the payload as `&T` / `&mut T`; a value scrutinee binds it by value.
        const bool k_Borrowed = scrutinee.Reference() && scrutinee.m_Element->m_Form == Type::Form::Optional;
        if (scrutinee.m_Form != Type::Form::Optional && !k_Borrowed)
        {
            FailNonthrowing(m_S, "E0102", "if let requires an optional scrutinee", st.m_Condition->m_Span);
            return false;
        }
        m_Scopes.Push();
        struct ScopePop
        {
            decltype(m_Scopes)& m_S;
            bool m_Active = true;
            ~ScopePop()
            {
                if (m_Active)
                {
                    m_S.Pop();
                }
            }
        } ifletScope{m_Scopes};
        st.m_Type =
            k_Borrowed ? Type::Compose(scrutinee.m_Form, *scrutinee.m_Element->m_Element) : *scrutinee.m_Element;
        ChargeValueResults(m_Program, m_S, st.m_Type, st.m_Span);
        if (Aborted())
        {
            return false;
        }
        st.m_Symbol = m_Symbols.Bind(st.m_Name, st.m_Type, false, st.m_Span);
        const bool k_A = Statement(*st.m_Body, false);
        if (Aborted())
        {
            return false;
        }
        m_Scopes.Pop();
        ifletScope.m_Active = false;
        const bool k_B = st.m_Otherwise ? Statement(*st.m_Otherwise) : false;
        if (Aborted())
        {
            return false;
        }
        return k_A && k_B;
    }
    case Stmt::Kind::While:
    case Stmt::Kind::For:
    {
        m_Scopes.Push();
        const struct ScopePop
        {
            decltype(m_Scopes)& m_S;
            ~ScopePop()
            {
                m_S.Pop();
            }
        } k_LoopScope{m_Scopes};
        if (st.m_Init)
        {
            Statement(*st.m_Init);
            if (Aborted())
            {
                return false;
            }
        }
        if (st.m_Condition)
        {
            Expression(st.m_Condition, Type{"bool"});
            if (Aborted())
            {
                return false;
            }
        }
        if (!st.m_Label.Empty())
        {
            for (const auto& frame : m_LoopBreaks)
            {
                if (frame.m_Label == st.m_Label)
                {
                    FailNonthrowing(m_S, "E0911", "label '" + st.m_Label + "' shadows the label of an enclosing loop",
                                    st.m_Span);
                    return false;
                }
            }
        }
        m_LoopBreaks.push_back({false, false, st.m_Label});
        struct LoopPop
        {
            decltype(m_LoopBreaks)& m_Breaks;
            bool m_Active = true;
            ~LoopPop()
            {
                if (m_Active)
                {
                    m_Breaks.pop_back();
                }
            }
        } loopPop{m_LoopBreaks};
        Statement(*st.m_Body);
        if (Aborted())
        {
            return false;
        }
        if (st.m_Increment)
        {
            Statement(*st.m_Increment);
            if (Aborted())
            {
                return false;
            }
        }
        const bool k_Broke = m_LoopBreaks.back().m_Broke;
        const bool k_Used = m_LoopBreaks.back().m_LabelUsed;
        m_LoopBreaks.pop_back();
        loopPop.m_Active = false;
        if (!st.m_Label.Empty() && !k_Used)
        {
            FailNonthrowing(m_S, "E0912",
                            "label '" + st.m_Label + "' is never used; remove it or name it in a 'break' / 'continue'",
                            st.m_Span);
            return false;
        }
        // Only a literal `while (true)` (parentheses allowed) without a break targeting it
        // never completes normally; other constant conditions are not inferred.
        return st.m_Kind == Stmt::Kind::While && st.m_Condition && st.m_Condition->m_Kind == Expr::Kind::Boolean &&
               st.m_Condition->m_Text == "true" && !k_Broke;
    }
    case Stmt::Kind::ConstFor:
    {
        if (auto* ctx = g_ActiveBodyCtx)
        {
            ctx->m_HasConstFor = true;
        }
        else
        {
            m_Program.m_HasConstFor = true;
        }
        if (!st.m_ConstFor)
        {
            return false;
        }
        if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
        {
            st.m_ConstFor = std::make_shared<Stmt::ConstForInfo>(*st.m_ConstFor);
        }
        std::optional<Binding> foundVar;
        bool isVariantFields = false;
        int matchFnArity = -1;
        if (st.m_Expr)
        {
            std::string recvName;
            Span recvSpan = st.m_Expr->m_Span;
            std::string mname;
            if (st.m_Expr->m_Kind == Expr::Kind::MethodCall && st.m_Expr->m_Args.size() == 1 &&
                st.m_Expr->m_Args[0]->m_Kind == Expr::Kind::Name)
            {
                recvName = st.m_Expr->m_Args[0]->m_Text;
                recvSpan = st.m_Expr->m_Args[0]->m_Span;
                mname = st.m_Expr->m_Text;
            }
            else if (st.m_Expr->m_Kind == Expr::Kind::Call && st.m_Expr->m_Args.empty())
            {
                const auto k_Dot = st.m_Expr->m_Text.rfind('.');
                if (k_Dot != std::string::npos && m_Scopes.HasLocalRoot(st.m_Expr->m_Text))
                {
                    recvName = st.m_Expr->m_Text.substr(0, k_Dot);
                    mname = st.m_Expr->m_Text.substr(k_Dot + 1);
                }
            }
            if (!mname.empty() && mname == "fields" && !st.m_Expr->m_TypeArgs)
            {
                isVariantFields = true;
            }
            else if (!mname.empty() && (mname == "match_fn0" || mname == "match_fn1" || mname == "match_fn2"))
            {
                matchFnArity = mname == "match_fn0" ? 0 : (mname == "match_fn1" ? 1 : 2);
            }
            if (isVariantFields || matchFnArity >= 0)
            {
                for (auto i = m_Scopes.ReverseBegin(); i != m_Scopes.ReverseEnd(); ++i)
                {
                    if (const auto k_It = i->find(recvName); k_It != i->end())
                    {
                        foundVar = k_It->second;
                        break;
                    }
                }
                const ConstForHandle k_WantHandle = isVariantFields ? ConstForHandle::Variant : ConstForHandle::Method;
                if (!foundVar || !m_ConstForSymbols.contains(foundVar->m_Id) ||
                    m_ConstForSymbols.at(foundVar->m_Id) != k_WantHandle)
                {
                    FailNonthrowing(m_S, "E0805",
                                    "`const for` iterable must be `meta::fields<T>()`, "
                                    "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                                    "`m.match_fn*()`",
                                    st.m_Expr->m_Span);
                    return false;
                }
                if (st.m_Expr->m_Kind == Expr::Kind::Call)
                {
                    auto obj = MakeExpr();
                    obj->m_Kind = Expr::Kind::Name;
                    obj->m_Text = recvName;
                    obj->m_Span = recvSpan;
                    st.m_Expr->m_Text = mname;
                    st.m_Expr->m_Kind = Expr::Kind::MethodCall;
                    st.m_Expr->m_Args.push_back(std::move(obj));
                }
                st.m_Expr->m_Args[0]->m_Symbol = foundVar->m_Id;
                st.m_Expr->m_Args[0]->m_Type = foundVar->m_Type;
            }
        }
        if (matchFnArity >= 0)
        {
            if (const auto* code = BuiltinArgumentError(*st.m_Expr, static_cast<size_t>(matchFnArity)))
            {
                FailNonthrowing(m_S, code,
                                "meta::Method.match_fn" + std::to_string(matchFnArity) + " takes " +
                                    std::to_string(matchFnArity) + " type argument" + (matchFnArity == 1 ? "" : "s"),
                                st.m_Expr->m_Span);
                return false;
            }
            if (st.m_ConstFor->m_Bounds.empty())
            {
                FailNonthrowing(m_S, "E0805",
                                "`const for` over `m.match_fn*()` requires at least a return type "
                                "parameter `<R>`",
                                st.m_Span);
                return false;
            }
            std::vector<Type> resolvedPrefixes;
            resolvedPrefixes.reserve(static_cast<size_t>(matchFnArity));
            if (st.m_Expr->m_TypeArgs)
            {
                for (const auto& ta : *st.m_Expr->m_TypeArgs)
                {
                    resolvedPrefixes.push_back(ResolveLocalType(m_Program, m_Unit, m_Scopes, ta.m_Type, ta.m_Span));
                    if (Aborted())
                    {
                        return false;
                    }
                }
            }
            for (auto& p : st.m_ConstFor->m_Bounds)
            {
                p.m_Type = ScopedParameter(m_Unit, st.m_Span, p.m_Name);
            }
            ResolveBounds(m_Program, m_Unit, st.m_ConstFor->m_Bounds, BoundSite::Local);
            if (Aborted())
            {
                return false;
            }
            std::vector<GenericParam> loopParams;
            if (const auto* activeParams = ActiveTypeParameters(m_Program))
            {
                loopParams = *activeParams;
            }
            for (const auto& p : st.m_ConstFor->m_Bounds)
            {
                loopParams.push_back(p);
            }
            const struct ParamScope
            {
                Program& m_Program;
                const std::vector<GenericParam>* m_Prev;
                ~ParamScope()
                {
                    SetActiveTypeParameters(m_Program, m_Prev);
                }
            } k_ParamScope{m_Program, ActiveTypeParameters(m_Program)};
            SetActiveTypeParameters(m_Program, &loopParams);
            std::vector<Type> fnParams = resolvedPrefixes;
            for (size_t i = 0; i + 1 < st.m_ConstFor->m_Bounds.size(); ++i)
            {
                fnParams.push_back(st.m_ConstFor->m_Bounds[i].m_Type);
            }
            const Type k_FnRet = st.m_ConstFor->m_Bounds.back().m_Type;
            const Type k_FnType = Type::FunctionPointer(std::move(fnParams), k_FnRet);
            st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::MethodSig;
            if (!foundVar)
            {
                return false;
            }
            st.m_ConstFor->m_ParentVariantSymbol = foundVar->m_Id;
            st.m_ConstFor->m_TargetType = m_ConstForMethodTargets.at(foundVar->m_Id);
            st.m_ConstFor->m_PrefixTypes = std::move(resolvedPrefixes);
            st.m_ConstFor->m_FieldType = k_FnType;
            st.m_Expr->m_Type = Type{"void"};
            if (!st.m_Label.Empty())
            {
                for (const auto& frame : m_LoopBreaks)
                {
                    if (frame.m_Label == st.m_Label)
                    {
                        FailNonthrowing(m_S, "E0911",
                                        "label '" + st.m_Label + "' shadows the label of an enclosing loop", st.m_Span);
                        return false;
                    }
                }
            }
            m_Scopes.Push();
            st.m_Name = st.m_ConstFor->m_VarName;
            st.m_Type = k_FnType;
            st.m_Symbol = m_Symbols.Bind(st.m_Name, st.m_Type, false, st.m_ConstFor->m_VarSpan);
            const struct MultiParamCleanup
            {
                std::vector<const GenericParam*>& m_CfParams;
                size_t m_Count = 0;
                ~MultiParamCleanup()
                {
                    while (m_Count-- > 0)
                    {
                        m_CfParams.pop_back();
                    }
                }
            } k_MpCleanup{m_ConstForParams, st.m_ConstFor->m_Bounds.size()};
            for (const auto& bp : st.m_ConstFor->m_Bounds)
            {
                m_ConstForParams.push_back(&bp);
            }
            struct LoopScopeGuard
            {
                decltype(m_Scopes)& m_Scopes;
                decltype(m_LoopBreaks)& m_Breaks;
                bool m_Active = true;
                ~LoopScopeGuard()
                {
                    if (m_Active)
                    {
                        m_Breaks.pop_back();
                        m_Scopes.Pop();
                    }
                }
            } loopScopeGuard{m_Scopes, m_LoopBreaks};
            m_LoopBreaks.push_back({false, false, st.m_Label});
            Statement(*st.m_Body);
            if (Aborted())
            {
                return false;
            }
            const bool k_Used = m_LoopBreaks.back().m_LabelUsed;
            m_LoopBreaks.pop_back();
            loopScopeGuard.m_Active = false;
            if (!st.m_Label.Empty() && !k_Used)
            {
                FailNonthrowing(m_S, "E0912",
                                "label '" + st.m_Label +
                                    "' is never used; remove it or name it in a 'break' / 'continue'",
                                st.m_Span);
                m_Scopes.Pop();
                return false;
            }
            m_Scopes.Pop();
            return false;
        }
        bool isVariants = false;
        bool isMethods = false;
        int parentVariantSymbol = -1;
        Type target;
        if (isVariantFields)
        {
            if (st.m_ConstFor->m_Bounds.size() > 1)
            {
                FailNonthrowing(m_S, "E0805", "`const for` takes at most one field-type parameter `<F: Bounds>`",
                                st.m_ConstFor->m_Bounds[1].m_Span);
                return false;
            }
            parentVariantSymbol = foundVar->m_Id;
            target = m_ConstForVariantEnums.at(parentVariantSymbol);
            st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::VariantFields;
            st.m_ConstFor->m_ParentVariantSymbol = parentVariantSymbol;
        }
        else
        {
            if (!st.m_Expr || st.m_Expr->m_Kind != Expr::Kind::Call || !st.m_Expr->m_Args.empty() ||
                m_Scopes.HasLocalRoot(st.m_Expr->m_Text))
            {
                FailNonthrowing(m_S, "E0805",
                                "`const for` iterable must be `meta::fields<T>()`, "
                                "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                                "`m.match_fn*()`",
                                st.m_Expr ? st.m_Expr->m_Span : st.m_Span);
                return false;
            }
            const auto k_Selected = FindModuleMember(m_Program, m_Unit, st.m_Expr->m_Text);
            if (!k_Selected || m_Program.BuiltinFamily(*k_Selected->first, k_Selected->second) != BuiltinFamily::Meta ||
                (k_Selected->second != "fields" && k_Selected->second != "variants" && k_Selected->second != "methods"))
            {
                FailNonthrowing(m_S, "E0805",
                                "`const for` iterable must be `meta::fields<T>()`, "
                                "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                                "`m.match_fn*()`",
                                st.m_Expr->m_Span);
                return false;
            }
            isVariants = k_Selected->second == "variants";
            isMethods = k_Selected->second == "methods";
            if (isVariants)
            {
                if (!st.m_ConstFor->m_Bounds.empty())
                {
                    FailNonthrowing(m_S, "E0805",
                                    "`const for` over `meta::variants<E>()` takes no field-type "
                                    "parameter",
                                    st.m_ConstFor->m_Bounds[0].m_Span);
                    return false;
                }
                if (const auto* code = BuiltinArgumentError(*st.m_Expr, 1))
                {
                    FailNonthrowing(m_S, code, "meta::variants<E>() takes one type argument", st.m_Expr->m_Span);
                    return false;
                }
                target = ResolveLocalType(m_Program, m_Unit, m_Scopes, (*st.m_Expr->m_TypeArgs)[0].m_Type,
                                          (*st.m_Expr->m_TypeArgs)[0].m_Span);
                if (Aborted())
                {
                    return false;
                }
                if (!IsMetaEnum(m_Program, target) && !IsSelfEnumOk(target))
                {
                    FailNonthrowing(m_S, "E0102",
                                    "type " + DisplayType(target) +
                                        " does not implement meta::Enum (expected an `enum`)",
                                    st.m_Expr->m_Span);
                    return false;
                }
                st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::Variants;
            }
            else if (isMethods)
            {
                if (!st.m_ConstFor->m_Bounds.empty())
                {
                    FailNonthrowing(m_S, "E0805", "`const for` over `meta::methods<T>()` takes no type parameter",
                                    st.m_ConstFor->m_Bounds[0].m_Span);
                    return false;
                }
                if (const auto* code = BuiltinArgumentError(*st.m_Expr, 1))
                {
                    FailNonthrowing(m_S, code, "meta::methods<T>() takes one type argument", st.m_Expr->m_Span);
                    return false;
                }
                target = ResolveLocalType(m_Program, m_Unit, m_Scopes, (*st.m_Expr->m_TypeArgs)[0].m_Type,
                                          (*st.m_Expr->m_TypeArgs)[0].m_Span);
                if (Aborted())
                {
                    return false;
                }
                if (!IsMetaRecord(m_Program, target) && !IsSelfRecordOk(target))
                {
                    FailNonthrowing(m_S, "E0102",
                                    "type " + DisplayType(target) +
                                        " does not implement meta::Record (expected a `struct` or `c "
                                        "struct`)",
                                    st.m_Expr->m_Span);
                    return false;
                }
                st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::Methods;
            }
            else
            {
                if (st.m_ConstFor->m_Bounds.size() > 1)
                {
                    FailNonthrowing(m_S, "E0805", "`const for` takes at most one field-type parameter `<F: Bounds>`",
                                    st.m_ConstFor->m_Bounds[1].m_Span);
                    return false;
                }
                if (const auto* code = BuiltinArgumentError(*st.m_Expr, 1))
                {
                    FailNonthrowing(m_S, code, "meta::fields<T>() takes one type argument", st.m_Expr->m_Span);
                    return false;
                }
                target = ResolveLocalType(m_Program, m_Unit, m_Scopes, (*st.m_Expr->m_TypeArgs)[0].m_Type,
                                          (*st.m_Expr->m_TypeArgs)[0].m_Span);
                if (Aborted())
                {
                    return false;
                }
                if (!IsMetaRecord(m_Program, target) && !IsSelfRecordOk(target))
                {
                    FailNonthrowing(m_S, "E0102",
                                    "type " + DisplayType(target) +
                                        " does not implement meta::Record (expected a `struct` or `c "
                                        "struct`)",
                                    st.m_Expr->m_Span);
                    return false;
                }
                st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::Fields;
            }
        }
        st.m_ConstFor->m_TargetType = target;
        st.m_Expr->m_Type = Type{"void"};
        if (!st.m_Label.Empty())
        {
            for (const auto& frame : m_LoopBreaks)
            {
                if (frame.m_Label == st.m_Label)
                {
                    FailNonthrowing(m_S, "E0911", "label '" + st.m_Label + "' shadows the label of an enclosing loop",
                                    st.m_Span);
                    return false;
                }
            }
        }
        if (isMethods)
        {
            const auto* methodTemplate = RequireLangStruct(m_Program, LangItem::Method, m_S, st.m_Span);
            if (Aborted() || !methodTemplate)
            {
                return false;
            }
            const Type k_MethType = InstantiateType(m_Program, methodTemplate, nullptr, {target}, &m_Unit, st.m_Span);
            if (Aborted())
            {
                return false;
            }
            st.m_ConstFor->m_FieldType = k_MethType;
            m_Scopes.Push();
            st.m_Name = st.m_ConstFor->m_VarName;
            st.m_Type = k_MethType;
            st.m_Symbol = m_Symbols.Bind(st.m_Name, st.m_Type, false, st.m_ConstFor->m_VarSpan);
            m_ConstForSymbols[st.m_Symbol] = ConstForHandle::Method;
            m_ConstForMethodTargets[st.m_Symbol] = target;
            const struct MethodCleanup
            {
                std::unordered_map<int, ConstForHandle>& m_Syms;
                std::unordered_map<int, Type>& m_Targets;
                int m_Sym = 0;
                ~MethodCleanup()
                {
                    m_Syms.erase(m_Sym);
                    m_Targets.erase(m_Sym);
                }
            } k_MethCleanup{m_ConstForSymbols, m_ConstForMethodTargets, st.m_Symbol};
            struct LoopScopeGuard
            {
                decltype(m_Scopes)& m_Scopes;
                decltype(m_LoopBreaks)& m_Breaks;
                bool m_Active = true;
                ~LoopScopeGuard()
                {
                    if (m_Active)
                    {
                        m_Breaks.pop_back();
                        m_Scopes.Pop();
                    }
                }
            } loopScopeGuard{m_Scopes, m_LoopBreaks};
            m_LoopBreaks.push_back({false, false, st.m_Label});
            Statement(*st.m_Body);
            if (Aborted())
            {
                return false;
            }
            const bool k_Used = m_LoopBreaks.back().m_LabelUsed;
            m_LoopBreaks.pop_back();
            loopScopeGuard.m_Active = false;
            if (!st.m_Label.Empty() && !k_Used)
            {
                FailNonthrowing(m_S, "E0912",
                                "label '" + st.m_Label +
                                    "' is never used; remove it or name it in a 'break' / 'continue'",
                                st.m_Span);
                m_Scopes.Pop();
                return false;
            }
            m_Scopes.Pop();
            return false;
        }
        if (isVariants)
        {
            const auto* variantTemplate = RequireLangStruct(m_Program, LangItem::Variant, m_S, st.m_Span);
            if (Aborted() || !variantTemplate)
            {
                return false;
            }
            const Type k_VarType = InstantiateType(m_Program, variantTemplate, nullptr, {target}, &m_Unit, st.m_Span);
            if (Aborted())
            {
                return false;
            }
            st.m_ConstFor->m_FieldType = k_VarType;
            m_Scopes.Push();
            st.m_Name = st.m_ConstFor->m_VarName;
            st.m_Type = k_VarType;
            st.m_Symbol = m_Symbols.Bind(st.m_Name, st.m_Type, false, st.m_ConstFor->m_VarSpan);
            m_ConstForSymbols[st.m_Symbol] = ConstForHandle::Variant;
            m_ConstForVariantEnums[st.m_Symbol] = target;
            const struct VariantCleanup
            {
                std::unordered_map<int, ConstForHandle>& m_Syms;
                std::unordered_map<int, Type>& m_Enums;
                int m_Sym = 0;
                ~VariantCleanup()
                {
                    m_Syms.erase(m_Sym);
                    m_Enums.erase(m_Sym);
                }
            } k_VarCleanup{m_ConstForSymbols, m_ConstForVariantEnums, st.m_Symbol};
            struct LoopScopeGuard
            {
                decltype(m_Scopes)& m_Scopes;
                decltype(m_LoopBreaks)& m_Breaks;
                bool m_Active = true;
                ~LoopScopeGuard()
                {
                    if (m_Active)
                    {
                        m_Breaks.pop_back();
                        m_Scopes.Pop();
                    }
                }
            } loopScopeGuard{m_Scopes, m_LoopBreaks};
            m_LoopBreaks.push_back({false, false, st.m_Label});
            Statement(*st.m_Body);
            if (Aborted())
            {
                return false;
            }
            const bool k_Used = m_LoopBreaks.back().m_LabelUsed;
            m_LoopBreaks.pop_back();
            loopScopeGuard.m_Active = false;
            if (!st.m_Label.Empty() && !k_Used)
            {
                FailNonthrowing(m_S, "E0912",
                                "label '" + st.m_Label +
                                    "' is never used; remove it or name it in a 'break' / 'continue'",
                                st.m_Span);
                m_Scopes.Pop();
                return false;
            }
            m_Scopes.Pop();
            return false;
        }
        if (!st.m_ConstFor->m_Bounds.empty())
        {
            for (auto& p : st.m_ConstFor->m_Bounds)
            {
                p.m_Type = ScopedParameter(m_Unit, st.m_Span, p.m_Name);
            }
            ResolveBounds(m_Program, m_Unit, st.m_ConstFor->m_Bounds, BoundSite::Local);
            if (Aborted())
            {
                return false;
            }
        }
        GenericParam fieldParam;
        if (!st.m_ConstFor->m_Bounds.empty())
        {
            fieldParam = st.m_ConstFor->m_Bounds[0];
        }
        else
        {
            const int k_FieldId = m_Symbols.FreshId(st.m_Span);
            if (Aborted() || k_FieldId < 0)
            {
                return false;
            }
            fieldParam.m_Name = "$field$" + std::to_string(k_FieldId);
            fieldParam.m_Span = st.m_Span;
            fieldParam.m_Ref = true;
            fieldParam.m_Linear = true;
            fieldParam.m_LinearBound = true;
            fieldParam.m_Type = ScopedParameter(m_Unit, st.m_Span, fieldParam.m_Name);
            auto traits = std::make_shared<TypeTraits>();
            traits->m_Copyable = false;
            traits->m_Borrows = true;
            traits->m_MutableBorrows = true;
            traits->m_Share = false;
            traits->m_Transfer = false;
            traits->m_ReloadSafe = false;
            traits->m_Plain = false;
            traits->m_ZeroValid = false;
            fieldParam.m_Type.m_Traits = std::move(traits);
        }
        st.m_ConstFor->m_ParamName = fieldParam.m_Name;
        if (!st.m_ConstFor->m_Bounds.empty())
        {
            if (!TypeMentionsParameter(target))
            {
                if (isVariantFields)
                {
                    const auto k_Found = m_Program.m_Enumerations->find(target.m_Name);
                    if (k_Found != m_Program.m_Enumerations->end())
                    {
                        for (const auto& variant : k_Found->second->m_Variants)
                        {
                            if (variant.m_Inactive)
                            {
                                continue;
                            }
                            for (const auto& field : variant.m_Fields)
                            {
                                if (const auto k_Why =
                                        ConstForBoundMiss(m_Program, st.m_ConstFor->m_Bounds[0], field.m_Type);
                                    !k_Why.empty())
                                {
                                    FailNonthrowing(m_S, "E0806",
                                                    "variant '" + variant.m_Name + "' field '" + field.m_Name +
                                                        "' of " + DisplayType(target) +
                                                        " does not satisfy `const for` bound '" +
                                                        st.m_ConstFor->m_Bounds[0].m_Name + "': " + k_Why,
                                                    st.m_Span);
                                    return false;
                                }
                            }
                        }
                    }
                }
                else
                {
                    const auto k_Found = m_Program.m_Structures->find(target.m_Name);
                    if (k_Found != m_Program.m_Structures->end())
                    {
                        for (const auto& field : k_Found->second->m_Fields)
                        {
                            if (!MetaFieldVisible(*k_Found->second, field, m_Module.m_Name))
                            {
                                continue;
                            }
                            if (const auto k_Why =
                                    ConstForBoundMiss(m_Program, st.m_ConstFor->m_Bounds[0], field.m_Type);
                                !k_Why.empty())
                            {
                                FailNonthrowing(m_S, "E0806",
                                                "field '" + field.m_Name + "' of " + DisplayType(target) +
                                                    " does not satisfy `const for` bound '" +
                                                    st.m_ConstFor->m_Bounds[0].m_Name + "': " + k_Why,
                                                st.m_Span);
                                return false;
                            }
                        }
                    }
                }
            }
            else if (m_CurrentFunction)
            {
                m_FnConstForReqs.push_back({m_CurrentFunction, target, st.m_ConstFor->m_Bounds[0], st.m_Span,
                                            m_Module.m_Name, isVariantFields});
            }
        }
        const auto* fieldTemplate = RequireLangStruct(m_Program, LangItem::Field, m_S, st.m_Span);
        if (Aborted() || !fieldTemplate)
        {
            return false;
        }
        std::vector<GenericParam> loopParams;
        if (const auto* activeParams = ActiveTypeParameters(m_Program))
        {
            loopParams = *activeParams;
        }
        loopParams.push_back(fieldParam);
        const struct ParamScope
        {
            Program& m_Program;
            const std::vector<GenericParam>* m_Prev;
            ~ParamScope()
            {
                SetActiveTypeParameters(m_Program, m_Prev);
            }
        } k_ParamScope{m_Program, ActiveTypeParameters(m_Program)};
        SetActiveTypeParameters(m_Program, &loopParams);
        const Type k_FieldType =
            InstantiateType(m_Program, fieldTemplate, nullptr, {target, fieldParam.m_Type}, &m_Unit, st.m_Span);
        if (Aborted())
        {
            return false;
        }
        st.m_ConstFor->m_FieldType = k_FieldType;
        m_Scopes.Push();
        st.m_Name = st.m_ConstFor->m_VarName;
        st.m_Type = k_FieldType;
        st.m_Symbol = m_Symbols.Bind(st.m_Name, st.m_Type, false, st.m_ConstFor->m_VarSpan);
        m_ConstForSymbols[st.m_Symbol] = isVariantFields ? ConstForHandle::VariantField : ConstForHandle::StructField;
        struct SymCleanup
        {
            std::unordered_map<int, ConstForHandle>& m_Set;
            int m_Sym = 0;
            std::vector<const GenericParam*>& m_CfParams;
            bool m_HasParam = false;
            ~SymCleanup()
            {
                m_Set.erase(m_Sym);
                if (m_HasParam)
                {
                    m_CfParams.pop_back();
                }
            }
        } symCleanup{m_ConstForSymbols, st.m_Symbol, m_ConstForParams, false};
        if (!st.m_ConstFor->m_Bounds.empty())
        {
            m_ConstForParams.push_back(&st.m_ConstFor->m_Bounds[0]);
            symCleanup.m_HasParam = true;
        }
        struct LoopScopeGuard
        {
            decltype(m_Scopes)& m_Scopes;
            decltype(m_LoopBreaks)& m_Breaks;
            bool m_Active = true;
            ~LoopScopeGuard()
            {
                if (m_Active)
                {
                    m_Breaks.pop_back();
                    m_Scopes.Pop();
                }
            }
        } loopScopeGuard{m_Scopes, m_LoopBreaks};
        m_LoopBreaks.push_back({false, false, st.m_Label});
        Statement(*st.m_Body);
        if (Aborted())
        {
            return false;
        }
        const bool k_Used = m_LoopBreaks.back().m_LabelUsed;
        m_LoopBreaks.pop_back();
        loopScopeGuard.m_Active = false;
        if (!st.m_Label.Empty() && !k_Used)
        {
            FailNonthrowing(m_S, "E0912",
                            "label '" + st.m_Label + "' is never used; remove it or name it in a 'break' / 'continue'",
                            st.m_Span);
            m_Scopes.Pop();
            return false;
        }
        m_Scopes.Pop();
        return false;
    }
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        if (m_LoopBreaks.empty())
        {
            FailNonthrowing(m_S, "E0105", "break/continue requires an enclosing loop", st.m_Span);
            return false;
        }
        if (st.m_Label.Empty())
        {
            if (m_DeferDepth > 0 && m_LoopBreaks.size() <= m_DeferLoopFloor)
            {
                FailNonthrowing(m_S, "E0106", "break/continue cannot leave a `defer`", st.m_Span);
                return false;
            }
            st.m_LoopDepth = -1;
            if (st.m_Kind == Stmt::Kind::Break)
            {
                m_LoopBreaks.back().m_Broke = true;
            }
            break;
        }
        {
            size_t target = m_LoopBreaks.size();
            while (target > 0 && m_LoopBreaks[target - 1].m_Label != st.m_Label)
            {
                --target;
            }
            if (target == 0)
            {
                FailNonthrowing(m_S, "E0910", "no enclosing loop is labeled '" + st.m_Label + "'", st.m_Span);
                return false;
            }
            if (m_DeferDepth > 0 && target - 1 < m_DeferLoopFloor)
            {
                FailNonthrowing(m_S, "E0106", "break/continue cannot leave a `defer`", st.m_Span);
                return false;
            }
            auto& frame = m_LoopBreaks[target - 1];
            frame.m_LabelUsed = true;
            if (st.m_Kind == Stmt::Kind::Break)
            {
                frame.m_Broke = true;
            }
            st.m_LoopDepth = static_cast<int>(target - 1);
        }
        break;
    }
    return false;
}

} // namespace Agni
