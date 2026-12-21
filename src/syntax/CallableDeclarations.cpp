#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::SyntaxInternal
{

void Parser::ParseCAbiPrefix(Function& f, bool& cStorage)
{
    // R6a.1 (spec 14): `extern C fn f(..): R;` / `export C [unsafe] fn
    // f(..) {..}`. H6.1: `extern <abi> fn` / `export <abi> fn`, any ABI
    // name (spec 15).
    const auto k_Keyword = Take();
    const auto k_AbiToken = Take();
    f.m_Abi = AbiWord(k_Keyword.m_Text, k_AbiToken);
    if (m_Stopped)
    {
        return;
    }
    cStorage = k_Keyword.m_Text == "extern" && (At("let") || At("var"));
    if (cStorage && f.m_Abi != Agni::Abi::C)
    {
        Fail("E0610", "C storage takes no calling convention: write `extern C " + Peek().m_Text + "`",
             k_AbiToken.m_Span);
        return;
    }
    if (!cStorage && !At("fn") &&
        !(At("unsafe") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "fn"))
    {
        if (m_LanguageMode == LanguageMode::Beta2026)
        {
            size_t t = m_Position;
            if (t < m_Tokens.size() && m_Tokens[t].m_Text == "unsafe")
            {
                ++t;
            }
            if (t < m_Tokens.size() && (m_Tokens[t].m_Text == "mut" || m_Tokens[t].m_Text == "move"))
            {
                size_t u = t + 1;
                while (u < m_Tokens.size() && (m_Tokens[u].m_Text == "mut" || m_Tokens[u].m_Text == "move"))
                {
                    ++u;
                }
                if (u < m_Tokens.size() && m_Tokens[u].m_Text == "fn")
                {
                    Fail("E0003",
                         "receiver modifier '" + m_Tokens[t].m_Text + "' is not allowed on extern/export functions",
                         m_Tokens[t].m_Span);
                    return;
                }
            }
        }
        Fail("E0610",
             "`" + k_Keyword.m_Text + ' ' + k_AbiToken.m_Text + ' ' + Peek().m_Text +
                 "` is not implemented; only C functions and `extern C let / var` "
                 "are",
             Peek().m_Span);
        return;
    }
    f.m_CAbi = k_Keyword.m_Text == "extern" ? Function::CAbi::Extern : Function::CAbi::Export;
    // Spec 14: an imported call needs an unsafe block, scalars included.
    f.m_UnsafeFunction = f.m_CAbi == Function::CAbi::Extern;
    if (!cStorage)
    {
        AttachBuiltins(f.m_Annotations, Annotations::Target::k_CFunction); // R6a.8
        if (m_Stopped)
        {
            return;
        }
        AttachUserAnnotations(f.m_UserAnnotations);
    }
}

auto Parser::ParseGlobalDeclaration(Module& m, Function& f, size_t declarationStart, bool cStorage) -> bool
{
    // R8.5 (spec 12 rule 8): `[pub] thread_local static NAME: T = init;`,
    // one copy per thread (T need not be Share; no cleanup, E0862).
    bool perThread = false;
    if (At("thread_local") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "static" &&
        !cStorage)
    {
        Take();
        perThread = true;
    }
    if (m_LanguageMode == LanguageMode::Beta2026 && At("static") && !cStorage)
    {
        size_t t = m_Position + 1;
        if (t < m_Tokens.size() && m_Tokens[t].m_Text == "const")
        {
            ++t;
        }
        if (t < m_Tokens.size() && m_Tokens[t].m_Text == "async")
        {
            ++t;
        }
        if (t < m_Tokens.size() && m_Tokens[t].m_Text == "unsafe")
        {
            ++t;
        }
        while (t < m_Tokens.size() && (m_Tokens[t].m_Text == "mut" || m_Tokens[t].m_Text == "move"))
        {
            ++t;
        }
        if (t < m_Tokens.size() && m_Tokens[t].m_Text == "fn")
        {
            Fail("E0003", "`static fn` is not supported; declare associated functions as `fn Type::name(...)`",
                 Peek().m_Span);
            return true;
        }
    }
    if (At("static") && !cStorage)
    {
        // H4.3 (spec 12 rule 8): `[pub] static NAME: T = init;`, one global
        // the program shares; T Share + constant init are checked (E0862).
        GlobalDeclaration global;
        global.m_Span.m_Start = declarationStart;
        Take();
        global.m_IsStatic = true;
        global.m_PerThread = perThread;
        global.m_PublicSymbol = f.m_PublicSymbol;
        global.m_TargetConditions = std::move(f.m_TargetConditions);
        AttachBuiltins(global.m_Annotations, Annotations::Target::k_Static);
        if (m_Stopped)
        {
            return true;
        }
        for (const auto& a : global.m_Annotations)
        {
            if (a.m_Space == "link")
            {
                Fail("E0901", "@link:: directives on a static are not implemented", a.m_Span);
                return true;
            }
        }
        global.m_Name = ParseIdentifier().m_Text;
        Need(":");
        global.m_Annotation = ParseType();
        Need("=");
        global.m_Initializer = ParseExpression();
        global.m_Span.m_End = Need(";").m_Span.m_End;
        if (m_Stopped)
        {
            return true;
        }
        m.m_Globals.push_back(std::move(global));
        return true;
    }
    if (At("var") || At("let"))
    {
        GlobalDeclaration global;
        global.m_Span.m_Start = declarationStart;
        global.m_MutableBinding = Take().m_Text == "var";
        global.m_PublicSymbol = f.m_PublicSymbol;
        global.m_TargetConditions = std::move(f.m_TargetConditions);
        AttachBuiltins(global.m_Annotations, Annotations::Target::k_Static);
        if (m_Stopped)
        {
            return true;
        }
        for (const auto& a : global.m_Annotations)
        {
            if (a.m_Space == "layout" && a.m_Name == "align")
            {
                // H4.3: only a `static` has storage to align.
                Fail("E0801", "'@layout::align' attaches to a `static`, not a module let / var", a.m_Span);
                return true;
            }
            if (!cStorage && a.m_Space == "link" && a.m_Name == "name")
            {
                // Spec 15: `@link::name` only on `export` / `extern` items.
                Fail("E0801", "@link::name attaches to extern / export C fn, extern C let / var", a.m_Span);
                return true;
            }
        }
        global.m_Name = ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return true;
        }
        if (Eat(":"))
        {
            global.m_Annotation = ParseType();
            if (m_Stopped)
            {
                return true;
            }
        }
        global.m_CExtern = cStorage;
        if (cStorage)
        {
            // Spec 14: an imported declaration names its C type and has no
            // initializer (the storage is defined by the C side).
            if (!global.m_Annotation)
            {
                Fail("E0603",
                     "an `extern C " + std::string(global.m_MutableBinding ? "var" : "let") +
                         "` needs its C type: `name: T;`",
                     Peek().m_Span);
                return true;
            }
            if (At("="))
            {
                Fail("E0603", "an imported C global has no initializer; the C side defines it", Peek().m_Span);
                return true;
            }
            global.m_Span.m_End = Need(";").m_Span.m_End;
            if (m_Stopped)
            {
                return true;
            }
            m.m_Globals.push_back(std::move(global));
            return true;
        }
        Need("=");
        global.m_Initializer = ParseExpression();
        global.m_Span.m_End = Need(";").m_Span.m_End;
        if (m_Stopped)
        {
            return true;
        }
        m.m_Globals.push_back(std::move(global));
        return true;
    }
    return false;
}

