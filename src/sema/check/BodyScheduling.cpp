#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <ios>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace Agni
{

void Checker::CheckVoidCalls()
{
    m_ValueRequirements.Publish();
    for (const auto& site : m_VoidCalls)
    {
        RecoverNonthrowing(m_S,
                           [&]
                           {
                               const auto& call = *site.m_Call;
                               for (size_t i = 0; i < call.m_Args.size(); ++i)
                               {
                                   const auto& req = call.m_Generic->m_Generics[i].m_RequiresValue;
                                   if (req && call.m_Args[i].m_Name == "void")
                                   {
                                       const auto* callback = site.CallbackFor(i);
                                       const VoidResultUse k_Context(
                                           m_Program, m_S, callback ? callback->m_Use : site.m_Use,
                                           callback ? callback->m_Bound : nullptr, site.m_Declaration);
                                       VoidResultUse::Fail(m_Program, *req->m_Unit->m_Source, req->m_Span, req->m_Kind);
                                       return;
                                   }
                               }
                           });
        if (Aborted())
        {
            return;
        }
    }
}
void Checker::CheckBenchSignature(const Function& f)
{
    if (f.m_Parameters.size() != 1 || f.m_Parameters[0].m_Type.m_Form != Type::Form::MutableReference ||
        !f.m_Parameters[0].m_Type.m_Element || f.m_Parameters[0].m_Type.m_Element->m_Form != Type::Form::Named)
    {
        FailNonthrowing(m_S, "E0880", "a bench takes one parameter `(b: &mut std::test::Bencher)`", f.m_Span);
        return;
    }
    if (!m_Program.IsLangItem(LangItem::Bencher, *f.m_Parameters[0].m_Type.m_Element))
    {
        FailNonthrowing(m_S, "E0880", "a bench parameter must have type `&mut std::test::Bencher`",
                        f.m_Parameters[0].m_Span);
        return;
    }
}
auto Checker::RunSingleBodySerial(Function& f, bool focused) -> bool
{
    if (ClosureNeedsInference(f) || m_CheckedClosures.contains(f.m_Name))
    {
        return true; // Checked at the literal, after rewriting any captures.
    }
    if (f.m_Builtin && !m_Unit.m_ShippedStd)
    {
        FailNonthrowing(m_S, "E0801", "@runtime::builtin attaches to fn declarations in shipped std", f.m_Span);
        return false;
    }
    if (!m_Unit.m_ShippedStd)
    {
        for (const auto& a : f.m_Annotations)
        {
            if (a.m_Space == "runtime" && a.m_Name == "print")
            {
                FailNonthrowing(m_S, "E0801", "@runtime::print attaches to fn declarations in shipped std", a.m_Span);
                return false;
            }
        }
    }
    if (!f.m_TargetFeatures.empty())
    {
        RecoverNonthrowing(m_S,
                           [&]
                           {
                               TargetFeatureDeclaration(f);
                           });
        if (Aborted())
        {
            return false;
        }
    }
    if (f.m_Bench && !f.m_Poisoned)
    {
        CheckBenchSignature(f);
        if (Aborted())
        {
            return false;
        }
    }
    if (f.m_Poisoned || f.m_PartialBody || f.m_CAbi == Function::CAbi::Extern || f.m_Builtin)
    {
        return true; // R6a.1: an `extern C fn` (or a builtin) has no body to check
    }
    if (m_Unit.m_ShippedStd && f.m_LazyBody.m_End != 0)
    {
        return true; // L5.3 Part 2: declaration-only std body left unparsed
    }
    if (focused && !f.m_ConstFn)
    {
        const auto& focus = m_Program.m_Resolutions->m_ProbeFocus;
        if (!f.m_Body || !focus || f.m_Body->m_Span.m_Start > *focus || *focus > f.m_Body->m_Span.m_End)
        {
            ++m_Program.m_Resolutions->m_ProbeBodiesSkipped;
            return true;
        }
    }
    auto* const k_Summaries = m_Program.m_BodySummaries;
    const bool k_Plain = k_Summaries && SummaryPlainFunction(f);
    const bool k_StageC = !k_Plain && k_Summaries && k_Summaries->m_CapturePerFn &&
                          SummaryExclusion(f) == "single_return" && !f.m_PublicSymbol && !f.m_PackageOnly;
    const bool k_CaptureFn = k_Plain || k_StageC;
    if (f.m_FnSummarySkipped || (k_Plain && f.m_SummarySkipped))
    {
        return true;
    }
    const uint64_t k_RegStart = k_CaptureFn ? RegistryEffectMark(m_Program) : 0;
    const uint64_t k_FxStart = k_CaptureFn ? m_Program.m_BodyEffects : 0;
    const auto k_Reports = m_S.m_Diagnostics.size() + m_S.m_Warnings.size();
    const struct PlainBodyScope
    {
        BodySummaries* m_Summaries = nullptr;
        PlainBodyScope(BodySummaries* bs, bool active, bool trace, const std::string& fnLink)
        {
            if (!active)
            {
                return;
            }
            m_Summaries = bs;
            m_Summaries->m_PendingEffects.clear();
            m_Summaries->m_CurrentPlainFn = fnLink;
            m_Summaries->m_CaptureFailed = fnLink.empty();
            m_Summaries->m_EffectScopeDepth = 0;
            m_Summaries->m_ScopeEntryReg = 0;
            m_Summaries->m_ScopeRegDelta = 0;
            m_Summaries->m_RecordingPlain = true;
            if (trace)
            {
                m_Summaries->m_ActiveEffects = {};
            }
        }
        ~PlainBodyScope()
        {
            if (m_Summaries)
            {
                m_Summaries->m_RecordingPlain = false;
                m_Summaries->m_CurrentPlainFn.clear();
            }
        }
    } k_PlainScope(k_Summaries, k_CaptureFn, k_Plain && k_Summaries->m_Trace, f.m_LinkName);
    const Unwind k_Restore(*this);
    const bool k_Checked = RecoverNonthrowing(m_S,
                                              [&]
                                              {
                                                  Body(f);
                                              });
    if (Aborted())
    {
        return false;
    }
    if (f.m_ConstFn && k_Checked)
    {
        RecoverNonthrowing(m_S,
                           [&]
                           {
                               ConstFnSubset(f);
                           });
        if (Aborted())
        {
            return false;
        }
    }
    if (k_Plain && k_Summaries->m_Current < k_Summaries->m_Tainted.size())
    {
        const uint64_t k_RegDelta = RegistryEffectMark(m_Program) - k_RegStart;
        const uint64_t k_NonReplayable = m_Program.m_BodyEffects - k_FxStart;
        const size_t k_ReportDelta = (m_S.m_Diagnostics.size() + m_S.m_Warnings.size()) - k_Reports;
        const bool k_UntrackedRegistry = (k_RegDelta != k_Summaries->m_ScopeRegDelta) && k_NonReplayable == 0 &&
                                         k_ReportDelta == 0 && k_Checked && !k_Summaries->m_CaptureFailed;
        if (k_UntrackedRegistry && k_Options.m_VerifySummaryEffects)
        {
            std::fprintf(stderr, "internal error: untracked body effect in plain function '%s'\n",
                         f.m_LinkName.c_str());
            std::fflush(stderr);
            std::abort();
        }
        const bool k_Committed = !k_UntrackedRegistry && k_NonReplayable == 0 && k_ReportDelta == 0 && k_Checked &&
                                 !k_Summaries->m_CaptureFailed &&
                                 k_Summaries->CommitPendingEffects(k_Summaries->m_Current);
        if (!k_Committed)
        {
            k_Summaries->m_PendingEffects.clear();
            k_Summaries->m_Tainted[k_Summaries->m_Current] = 1;
            k_Summaries->RecordFnTaint(f.m_LinkName);
            if (k_Summaries->m_Trace)
            {
                auto effects = k_Summaries->m_ActiveEffects;
                if (k_ReportDelta != 0)
                {
                    effects.Add(SummaryEffect::Diagnostic);
                }
                if (k_UntrackedRegistry || !effects.m_Kinds.any())
                {
                    effects.Add(SummaryEffect::Registry);
                }
                k_Summaries->m_Observations[k_Summaries->m_Current].Record(f, effects);
            }
        }
    }
    else if (k_StageC)
    {
        const uint64_t k_RegDelta = RegistryEffectMark(m_Program) - k_RegStart;
        const uint64_t k_NonReplayable = m_Program.m_BodyEffects - k_FxStart;
        const size_t k_ReportDelta = (m_S.m_Diagnostics.size() + m_S.m_Warnings.size()) - k_Reports;
        const bool k_UntrackedRegistry = (k_RegDelta != k_Summaries->m_ScopeRegDelta) && k_NonReplayable == 0 &&
                                         k_ReportDelta == 0 && k_Checked && !k_Summaries->m_CaptureFailed;
        const bool k_Committed = !k_UntrackedRegistry && k_NonReplayable == 0 && k_ReportDelta == 0 && k_Checked &&
                                 !k_Summaries->m_CaptureFailed && k_Summaries->CommitPendingEffectsForFn(f.m_LinkName);
        if (!k_Committed)
        {
            k_Summaries->m_PendingEffects.clear();
            k_Summaries->RecordFnTaint(f.m_LinkName);
        }
    }
    return k_Checked;
}

void Checker::RunSerialPrefix(bool executable)
{
    if (executable)
    {
        RecoverNonthrowing(
            m_S,
            [&]
            {
                const auto k_It = m_Functions.find("main");
                if (k_It == m_Functions.end())
                {
                    FailNonthrowing(m_S, "E0107",
                                    "executable requires fn main() or fn main(): <integer> (either may add "
                                    "fails E)",
                                    {0, 0});
                    return;
                }
                const auto& f = *k_It->second;
                if (f.m_Poisoned)
                {
                    RecordPoisoned();
                    return;
                }
                const bool k_Status = f.m_Result.m_Form == Type::Form::Named && f.m_Result.Integer();
                if (!f.m_Parameters.empty() || !f.m_Generics.empty() || (f.m_Result.m_Name != "void" && !k_Status))
                {
                    FailNonthrowing(m_S, "E0107",
                                    "main must take no parameters and return void or an integer type "
                                    "(either may add fails E)",
                                    f.m_Span);
                    return;
                }
            });
        if (Aborted())
        {
            return;
        }
    }
    std::vector<Function*> constFns;
    for (auto& f : m_Module.m_Functions)
    {
        if (f.m_ConstFn)
        {
            constFns.push_back(&f);
            if (!f.m_LinkName.empty())
            {
                m_Program.m_ConstFunctions[f.m_LinkName] = &f;
            }
        }
    }
    const auto k_TargetMaskText = [](uint8_t mask)
    {
        static constexpr std::array<std::pair<uint8_t, std::string_view>, 5> k_Labels = {{
            {1U << 0U, "struct"},
            {1U << 1U, "enum"},
            {1U << 2U, "field"},
            {1U << 3U, "variant"},
            {1U << 4U, "fn"},
        }};
        std::string out;
        for (const auto& [k_Bit, k_Label] : k_Labels)
        {
            if ((mask & k_Bit) != 0)
            {
                if (!out.empty())
                {
                    out += ", ";
                }
                out += k_Label;
            }
        }
        return out;
    };
    const bool k_Focused = FocusedCursor();
    const auto k_CheckBody = [&](Function& f)
    {
        (void)RunSingleBodySerial(f, k_Focused);
    };
    auto hasMetaStmtOrCall = [&](const auto& selfExpr, const Expr& ex) -> bool
    {
        if (const auto k_Mb = MetaBuiltinName(ex.m_Text);
            k_Mb && (*k_Mb == "of" || *k_Mb == "annotation" || *k_Mb == "has_annotation"))
        {
            return true;
        }
        if (ex.m_Kind == Expr::Kind::PointerMethod &&
            (ex.m_Text == "meta_fn_annotation" || ex.m_Text == "meta_fn_has_annotation"))
        {
            return true;
        }
        for (const auto& a : ex.m_Args)
        {
            if (a && selfExpr(selfExpr, *a))
            {
                return true;
            }
        }
        if (ex.m_UpdateBase && selfExpr(selfExpr, *ex.m_UpdateBase))
        {
            return true;
        }
        for (const auto& arm : ex.m_Arms)
        {
            for (const E* p : {&arm->m_Guard, &arm->m_Expr})
            {
                if (*p && selfExpr(selfExpr, **p))
                {
                    return true;
                }
            }
        }
        return false;
    };
    const auto k_HasMetaStmt = [&](const auto& selfStmt, const Stmt& st) -> bool
    {
        if (st.m_Kind == Stmt::Kind::ConstFor)
        {
            return true;
        }
        for (const E* p : {&st.m_Expr, &st.m_Condition, &st.m_Place})
        {
            if (*p && hasMetaStmtOrCall(hasMetaStmtOrCall, **p))
            {
                return true;
            }
        }
        if (st.m_Expr)
        {
            for (const auto& arm : st.m_Expr->m_Arms)
            {
                if (arm->m_Body && selfStmt(selfStmt, *arm->m_Body))
                {
                    return true;
                }
            }
        }
        for (const auto& child : st.m_Statements)
        {
            if (child && selfStmt(selfStmt, *child))
            {
                return true;
            }
        }
        for (const S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
        {
            if (*child && selfStmt(selfStmt, **child))
            {
                return true;
            }
        }
        return false;
    };
    const std::vector<std::pair<Function*, Constant*>> k_Order = ConstOrder(constFns);
    std::unordered_set<const Constant*> deferredConstants;
    if (!k_Order.empty())
    {
        std::unordered_set<std::string> metaConstFns;
        for (const Function* cf : constFns)
        {
            if (cf->m_Body && k_HasMetaStmt(k_HasMetaStmt, *cf->m_Body))
            {
                metaConstFns.insert(cf->m_Name);
            }
        }
        // Transitive closure over calls between const_fns.
        for (bool grew = !metaConstFns.empty(); grew;)
        {
            grew = false;
            for (const Function* cf : constFns)
            {
                if (metaConstFns.contains(cf->m_Name) || !cf->m_Body)
                {
                    continue;
                }
                std::vector<std::string> calls;
                std::vector<std::string> names;
                Spelled(*cf->m_Body, calls, names);
                for (const std::string& callee : calls)
                {
                    if (metaConstFns.contains(callee))
                    {
                        metaConstFns.insert(cf->m_Name);
                        grew = true;
                        break;
                    }
                }
            }
        }
        std::unordered_set<std::string> deferredNames;
        for (bool grew = true; grew;)
        {
            grew = false;
            for (const auto& [k_Next, k_Constant] : k_Order)
            {
                if (!k_Constant || deferredConstants.contains(k_Constant))
                {
                    continue;
                }
                bool needsUa = hasMetaStmtOrCall(hasMetaStmtOrCall, *k_Constant->m_Expr);
                if (!needsUa)
                {
                    std::vector<std::string> calls;
                    std::vector<std::string> names;
                    Spelled(*k_Constant->m_Expr, calls, names);
                    for (const auto& c : calls)
                    {
                        if (metaConstFns.contains(c))
                        {
                            needsUa = true;
                            break;
                        }
                        if (const auto k_FoundFn = m_Functions.find(c);
                            k_FoundFn != m_Functions.end() && k_FoundFn->second->m_Body &&
                            k_HasMetaStmt(k_HasMetaStmt, *k_FoundFn->second->m_Body))
                        {
                            needsUa = true;
                            break;
                        }
                        if (const auto k_Sel = FindModuleMember(m_Program, m_Unit, c))
                        {
                            for (const auto& rf : k_Sel->first->m_Functions)
                            {
                                if (rf.m_Name == k_Sel->second && rf.m_Body && k_HasMetaStmt(k_HasMetaStmt, *rf.m_Body))
                                {
                                    needsUa = true;
                                    break;
                                }
                            }
                        }
                        if (needsUa)
                        {
                            break;
                        }
                    }
                    for (const auto& n : names)
                    {
                        if (deferredNames.contains(n.substr(0, n.find('.'))))
                        {
                            needsUa = true;
                            break;
                        }
                    }
                }
                if (needsUa)
                {
                    deferredConstants.insert(k_Constant);
                    deferredNames.insert(k_Constant->m_Name);
                    grew = true;
                }
            }
        }
        for (const auto& [k_Next, k_Constant] : k_Order)
        {
            if (k_Next)
            {
                k_CheckBody(*k_Next);
            }
            else if (!deferredConstants.contains(k_Constant))
            {
                const Unwind k_Restore(*this);
                CheckConstant(*k_Constant);
            }
            if (Aborted())
            {
                return;
            }
        }
    }
    CheckUserAnnotations(k_TargetMaskText);
    if (Aborted())
    {
        return;
    }
    m_UserAnnotationsChecked = true;
    // UA: instances made before this point copied the unchecked lists: copy them again.
    bool anyStructUa = false;
    for (const auto& st : m_Module.m_Structures)
    {
        if (!st.m_Generics.empty() && !st.m_UserAnnotations.empty())
        {
            anyStructUa = true;
            break;
        }
        if (!st.m_Generics.empty())
        {
            for (const auto& fl : st.m_Fields)
            {
                if (!fl.m_UserAnnotations.empty())
                {
                    anyStructUa = true;
                    break;
                }
            }
            if (anyStructUa)
            {
                break;
            }
        }
    }
    if (anyStructUa)
    {
        for (const auto& instance : m_Program.m_StructureInstances)
        {
            if (instance->m_InstanceOf && instance->m_InstanceOf->m_ModuleName == m_Module.m_Name)
            {
                CopyInstanceAnnotations(*instance, *instance->m_InstanceOf);
            }
        }
    }
    bool anyEnumUa = false;
    for (const auto& en : m_Module.m_Enumerations)
    {
        if (!en.m_Generics.empty() && !en.m_UserAnnotations.empty())
        {
            anyEnumUa = true;
            break;
        }
        if (!en.m_Generics.empty())
        {
            for (const auto& v : en.m_Variants)
            {
                if (!v.m_UserAnnotations.empty())
                {
                    anyEnumUa = true;
                    break;
                }
                for (const auto& fl : v.m_Fields)
                {
                    if (!fl.m_UserAnnotations.empty())
                    {
                        anyEnumUa = true;
                        break;
                    }
                }
                if (anyEnumUa)
                {
                    break;
                }
            }
            if (anyEnumUa)
            {
                break;
            }
        }
    }
    if (anyEnumUa)
    {
        for (const auto& instance : m_Program.m_EnumerationInstances)
        {
            if (instance->m_InstanceOf && instance->m_InstanceOf->m_ModuleName == m_Module.m_Name)
            {
                CopyInstanceAnnotations(*instance, *instance->m_InstanceOf);
            }
        }
    }
    // Fold concrete meta annotation queries that appeared in const_fn bodies before
    // check_user_annotations ran so runtime calls to non-generic const fns work cleanly.
    auto resolveDeferredExpr = [&](const auto& selfEx, E& ex) -> void
    {
        if (!ex)
        {
            return;
        }
        for (auto& a : ex->m_Args)
        {
            selfEx(selfEx, a);
        }
        if (ex->m_UpdateBase)
        {
            selfEx(selfEx, ex->m_UpdateBase);
        }
        for (auto& arm : ex->m_Arms)
        {
            selfEx(selfEx, arm->m_Guard);
            selfEx(selfEx, arm->m_Expr);
        }
        if (ex->m_Kind == Expr::Kind::PointerMethod &&
            (ex->m_Text == "meta_fn_annotation" || ex->m_Text == "meta_fn_has_annotation") &&
            !TypeMentionsParameter(ex->m_CastType))
        {
            for (const auto& u : m_Program.m_Units)
            {
                for (const auto& fnItem : u->m_Module.m_Functions)
                {
                    if (fnItem.m_LinkName == ex->m_LinkName)
                    {
                        const Type k_AnnCopy = ex->m_CastType;
                        FoldMetaFnQuery(ex, ex->m_Text == "meta_fn_has_annotation", fnItem, k_AnnCopy);
                        return;
                    }
                }
            }
        }
        if (ex->m_Kind == Expr::Kind::Call && ex->m_InstanceCall && ex->m_InstanceCall->m_Generic &&
            ex->m_InstanceCall->m_Generic->m_Builtin)
        {
            if (m_Program.BuiltinFamily(*ex->m_InstanceCall->m_Generic) == BuiltinFamily::Meta &&
                (ex->m_InstanceCall->m_Generic->m_Name == "Type.annotation" ||
                 ex->m_InstanceCall->m_Generic->m_Name == "Type.has") &&
                !ex->m_Args.empty() && ex->m_InstanceCall->m_Args.size() >= 2)
            {
                const auto k_Recv = m_Program.m_Structures->find(ex->m_Args[0]->m_Type.m_Name.Str());
                if (k_Recv != m_Program.m_Structures->end() && !k_Recv->second->m_InstanceArgs.empty())
                {
                    const Type k_Target = k_Recv->second->m_InstanceArgs[0];
                    const Type k_Ann = ex->m_InstanceCall->m_Args[1];
                    if (!TypeMentionsParameter(k_Target) && !TypeMentionsParameter(k_Ann))
                    {
                        FoldMetaTypeQuery(ex, ex->m_InstanceCall->m_Generic->m_Name, k_Target, &k_Ann);
                    }
                }
            }
        }
    };
    const auto k_ResolveDeferredStmt = [&](const auto& selfSt, Stmt& st) -> void
    {
        for (E* p : {&st.m_Expr, &st.m_Condition, &st.m_Place})
        {
            if (*p)
            {
                resolveDeferredExpr(resolveDeferredExpr, *p);
            }
        }
        if (st.m_Expr)
        {
            for (auto& arm : st.m_Expr->m_Arms)
            {
                if (arm->m_Body)
                {
                    selfSt(selfSt, *arm->m_Body);
                }
            }
        }
        for (auto& child : st.m_Statements)
        {
            if (child)
            {
                selfSt(selfSt, *child);
            }
        }
        for (S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
        {
            if (*child)
            {
                selfSt(selfSt, **child);
            }
        }
    };
    for (Function* cf : constFns)
    {
        if (cf->m_Body)
        {
            k_ResolveDeferredStmt(k_ResolveDeferredStmt, *cf->m_Body);
        }
    }
    for (const auto& [k_Next, k_Constant] : k_Order)
    {
        if (!k_Next && deferredConstants.contains(k_Constant))
        {
            const Unwind k_Restore(*this);
            CheckConstant(*k_Constant);
            if (Aborted())
            {
                return;
            }
        }
    }
    for (auto& g : m_Module.m_Globals)
    {
        if (g.m_IsStatic && !g.m_Poisoned &&
            !RecoverNonthrowing(m_S,
                                [&]
                                {
                                    const Unwind k_Restore(*this);
                                    StaticValue(g);
                                }))
        {
            if (Aborted())
            {
                return;
            }
            g.m_Poisoned = true;
        }
    }
    (void)ReexportHomes();
}

void Checker::RunPostBodies(bool focused)
{
    for (auto& f : m_Module.m_Functions)
    {
        if (!f.m_ConstFn && f.m_Closure)
        {
            (void)RunSingleBodySerial(f, focused);
            if (Aborted())
            {
                return;
            }
        }
    }
    if (!focused)
    {
        for (auto& assertion : m_Module.m_StaticAsserts)
        {
            const Unwind k_Restore(*this);
            RecoverNonthrowing(m_S,
                               [&]
                               {
                                   StaticAssertion(assertion.m_Expr, true);
                               });
            if (Aborted())
            {
                return;
            }
        }
    }
}

void Checker::Run(bool executable)
{
    RunSerialPrefix(executable);
    if (Aborted())
    {
        return;
    }
    const bool k_Focused = FocusedCursor();
    for (auto& f : m_Module.m_Functions)
    {
        if (!f.m_ConstFn && !f.m_Closure)
        {
            (void)RunSingleBodySerial(f, k_Focused);
            if (Aborted())
            {
                return;
            }
        }
    }
    for (const auto& fp : m_Module.m_SynthesizedMethods)
    {
        if (fp->m_DefaultBodyTemplate && !fp->m_ConstFn)
        {
            (void)RunSingleBodySerial(*fp, k_Focused);
            if (Aborted())
            {
                return;
            }
        }
    }
    RunPostBodies(k_Focused);
}

auto Checker::RunSpeculativeWorker(Checker& parent, Function& orig, bool isSynthesized, BodyResult& br) -> WorkerOutcome
{
    WorkerOutcome out;
    if (orig.m_ConstFn || orig.m_Closure || (isSynthesized && !orig.m_DefaultBodyTemplate))
    {
        out.m_Skipped = true;
        return out;
    }
    if (orig.m_Poisoned || orig.m_PartialBody || orig.m_CAbi == Function::CAbi::Extern ||
        (orig.m_Builtin && parent.m_Unit.m_ShippedStd) || (parent.m_Unit.m_ShippedStd && orig.m_LazyBody.m_End != 0) ||
        orig.m_SummarySkipped || orig.m_FnSummarySkipped)
    {
        out.m_Skipped = true;
        return out;
    }

    Source workerSource;
    workerSource.m_Path = parent.m_S.m_Path;
    workerSource.m_Text = parent.m_S.m_Text;
    workerSource.m_LineStarts = parent.m_S.m_LineStarts;
    workerSource.m_IndexedSize = parent.m_S.m_IndexedSize;

    // A speculative attempt publishes its local count only with its accepted result.
    uint64_t bodiesChecked = 0;
    Checker worker(parent.m_Program, parent.m_Unit, parent.k_Options, workerSource, &bodiesChecked);
    worker.InitWorkerFrom(parent);

    auto draft = CloneFunctionForBody(orig);
    const auto* summaries = parent.m_Program.m_BodySummaries;
    const bool k_Plain = summaries && SummaryPlainFunction(orig);
    const bool k_StageC = !k_Plain && summaries && summaries->m_CapturePerFn &&
                          SummaryExclusion(orig) == "single_return" && !orig.m_PublicSymbol && !orig.m_PackageOnly;
    out.m_Plain = k_Plain;

    BodyCheckContext ctx;
    ctx.m_Program = &parent.m_Program;
    ctx.m_Unit = &parent.m_Unit;
    ctx.m_TaskSource = &workerSource;
    ctx.m_Result = &br;
    ctx.m_CanonicalFn = &orig;
    ctx.m_DraftFn = draft.get();
    ctx.m_Speculative = true;
    ctx.m_CheckingUnit = &parent.m_Unit;
    ctx.m_BaseAliasResultPositions = parent.m_Program.m_AliasResultPositions;
    if (k_Plain || k_StageC)
    {
        ctx.m_RecordingPlain = true;
        ctx.m_CurrentPlainFn = orig.m_LinkName;
        ctx.m_CaptureFailed = orig.m_LinkName.empty();
        ctx.m_TraceEffects = k_Plain && summaries->m_Trace;
    }

    const ScopedWorkerContext k_CtxGuard(ctx);

    if (orig.m_Builtin && !parent.m_Unit.m_ShippedStd)
    {
        worker.FailNonthrowing(workerSource, "E0801", "@runtime::builtin attaches to fn declarations in shipped std",
                               orig.m_Span);
    }
    if (!worker.Aborted() && !parent.m_Unit.m_ShippedStd)
    {
        for (const auto& a : orig.m_Annotations)
        {
            if (a.m_Space == "runtime" && a.m_Name == "print")
            {
                worker.FailNonthrowing(workerSource, "E0801",
                                       "@runtime::print attaches to fn declarations in shipped std", a.m_Span);
                break;
            }
        }
    }
    if (!worker.Aborted() && !orig.m_TargetFeatures.empty())
    {
        worker.RecoverNonthrowing(workerSource,
                                  [&]
                                  {
                                      worker.TargetFeatureDeclaration(orig);
                                  });
    }
    if (!worker.Aborted() && orig.m_Bench && !orig.m_Poisoned)
    {
        worker.CheckBenchSignature(orig);
    }
    if (!worker.Aborted())
    {
        const Unwind k_Restore(worker);
        out.m_Checked = worker.RecoverNonthrowing(workerSource,
                                                  [&]
                                                  {
                                                      worker.Body(*draft);
                                                  });
    }
    if (worker.CurrentBail() == BailKind::Deferred)
    {
        br.m_Diagnostics.clear();
        br.m_Warnings.clear();
        br.m_Effects.clear();
        br.m_InstanceRequests.clear();
        out.m_Deferred = true;
        out.m_DeferNonInstance = ctx.m_DeferNonInstance;
        out.m_MissRequest = std::move(ctx.m_MissRequest);
        if (out.m_MissRequest)
        {
            br.RecordInstance(*out.m_MissRequest);
        }
        return out;
    }
    if (worker.CurrentBail() == BailKind::Stop || worker.CurrentBail() == BailKind::Cancelled)
    {
        out.m_Stopped = true;
    }

    br.m_Telemetry.m_BodiesChecked = bodiesChecked;

    out.m_CaptureFailed = ctx.m_CaptureFailed;
    out.m_NonReplayableEffects = ctx.m_NonReplayableEffects;
    out.m_ActiveEffects = ctx.m_ActiveEffects;
    out.m_TouchedNonRootStructs = std::move(ctx.m_TouchedNonRootStructs);
    out.m_TouchedNonRootEnums = std::move(ctx.m_TouchedNonRootEnums);
    out.m_ImplicitImportUses = std::move(ctx.m_ImplicitImportUses);
    out.m_ConsumedConstModules = std::move(ctx.m_ConsumedConstModules);
    out.m_DeltaAliasResultPositions = ctx.m_DeltaAliasResultPositions;
    out.m_DeltaRootResultPositions = ctx.m_DeltaRootResultPositions;
    out.m_DeltaStdResultPositions = ctx.m_DeltaStdResultPositions;
    out.m_HasConstFor = ctx.m_HasConstFor;
    out.m_ReclaimFailed = ctx.m_ReclaimFailed;
    out.m_SnapshotReclaimFailed = ctx.m_SnapshotReclaimFailed;

    for (auto& r : worker.m_FnConstForReqs)
    {
        if (r.m_Fn == draft.get())
        {
            r.m_Fn = &orig;
        }
    }
    for (auto& r : worker.m_FnStaticAssertReqs)
    {
        if (r.m_Fn == draft.get())
        {
            r.m_Fn = &orig;
        }
    }
    for (auto& e : worker.m_GenericCallEdges)
    {
        if (e.m_Caller == draft.get())
        {
            e.m_Caller = &orig;
        }
    }
    for (auto& h : worker.m_DefaultSelfEquatedHits)
    {
        if (h.first == draft.get())
        {
            h.first = &orig;
        }
    }

    out.m_ConstForReqs = std::move(worker.m_FnConstForReqs);
    out.m_StaticAssertReqs = std::move(worker.m_FnStaticAssertReqs);
    out.m_ConcreteCalls = std::move(worker.m_ConcreteGenericCalls);
    out.m_GenericEdges = std::move(worker.m_GenericCallEdges);
    out.m_VoidCallsOut = std::move(worker.m_VoidCalls);
    out.m_SelfHits = std::move(worker.m_DefaultSelfEquatedHits);
    out.m_Draft = std::move(draft);

    out.m_DiagCount = workerSource.m_Diagnostics.size();
    out.m_WarnCount = workerSource.m_Warnings.size();
    for (auto& d : workerSource.m_Diagnostics)
    {
        br.RecordDiagnostic(std::move(d));
    }
    for (auto& w : workerSource.m_Warnings)
    {
        br.RecordWarning(std::move(w));
    }
    return out;
}

void Checker::CommitWorkerOutcome(Function& orig, WorkerOutcome& out, BodyResult& br, bool commitSummary)
{
    if (out.m_Draft)
    {
        CommitFunctionDraft(orig, *out.m_Draft, br.m_Key.m_BaseSymbol, br.m_NextLocalSymbol, m_Symbols.SerialCursor());
    }
    if (m_BodiesChecked)
    {
        *m_BodiesChecked += br.m_Telemetry.m_BodiesChecked;
    }
    ApplyWorkerState(m_Program, m_Unit, out);
    for (const Module* home : out.m_ImplicitImportUses)
    {
        NoteImportUse(home);
    }
    for (const Module* home : out.m_ConsumedConstModules)
    {
        NoteConstModuleUse(home);
    }
    for (auto& r : out.m_ConstForReqs)
    {
        m_FnConstForReqs.push_back(std::move(r));
    }
    for (auto& r : out.m_StaticAssertReqs)
    {
        m_FnStaticAssertReqs.push_back(std::move(r));
    }
    for (auto& c : out.m_ConcreteCalls)
    {
        m_ConcreteGenericCalls.push_back(std::move(c));
    }
    const size_t k_FirstEdge = m_GenericCallEdges.size();
    for (auto& e : out.m_GenericEdges)
    {
        m_GenericCallEdges.push_back(std::move(e));
    }
    if (!orig.m_Generics.empty() && !m_Program.m_Navigating)
    {
        m_ValueRequirements.Record(m_Program, m_Unit, orig, std::span(m_GenericCallEdges).subspan(k_FirstEdge));
    }
    for (auto& v : out.m_VoidCallsOut)
    {
        m_VoidCalls.push_back(std::move(v));
    }
    for (auto& h : out.m_SelfHits)
    {
        m_DefaultSelfEquatedHits.push_back(std::move(h));
    }
    if (commitSummary && m_Program.m_BodySummaries)
    {
        auto* summaries = m_Program.m_BodySummaries;
        if (out.m_Plain)
        {
            if (summaries->m_Current < summaries->m_Tainted.size())
            {
                const size_t k_ReportDelta = out.m_DiagCount + out.m_WarnCount;
                const bool k_Committed = out.m_NonReplayableEffects == 0 && k_ReportDelta == 0 && out.m_Checked &&
                                         !out.m_CaptureFailed && !out.m_Stopped && [&]
                {
                    summaries->m_PendingEffects = std::move(br.m_Effects);
                    summaries->m_CurrentPlainFn = orig.m_LinkName;
                    const bool k_Ok = summaries->CommitPendingEffects(summaries->m_Current);
                    summaries->m_CurrentPlainFn.clear();
                    return k_Ok;
                }();
                if (!k_Committed)
                {
                    summaries->m_PendingEffects.clear();
                    summaries->m_Tainted[summaries->m_Current] = 1;
                    summaries->RecordFnTaint(orig.m_LinkName);
                    if (summaries->m_Trace)
                    {
                        auto effects = out.m_ActiveEffects;
                        if (k_ReportDelta != 0)
                        {
                            effects.Add(SummaryEffect::Diagnostic);
                        }
                        if (!effects.m_Kinds.any())
                        {
                            effects.Add(SummaryEffect::Registry);
                        }
                        summaries->m_Observations[summaries->m_Current].Record(orig, effects);
                    }
                }
            }
            m_Program.m_BodyEffects += out.m_NonReplayableEffects;
        }
        else if (summaries->m_CapturePerFn && SummaryExclusion(orig) == "single_return" && !orig.m_PublicSymbol &&
                 !orig.m_PackageOnly)
        {
            const size_t k_ReportDelta = out.m_DiagCount + out.m_WarnCount;
            const bool k_Committed = out.m_NonReplayableEffects == 0 && k_ReportDelta == 0 && out.m_Checked &&
                                     !out.m_CaptureFailed && !out.m_Stopped && [&]
            {
                summaries->m_PendingEffects = std::move(br.m_Effects);
                return summaries->CommitPendingEffectsForFn(orig.m_LinkName);
            }();
            if (!k_Committed)
            {
                summaries->m_PendingEffects.clear();
                summaries->RecordFnTaint(orig.m_LinkName);
            }
            m_Program.m_BodyEffects += out.m_NonReplayableEffects;
        }
    }
}
void Checker::AnnotationValueText(const ConstEval::Value& v, const Type& type, const Program& program,
                                  std::ostringstream& out)
{
    if (type.m_Form == Type::Form::Named)
    {
        if (type.m_Name == "bool")
        {
            out << (v.m_Bits != 0 ? "b1" : "b0");
            return;
        }
        if (type.Character())
        {
            out << 'c' << static_cast<uint32_t>(v.m_Bits);
            return;
        }
        if (type.Integer())
        {
            out << 'i' << type.m_Name << ':' << WideDecimal(v.m_Bits);
            return;
        }
        if (type.Floating())
        {
            out << 'f' << type.m_Name << ':' << FloatingBits(ConstEval::FloatValue(v.m_Bits));
            return;
        }
        if (type.StringView())
        {
            const std::string& sv = v.m_Text ? *v.m_Text : std::string();
            out << 't' << sv.size() << ':' << sv;
            return;
        }
        if (program.m_Enumerations->contains(type.m_Name))
        {
            out << 'e' << type.m_Name << ':' << WideDecimal(v.m_Bits);
            return;
        }
        if (const auto k_St = program.m_Structures->find(type.m_Name); k_St != program.m_Structures->end())
        {
            const Structure& structure = *k_St->second;
            out << 's' << type.m_Name << '{';
            for (size_t i = 0; i < structure.m_Fields.size() && i < v.m_Parts.size(); ++i)
            {
                if (i > 0)
                {
                    out << ',';
                }
                out << structure.m_Fields[i].m_Name << '=';
                AnnotationValueText(v.m_Parts[i], structure.m_Fields[i].m_Type, program, out);
            }
            out << '}';
            return;
        }
    }
    if (type.m_Form == Type::Form::Array && type.m_Element)
    {
        out << 'a' << type.m_Length << '[';
        for (size_t i = 0; i < v.m_Parts.size(); ++i)
        {
            if (i > 0)
            {
                out << ',';
            }
            AnnotationValueText(v.m_Parts[i], *type.m_Element, program, out);
        }
        out << ']';
    }
}
void Checker::AnnotationDisplayText(const ConstEval::Value& v, const Type& type, const Program& program,
                                    std::ostringstream& out)
{
    if (type.m_Form == Type::Form::Named)
    {
        if (type.m_Name == "bool")
        {
            out << (v.m_Bits != 0 ? "true" : "false");
            return;
        }
        if (type.Character())
        {
            const uint32_t k_Ch = static_cast<uint32_t>(v.m_Bits);
            if (k_Ch >= 0x20 && k_Ch < 0x7f && k_Ch != '\'' && k_Ch != '\\')
            {
                out << '\'' << static_cast<char>(k_Ch) << '\'';
            }
            else
            {
                out << "'\\u{" << std::hex << k_Ch << std::dec << "}'";
            }
            return;
        }
        if (type.Integer())
        {
            out << WideDecimal(v.m_Bits);
            return;
        }
        if (type.Floating())
        {
            out << ConstEval::FloatValue(v.m_Bits);
            return;
        }
        if (type.StringView())
        {
            out << '"';
            if (v.m_Text)
            {
                for (const char k_Ch : *v.m_Text)
                {
                    const auto k_C = static_cast<unsigned char>(k_Ch);
                    if (k_C == '"')
                    {
                        out << "\\\"";
                    }
                    else if (k_C == '\\')
                    {
                        out << "\\\\";
                    }
                    else if (k_C == '\n')
                    {
                        out << "\\n";
                    }
                    else if (k_C == '\r')
                    {
                        out << "\\r";
                    }
                    else if (k_C == '\t')
                    {
                        out << "\\t";
                    }
                    else
                    {
                        out << k_Ch;
                    }
                }
            }
            out << '"';
            return;
        }
        if (const auto k_En = program.m_Enumerations->find(type.m_Name); k_En != program.m_Enumerations->end())
        {
            out << Agni::DisplayType(type);
            const auto& variants = k_En->second->m_Variants;
            if (v.m_Bits >= 0 && v.m_Bits < static_cast<Wide>(variants.size()))
            {
                out << '.' << variants[static_cast<size_t>(v.m_Bits)].m_Name;
            }
            return;
        }
        if (const auto k_St = program.m_Structures->find(type.m_Name); k_St != program.m_Structures->end())
        {
            const Structure& structure = *k_St->second;
            out << Agni::DisplayType(type) << " {";
            for (size_t i = 0; i < structure.m_Fields.size() && i < v.m_Parts.size(); ++i)
            {
                out << (i == 0 ? " " : ", ") << structure.m_Fields[i].m_Name << ": ";
                AnnotationDisplayText(v.m_Parts[i], structure.m_Fields[i].m_Type, program, out);
            }
            out << (v.m_Parts.empty() ? "}" : " }");
            return;
        }
    }
    if (type.m_Form == Type::Form::Array && type.m_Element)
    {
        out << '[';
        for (size_t i = 0; i < v.m_Parts.size(); ++i)
        {
            if (i > 0)
            {
                out << ", ";
            }
            AnnotationDisplayText(v.m_Parts[i], *type.m_Element, program, out);
        }
        out << ']';
    }
}
void Checker::Body(Function& f)
{
    const DeprecatedSuppressGuard k_DepGuard(FindDeprecation(f.m_Annotations).has_value());
    const void* ownerDecl = nullptr;
    if (f.m_MethodType && f.m_MethodType->m_Form == Type::Form::Named)
    {
        if (const auto k_St = m_Program.m_Structures->find(f.m_MethodType->m_Name);
            k_St != m_Program.m_Structures->end())
        {
            ownerDecl = k_St->second->m_InstanceOf ? k_St->second->m_InstanceOf : k_St->second;
        }
        else if (const auto k_En = m_Program.m_Enumerations->find(f.m_MethodType->m_Name);
                 k_En != m_Program.m_Enumerations->end())
        {
            ownerDecl = k_En->second->m_InstanceOf ? k_En->second->m_InstanceOf : k_En->second;
        }
    }
    const DeprecatedOwnerGuard k_OwnerGuard(ownerDecl);
    // R4d d3: a capturing closure's body checks only after its literal rewrote it (the
    // enclosing body runs first); a literal that never checked has reported its error.
    if (f.m_Closure && !f.m_ClosureRewritten)
    {
        if (!f.m_ClosureScanned)
        {
            std::vector<std::string> rebound;
            f.m_ClosureScanned = true;
            ScanClosure(f, rebound,
                        [&](const std::string& inner)
                        {
                            return CapturingClosure(inner, f.m_Span);
                        });
        }
        if (!f.m_ClosureCaptures.empty())
        {
            return;
        }
    }
    // D115: a generic body checks once, here, with its parameters opaque.
    if (m_BodiesChecked)
    {
        ++*m_BodiesChecked;
    }
    const TypeParameters k_GenericScope(m_Program, f);
    m_ScopeFloor = m_Scopes.Size();
    m_Scopes.Push();
    m_Result = f.m_Result;
    m_CurrentFunction = &f;
    const struct SelfEqGuard
    {
        std::unordered_set<std::string>& m_Set;
        std::unordered_set<std::string> m_Prev;
        SelfEqGuard(std::unordered_set<std::string>& s, std::unordered_set<std::string> next)
            : m_Set(s), m_Prev(std::move(s))
        {
            m_Set = std::move(next);
        }
        ~SelfEqGuard()
        {
            m_Set = std::move(m_Prev);
        }
    } k_SelfEqGuard(m_DefaultSelfEqParams, CanonicalCurrentFn(&f)->m_DefaultBodyTemplate
                                               ? DefaultInterfaceSelfParams(m_Unit, *CanonicalCurrentFn(&f))
                                               : std::unordered_set<std::string>{});
    if (f.m_AsyncFunction && !f.m_AsyncOp &&
        !(f.m_Closure &&
          (f.m_InferClosureResult || (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty()))))
    {
        AsyncSignature(f);
        if (Aborted())
        {
            m_Scopes.Pop();
            return;
        }
    }
    // An unsafe fn body is not an unsafe block (D556); the caller's depth comes back after.
    const DepthRestore k_Depth(m_UnsafeDepth, 0);
    for (auto& p : f.m_Parameters)
    {
        p.m_Symbol = m_Symbols.Bind(p.m_Name, p.m_Type, p.m_MutableBinding, p.m_Span);
    }
    const auto k_FirstEdge = m_GenericCallEdges.size();
    const bool k_Returns = Statement(*f.m_Body, false);
    if (Aborted())
    {
        m_Scopes.Pop();
        return;
    }
    if (f.m_AsyncFunction && f.m_Closure && !f.m_AsyncOp)
    {
        if (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty())
        {
            f.m_Result = CanonicalType("void");
        }
        AsyncSignature(f);
        if (Aborted())
        {
            m_Scopes.Pop();
            return;
        }
    }
    m_CurrentFunction = nullptr;
    if (!f.m_Generics.empty() && !m_Program.m_Navigating && !g_ActiveBodyCtx)
    {
        m_ValueRequirements.Record(m_Program, m_Unit, f, std::span(m_GenericCallEdges).subspan(k_FirstEdge));
    }
    if (f.m_NeverResult && !k_Returns)
    {
        FailNonthrowing(m_S, "E0815",
                        "a `never` function can reach the end of its body; end every path in a call to "
                        "a `never` function or a literal while (true) without break",
                        f.m_Span);
        m_Scopes.Pop();
        return;
    }
    if (f.m_Result.m_Name != "void" && !k_Returns)
    {
        FailNonthrowing(m_S, "E0108",
                        "non-void function must return on every path (only a literal while "
                        "(true) without break never completes)",
                        f.m_Span);
        m_Scopes.Pop();
        return;
    }
    m_Scopes.Pop();
}
// Phase 7A: Prepare a fresh Checker on an already-checked unit whose declarations, constants,
// globals, and annotations are unchanged, so only its plain function bodies need rechecking.
void Checker::PrepareForBodyRecheck()
{
    RegisterFunctions();
    auto& scope = m_Scopes.ModuleScope();
    for (const auto& c : m_Module.m_Constants)
    {
        if (c.m_Symbol >= 0 && c.m_Symbol >= m_Symbols.NextId())
        {
            m_Symbols.SerialCursor() = c.m_Symbol + 1;
        }
        if (c.m_Poisoned)
        {
            scope[c.m_Name] = {c.m_Type, -1, false, {}, {}, c.m_LinkName, true};
            continue;
        }
        if (c.m_Symbol >= 0)
        {
            m_Symbols.RecordConstant(c);
        }
        Binding b;
        b.m_Type = c.m_Type;
        b.m_Id = c.m_Symbol;
        b.m_Mut = false;
        b.m_LinkName = c.m_LinkName;
        if (c.m_Expr && StaticViewLiteral(c))
        {
            b.m_View = &c;
        }
        else if (c.m_Expr && CompositeConstant(c))
        {
            b.m_Composite = &c;
        }
        else if (c.m_Expr)
        {
            b.m_Constant = c.m_Expr->m_Constant;
            b.m_FloatingConstant = c.m_Expr->m_FloatingConstant;
        }
        scope[c.m_Name] = std::move(b);
    }
    for (const auto& g : m_Module.m_Globals)
    {
        if (g.m_Poisoned)
        {
            continue;
        }
        if (g.m_CExtern)
        {
            RecoverNonthrowing(m_S,
                               [&]
                               {
                                   m_Symbols.BindForeign(g);
                               });
        }
        else if (g.m_IsStatic)
        {
            RecoverNonthrowing(m_S,
                               [&]
                               {
                                   m_Symbols.BindStatic(g, g.m_Name, g.m_Span);
                               });
        }
        if (Aborted())
        {
            return;
        }
    }
    for (const auto& [k_Name, k_Symbol] : m_Unit.m_ImportedSymbols)
    {
        if (k_Symbol.m_Kind != Unit::ImportedSymbol::Kind::Static)
        {
            continue;
        }
        for (const auto& g : m_Program.m_Units[k_Symbol.m_Unit]->m_Module.m_Globals)
        {
            if (g.m_IsStatic && g.m_Name == k_Symbol.m_Name && !g.m_Poisoned)
            {
                RecoverNonthrowing(m_S,
                                   [&]
                                   {
                                       m_Symbols.BindStatic(g, k_Name, k_Symbol.m_ImportSpan);
                                   });
                if (Aborted())
                {
                    return;
                }
            }
        }
    }
    m_UserAnnotationsChecked = true;
}

void Checker::CheckPlainBody(Function& f)
{
    if (Aborted())
    {
        return;
    }
    if (f.m_Builtin && !m_Unit.m_ShippedStd)
    {
        FailNonthrowing(m_S, "E0801", "@runtime::builtin attaches to fn declarations in shipped std", f.m_Span);
        return;
    }
    if (!m_Unit.m_ShippedStd)
    {
        for (const auto& a : f.m_Annotations)
        {
            if (a.m_Space == "runtime" && a.m_Name == "print")
            {
                FailNonthrowing(m_S, "E0801", "@runtime::print attaches to fn declarations in shipped std", a.m_Span);
                return;
            }
        }
    }
    if (!f.m_TargetFeatures.empty())
    {
        RecoverNonthrowing(m_S,
                           [&]
                           {
                               TargetFeatureDeclaration(f);
                           });
        if (Aborted())
        {
            return;
        }
    }
    if (f.m_Bench && !f.m_Poisoned)
    {
        CheckBenchSignature(f);
        if (Aborted())
        {
            return;
        }
    }
    if (f.m_Poisoned || f.m_PartialBody || f.m_CAbi == Function::CAbi::Extern || f.m_Builtin)
    {
        return;
    }
    if (m_Unit.m_ShippedStd && f.m_LazyBody.m_End != 0)
    {
        return; // L5.3 Part 2: declaration-only std body left unparsed
    }
    const Unwind k_Restore(*this);
    RecoverNonthrowing(m_S,
                       [&]
                       {
                           Body(f);
                       });
}

auto Checker::ScheduleBodies(Program& program, const PhaseUnits& phaseUnits,
                             std::vector<std::unique_ptr<Checker>>& checkers, DeclarationRecovery& recovery,
                             AssociatedChecks& associatedChecks,
                             std::vector<DefaultConformanceUse>& defaultConformanceUses, CheckIndex& checkScope,
                             BodyCheckRunStats& totalStats, const PassReport* report, bool executable)
    -> std::expected<void, SummaryStale>
{
    const auto k_PrepareUnitBodies = [&](Unit& unit, size_t index) -> bool
    {
        CheckBodySignatures(program, unit, recovery);
        if (recovery.Stopped())
        {
            return true;
        }
        if (program.m_BodySummaries)
        {
            if (const auto k_Entered = program.m_BodySummaries->EnterUnit(program, index, ParseLazyBody); !k_Entered)
            { // P2 b4
                program.m_BodySummaries->m_Stale = true;
                return false;
            }
        }
        return true;
    };
    program.m_CheckingPhase = Program::k_PhaseBodies;
    checkScope.PrepareBodies();
    program.m_NominalContainsArray = std::make_unique<StringUnorderedMap<bool>>();
    if (program.m_Structures && program.m_Enumerations)
    {
        program.m_NominalContainsArray->reserve(program.m_Structures->size() + program.m_Enumerations->size());
    }
    associatedChecks.CheckMarkers(program);
    if (HasThreadBail())
    {
        const ThreadBailKind k_Bail = CurrentThreadBail();
        recovery.Stop(k_Bail);
        if (k_Bail != ThreadBailKind::Cancelled)
        {
            ClearThreadBail();
        }
        return {};
    }
    struct ReplaySession
    {
        Program& m_Owner;
        BodySummaries* m_Summaries;
        std::vector<std::unique_ptr<Checker>>& m_Checkers;
        std::optional<EffectReplay> m_Replay;

        ReplaySession(Program& owner, std::vector<std::unique_ptr<Checker>>& ch)
            : m_Owner(owner), m_Summaries(owner.m_BodySummaries), m_Checkers(ch)
        {
        }
        ReplaySession(const ReplaySession&) = delete;
        auto operator=(const ReplaySession&) -> ReplaySession& = delete;
        ~ReplaySession()
        {
            if (m_Summaries)
            {
                m_Summaries->m_ReplayEffect = nullptr;
            }
        }

        auto Apply(const RecordedEffect& fx) -> bool
        {
            if (!m_Replay)
            {
                return false;
            }
            const size_t k_UnitIdx = m_Summaries->m_Current;
            auto action = m_Replay->Apply(fx, k_UnitIdx);
            if (HasThreadBail())
            {
                if (CurrentThreadBail() != ThreadBailKind::Cancelled)
                {
                    ClearThreadBail();
                }
                return false;
            }
            if (auto* call = std::get_if<ReplayGenericCall>(&action))
            {
                if (k_UnitIdx < m_Checkers.size() && m_Checkers[k_UnitIdx])
                {
                    m_Checkers[k_UnitIdx]->ReplayConcreteGenericCall(call->m_Callee, std::move(call->m_Args),
                                                                     call->m_Use, call->m_Callee->m_Span);
                    if (m_Checkers[k_UnitIdx]->Aborted())
                    {
                        if (m_Checkers[k_UnitIdx]->CurrentBail() != ThreadBailKind::Cancelled)
                        {
                            m_Checkers[k_UnitIdx]->ClearBail();
                        }
                        return false;
                    }
                }
                return true;
            }
            if (const auto* op = std::get_if<ReplayAsyncOperation>(&action))
            {
                if (op->m_Owner >= m_Checkers.size() || !m_Checkers[op->m_Owner])
                {
                    return false;
                }
                auto& owner = *m_Owner.m_Units[op->m_Owner];
                EnsureAsyncOperation(m_Owner, owner, *owner.m_Source, *op->m_Target);
                if (HasThreadBail())
                {
                    if (CurrentThreadBail() != ThreadBailKind::Cancelled)
                    {
                        ClearThreadBail();
                    }
                    return false;
                }
                return true;
            }
            if (const auto* ok = std::get_if<bool>(&action))
            {
                return *ok;
            }
            return false;
        }
    } session(program, checkers);
    if (auto* summaries = program.m_BodySummaries)
    {
        session.m_Replay.emplace(program, summaries->m_ReplayedInstanceCalls, summaries->m_ReplayedFnInstanceCalls);
        summaries->m_ReplayEffect = [&session](const RecordedEffect& fx)
        {
            return session.Apply(fx);
        };
        if (summaries->m_AdoptDeferredFnReuse)
        {
            summaries->m_AdoptDeferredFnReuse();
        }
    }
    const auto& order = phaseUnits.DependencyOrder();
    const auto* progress = report ? report->m_Progress : nullptr;
    if (progress)
    {
        progress->Reset(order.size());
    }
    bool anyFocused = false;
    for (const size_t k_Index : order)
    {
        if (checkers[k_Index] && checkers[k_Index]->FocusedCursor())
        {
            anyFocused = true;
            break;
        }
    }
    const bool k_Eligible = !program.m_Navigating && !anyFocused && !program.m_Resolutions && !ThreadScopesBound();
    const auto k_BodyPolicy = k_Eligible ? ReadBodyWorkerPolicy() : BodyWorkerPolicy{false, 0};
    const bool k_AllowParallel = k_BodyPolicy.Workers(order.size() * 8 + 16) > 1;
    std::vector<BodyTaskKey> plannedTasks;
    size_t plannedWorkers = 1;
    if (k_AllowParallel)
    {
        auto plannedRes = PlanBodyTasks(program, order, 1, 65536, true);
        if (!plannedRes)
        {
            std::fprintf(stderr, "internal error: %s\n", plannedRes.error().c_str());
            std::fflush(stderr);
            std::abort();
        }
        plannedTasks = std::move(*plannedRes);
        plannedWorkers = k_BodyPolicy.Workers(plannedTasks.size());
    }
    if (plannedWorkers <= 1)
    {
        for (const size_t k_Index : order)
        {
            const ScopedUnitVisit k_Visiting(program, program.m_Units[k_Index].get());
            auto& unit = *program.m_Units[k_Index];
            const PassStep k_Step(progress, unit.m_Module.m_Name);
            if (!k_PrepareUnitBodies(unit, k_Index))
            {
                return std::unexpected(SummaryStale{});
            }
            if (recovery.Stopped())
            {
                return {};
            }
            checkers[k_Index]->Run(executable && k_Index == 0);
            if (checkers[k_Index]->Aborted())
            {
                recovery.Stop(SemaBailKind::Stop);
                return {};
            }
            // The next unit's summary key reads its imports' interfaces.
            checkers[k_Index]->CheckVoidCalls();
            if (checkers[k_Index]->Aborted())
            {
                recovery.Stop(SemaBailKind::Stop);
                return {};
            }
            CheckResultLayouts(program, unit, ActiveWorkerLayouts());
            if (HasThreadBail())
            {
                const ThreadBailKind k_Bail = CurrentThreadBail();
                recovery.Stop(k_Bail);
                if (k_Bail != ThreadBailKind::Cancelled)
                {
                    ClearThreadBail();
                }
                return {};
            }
        }
    }
    else
    {
        std::vector<UnitPrefixCapture> prefixCaptures(program.m_Units.size());
        const auto k_Batches = PlanBodyBatches(program, order);

        int32_t initialBaseSymbol = 65536;
        for (const auto& batch : k_Batches)
        {
            if (batch.empty())
            {
                continue;
            }
            bool anyPrefixStopped = false;
            for (const size_t k_Index : batch)
            {
                const ScopedUnitVisit k_Visiting(program, program.m_Units[k_Index].get());
                auto& unit = *program.m_Units[k_Index];
                const PassStep k_Step(progress, unit.m_Module.m_Name);
                const size_t k_DiagStart = unit.m_Source->m_Diagnostics.size();
                const size_t k_WarnStart = unit.m_Source->m_Warnings.size();
                if (!k_PrepareUnitBodies(unit, k_Index))
                {
                    return std::unexpected(SummaryStale{});
                }
                if (recovery.Stopped())
                {
                    prefixCaptures[k_Index].m_Stopped = true;
                    anyPrefixStopped = true;
                }
                else
                {
                    checkers[k_Index]->RunSerialPrefix(executable && k_Index == 0);
                    if (checkers[k_Index]->Aborted())
                    {
                        if (checkers[k_Index]->CurrentBail() != ThreadBailKind::Cancelled)
                        {
                            checkers[k_Index]->ClearBail();
                        }
                        prefixCaptures[k_Index].m_Stopped = true;
                        anyPrefixStopped = true;
                    }
                    else
                    {
                        prefixCaptures[k_Index].m_Entered = true;
                        initialBaseSymbol = std::max(initialBaseSymbol, checkers[k_Index]->Symbols().NextId() + 1);
                    }
                }
                prefixCaptures[k_Index].Detach(*unit.m_Source, k_DiagStart, k_WarnStart);
                if (anyPrefixStopped)
                {
                    break;
                }
            }

            std::vector<size_t> activeUnits;
            activeUnits.reserve(batch.size());
            for (const size_t k_Index : batch)
            {
                if (prefixCaptures[k_Index].m_Entered && !prefixCaptures[k_Index].m_Stopped)
                {
                    activeUnits.push_back(k_Index);
                }
            }
            auto keysRes = PlanBodyTasks(program, activeUnits, initialBaseSymbol, 65536, true);
            if (!keysRes)
            {
                std::fprintf(stderr, "internal error: %s\n", keysRes.error().c_str());
                std::fflush(stderr);
                std::abort();
            }
            std::vector<BodyTaskKey> keys = std::move(*keysRes);
            std::vector<WorkerOutcome> outcomes(keys.size());
            std::vector<BodyResult> committedResults(keys.size());

            auto slotOf = [&](const BodyTaskKey& key) -> size_t
            {
                const auto k_It = std::lower_bound(keys.begin(), keys.end(), key);
                return static_cast<size_t>(k_It - keys.begin());
            };
            auto fnForKey = [&](const BodyTaskKey& key) -> Function&
            {
                auto& u = *program.m_Units[key.m_UnitIndex];
                return key.m_IsSynthesized ? *u.m_Module.m_SynthesizedMethods[key.m_DeclIndex]
                                           : u.m_Module.m_Functions[key.m_DeclIndex];
            };

            const auto k_RunWave = [&](const std::vector<BodyTaskKey>& waveKeys, BodyCheckRunStats& statsAccum)
            {
                if (waveKeys.empty())
                {
                    return;
                }
                WaveDiagnostics diagnostics(program);
                std::vector<BodyResult> waveResults;
                const BodyMergeStats k_Mstats = RunParallelBodyChecks(
                    program, waveKeys, k_BodyPolicy,
                    [&](BodyResult& br)
                    {
                        const size_t k_Slot = slotOf(br.m_Key);
                        Function& orig = fnForKey(br.m_Key);
                        outcomes[k_Slot] = Checker::RunSpeculativeWorker(*checkers[br.m_Key.m_UnitIndex], orig,
                                                                         br.m_Key.m_IsSynthesized, br);
                    },
                    &waveResults);
                statsAccum.m_UniqueInstances += k_Mstats.m_UniqueInstancesCommitted;
                statsAccum.m_DedupedInstances += k_Mstats.m_DuplicateInstancesDeduped;

                // Detach diagnostics/warnings merged by RunParallelBodyChecks per slot so
                // Step 3 adopts diagnostics in exact topological `order` + `decl_index`.
                for (size_t wi = 0; wi < waveResults.size(); ++wi)
                {
                    const size_t k_Slot = slotOf(waveResults[wi].m_Key);
                    const size_t k_Ui = waveResults[wi].m_Key.m_UnitIndex;
                    const auto& out = outcomes[k_Slot];
                    if (!out.m_Deferred && !out.m_Skipped)
                    {
                        committedResults[k_Slot] = std::move(waveResults[wi]);
                        diagnostics.AssignSlot(k_Ui, out, committedResults[k_Slot].m_Diagnostics,
                                               committedResults[k_Slot].m_Warnings);
                    }
                }
                diagnostics.RestoreSources();
            };

            // Index planned task slots by unit_index in exact decl order before deferred rounds
            // so materialization runs in topological batch order and never unit_index order.
            std::vector<std::vector<size_t>> unitSlots(program.m_Units.size());
            for (size_t slot = 0; slot < keys.size(); ++slot)
            {
                unitSlots[keys[slot].m_UnitIndex].push_back(slot);
            }

            totalStats.m_Tasks += keys.size();
            const size_t k_BatchWorkers = k_BodyPolicy.Workers(keys.size());
            totalStats.m_Workers = std::max(totalStats.m_Workers, k_BatchWorkers);
            const bool k_RunBatchSerial = k_BatchWorkers <= 1;
            if (!k_RunBatchSerial)
            {
                k_RunWave(keys, totalStats);

                // Materialize unique safe DeferredInstanceRequests in topological batch + decl
                // order across up to 4 rounds. Failed/diagnostic materializations roll back and
                // defer to serial Step 3 so nothing leaks pre-commit or swallows Stop{}.
                std::set<std::string> materializedKeys;
                std::set<std::string> failedKeys;
                InstanceMaterializer materializer(program);
                for (size_t round = 0; round < 4; ++round)
                {
                    std::vector<BodyTaskKey> nextKeys;
                    for (const size_t k_Ui : batch)
                    {
                        for (const size_t k_Slot : unitSlots[k_Ui])
                        {
                            auto& out = outcomes[k_Slot];
                            if (!out.m_Deferred || out.m_DeferNonInstance || !out.m_MissRequest)
                            {
                                continue;
                            }
                            const std::string k_ReqKey = out.m_MissRequest->m_CanonicalKey;
                            if (failedKeys.contains(k_ReqKey))
                            {
                                out.m_DeferNonInstance = true;
                                out.m_MissRequest.reset();
                                continue;
                            }
                            if (materializedKeys.insert(k_ReqKey).second)
                            {
                                const auto& req = *out.m_MissRequest;
                                auto& u = *program.m_Units[k_Ui];
                                const ScopedUnitVisit k_Visiting(program, &u);
                                if (!materializer.Try(u, req))
                                {
                                    failedKeys.insert(k_ReqKey);
                                    out.m_DeferNonInstance = true;
                                    out.m_MissRequest.reset();
                                    continue;
                                }
                            }
                            nextKeys.push_back(keys[k_Slot]);
                        }
                    }
                    if (nextKeys.empty())
                    {
                        break;
                    }
                    std::stable_sort(nextKeys.begin(), nextKeys.end());
                    ++totalStats.m_DeferredWaves;
                    k_RunWave(nextKeys, totalStats);
                }
            }

            for (const size_t k_Index : batch)
            {
                const ScopedUnitVisit k_Visiting(program, program.m_Units[k_Index].get());
                auto& unit = *program.m_Units[k_Index];
                if (program.m_BodySummaries)
                {
                    program.m_BodySummaries->m_Current = k_Index;
                }
                const size_t k_UnitDiagStart = unit.m_Source->m_Diagnostics.size();
                prefixCaptures[k_Index].Restore(*unit.m_Source);
                AdoptFailures(*unit.m_Source, k_UnitDiagStart);
                if (prefixCaptures[k_Index].m_Stopped)
                {
                    recovery.Stop(SemaBailKind::Stop);
                    return {};
                }
                if (!prefixCaptures[k_Index].m_Entered)
                {
                    continue;
                }
                const bool k_Focused = checkers[k_Index]->FocusedCursor();
                for (const size_t k_Slot : unitSlots[k_Index])
                {
                    Function& fn = fnForKey(keys[k_Slot]);
                    if (k_RunBatchSerial)
                    {
                        if (!fn.m_ConstFn && !fn.m_Closure &&
                            (!keys[k_Slot].m_IsSynthesized || fn.m_DefaultBodyTemplate))
                        {
                            (void)checkers[k_Index]->RunSingleBodySerial(fn, k_Focused);
                            if (checkers[k_Index]->Aborted())
                            {
                                recovery.Stop(SemaBailKind::Stop);
                                return {};
                            }
                        }
                        continue;
                    }
                    auto& out = outcomes[k_Slot];
                    auto& br = committedResults[k_Slot];
                    if (out.m_Skipped)
                    {
                        continue;
                    }
                    if (out.m_Deferred)
                    {
                        ++totalStats.m_Fallbacks;
                        (void)checkers[k_Index]->RunSingleBodySerial(fn, k_Focused);
                        if (checkers[k_Index]->Aborted())
                        {
                            recovery.Stop(SemaBailKind::Stop);
                            return {};
                        }
                        continue;
                    }
                    const size_t k_D0 = unit.m_Source->m_Diagnostics.size();
                    for (auto& d : br.m_Diagnostics)
                    {
                        unit.m_Source->m_Diagnostics.push_back(std::move(d));
                    }
                    for (auto& w : br.m_Warnings)
                    {
                        unit.m_Source->m_Warnings.push_back(std::move(w));
                    }
                    AdoptFailures(*unit.m_Source, k_D0);
                    checkers[k_Index]->CommitWorkerOutcome(fn, out, br, true);
                    if (out.m_Stopped)
                    {
                        recovery.Stop(SemaBailKind::Stop);
                        return {};
                    }
                    if (const size_t k_Limit = ErrorLimit();
                        k_Limit != 0 && unit.m_Source->m_Diagnostics.size() >= k_Limit)
                    {
                        if (unit.m_Source->m_Diagnostics.back().m_Code != "E0002")
                        {
                            FailNonThrowing(*unit.m_Source, "E0002", ErrorLimitNote(k_Limit),
                                            unit.m_Source->m_Diagnostics.back().m_Span);
                        }
                        recovery.Stop(SemaBailKind::Stop);
                        return {};
                    }
                }
                checkers[k_Index]->RunPostBodies(k_Focused);
                if (checkers[k_Index]->Aborted())
                {
                    recovery.Stop(SemaBailKind::Stop);
                    return {};
                }
                checkers[k_Index]->CheckVoidCalls();
                if (checkers[k_Index]->Aborted())
                {
                    recovery.Stop(SemaBailKind::Stop);
                    return {};
                }
                CheckResultLayouts(program, unit, ActiveWorkerLayouts());
                if (HasThreadBail())
                {
                    const ThreadBailKind k_Bail = CurrentThreadBail();
                    recovery.Stop(k_Bail);
                    if (k_Bail != ThreadBailKind::Cancelled)
                    {
                        ClearThreadBail();
                    }
                    return {};
                }
                initialBaseSymbol = std::max(initialBaseSymbol, checkers[k_Index]->Symbols().NextId() + 1);
            }
            if (anyPrefixStopped)
            {
                recovery.Stop(SemaBailKind::Stop);
                return {};
            }
        } // for batch : batches
    }
    std::vector<DeferredUnitChecks> deferredChecks;
    for (const size_t k_Index : phaseUnits.DependencyOrder())
    {
        if (!checkers[k_Index])
        {
            continue;
        }
        deferredChecks.push_back(DeferredUnitChecks{
            program.m_Units[k_Index].get(),
            checkers[k_Index]->ConstForReqs(),
            checkers[k_Index]->GenericEdges(),
            checkers[k_Index]->StaticAssertReqs(),
            checkers[k_Index]->DefaultSelfHits(),
            checkers[k_Index]->ConcreteCalls(),
        });
    }
    CheckDeferredBodyObligations(program, phaseUnits, defaultConformanceUses, deferredChecks);
    if (HasThreadBail())
    {
        const ThreadBailKind k_Bail = CurrentThreadBail();
        recovery.Stop(k_Bail);
        if (k_Bail != ThreadBailKind::Cancelled)
        {
            ClearThreadBail();
        }
        return {};
    }
    return {};
}

} // namespace Agni
