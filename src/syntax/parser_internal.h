#ifndef AGNI_SRC_SYNTAX_PARSER_INTERNAL_H_
#define AGNI_SRC_SYNTAX_PARSER_INTERNAL_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/depth_limits.h"
#include "diagnostics/diagnostic.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/type.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/identifier.h"
#include "syntax/layout.h"
#include "syntax/lexer_internal.h"
#include "syntax/parser.h"
#include "syntax/token.h"

namespace crux::syntax_internal {

// One parser borrows a source, its immutable tokens and optional formatter
// layout for a single parse. Nested interpolation parsers share the scan cache.
// The module retains the arena. No parser state escapes into the resulting AST.
class Parser {
    Source& s;
    const std::vector<Token>& ts;
    SyntaxLayout* layout;
    void mark(const Token& token, SyntaxLayout::Role role) {
        if (layout) {
            layout->mark(token.span.start, role);
        }
    }
    void mark_previous(SyntaxLayout::Role role) {
        mark(ts[pos - 1], role);
    }
    size_t pos = 0;
    // R4c c5 slice 2 (D475): the type parameters of the fn being parsed (signature + body), so
    // `T.Name` parses as an associated type path (any other `X.Y` type stays E0003).
    std::vector<std::string> type_parameter_names;
    // RF2.d.2 (F-030): each generic struct / enum of this file -> its parameter names, so a
    // method `fn Owner.m` (whose params are the owner's, D476) parses `B.Assoc` projections.
    // One token scan, on first need; a declaration after the method counts too.
    std::optional<std::map<std::string, std::vector<std::string>>> owner_generic_names;
    const std::vector<std::string>* owner_params(const std::string& owner);
    // R4d d3 slice 7 (D755): the generics of the fn whose body is being parsed; a closure
    // literal whose tokens name one inherits them all (it is generic over them).
    std::vector<GenericParam> enclosing_generics;
    // R4d d2: closure literals lifted to module fns (appended after the module's own fns), and
    // the parameter / `let` names of the enclosing bodies (a closure naming one is a capture).
    std::vector<Function> closures;
    std::vector<std::string> local_names;
    size_t closure_count = 0;
    // L1: numbers the hidden locals of each range `for` (`$i1`, `$end1`, `$s1`).
    size_t hidden_loops = 0;
    size_t hidden_destructures = 0;
    // R4-4: statements a destructuring `let` adds after itself; block() splices them in.
    std::vector<S> spliced;
    // D1107: inside an `if` expression arm block, a last expression statement without `;`
    // (`{ let t = f(); t + 1 }`) is the arm's value. if_arm sets `tail_allowed` around each of
    // its direct statements (block() clears it for nested blocks); simple() / stmt() set
    // `tail_found` when they took such a tail.
    bool tail_allowed = false;
    bool tail_found = false;
    // L1 slice 5 (D628): a range value names `std::ops::Range` / `RangeInclusive` through a
    // hidden import (`$Range` / `$RangeInclusive`), added once per module that writes one.
    bool range_value_used = false;
    bool inclusive_range_used = false;
    bool text_literals = false;     // D780: a StringView text literal was parsed
    bool c_text_literals = false;   // SA.5: a `c"..."` / `w"..."` literal was parsed
    bool layout_query_used = false; // L7.12: `size_of`/`align_of`/`offset_of` without import
    // Parsing the type after `as`: a `*` there is multiplication, not a pointer suffix (D591).
    bool in_cast_type = false;
    // L4: the `@build::embed` literals made so far, in source order (Module::embeds).
    std::vector<Module::EmbedSite> embeds;
    // H5.4: conditional block statements, inner first (Module::condition_blocks).
    std::vector<Module::ConditionBlock> condition_blocks;
    // Recovery from token `origin` discards every node made at or after it.
    void drop_embeds(size_t origin);
    // L4 (history.md#core-ergonomics section 4, D641, D-C217): `@build::embed("path")` ->
    // `Slice<u8>`,
    // `@build::embed_text("path")` -> `StringView`, `@build::embed_dir("path")` ->
    // `Slice<(StringView, Slice<u8>)>`, after `@` (taken). The only built-in directives allowed in
    // expression position; the loader reads the file / directory (load_program).
    E embedding(const Token& at_sign);
    struct CastTypeScope {
        Parser& p;
        bool outer;
        CastTypeScope(Parser& p, bool value) : p(p), outer(p.in_cast_type) {
            p.in_cast_type = value;
        }
        ~CastTypeScope() {
            p.in_cast_type = outer;
        }
        CastTypeScope(const CastTypeScope&) = delete;
        CastTypeScope& operator=(const CastTypeScope&) = delete;
    };
    // The last type_head ended in its own spelled `const T*` (not a parenthesized one): `?`
    // right after it is ambiguous, spec grammar notes ask for `(const T*)?`.
    bool spelled_const_pointer = false;
    // Statement-level resyncs so far: a function body that needed one is marked partial (D227).
    size_t resyncs = 0;
    // Parser and module state a body parse may change: a body that changes none of it (and
    // holds no token a file-wide scan reads) parses alone exactly as inside its file.
    struct BodyMark {
        size_t pos, closures, closure_count, hidden_loops, hidden_destructures, embeds, conditions,
            resyncs, diagnostics, warnings;
        bool flags[5];
    };
    BodyMark body_mark() const;
    void restore_body_mark(const BodyMark& mark);
    bool body_unchanged(const BodyMark& mark) const;
    // A fn whose body may be lazy: free, non-generic, synchronous, no member / test / main /
    // foreign ABI (the checker rewrites member bodies before checking them, `Self`).
    static bool portable_signature(const Function& f);
    bool at_lazy_body() const {
        return peek().kind == Token::Symbol && peek().text == lazy_body_text;
    }
    bool decl_only_bodies = false;
    // L5.3: non-generic, non-const, synchronous fn/method bodies in declaration-only std
    // loading can skip block parsing (`lazy_body` keeps the balanced `{..}` span).
    bool decl_only_skippable(const Function& f) const;
    bool body_module_side_effects_clear(const BodyMark& mark) const;
    bool try_skip_decl_only_body(Function& f);
    // The declaration being parsed, from its name on: when it fails, a poisoned placeholder keeps
    // the name, so uses stay silent instead of reporting an unknown name (R3b.2, D227).
    struct Pending {
        enum class Kind {
            None,
            Function,
            Constant,
            Alias,
            Structure,
            Enumeration
        } kind = Kind::None;
        std::string name;
        size_t start = 0;
        bool visible = false;
        std::vector<TargetPredicate> conditions;
    } pending;
    // H3.1a: the current `@` stack's non-target directives until a declaration attaches them.
    std::vector<BuiltinAnnotation> builtins;
    std::vector<UserAnnotation> user_annotations;
    std::set<std::string> import_aliases;
    // A function whose signature parsed and whose body then failed at declaration level.
    std::optional<Function> partial;
    std::optional<Token> type_remainder;
    size_t depth = 0;
    // Interpolated literal scans this parse and its hole parsers share (made on first use).
    std::shared_ptr<InterpolationScans> scans;
    // Recursion guards derived from this thread's stack (base/depth_limits.h). Later passes recurse once
    // per syntax level too, so these also bound the checker, borrow analysis and lowering.
    const DepthLimits limits = GetDepthLimits();
    struct Guard {
        Parser& p;
        explicit Guard(Parser& p) : p(p) {
            if (++p.depth > p.limits.nesting) {
                p.s.fail("E0002",
                         "nesting exceeds the compiler's stack-derived limit of " +
                             std::to_string(p.limits.nesting) + " levels",
                         p.peek().span);
            }
        }
        ~Guard() {
            --p.depth;
        }
    };
    const Token& peek() const {
        return type_remainder ? *type_remainder : ts[pos];
    }
    Token take() {
        auto t = peek();
        if (t.kind != Token::End) {
            if (layout) {
                layout->tokens.push_back(t);
            }
            type_remainder.reset();
            ++pos;
        }
        return t;
    }
    bool at(const std::string& x) const {
        return peek().text == x;
    }
    bool eat(const std::string& x) {
        if (!at(x)) {
            return false;
        }
        take();
        return true;
    }
    // D595: after `&`, `raw` starts a raw address when an operand follows it (`mut`, a word
    // other than a keyword that cannot start an operand, a literal or `*`); `&raw`, `&raw.f`,
    // `&raw(x)`, `&raw as T`, `&raw else` borrow a name `raw`.
    bool raw_address_follows() const;
    // `std_only` (top level) receives the written `pub(pkg)` and `package` whether it was
    // package-scoped; a struct field passes only `package`.
    bool visibility(std::optional<Span>* std_only = nullptr, bool* package = nullptr);
    // D939: names a `pub(std)` declaration adds to the module (every collection a top-level
    // declaration lands in), recorded when the declaration's parse ends (any exit path).
    struct StdOnlyNames {
        Module& m;
        std::optional<Span> written;
        bool package = false; // D1106: `written` is a `pub(pkg)`
        size_t sizes[7];
        explicit StdOnlyNames(Module& module)
            : m(module),
              sizes{module.functions.size(),  module.constants.size(),    module.aliases.size(),
                    module.structures.size(), module.enumerations.size(), module.globals.size(),
                    module.interfaces.size()} {}
        StdOnlyNames(const StdOnlyNames&) = delete;
        StdOnlyNames& operator=(const StdOnlyNames&) = delete;
        template <class T> void add(const std::vector<T>& items, size_t from) {
            for (size_t k = from; k < items.size(); ++k) {
                Module::list(package ? m.pkg_only : m.std_only, items[k].name, *written);
            }
        }
        // Runs on every exit of the declaration branch (many `continue`s); only bad_alloc can
        // escape, which ends the compile anyway.
        // NOLINTNEXTLINE(bugprone-exception-escape)
        ~StdOnlyNames() {
            if (!written) {
                return;
            }
            add(m.functions, sizes[0]);
            add(m.constants, sizes[1]);
            add(m.aliases, sizes[2]);
            add(m.structures, sizes[3]);
            add(m.enumerations, sizes[4]);
            add(m.globals, sizes[5]);
            add(m.interfaces, sizes[6]);
        }
    };
    // c2 slice 4: a failed member of the interface / impl block opened at token `open` resyncs
    // to the next member (`fn`, `pub`, `type` between members) or the block's `}`, so later
    // members still parse in the block (Self in scope) instead of as top-level declarations.
    void recover_member(size_t open, size_t member_start);
    // IS1 A1: true at `Word {:: Word} [<..>] impl` (spec 20 `conformance_stmt` head). The
    // statement branch and recovery both use it, so `u32 impl Hash;`, `Vec<i32> impl I;` and
    // `m::T impl I;` resync at their target (not at `impl`, the legacy block keyword), and a
    // `later` word such as `c fn` keeps its E0901. Linear token scan, no recursion.
    //
    // IS1 phase-end security review: recover() asks at every skipped token, so a fresh scan per
    // token was quadratic (`a<a<a<..`, `a::a::..`, `; a<[ ; a<[ ..`: 4 KB took 0.44 s). Each
    // path end and each `<` group's close is now computed once per parse (memo below), so all
    // calls together stay linear in the token count.
    bool conformance_statement_start() const;
    // H4.1b: a statement head `Name<.. P: B ..>` or `m::Name<.. P: B ..>` (a `:` right after a word
    // inside the group).
    bool bounded_statement_head() const;
    bool statement_word(size_t k) const {
        return k < ts.size() && ts[k].kind == Token::Word && !reserved_word(ts[k].text);
    }
    // Tokens the statement-head scans visited (AGNI_INTERNAL_TYPE_SCAN hook, `statement-scan`).
    mutable uint64_t statement_scanned = 0;
    // Index after the path `Word {:: Word}` starting at word k; memoized per chain.
    mutable std::vector<size_t> path_ends;
    size_t path_end(size_t k) const;
    // The `<` group opened at token q: (index of the `>`-run token that closes it, levels that
    // run closes beyond this group), or close -1 when a terminator / unbalanced bracket / End
    // comes first. Balanced `(..)` / `[..]` inside the args (`Vec<(A, B)>`, `Holder<[u8; 4]>`);
    // `;` only directly inside `[..]`; `<` / `>` inside brackets are not angles. Every nested
    // group (angle or bracket) is a frame on an explicit stack (any depth, no recursion) and its
    // outcome depends only on the tokens after its opener, so it is memoized (close index or
    // -1) and a later scan jumps over it: each token is scanned directly by at most one angle
    // group and one bracket group. Angle frames sit below bracket frames (a `<` inside
    // brackets opens no frame of this scan; asked on its own it starts a fresh one).
    struct AngleClose {
        long long close = -2; // -2 = not computed yet
        long long rem = 0;
    };
    mutable std::vector<AngleClose> angle_closes; // per opener token: `<`, `(` or `[`
    AngleClose angle_group(size_t q0) const;
    void recover(size_t origin, bool declaration);
    // AX (D-C250): a diagnostic plus a note naming the Agni form of another language's spelling.
    [[noreturn]] void fail_note(const char* code, std::string message, Span span,
                                const char* note) {
        Diagnostic diagnostic{code, std::move(message), span, s.locate(span)};
        diagnostic.related.push_back({s.locate(span), note});
        s.fail(std::move(diagnostic));
    }
    // AX (D-C250): the note for a token other languages put where Agni expected `x`, or null.
    const char* foreign_token_note(const std::string& x) const;
    Token need(const std::string& x) {
        if (!at(x)) {
            std::string message = "expected '" + x + "', found '" + peek().text + "'";
            if (const char* note = foreign_token_note(x)) {
                fail_note("E0003", std::move(message), peek().span, note);
            }
            s.fail("E0003", std::move(message), peek().span);
        }
        return take();
    }
    void validate_identifier(const Token& token);
    Token identifier() {
        validate_identifier(peek());
        return take();
    }
    // D678: a member after `.` may be the keyword `new` (`Uninit<T>.new()`, `fn Uninit.new`):
    // `new X` is prefix-only, so `.new` is never a heap allocation.
    Token member_name() {
        if (peek().kind == Token::Word && peek().text == "new") {
            return take();
        }
        return identifier();
    }
    // H3.1a: an unsuffixed integer literal (`16`, `0x10`, `1_024`); nullopt otherwise.
    static std::optional<unsigned long long> literal_number(const std::string& text);
    static std::string directive_name(const BuiltinAnnotation& a);
    // H3.1a: `@ns::name[(arg)]` of a reserved non-target namespace against the registry.
    // One literal argument at most (every schema takes <= 1), so no nesting reaches here.
    void builtin_annotation(const Token& start, const Token& space, bool bare_deprecated = false);
    // UA.1: `@module::Type [{ ... }]` in annotation position (initializer evaluated at compile
    // time).
    void user_annotation(const Token& start, const Token& first);
    void attach_user_annotations(std::vector<UserAnnotation>& into) {
        into = std::move(user_annotations);
        user_annotations.clear();
    }
    // H3.1a: hand the stack's directives to a declaration of kind `target`, or E0801.
    void attach_builtins(std::vector<BuiltinAnnotation>& into, unsigned target);
    // Directives left when the next declaration starts: their declaration kind took none.
    void refuse_unattached();
    bool user_annotation_attachable() const;
    // Whether the declaration after an `@` stack can take built-in directives: `[pub] struct`,
    // `[pub] let` / `var`. Any other kind refuses the stack before it parses (E0801).
    bool directive_attachable() const;
    // A struct field's `@` stack: `@target` stays top-level only (E0122). H3.4a: a field of a
    // `@layout::gpu` record also takes `@layout::vec` (GpuField); elsewhere it is E0801.
    // H9.2b: a `c struct` field also takes `@link::name` (CField).
    std::vector<BuiltinAnnotation>
    field_builtins(bool gpu_record = false, bool c_record = false, bool allow_user = true,
                   std::vector<UserAnnotation>* field_users = nullptr);
    std::vector<UserAnnotation> variant_field_annotations();
    bool is_at_import_c_at(size_t idx) const {
        return idx + 1 < ts.size() && ts[idx].text == "@" && ts[idx + 1].text == "import_c";
    }
    bool is_const_import_c_at(size_t idx) const {
        return idx + 4 < ts.size() && ts[idx].text == "const" && ts[idx + 1].kind == Token::Word &&
               ts[idx + 2].text == "=" && ts[idx + 3].text == "@" && ts[idx + 4].text == "import_c";
    }
    static bool valid_c_header_spec(std::string_view raw);
    std::string parse_c_header_spec(Token& out_tok);
    std::string derive_c_import_alias(std::string_view raw_spec, Span span);
    void push_c_import(Module& m, std::string alias, std::string header_spec, Span span,
                       std::vector<TargetPredicate> conditions, bool public_import);
    std::vector<TargetPredicate> target_annotations();
    // H5.1: one condition after `@target::` or inside a combinator: a leaf `os("linux")`,
    // `build::feature("x")` (qualified inside combinators, D-H5.1), or `any` / `all` / `not`
    // of nested conditions.
    TargetPredicate condition_term(const Token& start);
    // `predicate("value")` after its name; `name_span` = the predicate name for E0120.
    TargetPredicate condition_leaf(const Token& start, const std::string& predicate,
                                   std::optional<Span> name_span = std::nullopt);
    std::string path(size_t* qualifiers = nullptr);
    // D1104: one import item, flat (`a::b::X as Y`) or grouped (`a::{X, b::{Y, Z as W}}`),
    // appended to `out` as the flat imports it means (parse-time desugar: the resolver only
    // sees flat imports). `prefix` = the dotted path written before this item's group.
    // Returns true when the item held a group.
    struct ImportItem {
        std::string path, alias;
        Span span;
    };
    bool import_tree(const std::string& prefix, std::vector<ImportItem>& out);
    // A declaration or callable whose ungrouped result is itself a callback
    // owns the trailing 'fails'. Parentheses and other delimiters start fresh.
    enum class FailsOwner { Callable, Enclosing };
    Type type_head(FailsOwner owner);
    void close_angle() {
        // In a type, consume one closing angle even when the lexer formed >= or >>.
        if (peek().text.size() > 1 && peek().text.starts_with('>')) {
            split_first(SyntaxLayout::AngleClose);
        } else {
            mark(need(">"), SyntaxLayout::AngleClose);
        }
    }
    // Consume the first character of a multi-character token (`>>`, `>=`, `*=`) in a type; the
    // rest stays as the next token.
    void split_first(SyntaxLayout::Role role) {
        auto remainder = peek();
        if (layout) {
            auto first = remainder;
            first.text = remainder.text.substr(0, 1);
            first.span.end = first.span.start + 1;
            layout->tokens.push_back(first);
            mark(first, role);
        }
        remainder.text.erase(0, 1);
        ++remainder.span.start;
        type_remainder = std::move(remainder);
    }
    // `<A, B>` after a type or expression name (R4c c1, D559): each argument is a type, or an
    // integer / char literal (optionally negated) for a `const` parameter. Richer constant
    // arguments arrive with const generics (c6).
    std::shared_ptr<const TypeArguments> type_arguments();
    static bool fn_interface_name(std::string_view word) {
        return word == "Fn" || word == "FnMut" || word == "FnOnce";
    }
    // `<T: A + B, const N: usize>` after a declaration name (R4c c1, D114).
    std::vector<GenericParam> generic_params();
    // Spec section 11 expression rule (D560): after a name, `<` opens a type-argument list when
    // the tokens up to its matching `>` can form one and that `>` is followed by `(`, `.`, `::`
    // or `{`; otherwise it is less-than. A token scan (stops at the first token no type argument
    // holds), so no backtracking parse. One scan decides every `<` it passes (each candidate
    // keeps its own depth / paren base on a deque) and memoizes them, so `a < b, c < d, ...`
    // costs linear work, not one scan per `<` (c1 review: was quadratic).
    bool type_arguments_follow() const;
    // Verdicts per `<` token index: 0 unknown, 1 type arguments, 2 less-than.
    mutable std::vector<int8_t> verdicts;
    // Tokens the scans visited (AGNI_INTERNAL_TYPE_SCAN test hook in parse()).
    mutable uint64_t scanned = 0;
    void scan_type_arguments(size_t from) const;
    // H6.1 (spec 15): the ABI name after `extern` / `export` (`C`, `sysv64`, `win64`, `efiapi`,
    // `vectorcall`); whether the target supports it is the checker's call (E0608 there too).
    Abi abi_word(const std::string& keyword, const Token& word);
    Type callable_result(FailsOwner owner);
    Type type_atom(FailsOwner owner);
    Type type(FailsOwner owner = FailsOwner::Callable);
    // A prefix operator's operand (`*` `&` `-` `!` `~` `move` `try` `await` `&raw`): postfix
    // calls / members / indexing only (13), so `as` (12) applies to the whole prefix expression:
    // `*p as u64` = `(*p) as u64` (spec 20 `cast_expr = unary_expression "as" type`; CX-463).
    static constexpr int prefix_operand = 13;
    static int precedence(const std::string& op);
    void tree_limit(Expr& e) {
        // A call through a dotted name keeps its segments' depth (see the name fold in
        // postfix parsing).
        e.tree_depth =
            e.kind == Expr::Call ? 1 + static_cast<size_t>(std::ranges::count(e.text, '.')) : 1;
        for (const auto& arg : e.args) {
            e.tree_depth = std::max(e.tree_depth, arg->tree_depth + 1);
        }
        if (e.count) {
            e.tree_depth = std::max(e.tree_depth, e.count->tree_depth + 1);
        }
        for (const auto& arm : e.arms) {
            if (arm->expr) {
                e.tree_depth = std::max(e.tree_depth, arm->expr->tree_depth + 1);
            }
        }
        if (e.tree_depth > limits.expression) {
            s.fail("E0002",
                   "expression tree depth exceeds the compiler's stack-derived limit of " +
                       std::to_string(limits.expression),
                   e.span);
        }
    }
    void initializer(Expr& e);
    static E synthetic(Expr::Kind kind, std::string text, Span span);
    static S hidden_binding(std::string_view name, bool mutable_binding, E value, Span span);
    static bool literal_bound(const Expr& e) {
        if (e.kind == Expr::Unary && e.text == "-") {
            return literal_bound(*e.args[0]);
        }
        return e.kind == Expr::Integer && e.literal == Expr::Literal::Number;
    }
    // L1 (history.md#core-ergonomics section 1, D627-D631): `for (x in a..b)` / `a..=b` and
    // `for (x in xs)` over an array or view. `loop` has consumed `for (`. A parser rewrite to a
    // counting `for` inside a Block (`range_for`), so the checker, borrow checker and lowering
    // see an ordinary index loop:
    //   range: `{ let $endN = b; var $iN = a; for (; $iN < $endN; $iN += 1) { let x = $iN; .. } }`
    //          (a literal start binds after the end, so it takes the end's type; the checker
    //          types the second hidden binding as the first, D-C264)
    //   view:  `{ let $sN = &xs[..]; var $iN: usize = 0; for (; $iN < $sN.len(); $iN += 1)
    //          { let x = &$sN[$iN]; .. } }` (the view holds the loan on xs for the whole loop)
    bool for_in_pattern_follows() const;
    S range_for(S loop);
    // `if let NAME = optional` (not a pattern): a plain word followed by `=`. Literal words
    // (`true` / `false` / `null`) are never a binding name: they take the pattern path, which
    // rejects them as patterns (E0003).
    bool let_name_form();
    // L1 (D-C221): `while let PATTERN = v { body }` is `while (true) { if let PATTERN = v { body }
    // else { break; } }` (the `if let` either form), so it keeps every `if let` / match rule and
    // `continue` re-tests the scrutinee. `loop` has consumed `while`.
    S while_let(S loop);
    // A match value pattern bound: an integer or char / byte literal, optionally negated.
    // L8 (D-C221): `if let PATTERN = value { A } else { B }` with any match pattern is the
    // statement `match value { PATTERN => { A } _ => { B } }`, so it keeps every match rule
    // (bindings, exhaustiveness-free catch-all, borrow narrowing). `if let name = optional`
    // stays Stmt::IfLet. `st` has consumed `if let`.
    S if_let_pattern(S st);
    // D1107: an `if` expression arm `{ statements.. value }`: the last statement, an expression
    // without `;`, is the arm's value (arm.expr); the statements before it stay arm.body, a
    // Block (absent when the arm is just `{ value }`). An arm without a value keeps its body
    // only, which must leave (`return` / panic) like a value match's block arm (D1068). Inside
    // the arm, `if` not followed by `(` / `let` starts a nested `if` expression.
    void if_arm(MatchArm& arm);
    // D1107: `if c { a } else { b }` in expression position (`t` = the taken `if`) is the value
    // match `Expr::Match` with text "if": args = {c}, arms = {then, else (wildcard)}; the checker
    // types c as bool and dispatches on it. `else if` nests another such expression as the else
    // arm's value; `if let PATTERN = v { a } else { b }` is text "if let" with the pattern arm
    // (the `if let` statement's D-C221 form). `else` is required: the expression needs a value
    // either way.
    E if_expression(const Token& t);
    // `ok(` / `err(`: the positional result variant form (a bare `ok` stays an identifier).
    bool result_pattern_follows() const {
        return (at("ok") || at("err")) && pos + 1 < ts.size() && ts[pos + 1].text == "(";
    }
    bool sub_pattern_follows() const {
        return at("(") || at("{") || typed_struct_pattern_follows() || at("true") || at("false") ||
               at("-") || peek().kind == Token::Number || peek().kind == Token::Char || at(".") ||
               result_pattern_follows();
    }
    std::vector<MatchValuePattern> parse_value_patterns();
    std::shared_ptr<MatchPattern> parse_match_pattern(std::vector<std::string>& out_bindings);
    // One match arm's pattern (shared by `match` and the `if let` pattern form, D-C221).
    template <typename Target> void parse_variant_arm_pattern(Target& out);
    static std::vector<std::string> sorted_binding_names(const std::vector<std::string>& raw,
                                                         bool& has_duplicate);
    void match_pattern(MatchArm& arm);
    E pattern_literal();
    // `{{` / `}}` -> one brace in an interpolated text segment; escapes stay for decode_text.
    static std::string collapse_braces(std::string_view text, bool escapes);
    // `$"..."` / `$"""..."""` (history.md#string-format F0): a left-nested `+` chain of text
    // segments and hole expressions marked `interpolation`. The checker folds it to one static
    // literal when every hole is constant text (D607) and refuses runtime holes (D600).
    E interpolated(const Token& t);
    E expr(int lowest = 1, bool named_initializer = true, bool statement_match = false);
    S block();
    // L1 slice 5 (D628, D-C268): `a..b` / `a..=b` as a value (a binding / assignment value or
    // a `return`) is the initializer `$Range{start: a, end: b}` of std::ops::Range<T> (T from
    // the bounds). `for` heads and `xs[a..b]` keep their own forms.
    E value_expr();
    // R4-4: `let T {` / `let a::T {` / `let T<A> {` / L2.1 `let (` / L2.2 `let {` starts a
    // destructuring `let`.
    bool destructure_follows() const;
    struct BindingPattern {
        enum class Kind { Name, Wildcard, Tuple, Struct };
        Kind kind = Kind::Name;
        Span span;
        std::string name;
        bool mut = false;
        std::optional<Type> struct_type;
        struct Field {
            std::string key;
            Span span;
            std::unique_ptr<BindingPattern> sub;
        };
        std::vector<Field> fields;
        size_t arity = 0;
        bool rest = false;
    };
    bool typed_struct_pattern_follows() const {
        return peek().kind == Token::Word && pos + 1 < ts.size() &&
               (ts[pos + 1].text == "{" || ts[pos + 1].text == "::" || ts[pos + 1].text == "<");
    }
    BindingPattern parse_binding_pattern(bool default_mut);
    BindingPattern parse_binding_element(bool default_mut);
    static void collect_binding_names(const BindingPattern& bp, std::vector<std::string>& out);
    std::shared_ptr<Stmt::Destructure> build_destructure_info(const BindingPattern& bp,
                                                              bool allow_ref);
    void splice_pattern_elements(const std::string& hidden, const BindingPattern& bp, Span end_span,
                                 bool allow_ref, std::vector<S>& out, bool record_locals);
    // R4-4 / L2: `let T { a, b: x, .. } = v;`, `let { a, b } = v;`, `let (a, b) = v;`
    // become the hidden binding `let $dN = v;` plus per-element bindings and `discard $dN;` end.
    S destructure(bool semicolon);
    S simple(bool semicolon = true);
    // H5.4: a statement starting `@target::` or `@build::feature` / `@build::profile` /
    // `@build::test`.
    bool at_condition() const;
    // H5.4b: the condition stack of a variant or match arm (built-in directives -> E0122).
    std::vector<TargetPredicate> gated_part(const char* what);
    S stmt();