void Parser::ParseConformanceStatement(Module& m, const Function& f)
{
    // IS1 A1 (spec 20 `conformance_stmt`): `T impl I<..>;` at module scope.
    // An item that starts with a type name: a type, then keyword `impl`.
    const Span k_Start = Peek().m_Span;
    // H4.1b (D-H4.2): `Name<T: B, ..>` = a bounded head (marker
    // conditions); the checker refuses it on any interface but Share /
    // Transfer.
    std::vector<GenericParam> bounded;
    Type target;
    if (BoundedStatementHead())
    {
        target = Type{ParsePath()};
        bounded = ParseGenericParams();
    }
    else
    {
        target = ParseType();
    }
    if (m_Stopped)
    {
        return;
    }
    const Span k_TargetSpan{k_Start.m_Start, m_Tokens[m_Position - 1].m_Span.m_End};
    if (!Eat("impl"))
    {
        Fail("E0003", "expected function or constant declaration", k_Start);
        return;
    }
    if (f.m_PublicSymbol)
    {
        Fail("E0003", "a conformance statement has no 'pub'", f.m_Span);
        return;
    }
    const size_t k_First = m.m_Conformances.size();
    ParseConformanceList(m, target, k_TargetSpan, true, f.m_TargetConditions);
    if (m_Stopped)
    {
        return;
    }
    for (size_t k = k_First; k < m.m_Conformances.size(); ++k)
    {
        m.m_Conformances[k].m_StatementGenerics = bounded;
    }
    const auto k_Semi = Need(";");
    if (m_Stopped)
    {
        return;
    }
    if (m.m_Conformances.size() == k_First + 1)
    {
        m.m_Conformances[k_First].m_StatementSpan = {k_Start.m_Start, k_Semi.m_Span.m_End};
    }
}

