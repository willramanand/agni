#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/DepthLimits.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::SyntaxInternal
{

// One parser borrows a source, its immutable tokens and optional formatter
// layout for a single parse. Nested interpolation parsers share the scan cache.
// The module retains the arena. No parser state escapes into the resulting AST.
class Parser
{
    Source& m_Source;
    const std::vector<Token>& m_Tokens;
    SyntaxLayout* m_Layout;
    void Mark(const Token& token, SyntaxLayout::Role role)
    {
        if (m_Layout)
        {
            m_Layout->Mark(token.m_Span.m_Start, role);
        }
    }
    void MarkPrevious(SyntaxLayout::Role role)
    {
        Mark(m_Tokens[m_Position - 1], role);
    }
    size_t m_Position = 0;
    // R4c c5 slice 2 (D475): the type parameters of the fn being parsed
    // (signature + body), so `T.Name` parses as an associated type path (any
    // other `X.Y` type stays E0003).
    std::vector<std::string> m_TypeParameterNames;
    // RF2.d.2 (F-030): each generic struct / enum of this file -> its parameter
    // names, so a method `fn Owner.m` (whose params are the owner's, D476) parses
    // `B.Assoc` projections. One token scan, on first need; a declaration after
    // the method counts too.
    std::optional<std::map<std::string, std::vector<std::string>>> m_OwnerGenericNames;
    auto OwnerParams(const std::string& owner) -> const std::vector<std::string>*;
    // R4d d3 slice 7 (D755): the generics of the fn whose body is being parsed; a
    // closure literal whose tokens name one inherits them all (it is generic over
    // them).
    std::vector<GenericParam> m_EnclosingGenerics;
    // R4d d2: closure literals lifted to module fns (appended after the module's
    // own fns), and the parameter / `let` names of the enclosing bodies (a
    // closure naming one is a capture).
    std::vector<Function> m_Closures;
    std::vector<std::string> m_LocalNames;
    size_t m_ClosureCount = 0;
    // L1: numbers the hidden locals of each range `for` (`$i1`, `$end1`, `$s1`).
    size_t m_HiddenLoops = 0;
    size_t m_HiddenDestructures = 0;
    // R4-4: statements a destructuring `let` adds after itself; ParseBlock()
    // splices them in.
    std::vector<S> m_Spliced;
    // D1107: inside an `if` expression arm block, a last expression statement
    // without `;`
    // (`{ let t = f(); t + 1 }`) is the arm's value. ParseIfArm sets
    // `tail_allowed_` around each of its direct statements (ParseBlock() clears
    // it for nested blocks); ParseSimpleStatement() / ParseStatement() set
    // `tail_found_` when they took such a tail.
    bool m_TailAllowed = false;
    bool m_TailFound = false;
    // L1 slice 5 (D628): a range value names `std::ops::Range` / `RangeInclusive`
    // through a hidden import (`$Range` / `$RangeInclusive`), added once per
    // module that writes one.
    bool m_RangeValueUsed = false;
    bool m_InclusiveRangeUsed = false;
    bool m_TextLiterals = false;    // D780: a StringView text literal was parsed
    bool m_CTextLiterals = false;   // SA.5: a `c"..."` / `w"..."` literal was parsed
    bool m_LayoutQueryUsed = false; // L7.12: `size_of`/`align_of`/`offset_of` without import
    // Parsing the type after `as`: a `*` there is multiplication, not a pointer
    // suffix (D591).
    bool m_InCastType = false;
    // True at top level of a match guard (`if ready => ...`) so the arm's `=>`
    // is never consumed as a shorthand closure arrow; cleared inside delimiters.
    bool m_DisallowShorthandClosure = false;
    // L4: the `@build::embed` literals made so far, in source order
    // (Module::embeds).
    std::vector<Module::EmbedSite> m_Embeds;
    // H5.4: conditional block statements, inner first (Module::condition_blocks).
    std::vector<Module::ConditionBlock> m_ConditionBlocks;
    // Recovery from token `origin` discards every node made at or after it.
    void DropEmbeds(size_t origin);
    // L4 (history.md#core-ergonomics section 4, D641, D-C217):
    // `@build::embed("path")` -> `Slice<u8>`,
    // `@build::embed_text("path")` -> `StringView`, `@build::embed_dir("path")`
    // -> `Slice<(StringView, Slice<u8>)>`, after `@` (taken). The only built-in
    // directives allowed in expression position; the loader reads the file /
    // directory (load_program).
    auto ParseEmbedding(const Token& atSign) -> E;
    struct CastTypeScope
    {
        Parser& m_P;
        bool m_Outer;
        CastTypeScope(Parser& p, bool value) : m_P(p), m_Outer(p.m_InCastType)
        {
            p.m_InCastType = value;
        }
        ~CastTypeScope()
        {
            m_P.m_InCastType = m_Outer;
        }
        CastTypeScope(const CastTypeScope&) = delete;
        auto operator=(const CastTypeScope&) -> CastTypeScope& = delete;
    };
    struct ShorthandClosureScope
    {
        Parser& m_P;
        bool m_Outer;
        ShorthandClosureScope(Parser& p, bool disallow) : m_P(p), m_Outer(p.m_DisallowShorthandClosure)
        {
            p.m_DisallowShorthandClosure = disallow;
        }
        ~ShorthandClosureScope()
        {
            m_P.m_DisallowShorthandClosure = m_Outer;
        }
        ShorthandClosureScope(const ShorthandClosureScope&) = delete;
        auto operator=(const ShorthandClosureScope&) -> ShorthandClosureScope& = delete;
    };
    // The last ParseTypeHead ended in its own spelled `const T*` (not a
    // parenthesized one): `?` right after it is ambiguous, spec grammar notes ask
    // for `(const T*)?`.
    bool m_SpelledConstPointer = false;
    // Statement-level resyncs so far: a function body that needed one is marked
    // partial (D227).
    size_t m_Resyncs = 0;
    // Parser and module state a body parse may change: a body that changes none
    // of it (and holds no token a file-wide scan reads) parses alone exactly as
    // inside its file.
    struct BodyMark
    {
        size_t m_Pos, m_Closures, m_ClosureCount, m_HiddenLoops, m_HiddenDestructures, m_Embeds, m_Conditions,
            m_Resyncs, m_Diagnostics, m_Warnings;
        bool m_Flags[5];
    };
    auto SaveBodyMark() const -> BodyMark;
    void RestoreBodyMark(const BodyMark& mark);
    auto BodyUnchanged(const BodyMark& mark) const -> bool;
    // A fn whose body may be lazy: free, non-generic, synchronous, no member /
    // test / main / foreign ABI (the checker rewrites member bodies before
    // checking them, `Self`).
    static auto PortableSignature(const Function& f) -> bool;
    auto AtLazyBody() const -> bool
    {
        return Peek().m_Kind == Token::Kind::Symbol && Peek().m_Text == k_LazyBodyText;
    }
    bool m_DeclOnlyBodies = false;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    // L5.3: non-generic, non-const, synchronous fn/method bodies in
    // declaration-only std loading can skip block parsing (`lazy_body` keeps the
    // balanced `{..}` span).
    auto DeclOnlySkippable(const Function& f) const -> bool;
    auto BodyModuleSideEffectsClear(const BodyMark& mark) const -> bool;
    auto TrySkipDeclOnlyBody(Function& f) -> bool;
    // The declaration being parsed, from its name on: when it fails, a poisoned
    // placeholder keeps the name, so uses stay silent instead of reporting an
    // unknown name (R3b.2, D227).
    struct Pending
    {
        enum class Kind
        {
            None,
            Function,
            Constant,
            Alias,
            Structure,
            Enumeration
        } m_Kind = Kind::None;
        std::string m_Name;
        size_t m_Start = 0;
        bool m_Visible = false;
        std::vector<TargetPredicate> m_Conditions;
    } m_Pending;
    // H3.1a: the current `@` stack's non-target directives until a declaration
    // attaches them.
    std::vector<BuiltinAnnotation> m_Builtins;
    std::vector<UserAnnotation> m_UserAnnotations;
    std::set<std::string> m_ImportAliases;
    // A function whose signature parsed and whose body then failed at declaration
    // level.
    std::optional<Function> m_Partial;
    std::optional<Token> m_TypeRemainder;
    size_t m_Depth = 0;
    // Interpolated literal scans this parse and its hole parsers share (made on
    // first use).
    std::shared_ptr<InterpolationScans> m_Scans;
    // Recursion guards derived from this thread's stack (base/depth_limits.h).
    // Later passes recurse once per syntax level too, so these also bound the
    // checker, borrow analysis and lowering.
    const DepthLimits k_Limits = GetDepthLimits();
    bool m_Stopped = false;
    void Fail(std::string code, std::string message, Span span)
    {
        RecordFailure(m_Source, Diagnostic{std::move(code), std::move(message), span, m_Source.Locate(span)});
        m_Stopped = true;
    }
    void Fail(Diagnostic diagnostic)
    {
        RecordFailure(m_Source, std::move(diagnostic));
        m_Stopped = true;
    }
    void FailRule(DiagnosticRules::Rule rule, Span span, std::string message, std::string operation, std::string note,
                  std::string place = {}, std::initializer_list<DiagnosticRules::LocalOrigin> origins = {})
    {
        auto diagnostic =
            DiagnosticRules::Error(m_Source, rule, span, std::move(message), std::move(operation), std::move(note));
        if (diagnostic.m_Facts)
        {
            auto& facts = *diagnostic.m_Facts;
            facts.m_Place = std::move(place);
            for (const auto& item : origins)
            {
                if (item.m_Span.m_Start < item.m_Span.m_End && item.m_Span.m_End <= m_Source.m_Text.size())
                {
                    facts.m_Origin.push_back({item.m_Role, m_Source.Locate(item.m_Span), item.m_Message});
                }
            }
        }
        Fail(std::move(diagnostic));
    }
    struct Guard
    {
        Parser& m_P;
        bool m_Active = true;
        explicit Guard(Parser& p) : m_P(p)
        {
            if (p.m_Stopped)
            {
                m_Active = false;
                return;
            }
            if (++p.m_Depth > p.k_Limits.m_Nesting)
            {
                p.Fail("E0002",
                       "nesting exceeds the compiler's stack-derived limit of " + std::to_string(p.k_Limits.m_Nesting) +
                           " levels",
                       p.Peek().m_Span);
                m_Active = false;
            }
        }
        ~Guard()
        {
            if (m_Active)
            {
                --m_P.m_Depth;
            }
        }
        explicit operator bool() const
        {
            return m_Active;
        }
    };
    auto Peek() const -> const Token&
    {
        return m_TypeRemainder ? *m_TypeRemainder : m_Tokens[m_Position];
    }
    auto Take() -> Token
    {
        auto t = Peek();
        if (t.m_Kind != Token::Kind::End)
        {
            if (m_Layout)
            {
                m_Layout->m_Tokens.push_back(t);
            }
            m_TypeRemainder.reset();
            ++m_Position;
        }
        return t;
    }
    auto At(const std::string& x) const -> bool
    {
        return Peek().m_Text == x;
    }
    auto Eat(const std::string& x) -> bool
    {
        if (!At(x))
        {
            return false;
        }
        Take();
        return true;
    }
    // D595: after `&`, `raw` starts a raw address when an operand follows it
    // (`mut`, a word other than a keyword that cannot start an operand, a literal
    // or `*`); `&raw`, `&raw.f`,
    // `&raw(x)`, `&raw as T`, `&raw else` borrow a name `raw`.
    auto RawAddressFollows() const -> bool;
    // `std_only` (top level) receives the written `pub(pkg)` and `package`
    // whether it was package-scoped; a struct field passes only `package`.
    auto ParseVisibility(std::optional<Span>* stdOnly = nullptr, bool* package = nullptr) -> bool;
    // D939: names a `pub(std)` declaration adds to the module (every collection a
    // top-level declaration lands in), recorded when the declaration's parse ends
    // (any exit path).
    struct StdOnlyNames
    {
        Module& m_M;
        std::optional<Span> m_Written;
        bool m_Package = false; // D1106: `written` is a `pub(pkg)`
        size_t m_Sizes[7];
        explicit StdOnlyNames(Module& module)
            : m_M(module), m_Sizes{module.m_Functions.size(),  module.m_Constants.size(),    module.m_Aliases.size(),
                                   module.m_Structures.size(), module.m_Enumerations.size(), module.m_Globals.size(),
                                   module.m_Interfaces.size()}
        {
        }
        StdOnlyNames(const StdOnlyNames&) = delete;
        auto operator=(const StdOnlyNames&) -> StdOnlyNames& = delete;
        template <class T>
        void Add(const std::vector<T>& items, size_t from, Span written)
        {
            for (size_t k = from; k < items.size(); ++k)
            {
                Module::List(m_Package ? m_M.m_PkgOnly : m_M.m_StdOnly, items[k].m_Name, written);
            }
        }
        // Runs on every exit of the declaration branch (many `continue`s); only
        // bad_alloc can escape, which ends the compile anyway.
        // NOLINTNEXTLINE(bugprone-exception-escape)
        ~StdOnlyNames()
        {
            if (!m_Written)
            {
                return;
            }
            const Span k_Written = *m_Written;
            Add(m_M.m_Functions, m_Sizes[0], k_Written);
            Add(m_M.m_Constants, m_Sizes[1], k_Written);
            Add(m_M.m_Aliases, m_Sizes[2], k_Written);
            Add(m_M.m_Structures, m_Sizes[3], k_Written);
            Add(m_M.m_Enumerations, m_Sizes[4], k_Written);
            Add(m_M.m_Globals, m_Sizes[5], k_Written);
            Add(m_M.m_Interfaces, m_Sizes[6], k_Written);
        }
    };
    // Failed recovery returns kPropagate with `stopped_` left true. Resource
    // limits report through Fail. Cancellation and unexpected exceptions bypass
    // syntax recovery.
    enum class Recovery
    {
        Resume,
        Propagate
    };
    enum class RecoverySite
    {
        Declaration,
        Statement
    };
    auto CanRecover() -> bool;
    // c2 slice 4: a failed member of the interface / impl block opened at token
    // `open` resyncs to the next member (`fn`, `pub`, `type` between members) or
    // the block's `}`, so later members still parse in the block (Self in scope)
    // instead of as top-level declarations.
    [[nodiscard]]
    auto RecoverMember(size_t open, size_t memberStart) -> Recovery;
    // IS1 A1: true at `Word {:: Word} [<..>] impl` (spec 20 `conformance_stmt`
    // head). The statement branch and recovery both use it, so `u32 impl Hash;`,
    // `Vec<i32> impl I;` and `m::T impl I;` resync at their target (not at
    // `impl`, the legacy block keyword), and a `later` word such as `c fn` keeps
    // its E0901. Linear token scan, no recursion.
    //
    // IS1 phase-end security review: Recover() asks at every skipped token, so a
    // fresh scan per token was quadratic (`a<a<a<..`, `a::a::..`, `; a<[ ; a<[
    // ..`: 4 KB took 0.44 s). Each path end and each `<` group's close is now
    // computed once per parse (memo below), so all calls together stay linear in
    // the token count.
    auto ConformanceStatementStart() const -> bool;
    // H4.1b: a statement head `Name<.. P: B ..>` or `m::Name<.. P: B ..>` (a `:`
    // right after a word inside the group).
    auto BoundedStatementHead() const -> bool;
    auto StatementWord(size_t k) const -> bool
    {
        return k < m_Tokens.size() && m_Tokens[k].m_Kind == Token::Kind::Word && !ReservedWord(m_Tokens[k].m_Text);
    }
    // Tokens the statement-head scans visited (AGNI_INTERNAL_TYPE_SCAN hook,
    // `statement-scan`).
    mutable uint64_t m_StatementScanned = 0;
    // Index after the path `Word {:: Word}` starting at word k; memoized per
    // chain.
    mutable std::vector<size_t> m_PathEnds;
    auto PathEnd(size_t k) const -> size_t;
    // The `<` group opened at token q: (index of the `>`-run token that closes
    // it, levels that run closes beyond this group), or close -1 when a
    // terminator / unbalanced bracket / End comes first. Balanced `(..)` / `[..]`
    // inside the args (`Vec<(A, B)>`, `Holder<[u8; 4]>`);
    // `;` only directly inside `[..]`; `<` / `>` inside brackets are not angles.
    // Every nested group (angle or bracket) is a frame on an explicit stack (any
    // depth, no recursion) and its outcome depends only on the tokens after its
    // opener, so it is memoized (close index or -1) and a later scan jumps over
    // it: each token is scanned directly by at most one angle group and one
    // bracket group. Angle frames sit below bracket frames (a `<` inside brackets
    // opens no frame of this scan; asked on its own it starts a fresh one).
    struct AngleClose
    {
        long long m_Close = -2; // -2 = not computed yet
        long long m_Rem = 0;
    };
    mutable std::vector<AngleClose> m_AngleCloses; // per opener token: `<`, `(` or `[`
    auto AngleGroup(size_t q0) const -> AngleClose;
    [[nodiscard]]
    auto Recover(size_t origin, RecoverySite site) -> Recovery;
    // AX (D-C250): a diagnostic plus a note naming the Agni form of another
    // language's spelling.
    void FailNote(const char* code, std::string message, Span span, const char* note)
    {
        Diagnostic diagnostic{code, std::move(message), span, m_Source.Locate(span)};
        diagnostic.m_Related.push_back({m_Source.Locate(span), note});
        Fail(std::move(diagnostic));
    }
    // AX (D-C250): the note for a token other languages put where Agni expected
    // `x`, or null.
    auto ForeignTokenNote(const std::string& x) const -> const char*;
    auto Need(const std::string& x) -> Token
    {
        if (m_Stopped)
        {
            return Peek();
        }
        if (!At(x))
        {
            std::string message = "expected '" + x + "', found '" + Peek().m_Text + "'";
            if (const char* note = ForeignTokenNote(x))
            {
                FailNote("E0003", std::move(message), Peek().m_Span, note);
                return Peek();
            }
            Fail("E0003", std::move(message), Peek().m_Span);
            return Peek();
        }
        return Take();
    }
    void ValidateIdentifier(const Token& token);
    auto ParseIdentifier() -> Token
    {
        if (m_Stopped)
        {
            return Peek();
        }
        ValidateIdentifier(Peek());
        if (m_Stopped)
        {
            return Peek();
        }
        return Take();
    }
    // D678: a member after `.` may be the keyword `new` (`Uninit<T>.new()`, `fn
    // Uninit.new`): `new X` is prefix-only, so `.new` is never a heap allocation.
    auto MemberName() -> Token
    {
        if (m_Stopped)
        {
            return Peek();
        }
        if (Peek().m_Kind == Token::Kind::Word && Peek().m_Text == "new")
        {
            return Take();
        }
        return ParseIdentifier();
    }
    // H3.1a: an unsuffixed integer literal (`16`, `0x10`, `1_024`); nullopt
    // otherwise.
    static auto LiteralNumber(const std::string& text) -> std::optional<unsigned long long>;
    static auto DirectiveName(const BuiltinAnnotation& a) -> std::string;
    // H3.1a: `@ns::name[(arg)]` of a reserved non-target namespace against the
    // registry. One literal argument at most (every schema takes <= 1), so no
    // nesting reaches here.
    void ParseBuiltinAnnotation(const Token& start, const Token& space, bool bareDeprecated = false);
    // UA.1: `@module::Type [{ ... }]` in annotation position (initializer
    // evaluated at compile time).
    void ParseUserAnnotation(const Token& start, const Token& first);
    void AttachUserAnnotations(std::vector<UserAnnotation>& into)
    {
        into = std::move(m_UserAnnotations);
        m_UserAnnotations.clear();
    }
    // H3.1a: hand the stack's directives to a declaration of kind `target`, or
    // E0801.
    void AttachBuiltins(std::vector<BuiltinAnnotation>& into, unsigned target);
    // Directives left when the next declaration starts: their declaration kind
    // took none.
    void RefuseUnattached();
    auto UserAnnotationAttachable() const -> bool;
    // Whether the declaration after an `@` stack can take built-in directives:
    // `[pub] struct`,
    // `[pub] let` / `var`. Any other kind refuses the stack before it parses
    // (E0801).
    auto DirectiveAttachable() const -> bool;
    // A struct field's `@` stack: `@target` stays top-level only (E0122). H3.4a:
    // a field of a
    // `@layout::gpu` record also takes `@layout::vec` (GpuField); elsewhere it is
    // E0801. H9.2b: a `c struct` field also takes `@link::name` (CField).
    auto ParseFieldBuiltins(bool gpuRecord = false, bool cRecord = false, bool allowUser = true,
                            std::vector<UserAnnotation>* fieldUsers = nullptr) -> std::vector<BuiltinAnnotation>;
    auto ParseVariantFieldAnnotations() -> std::vector<UserAnnotation>;
    auto IsAtImportCAt(size_t idx) const -> bool
    {
        return idx + 1 < m_Tokens.size() && m_Tokens[idx].m_Text == "@" && m_Tokens[idx + 1].m_Text == "import_c";
    }
    auto IsConstImportCAt(size_t idx) const -> bool
    {
        return idx + 4 < m_Tokens.size() && m_Tokens[idx].m_Text == "const" &&
               m_Tokens[idx + 1].m_Kind == Token::Kind::Word && m_Tokens[idx + 2].m_Text == "=" &&
               m_Tokens[idx + 3].m_Text == "@" && m_Tokens[idx + 4].m_Text == "import_c";
    }
    static auto ValidCHeaderSpec(std::string_view raw) -> bool;
    auto ParseCHeaderSpec(Token& outTok) -> std::string;
    auto DeriveCImportAlias(std::string_view rawSpec, Span span) -> std::string;
    void PushCImport(Module& m, std::string alias, std::string headerSpec, Span span,
                     std::vector<TargetPredicate> conditions, bool publicImport);
    auto ParseTargetAnnotations() -> std::vector<TargetPredicate>;
    // H5.1: one condition after `@target::` or inside a combinator: a leaf
    // `os("linux")`, `build::feature("x")` (qualified inside combinators,
    // D-H5.1), or `any` / `all` / `not` of nested conditions.
    auto ConditionTerm(const Token& start) -> TargetPredicate;
    // `predicate("value")` after its name; `name_span` = the predicate name for
    // E0120.
    auto ConditionLeaf(const Token& start, const std::string& predicate, std::optional<Span> nameSpan = std::nullopt)
        -> TargetPredicate;
    auto ParsePath(size_t* qualifiers = nullptr) -> std::string;
    // D1104: one import item, flat (`a::b::X as Y`) or grouped (`a::{X, b::{Y, Z
    // as W}}`), appended to `out` as the flat imports it means (parse-time
    // desugar: the resolver only sees flat imports). `prefix` = the dotted path
    // written before this item's group. Returns true when the item held a group.
    struct ImportItem
    {
        std::string m_Path, m_Alias;
        Span m_Span;
    };
    auto ParseImportTree(const std::string& prefix, std::vector<ImportItem>& out) -> bool;
    // A declaration or callable whose ungrouped result is itself a callback
    // owns the trailing 'fails'. Parentheses and other delimiters start fresh.
    enum class FailsOwner
    {
        Callable,
        Enclosing
    };
    auto ParseTypeHead(FailsOwner owner) -> Type;
    void CloseAngle()
    {
        if (m_Stopped)
        {
            return;
        }
        // In a type, consume one closing angle even when the lexer formed >= or >>.
        if (Peek().m_Text.size() > 1 && Peek().m_Text.starts_with('>'))
        {
            SplitFirst(SyntaxLayout::Role::AngleClose);
        }
        else
        {
            const auto k_Tok = Need(">");
            if (!m_Stopped)
            {
                Mark(k_Tok, SyntaxLayout::Role::AngleClose);
            }
        }
    }
    // Consume the first character of a multi-character token (`>>`, `>=`, `*=`)
    // in a type; the rest stays as the next token.
    void SplitFirst(SyntaxLayout::Role role)
    {
        auto remainder = Peek();
        if (m_Layout)
        {
            auto first = remainder;
            first.m_Text = remainder.m_Text.substr(0, 1);
            first.m_Span.m_End = first.m_Span.m_Start + 1;
            m_Layout->m_Tokens.push_back(first);
            Mark(first, role);
        }
        remainder.m_Text.erase(0, 1);
        ++remainder.m_Span.m_Start;
        m_TypeRemainder = std::move(remainder);
    }
    // `<A, B>` after a type or expression name (R4c c1, D559): each argument is a
    // type, or an integer / char literal (optionally negated) for a `const`
    // parameter. Richer constant arguments arrive with const generics (c6).
    auto ParseTypeArguments() -> std::shared_ptr<const TypeArguments>;
    static auto FnInterfaceName(std::string_view word) -> bool
    {
        return word == "Fn" || word == "FnMut" || word == "FnOnce";
    }
    // `<T: A + B, const N: usize>` after a declaration name (R4c c1, D114).
    auto ParseGenericParams() -> std::vector<GenericParam>;
    // Spec section 11 expression rule (D560): after a name, `<` opens a
    // type-argument list when the tokens up to its matching `>` can form one and
    // that `>` is followed by `(`, `.`, `::` or `{`; otherwise it is less-than. A
    // token scan (stops at the first token no type argument holds), so no
    // backtracking parse. One scan decides every `<` it passes (each candidate
    // keeps its own depth / paren base on a deque) and memoizes them, so `a < b,
    // c < d, ...` costs linear work, not one scan per `<` (c1 review: was
    // quadratic).
    auto TypeArgumentsFollow() const -> bool;
    // Verdicts per `<` token index: 0 unknown, 1 type arguments, 2 less-than.
    mutable std::vector<int8_t> m_Verdicts;
    // Tokens the scans visited (AGNI_INTERNAL_TYPE_SCAN test hook in Parse()).
    mutable uint64_t m_Scanned = 0;
    void ScanTypeArguments(size_t from) const;
    // H6.1 (spec 15): the ABI name after `extern` / `export` (`C`, `sysv64`,
    // `win64`, `efiapi`, `vectorcall`); whether the target supports it is the
    // checker's call (E0608 there too).
    auto AbiWord(const std::string& keyword, const Token& word) -> Agni::Abi;
    auto ParseCallableResult(FailsOwner owner) -> Type;
    auto ParseTypeAtom(FailsOwner owner) -> Type;
    auto ParseType(FailsOwner owner = FailsOwner::Callable) -> Type;
    // A prefix operator's operand (`*` `&` `-` `!` `~` `move` `try` `await`
    // `&raw`): postfix calls / members / indexing only (13), so `as` (12) applies
    // to the whole prefix expression:
    // `*p as u64` = `(*p) as u64` (spec 20 `cast_expr = unary_expression "as"
    // type`; CX-463).
    static constexpr int k_PrefixOperand = 13;
    static auto Precedence(const std::string& op) -> int;
    void TreeLimit(Expr& e)
    {
        if (m_Stopped)
        {
            return;
        }
        // A call through a dotted name keeps its segments' depth (see the name fold
        // in postfix parsing).
        e.m_TreeDepth = e.m_Kind == Expr::Kind::Call ? 1 + static_cast<size_t>(std::ranges::count(e.m_Text, '.')) : 1;
        for (const auto& arg : e.m_Args)
        {
            e.m_TreeDepth = std::max(e.m_TreeDepth, arg->m_TreeDepth + 1);
        }
        if (e.m_Count)
        {
            e.m_TreeDepth = std::max(e.m_TreeDepth, e.m_Count->m_TreeDepth + 1);
        }
        if (e.m_UpdateBase)
        {
            e.m_TreeDepth = std::max(e.m_TreeDepth, e.m_UpdateBase->m_TreeDepth + 1);
        }
        for (const auto& arm : e.m_Arms)
        {
            if (arm->m_Expr)
            {
                e.m_TreeDepth = std::max(e.m_TreeDepth, arm->m_Expr->m_TreeDepth + 1);
            }
        }
        if (e.m_TreeDepth > k_Limits.m_Expression)
        {
            Fail("E0002",
                 "expression tree depth exceeds the compiler's stack-derived limit "
                 "of " +
                     std::to_string(k_Limits.m_Expression),
                 e.m_Span);
        }
    }
    void ParseInitializer(Expr& e);
    static auto Synthetic(Expr::Kind kind, std::string text, Span span) -> E;
    static auto HiddenBinding(std::string_view name, bool mutableBinding, E value, Span span) -> S;
    static auto LiteralBound(const Expr& e) -> bool
    {
        if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "-")
        {
            return LiteralBound(*e.m_Args[0]);
        }
        return e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Number;
    }
    // L1 (history.md#core-ergonomics section 1, D627-D631): `for (x in a..b)` /
    // `a..=b` and `for (x in xs)` over an array or view. `loop` has consumed `for
    // (`. A parser rewrite to a counting `for` inside a Block (`ParseRangeFor`),
    // so the checker, borrow checker and lowering see an ordinary index loop:
    //   range: `{ let $endN = b; var $iN = a; for (; $iN < $endN; $iN += 1) { let
    //   x = $iN; .. } }`
    //          (a literal start binds after the end, so it takes the end's type;
    //          the checker types the second hidden binding as the first, D-C264)
    //   view:  `{ let $sN = &xs[..]; var $iN: usize = 0; for (; $iN < $sN.len();
    //   $iN += 1)
    //          { let x = &$sN[$iN]; .. } }` (the view holds the loan on xs for
    //          the whole loop)
    auto ForInPatternFollows() const -> bool;
    auto ParseRangeFor(S loop) -> S;
    // `if let NAME = optional` (not a pattern): a plain word followed by `=`.
    // Literal words
    // (`true` / `false` / `null`) are never a binding name: they take the pattern
    // path, which rejects them as patterns (E0003).
    auto LetNameForm() -> bool;
    // L1 (D-C221): `while let PATTERN = v { body }` is `while (true) { if let
    // PATTERN = v { body } else { break; } }` (the `if let` either form), so it
    // keeps every `if let` / match rule and `continue` re-tests the scrutinee.
    // `loop` has consumed `while`.
    auto ParseWhileLet(S loop) -> S;
    // A match value pattern bound: an integer or char / byte literal, optionally
    // negated. L8 (D-C221): `if let PATTERN = value { A } else { B }` with any
    // match pattern is the statement `match value { PATTERN => { A } _ => { B }
    // }`, so it keeps every match rule (bindings, exhaustiveness-free catch-all,
    // borrow narrowing). `if let name = optional` stays Stmt::Kind::IfLet. `st` has
    // consumed `if let`.
    auto ParseIfLetPattern(S st) -> S;
    // D1107: an `if` expression arm `{ statements.. value }`: the last statement,
    // an expression without `;`, is the arm's value (arm.expr); the statements
    // before it stay arm.body, a Block (absent when the arm is just `{ value }`).
    // An arm without a value keeps its body only, which must leave (`return` /
    // panic) like a value match's block arm (D1068). Inside the arm, `if` not
    // followed by `(` / `let` starts a nested `if` expression.
    void ParseIfArm(MatchArm& arm);
    // D1107: `if c { a } else { b }` in expression position (`t` = the taken
    // `if`) is the value match `Expr::Kind::Match` with text "if": args = {c}, arms =
    // {then, else (wildcard)}; the checker types c as bool and dispatches on it.
    // `else if` nests another such expression as the else arm's value; `if let
    // PATTERN = v { a } else { b }` is text "if let" with the pattern arm (the
    // `if let` statement's D-C221 form). `else` is required: the expression needs
    // a value either way.
    auto ParseIfExpression(const Token& t) -> E;
    // `ok(` / `err(`: the positional result variant form (a bare `ok` stays an
    // identifier).
    auto ResultPatternFollows() const -> bool
    {
        return (At("ok") || At("err")) && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "(";
    }
    auto QualifiedVariantPatternFollows() const -> bool
    {
        return m_LanguageMode == LanguageMode::Beta2026 && Peek().m_Kind == Token::Kind::Word &&
               !ReservedWord(Peek().m_Text) && m_Position + 1 < m_Tokens.size() &&
               m_Tokens[m_Position + 1].m_Text == "::";
    }
    auto QualifiedStructPatternFollows() const -> bool;
    auto SubPatternFollows() const -> bool
    {
        return At("(") || At("{") || TypedStructPatternFollows() || At("true") || At("false") || At("-") ||
               Peek().m_Kind == Token::Kind::Number || Peek().m_Kind == Token::Kind::Char || At(".") ||
               ResultPatternFollows() || QualifiedVariantPatternFollows();
    }
    auto ParseValuePatterns() -> std::vector<MatchValuePattern>;
    auto ParseMatchPattern(std::vector<std::string>& outBindings) -> std::shared_ptr<MatchPattern>;
    // One match arm's pattern (shared by `match` and the `if let` pattern form,
    // D-C221).
    template <typename Target>
    void ParseVariantArmPattern(Target& out);
    static auto SortedBindingNames(const std::vector<std::string>& raw, bool& hasDuplicate) -> std::vector<std::string>;
    void ParseMatchPattern(MatchArm& arm);
    auto ParsePatternLiteral() -> E;
    // `{{` / `}}` -> one brace in an interpolated text segment; escapes stay for
    // DecodeText.
    static auto CollapseBraces(std::string_view text, bool escapes) -> std::string;
    // `$"..."` / `$"""..."""` (history.md#string-format F0): a left-nested `+`
    // chain of text segments and hole expressions marked `interpolation`. The
    // checker folds it to one static literal when every hole is constant text
    // (D607) and refuses runtime holes (D600).
    auto ParseInterpolated(const Token& t) -> E;
    auto GuardExitFollows() const -> bool
    {
        if (!At("??") || m_Position + 1 >= m_Tokens.size())
        {
            return false;
        }
        const auto& next = m_Tokens[m_Position + 1].m_Text;
        return next == "return" || next == "break" || next == "continue";
    }
    auto ParseExpression(int lowest = 1, bool namedInitializer = true, bool statementMatch = false,
                         bool allowGuardExit = false) -> E;
    auto ParseBlock() -> S;
    // L1 slice 5 (D628, D-C268): `a..b` / `a..=b` as a value (a binding /
    // assignment value or a `return`) is the initializer `$Range{start: a, end:
    // b}` of std::ops::Range<T> (T from the bounds). `for` heads and `xs[a..b]`
    // keep their own forms.
    auto ValueExpr(bool allowGuardExit = false) -> E;
    // R4-4: `let T {` / `let a::T {` / `let T<A> {` / L2.1 `let (` / L2.2 `let {`
    // starts a destructuring `let`.
    auto DestructureFollows() const -> bool;
    struct BindingPattern
    {
        enum class Kind
        {
            Name,
            Wildcard,
            Tuple,
            Struct
        };
        Kind m_Kind = Kind::Name;
        Span m_Span;
        std::string m_Name;
        bool m_Mut = false;
        std::optional<Type> m_StructType;
        struct Field
        {
            std::string m_Key;
            Span m_Span;
            std::unique_ptr<BindingPattern> m_Sub;
        };
        std::vector<Field> m_Fields;
        size_t m_Arity = 0;
        bool m_Rest = false;
    };
    auto TypedStructPatternFollows() const -> bool
    {
        return Peek().m_Kind == Token::Kind::Word && m_Position + 1 < m_Tokens.size() &&
               (m_Tokens[m_Position + 1].m_Text == "{" || m_Tokens[m_Position + 1].m_Text == "::" ||
                m_Tokens[m_Position + 1].m_Text == "<");
    }
    auto ParseBindingPattern(bool defaultMut) -> BindingPattern;
    auto ParseBindingElement(bool defaultMut) -> BindingPattern;
    static void CollectBindingNames(const BindingPattern& bp, std::vector<std::string>& out);
    auto BuildDestructureInfo(const BindingPattern& bp, bool allowRef) -> std::shared_ptr<Stmt::Destructure>;
    void SplicePatternElements(const std::string& hidden, const BindingPattern& bp, Span endSpan, bool allowRef,
                               std::vector<S>& out, bool recordLocals);
    // R4-4 / L2: `let T { a, b: x, .. } = v;`, `let { a, b } = v;`, `let (a, b) =
    // v;` become the hidden binding `let $dN = v;` plus per-element bindings and
    // `discard $dN;` end.
    auto ParseDestructure(bool semicolon) -> S;
    auto ParseSimpleStatement(bool semicolon = true) -> S;
    // H5.4: a statement starting `@target::` or `@build::feature` /
    // `@build::profile` /
    // `@build::test`.
    auto AtCondition() const -> bool;
    // H5.4b: the condition stack of a variant or match arm (built-in directives
    // -> E0122).
    auto GatedPart(const char* what) -> std::vector<TargetPredicate>;
    auto ParseStatement() -> S;

public:
    Parser(Source& source, const std::vector<Token>& tokens, SyntaxLayout* layout, bool declOnlyBodies = false,
           LanguageMode languageMode = k_DefaultLanguageMode)
        : m_Source(source), m_Tokens(tokens), m_Layout(layout), m_DeclOnlyBodies(declOnlyBodies),
          m_LanguageMode(languageMode)
    {
    }
    auto Stopped() const -> bool
    {
        return m_Stopped;
    }
    auto TakeEmbeds() -> std::vector<Module::EmbedSite>
    {
        return std::move(m_Embeds);
    }
    auto TakeConditionBlocks() -> std::vector<Module::ConditionBlock>
    {
        return std::move(m_ConditionBlocks);
    }
    auto TypeScanTokens() const -> uint64_t
    {
        return m_Scanned;
    }
    auto StatementScanTokens() const -> uint64_t
    {
        return m_StatementScanned;
    }
    auto ParsedTextLiterals() const -> bool
    {
        return m_TextLiterals;
    }
    auto ParsedCTextLiterals() const -> bool
    {
        return m_CTextLiterals;
    }
    // P2 b4 slice 2: the tokens are one fn body `{..}` + End; parses it in the
    // state the file parse had there (parameters in scope, no type parameters).
    // Null unless the body parsed to the end and portably.
    auto ParseLazyBody(const Function& f) -> S;
    auto ParseModule() -> Module;
    void ParseTopLevelItem(Module& m, bool& declarationsStarted);
    void ParseInterfaceMember(Interface& interface);
    // Cohesive top-level declaration parsers (TypeDeclarations.cpp,
    // CallableDeclarations.cpp).
    void ParseConstDeclaration(Module& m, Function& f);
    void ParseTypeOrAssocDeclaration(Module& m, Function& f);
    void ParseEnumDeclaration(Module& m, Function& f, bool linearEnum, bool refEnum);
    void ParseDistinctDeclaration(Module& m, Function& f);
    void ParseCTypeDeclaration(Module& m, Function& f, bool cEnum, bool cOpaque);
    void ParseStructDeclaration(Module& m, Function& f, bool reflectStruct, bool cStruct, bool cUnion, bool refStruct,
                                bool linearStruct);
    void ParseInterfaceDeclaration(Module& m, Function& f, bool unsafeInterface);
    void ParseCAbiPrefix(Function& f, bool& cStorage);
    auto ParseGlobalDeclaration(Module& m, Function& f, size_t declarationStart, bool cStorage) -> bool;
    void ParseConformanceStatement(Module& m, const Function& f);
    void ParseFunctionDeclaration(Module& m, Function& f, bool writtenUnsafe);
    // L3 (D637, D640): `test "name" [panics Pxxxx] { body }` at module scope. The
    // name is one plain string literal without control characters (the runner
    // lists names one per line, D-C226); the expected panic code is `P` + four
    // digits.
    auto ParseTestDeclaration(const Module& m, size_t start, std::vector<TargetPredicate> conditions) -> Function;
    // VG (G1b): `bench "name" (b: &mut test::Bencher) { body }` at module scope.
    auto BenchDeclaration(const Module& m, size_t start, std::vector<TargetPredicate> conditions) -> Function;
    // `<generics>(params): R fails E from p` after a function name.
    // R4b b2 (spec 4): `=> expr;` means exactly `{ return expr; }`, or `{ expr;
    // }` for a plain void (or `never`) result; a `fails` fn returns its Result
    // (`=> ok(v)`, `=> call()`). R4d d2 (spec 11 Closures, stage 1): `fn(a: A): R
    // { .. }` / `fn(a: A): R => e` lifts to a private module fn `$closure<N>`;
    // the expression is a Name of it (a named fn value, so it coerces to `fn(A):
    // R`). Names of enclosing params / locals are recorded for the checker's
    // capture error (captures are d3).
    auto AsyncClosureFollows() const -> bool;
    void FailAsyncGenerator(Span span, const char* message);
    auto ParseClosureInlineHint(size_t& spanStart) -> std::optional<std::string>;
    auto ParseAsyncClosure(const Token& asyncTok, std::string_view inlineHint = {}, size_t spanStart = SIZE_MAX) -> E;
    enum class ShorthandClosureForm
    {
        None,
        SingleParam,
        Parenthesized,
        InvalidHeader
    };
    auto ShorthandClosureKind(const Token& first) const -> ShorthandClosureForm;
    auto ParseShorthandClosure(const Token& first, bool parenthesized, std::string_view inlineHint = {},
                               size_t spanStart = SIZE_MAX) -> E;
    auto ParseClosureLiteral(const Token& t, bool asyncClosure = false, size_t spanStart = SIZE_MAX,
                             std::string_view inlineHint = {}) -> E;
    auto ParseExpressionBody(Function& f, bool closure = false) -> S;
    void ParseSignature(Function& f);
    // `type Name;` (interface) / `type Name = T;` (impl) after `type`.
    auto ParseAssociatedType(bool defined) -> AssociatedType;
    // IS1 A1 (spec 20 `conf_list`): `[unsafe] I<..> {, [unsafe] I<..>}` after
    // `impl` (the caller ate it), on a struct / enum head or a module-scope
    // statement. Interface paths go through type(), so its depth bound covers
    // hostile input; no count cap (D-none).
    void ParseConformanceList(Module& m, const Type& target, Span targetSpan, bool statement,
                              const std::vector<TargetPredicate>& conditions, std::optional<size_t> owner = {},
                              bool ownerEnumeration = false, bool allowDelegation = false);
    // IS1 A1: at a `<` after a receiver segment, true when its matching `>` is
    // followed by `.`
    // (`fn Vec3.Mul<f32>.mul`), false for a method's own generics (`fn
    // Pair.m<C>(..)`). A linear token scan that stops at the first token no
    // type-argument list holds.
    auto QualifierFollows() const -> bool;
    // IS1 A8 (D727): `fn Holder<T>.I<A>.m` / `type Holder<T>.I<A>.Name` write
    // owner args the member takes implicitly (D476). Bounded lookahead (depth <=
    // 64, stops at `;` `{` `}` `(`
    // `=` or the end): a balanced `<..>` followed by `.` is skipped and recorded;
    // the checker rejects it (E0419) naming the owner's declaration. Anything
    // else is left to the caller. R5c.1 (D-R5c.11): whether the owner args
    // skipped from `from` (at `<`) to `pos` bound a parameter (`<T: B>`, a `:` at
    // depth 1): a bounded member head, not E0419's case. D1071: whether tokens
    // [from, pos) are `<A, B>`, names only (a bare re-spell).
    auto ParseBareOwnerParams(size_t from, std::vector<std::string>& names) const -> bool;
    auto BoundedOwnerArgs(size_t from) const -> bool;
    auto SkipOwnerArgs() -> std::optional<Span>;
    // The written text of tokens [from, pos) (`.I<A, B>.m`), for E0419's
    // suggestion: one space wherever the source has a gap (whitespace / comments
    // / newlines) or after ',' (`[u8; 4]`).
    auto WrittenTokens(size_t from) const -> std::string;
    void RecordOwnerArgs(Module& m, std::optional<Span> args, const std::string& keyword, const std::string& owner,
                         size_t tailStart);
    // IS1 A1 (spec 20 `receiver`): after a receiver path, `. [iface_ref .] name`.
    // The qualifier is `I`, `m::I` or `I<A>`; without one the first segment is
    // the member name.
    struct ReceiverTail
    {
        std::optional<Type> m_Qualifier;
        Token m_Name;
    };
    auto ParseReceiverTail() -> ReceiverTail;
    void Expect(Pending::Kind kind, const std::string& name)
    {
        m_Pending.m_Kind = kind;
        m_Pending.m_Name = name;
    }
    // After a declaration-level resync: a function whose signature parsed stays,
    // its body partial; any other named declaration leaves a poisoned placeholder
    // (D227).
    void KeepFailed(Module& m);
};

} // namespace Agni::SyntaxInternal