  public:
    Parser(Source& s, const std::vector<Token>& ts, SyntaxLayout* layout,
           bool decl_only_bodies = false)
        : s(s), ts(ts), layout(layout), decl_only_bodies(decl_only_bodies) {}
    std::vector<Module::EmbedSite> take_embeds() {
        return std::move(embeds);
    }
    std::vector<Module::ConditionBlock> take_condition_blocks() {
        return std::move(condition_blocks);
    }
    uint64_t type_scan_tokens() const {
        return scanned;
    }
    uint64_t statement_scan_tokens() const {
        return statement_scanned;
    }
    bool parsed_text_literals() const {
        return text_literals;
    }
    bool parsed_c_text_literals() const {
        return c_text_literals;
    }
    // P2 b4 slice 2: the tokens are one fn body `{..}` + End; parses it in the state the file
    // parse had there (parameters in scope, no type parameters). Null unless the body parsed
    // to the end and portably.
    S lazy_body(const Function& f);
    Module module();
    // L3 (D637, D640): `test "name" [panics Pxxxx] { body }` at module scope. The name is one
    // plain string literal without control characters (the runner lists names one per line,
    // D-C226); the expected panic code is `P` + four digits.
    Function test_declaration(const Module& m, size_t start,
                              std::vector<TargetPredicate> conditions);
    // VG (G1b): `bench "name" (b: &mut test::Bencher) { body }` at module scope.
    Function bench_declaration(const Module& m, size_t start,
                               std::vector<TargetPredicate> conditions);
    // `<generics>(params): R fails E from p` after a function name.
    // R4b b2 (spec 4): `=> expr;` means exactly `{ return expr; }`, or `{ expr; }` for a plain
    // void (or `never`) result; a `fails` fn returns its Result (`=> ok(v)`, `=> call()`).
    // R4d d2 (spec 11 Closures, stage 1): `fn(a: A): R { .. }` / `fn(a: A): R => e` lifts to a
    // private module fn `$closure<N>`; the expression is a Name of it (a named fn value, so it
    // coerces to `fn(A): R`). Names of enclosing params / locals are recorded for the checker's
    // capture error (captures are d3).
    bool async_closure_follows() const;
    [[noreturn]] void fail_async_generator(Span span, const char* message);
    E parse_async_closure(const Token& async_tok);
    E closure_literal(const Token& t, bool async_closure = false, size_t span_start = SIZE_MAX);
    S expression_body(Function& f, bool closure = false);
    void signature(Function& f);
    // `type Name;` (interface) / `type Name = T;` (impl) after `type`.
    AssociatedType associated_type(bool defined);
    // IS1 A1 (spec 20 `conf_list`): `[unsafe] I<..> {, [unsafe] I<..>}` after `impl` (the
    // caller ate it), on a struct / enum head or a module-scope statement. Interface paths go
    // through type(), so its depth bound covers hostile input; no count cap (D-none).
    void conformance_list(Module& m, const Type& target, Span target_span, bool statement,
                          const std::vector<TargetPredicate>& conditions,
                          std::optional<size_t> owner = {}, bool owner_enumeration = false);
    // IS1 A1: at a `<` after a receiver segment, true when its matching `>` is followed by `.`
    // (`fn Vec3.Mul<f32>.mul`), false for a method's own generics (`fn Pair.m<C>(..)`). A
    // linear token scan that stops at the first token no type-argument list holds.
    bool qualifier_follows() const;
    // IS1 A8 (D727): `fn Holder<T>.I<A>.m` / `type Holder<T>.I<A>.Name` write owner args the
    // member takes implicitly (D476). Bounded lookahead (depth <= 64, stops at `;` `{` `}` `(`
    // `=` or the end): a balanced `<..>` followed by `.` is skipped and recorded; the checker
    // rejects it (E0419) naming the owner's declaration. Anything else is left to the caller.
    // R5c.1 (D-R5c.11): whether the owner args skipped from `from` (at `<`) to `pos` bound a
    // parameter (`<T: B>`, a `:` at depth 1): a bounded member head, not E0419's case.
    // D1071: whether tokens [from, pos) are `<A, B>`, names only (a bare re-spell).
    bool bare_owner_params(size_t from, std::vector<std::string>& names) const;
    bool bounded_owner_args(size_t from) const;
    std::optional<Span> skip_owner_args();
    // The written text of tokens [from, pos) (`.I<A, B>.m`), for E0419's suggestion: one space
    // wherever the source has a gap (whitespace / comments / newlines) or after ',' (`[u8; 4]`).
    std::string written_tokens(size_t from) const;
    void record_owner_args(Module& m, std::optional<Span> args, const std::string& keyword,
                           const std::string& owner, size_t tail_start);
    // IS1 A1 (spec 20 `receiver`): after a receiver path, `. [iface_ref .] name`. The qualifier
    // is `I`, `m::I` or `I<A>`; without one the first segment is the member name.
    struct ReceiverTail {
        std::optional<Type> qualifier;
        Token name;
    };
    ReceiverTail receiver_tail();
    void expect(Pending::Kind kind, const std::string& name) {
        pending.kind = kind;
        pending.name = name;
    }
    // After a declaration-level resync: a function whose signature parsed stays, its body
    // partial; any other named declaration leaves a poisoned placeholder (D227).
    void keep_failed(Module& m);
};

} // namespace crux::syntax_internal

#endif  // AGNI_SRC_SYNTAX_PARSER_INTERNAL_H_