void Parser::ParseFunctionDeclaration(Module& m, Function& f, bool writtenUnsafe)
{
    if (f.m_CAbi == Function::CAbi::None)
    {
        // SA.6 slice 3 (D-C296): `@runtime::builtin` on a plain fn.
        AttachBuiltins(f.m_Annotations, Annotations::Target::k_Function);
        if (m_Stopped)
        {
            return;
        }
        if (!f.m_DestructorTarget.empty())
        {
            RefuseUnattached();
            if (m_Stopped)
            {
                return;
            }
        }
        else
        {
            AttachUserAnnotations(f.m_UserAnnotations);
        }
        f.m_Builtin = std::ranges::any_of(f.m_Annotations,
                                          [](const auto& a)
                                          {
                                              return a.m_Space == "runtime" && a.m_Name == "builtin";
                                          });
        bool taskPolicy = false;
        for (const auto& a : f.m_Annotations)
        {
            if (a.m_Space == "task")
            {
                if (!f.m_AsyncFunction)
                {
                    Fail("E0801", DirectiveName(a) + " attaches to an async fn", a.m_Span);
                    return;
                }
                if (taskPolicy)
                {
                    Fail("E0803", "choose either @task::local or @task::no_share", a.m_Span);
                    return;
                }
                taskPolicy = true;
            }
            if (a.m_Space == "codegen" && (a.m_Name == "inline" || a.m_Name == "noinline"))
            {
                if (!f.m_InlineHint.empty() && f.m_InlineHint != a.m_Name)
                {
                    Fail("E0803", "choose either @codegen::inline or @codegen::noinline", a.m_Span);
                    return;
                }
                f.m_InlineHint = a.m_Name;
            }
            if (a.m_Space == "codegen" && a.m_Name == "target_feature" && a.m_Text)
            {
                f.m_TargetFeatures.push_back(*a.m_Text);
                f.m_TargetFeatures.insert(f.m_TargetFeatures.end(), a.m_MoreTexts.begin(), a.m_MoreTexts.end());
            }
        }
    }
    Need("fn");
    const bool k_HasModifier = f.m_WrittenReceiverMode == Function::WrittenReceiverMode::Mutable ||
                               f.m_WrittenReceiverMode == Function::WrittenReceiverMode::ByValue;
    bool isInstanceMethod = false;
    if (m_LanguageMode == LanguageMode::Beta2026)
    {
        const auto k_ParseOwnerArgsHere = [&](std::optional<Span>& ownerArgsOut, std::vector<std::string>& respellOut)
        {
            const size_t k_OwnerStart = m_Position;
            ownerArgsOut = SkipOwnerArgs();
            if (ownerArgsOut && !m_Layout && ParseBareOwnerParams(k_OwnerStart, respellOut))
            {
                const size_t k_After = m_Position;
                m_Position = k_OwnerStart;
                f.m_OwnerBoundsSpan = Peek().m_Span;
                f.m_OwnerBounds = ParseGenericParams();
                if (m_Stopped)
                {
                    return;
                }
                m_Position = k_After;
            }
            else if (ownerArgsOut && BoundedOwnerArgs(k_OwnerStart))
            {
                m_Position = k_OwnerStart;
                f.m_OwnerBoundsSpan = Peek().m_Span;
                f.m_OwnerBounds = ParseGenericParams();
                if (m_Stopped)
                {
                    return;
                }
                ownerArgsOut.reset();
            }
            else if (ownerArgsOut && m_Layout)
            {
                m_Position = k_OwnerStart;
                ParseTypeArguments();
            }
        };
        std::vector<Token> segs;
        segs.push_back(ParseIdentifier());
        if (m_Stopped)
        {
            return;
        }
        std::optional<Span> ownerArgs;
        std::vector<std::string> respell;
        bool stoppedAtArgs = false;
        while (Eat("::"))
        {
            const bool k_AllowNew = Peek().m_Text == "new" &&
                                    (m_Position + 1 >= m_Tokens.size() || (m_Tokens[m_Position + 1].m_Text != "::" &&
                                                                           m_Tokens[m_Position + 1].m_Text != "."));
            segs.push_back(k_AllowNew ? MemberName() : ParseIdentifier());
            if (m_Stopped)
            {
                return;
            }
            if (k_AllowNew)
            {
                break;
            }
            if (At("<") && QualifierFollows())
            {
                stoppedAtArgs = true;
                break;
            }
        }
        const auto k_JoinRange = [&](size_t count)
        {
            std::string joined = segs[0].m_Text;
            for (size_t i = 1; i < count; ++i)
            {
                joined += '.' + segs[i].m_Text;
            }
            return joined;
        };
        if (At("<") && (stoppedAtArgs || segs.size() == 1))
        {
            const size_t k_ArgsStart = m_Position;
            const auto k_MaybeOwnerArgs = SkipOwnerArgs();
            if (k_MaybeOwnerArgs)
            {
                const bool k_IsBounded = BoundedOwnerArgs(k_ArgsStart);
                m_Position = k_ArgsStart;
                if (segs.size() == 1 || k_IsBounded)
                {
                    // Owner type arguments: `fn Pair<T>.m`, `fn Pair<T: Eq>::make`, `fn q::Pair<T: Eq>::make`
                    k_ParseOwnerArgsHere(ownerArgs, respell);
                    if (m_Stopped)
                    {
                        return;
                    }
                    f.m_Name = k_JoinRange(segs.size());
                    const size_t k_TailStart = m_Position;
                    if (At("."))
                    {
                        auto tail = ParseReceiverTail();
                        if (m_Stopped)
                        {
                            return;
                        }
                        RecordOwnerArgs(m, ownerArgs, "fn", f.m_Name, k_TailStart);
                        if (ownerArgs && !respell.empty())
                        {
                            m.m_ExplicitOwnerArgs.back().m_Respell = std::move(respell);
                        }
                        if (segs.size() > 1 || tail.m_Qualifier)
                        {
                            f.m_ReceiverPath = Type{f.m_Name};
                            f.m_ConformanceQualifier = std::move(tail.m_Qualifier);
                        }
                        f.m_Name += '.' + tail.m_Name.m_Text;
                        isInstanceMethod = true;
                    }
                    else if (Eat("::"))
                    {
                        const auto k_FirstAfter = MemberName();
                        if (m_Stopped)
                        {
                            return;
                        }
                        if (At("<") && QualifierFollows())
                        {
                            Type qualifier{k_FirstAfter.m_Text};
                            qualifier.m_Args = ParseTypeArguments();
                            if (m_Stopped)
                            {
                                return;
                            }
                            const bool k_Assoc = Eat("::");
                            if (!k_Assoc)
                            {
                                Need(".");
                            }
                            const auto k_Member = MemberName();
                            if (m_Stopped)
                            {
                                return;
                            }
                            RecordOwnerArgs(m, ownerArgs, "fn", f.m_Name, k_TailStart);
                            if (ownerArgs && !respell.empty())
                            {
                                m.m_ExplicitOwnerArgs.back().m_Respell = std::move(respell);
                            }
                            f.m_ReceiverPath = Type{f.m_Name};
                            f.m_ConformanceQualifier = std::move(qualifier);
                            f.m_Name += '.' + k_Member.m_Text;
                            f.m_AssociatedSyntax = k_Assoc;
                            isInstanceMethod = !k_Assoc;
                        }
                        else if (Eat("."))
                        {
                            const auto k_Member = MemberName();
                            if (m_Stopped)
                            {
                                return;
                            }
                            RecordOwnerArgs(m, ownerArgs, "fn", f.m_Name, k_TailStart);
                            if (ownerArgs && !respell.empty())
                            {
                                m.m_ExplicitOwnerArgs.back().m_Respell = std::move(respell);
                            }
                            f.m_ReceiverPath = Type{f.m_Name};
                            f.m_ConformanceQualifier = Type{k_FirstAfter.m_Text};
                            f.m_Name += '.' + k_Member.m_Text;
                            isInstanceMethod = true;
                        }
                        else if (At("::"))
                        {
                            std::string qualPath = k_FirstAfter.m_Text;
                            std::vector<Token> qSegs;
                            qSegs.push_back(k_FirstAfter);
                            while (Eat("::"))
                            {
                                qSegs.push_back(MemberName());
                                if (m_Stopped)
                                {
                                    return;
                                }
                                if (At("<") && QualifierFollows())
                                {
                                    break;
                                }
                            }
                            if (At("<") && QualifierFollows())
                            {
                                qualPath = qSegs[0].m_Text;
                                for (size_t i = 1; i < qSegs.size(); ++i)
                                {
                                    qualPath += '.' + qSegs[i].m_Text;
                                }
                                Type qualifier{qualPath};
                                qualifier.m_Args = ParseTypeArguments();
                                if (m_Stopped)
                                {
                                    return;
                                }
                                const bool k_Assoc = Eat("::");
                                if (!k_Assoc)
                                {
                                    Need(".");
                                }
                                const auto k_Member = MemberName();
                                if (m_Stopped)
                                {
                                    return;
                                }
                                RecordOwnerArgs(m, ownerArgs, "fn", f.m_Name, k_TailStart);
                                if (ownerArgs && !respell.empty())
                                {
                                    m.m_ExplicitOwnerArgs.back().m_Respell = std::move(respell);
                                }
                                f.m_ReceiverPath = Type{f.m_Name};
                                f.m_ConformanceQualifier = std::move(qualifier);
                                f.m_Name += '.' + k_Member.m_Text;
                                f.m_AssociatedSyntax = k_Assoc;
                                isInstanceMethod = !k_Assoc;
                            }
                            else if (Eat("."))
                            {
                                const auto k_Member = MemberName();
                                if (m_Stopped)
                                {
                                    return;
                                }
                                RecordOwnerArgs(m, ownerArgs, "fn", f.m_Name, k_TailStart);
                                if (ownerArgs && !respell.empty())
                                {
                                    m.m_ExplicitOwnerArgs.back().m_Respell = std::move(respell);
                                }
                                qualPath = qSegs[0].m_Text;
                                for (size_t i = 1; i < qSegs.size(); ++i)
                                {
                                    qualPath += '.' + qSegs[i].m_Text;
                                }
                                f.m_ReceiverPath = Type{f.m_Name};
                                f.m_ConformanceQualifier = Type{qualPath};
                                f.m_Name += '.' + k_Member.m_Text;
                                f.m_AssociatedSyntax = false;
                                isInstanceMethod = true;
                            }
                            else
                            {
                                RecordOwnerArgs(m, ownerArgs, "fn", f.m_Name, k_TailStart);
                                if (ownerArgs && !respell.empty())
                                {
                                    m.m_ExplicitOwnerArgs.back().m_Respell = std::move(respell);
                                }
                                const auto& memberTok = qSegs.back();
                                qualPath = qSegs[0].m_Text;
                                for (size_t i = 1; i + 1 < qSegs.size(); ++i)
                                {
                                    qualPath += '.' + qSegs[i].m_Text;
                                }
                                f.m_ReceiverPath = Type{f.m_Name};
                                f.m_ConformanceQualifier = Type{qualPath};
                                f.m_Name += '.' + memberTok.m_Text;
                                f.m_AssociatedSyntax = true;
                                isInstanceMethod = false;
                            }
                        }
                        else
                        {
                            RecordOwnerArgs(m, ownerArgs, "fn", f.m_Name, k_TailStart);
                            if (ownerArgs && !respell.empty())
                            {
                                m.m_ExplicitOwnerArgs.back().m_Respell = std::move(respell);
                            }
                            if (segs.size() > 1)
                            {
                                f.m_ReceiverPath = Type{f.m_Name};
                            }
                            f.m_Name += '.' + k_FirstAfter.m_Text;
                            f.m_AssociatedSyntax = true;
                            isInstanceMethod = false;
                        }
                    }
                    else
                    {
                        Fail("E0003", "define a member with 'fn Type.member' or 'fn Type::member'", Peek().m_Span);
                        return;
                    }
                }
                else
                {
                    // Conformance qualifier args: `fn Vec3::Mul<f32>.mul`, `fn Vec3::Mul<f32>::make`
                    const std::string k_Owner = k_JoinRange(segs.size() - 1);
                    Type qualifier{segs.back().m_Text};
                    qualifier.m_Args = ParseTypeArguments();
                    if (m_Stopped)
                    {
                        return;
                    }
                    const bool k_Assoc = Eat("::");
                    if (!k_Assoc)
                    {
                        Need(".");
                    }
                    const auto k_Member = MemberName();
                    if (m_Stopped)
                    {
                        return;
                    }
                    f.m_ReceiverPath = Type{k_Owner};
                    f.m_ConformanceQualifier = std::move(qualifier);
                    f.m_Name = k_Owner + '.' + k_Member.m_Text;
                    f.m_AssociatedSyntax = k_Assoc;
                    // Edition 3 (§2.3, §2.4): >2 segments before `<Args>` may be either
                    // `mod::Owner::I<A>` or `Owner::mod::I<A>`; preserve both parts losslessly
                    // and flag ambiguity for sema instead of guessing in the parser.
                    f.m_AmbiguousColonQualifier = segs.size() > 2;
                    isInstanceMethod = !k_Assoc;
                }
            }
            else
            {
                // Free function or associated function with method generic params (`fn f<T>()`, `fn T::make<U>()`)
                if (segs.size() == 1)
                {
                    f.m_Name = segs[0].m_Text;
                }
                else
                {
                    const std::string k_Owner = k_JoinRange(segs.size() - 1);
                    if (segs.size() > 2)
                    {
                        f.m_ReceiverPath = Type{k_Owner};
                        f.m_AmbiguousColonQualifier = true;
                    }
                    f.m_Name = k_Owner + '.' + segs.back().m_Text;
                    f.m_AssociatedSyntax = true;
                }
            }
        }
        else if (At("."))
        {
            f.m_Name = k_JoinRange(segs.size());
            auto tail = ParseReceiverTail();
            if (m_Stopped)
            {
                return;
            }
            if (segs.size() > 1 || tail.m_Qualifier)
            {
                f.m_ReceiverPath = Type{f.m_Name};
                f.m_ConformanceQualifier = std::move(tail.m_Qualifier);
                f.m_AmbiguousColonQualifier = segs.size() > 1 && !f.m_ConformanceQualifier;
            }
            f.m_Name += '.' + tail.m_Name.m_Text;
            f.m_AssociatedSyntax = false;
            isInstanceMethod = true;
        }
        else if (segs.size() == 1)
        {
            f.m_Name = segs[0].m_Text;
        }
        else
        {
            const std::string k_Owner = k_JoinRange(segs.size() - 1);
            if (segs.size() > 2)
            {
                f.m_ReceiverPath = Type{k_Owner};
                f.m_AmbiguousColonQualifier = true;
            }
            f.m_Name = k_Owner + '.' + segs.back().m_Text;
            f.m_AssociatedSyntax = true;
        }
    }
    else
    {
        size_t definitionQualifiers = 0;
        f.m_Name = ParsePath(&definitionQualifiers);
        if (m_Stopped)
        {
            return;
        }
        const size_t k_OwnerStart = m_Position;
        auto ownerArgs = SkipOwnerArgs();
        std::vector<std::string> respell;
        if (ownerArgs && !m_Layout && ParseBareOwnerParams(k_OwnerStart, respell))
        {
            // RF2.d.3 (D1071): `fn List<T>.clear` on `struct List<linear T>`
            // narrows the member to non-linear T; the checker keeps E0419 for any
            // other owner.
            const size_t k_After = m_Position;
            m_Position = k_OwnerStart;
            f.m_OwnerBoundsSpan = Peek().m_Span;
            f.m_OwnerBounds = ParseGenericParams();
            if (m_Stopped)
            {
                return;
            }
            m_Position = k_After;
        }
        else if (ownerArgs && BoundedOwnerArgs(k_OwnerStart))
        {
            // R5c.1 (D-R5c.11): `fn Slice<T: ops::Eq>.contains` re-spells the
            // owner's params to add bounds; the checker matches them against the
            // owner.
            m_Position = k_OwnerStart;
            f.m_OwnerBoundsSpan = Peek().m_Span;
            f.m_OwnerBounds = ParseGenericParams();
            if (m_Stopped)
            {
                return;
            }
            ownerArgs.reset();
        }
        else if (ownerArgs && m_Layout)
        {
            // R5c.1 slice 3: the formatter keeps a plain `fn Owner<T>.m` (E0419 in
            // the checker) as written, so its tokens go through the layout as type
            // args (tools/fmt `type_arguments`).
            m_Position = k_OwnerStart;
            ParseTypeArguments();
            if (m_Stopped)
            {
                return;
            }
        }
        if (At("."))
        {
            // IS1 A1: `fn q::Sq.m` (module-qualified receiver) and
            // `fn Vec3.Mul<f32>.mul` (interface qualifier) keep their paths.
            const size_t k_TailStart = m_Position;
            auto tail = ParseReceiverTail();
            if (m_Stopped)
            {
                return;
            }
            RecordOwnerArgs(m, ownerArgs, "fn", f.m_Name, k_TailStart);
            if (ownerArgs && !respell.empty())
            {
                m.m_ExplicitOwnerArgs.back().m_Respell = std::move(respell);
            }
            if (definitionQualifiers || tail.m_Qualifier)
            {
                f.m_ReceiverPath = Type{f.m_Name};
                f.m_ConformanceQualifier = std::move(tail.m_Qualifier);
            }
            f.m_Name += '.' + tail.m_Name.m_Text;
        }
        else if (definitionQualifiers)
        {
            Fail("E0003", "define functions inside their module; members use 'Type.member'",
                 {f.m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End});
            return;
        }
    }
    if (At(".") || At("::"))
    {
        Fail("E0003",
             m_LanguageMode == LanguageMode::Beta2026
                 ? "define a member with 'fn Type.member' or 'fn Type::member', inside its module"
                 : "define a member with 'fn Type.member', inside its module",
             Peek().m_Span);
        return;
    }
    if (!f.m_DestructorTarget.empty())
    {
        if (m_LanguageMode == LanguageMode::Beta2026 && k_HasModifier)
        {
            Fail("E0003", "receiver modifier is not allowed on a destructor", f.m_Span);
            return;
        }
        f.m_DestructorTarget = f.m_Name;
        f.m_Name = "$drop." + f.m_Name;
    }
    else
    {
        if (m_LanguageMode == LanguageMode::Beta2026 && k_HasModifier &&
            (!isInstanceMethod || f.m_CAbi != Function::CAbi::None))
        {
            Fail("E0003", "receiver modifier is only allowed on instance methods (`fn Type.member`)", f.m_Span);
            return;
        }
        Expect(Pending::Kind::Function, f.m_Name); // destructors are never named
    }
    ParseSignature(f);
    if (m_Stopped)
    {
        return;
    }
    if (m_LanguageMode == LanguageMode::Beta2026 && isInstanceMethod && f.m_DestructorTarget.empty() &&
        f.m_CAbi == Function::CAbi::None && !f.m_AssociatedSyntax)
    {
        const bool k_HasPinSelf =
            !f.m_Parameters.empty() && f.m_Parameters[0].m_Name == "self" && f.m_Parameters[0].m_Pinning;
        if (f.m_ReceiverViewWritten || k_HasPinSelf)
        {
            if (k_HasModifier)
            {
                Fail("E0003", "cannot combine receiver modifier with explicit field-scoped or pinned receiver",
                     f.m_Span);
                return;
            }
            f.m_WrittenReceiverMode = f.m_ReceiverViewWritten ? Function::WrittenReceiverMode::FieldView
                                                              : Function::WrittenReceiverMode::Mutable;
        }
        else
        {
            for (const auto& p : f.m_Parameters)
            {
                if (p.m_Name == "self")
                {
                    Fail("E0003",
                         "implicit receiver already provides `self`; omit explicit `self` parameter and use `fn`, "
                         "`mut fn`, or `move fn`",
                         p.m_Span);
                    return;
                }
            }
            if (f.m_WrittenReceiverMode == Function::WrittenReceiverMode::None)
            {
                f.m_WrittenReceiverMode = Function::WrittenReceiverMode::Shared;
            }
            Parameter selfParam;
            selfParam.m_Name = "self";
            selfParam.m_Span = f.m_Span;
            switch (f.m_WrittenReceiverMode)
            {
            case Function::WrittenReceiverMode::Shared:
                selfParam.m_Type = Type::Compose(Type::Form::SharedReference, Type{"Self"});
                break;
            case Function::WrittenReceiverMode::Mutable:
                selfParam.m_Type = Type::Compose(Type::Form::MutableReference, Type{"Self"});
                break;
            case Function::WrittenReceiverMode::ByValue:
                selfParam.m_Type = Type{"Self"};
                selfParam.m_MutableBinding = true;
                break;
            case Function::WrittenReceiverMode::None:
            case Function::WrittenReceiverMode::FieldView:
                break;
            }
            f.m_Parameters.insert(f.m_Parameters.begin(), std::move(selfParam));
        }
    }
    for (const auto& p : f.m_Parameters)
    {
        m_LocalNames.push_back(p.m_Name);
    }
    if (f.m_CAbi == Function::CAbi::Extern && (At("{") || At("=>")))
    {
        // H6.1 (spec 15): the body form `extern <abi> fn f(..) {..}` is a local
        // Agni fn with a foreign convention (a callback / thunk), safe to call
        // unless written `unsafe`.
        f.m_CAbi = Function::CAbi::Local;
        f.m_UnsafeFunction = writtenUnsafe;
    }
    if (f.m_CAbi == Function::CAbi::Extern || f.m_Builtin)
    {
        // No body: the symbol comes from another object / library (or the
        // compiler,
        // `@runtime::builtin`). An empty block keeps passes that walk bodies
        // uniform; checker + lowering skip it.
        if (At("{") || At("=>"))
        {
            Fail("E0603", "a `@runtime::builtin` fn has no body; end it with ';'", Peek().m_Span);
            return;
        }
        const auto k_End = Need(";");
        if (m_Stopped)
        {
            return;
        }
        auto empty = MakeStmt();
        empty->m_Kind = Stmt::Kind::Block;
        empty->m_Span = k_End.m_Span;
        f.m_Body = std::move(empty);
        m_TypeParameterNames.clear();
        f.m_Span.m_End = k_End.m_Span.m_End;
        m.m_Functions.push_back(std::move(f));
        return;
    }
    const size_t k_ResyncsBefore = m_Resyncs;
    if (AtLazyBody() && PortableSignature(f))
    {
        // P2 b4 slice 2: a body the lexer skipped (LexSkipping).
        const auto k_Skipped = Take();
        auto empty = MakeStmt();
        empty->m_Kind = Stmt::Kind::Block;
        empty->m_Span = k_Skipped.m_Span;
        f.m_Body = std::move(empty);
        f.m_LazyBody = k_Skipped.m_Span;
        f.m_BodyPortable = true;
    }
    else if (DeclOnlySkippable(f) && TrySkipDeclOnlyBody(f))
    {
        // L5.3 Part 1: declaration-only std parse skips balanced `{..}`
        // bodies.
    }
    else if (At("=>"))
    {
        f.m_Body = ParseExpressionBody(f);
    }
    else
    {
        const auto k_Mark = SaveBodyMark();
        f.m_Body = ParseBlock();
        if (!m_Stopped)
        {
            f.m_BodyPortable = PortableSignature(f) && BodyUnchanged(k_Mark);
        }
    }
    if (m_Stopped)
    {
        m_TypeParameterNames.clear();
        if (f.m_DestructorTarget.empty())
        {
            m_Partial = std::move(f);
        }
        return;
    }
    m_TypeParameterNames.clear();
    f.m_PartialBody = m_Resyncs != k_ResyncsBefore;
    f.m_Span.m_End = f.m_Body->m_Span.m_End;
    m.m_Functions.push_back(std::move(f));
}

