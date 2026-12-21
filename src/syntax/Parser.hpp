#pragma once

#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "diagnostics/ScanReport.hpp"
#include "model/Ast.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "source/Span.hpp"
#include "syntax/Token.hpp"

namespace Agni
{

struct Source;
struct SyntaxLayout;
struct Function;
struct Trivia;

// Both pointers are borrowed for the duration of one parse. A null stream
// disables scan reporting even in an instrumented process.
struct ParseOptions
{
    SyntaxLayout* m_Layout = nullptr;
    std::ostream* m_ScanReport = DefaultScanReport();
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
};
[[nodiscard]]
auto TryParse(Source& source, const std::vector<Token>& tokens, Module& out, ParseOptions options = {}) -> bool;
auto Parse(Source& source, const std::vector<Token>& tokens, ParseOptions options = {}) -> Module;
// Validate UTF-8/size, lex (optionally collecting trivia), and parse. Returns
// false if any stage stops with Stop; diagnostics remain on `source`.
auto TryValidateLexParse(Source& source, std::vector<Trivia>* trivia, ParseOptions options, Module& out) noexcept
    -> bool;
// Parse declarations and retain body spans for eligible free functions.
[[nodiscard]]
auto TryParseDeclOnly(Source& source, const std::vector<Token>& tokens, Module& out, ParseOptions options = {}) -> bool;
auto ParseDeclOnly(Source& source, const std::vector<Token>& tokens, ParseOptions options = {}) -> Module;
// HX1.4 (L627): makes a counting `a..=b` loop stop at `b` without stepping past
// it (`b` = the type's max overflowed the step). `loop` = `for (; c <= e; c +=
// 1)`; it becomes `for (; flag && c <= e; if (c < e) { c += 1; } else { flag =
// false; })` and the `var flag = true;` binding to place before the loop is
// returned.
auto InclusiveRangeStep(Stmt& loop, const std::function<E(Span)>& counter, const std::function<E(Span)>& end,
                        const std::string& flag, Span head) -> S;

// The tokens of `source` with each span of `skips` (sorted, disjoint, each a
// `{..}`) replaced by one kLazyBodyText token; nothing when a span is out of
// order or bounds or does not end the tokens before it exactly (a comment or
// literal across its start).
inline constexpr std::string_view k_LazyBodyText = "\x01{..}";
auto LexSkipping(Source& source, const std::vector<Span>& skips) -> std::optional<std::vector<Token>>;
// Parses `f.lazy_body` into `f.body` (and clears it). False, with `f` and the
// source's diagnostics unchanged, unless the body parses alone, cleanly and
// portably.
auto ParseLazyBody(Source& source, Function& f, LanguageMode mode = k_DefaultLanguageMode) -> bool;

} // namespace Agni