auto Parser::ParseTestDeclaration(const Module& m, size_t start, std::vector<TargetPredicate> conditions) -> Function
{
    Function f;
    f.m_Test = true;
    f.m_Span = {start, start};
    f.m_TargetConditions = std::move(conditions);
    AttachBuiltins(f.m_Annotations, Annotations::Target::k_Test);
    if (m_Stopped)
    {
        return f;
    }
    for (const auto& a : f.m_Annotations)
    {
        if (a.m_Space == "test" && a.m_Name == "serial")
        {
            f.m_TestSerial = true;
        }
        else if (a.m_Space == "test" && a.m_Name == "tag" && a.m_Text)
        {
            f.m_TestTags.push_back(*a.m_Text);
            f.m_TestTags.insert(f.m_TestTags.end(), a.m_MoreTexts.begin(), a.m_MoreTexts.end());
        }
    }
    Take(); // `test`
    const auto k_Literal = Take();
    if (!TryDecodeText(m_Source, k_Literal, f.m_TestName))
    {
        m_Stopped = true;
        return f;
    }
    if (f.m_TestName.empty() || std::ranges::any_of(f.m_TestName,
                                                    [](char c)
                                                    {
                                                        return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
                                                    }))
    {
        Fail("E0880", "a test name is a non-empty string without control characters", k_Literal.m_Span);
        return f;
    }
    if (Eat("panics"))
    {
        const auto k_Code = Take();
        const bool k_Valid = k_Code.m_Kind == Token::Kind::Word && k_Code.m_Text.size() == 5 &&
                             k_Code.m_Text[0] == 'P' &&
                             std::all_of(k_Code.m_Text.begin() + 1, k_Code.m_Text.end(),
                                         [](char c)
                                         {
                                             return c >= '0' && c <= '9';
                                         });
        if (!k_Valid)
        {
            Fail("E0880", "expected a panic code such as P0001 after 'panics'", k_Code.m_Span);
            return f;
        }
        f.m_TestPanics = k_Code.m_Text;
    }
    size_t tests = 0;
    for (const auto& other : m.m_Functions)
    {
        tests += other.m_Test ? 1 : 0;
        if (other.m_Test && other.m_TestName == f.m_TestName)
        {
            Fail("E0880", "duplicate test name '" + f.m_TestName + "' in this module", k_Literal.m_Span);
            return f;
        }
    }
    f.m_Name = "$test" + std::to_string(tests);
    const size_t k_ResyncsBefore = m_Resyncs;
    f.m_Body = ParseBlock();
    if (m_Stopped)
    {
        return f;
    }
    f.m_PartialBody = m_Resyncs != k_ResyncsBefore;
    f.m_Span.m_End = f.m_Body->m_Span.m_End;
    return f;
}

auto Parser::BenchDeclaration(const Module& m, size_t start, std::vector<TargetPredicate> conditions) -> Function
{
    Function f;
    f.m_Bench = true;
    f.m_Span = {start, start};
    f.m_TargetConditions = std::move(conditions);
    Take(); // `bench`
    const auto k_Literal = Take();
    if (!TryDecodeText(m_Source, k_Literal, f.m_TestName))
    {
        m_Stopped = true;
        return f;
    }
    if (f.m_TestName.empty() || std::ranges::any_of(f.m_TestName,
                                                    [](char c)
                                                    {
                                                        return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
                                                    }))
    {
        Fail("E0880", "a bench name is a non-empty string without control characters", k_Literal.m_Span);
        return f;
    }
    size_t benches = 0;
    for (const auto& other : m.m_Functions)
    {
        benches += other.m_Bench ? 1 : 0;
        if (other.m_Bench && other.m_TestName == f.m_TestName)
        {
            Fail("E0880", "duplicate bench name '" + f.m_TestName + "' in this module", k_Literal.m_Span);
            return f;
        }
    }
    f.m_Name = "$bench" + std::to_string(benches);
    ParseSignature(f);
    if (m_Stopped)
    {
        return f;
    }
    if (!f.m_Generics.empty() || f.m_Parameters.size() != 1 || f.m_Result.m_Form != Type::Form::Named ||
        f.m_Result.m_Name != "void")
    {
        Fail("E0880",
             "a bench takes one parameter `(b: &mut test::Bencher)` and returns "
             "void",
             k_Literal.m_Span);
        return f;
    }
    const size_t k_ResyncsBefore = m_Resyncs;
    {
        // Keep the parameter visible only inside the bench. Restoring the
        // previous vector must not allocate while unwinding a failed body.
        struct BenchScope
        {
            Parser& m_Parser;
            std::vector<std::string> m_Saved;
            ~BenchScope()
            {
                m_Parser.m_LocalNames = std::move(m_Saved);
                m_Parser.m_TypeParameterNames.clear();
            }
        };
        const BenchScope k_Scope{*this, m_LocalNames};
        m_LocalNames.push_back(f.m_Parameters[0].m_Name);
        f.m_Body = ParseBlock();
    }
    if (m_Stopped)
    {
        return f;
    }
    f.m_PartialBody = m_Resyncs != k_ResyncsBefore;
    f.m_Span.m_End = f.m_Body->m_Span.m_End;
    return f;
}

} // namespace Agni::SyntaxInternal
