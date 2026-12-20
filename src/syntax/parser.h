#ifndef AGNI_SRC_SYNTAX_PARSER_H_
#define AGNI_SRC_SYNTAX_PARSER_H_

#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "diagnostics/ScanReport.hpp"
#include "model/ast.h"
#include "model/module.h"
#include "source/Span.hpp"
#include "syntax/token.h"

namespace Agni {

struct Source;
struct SyntaxLayout;
struct Function;
struct Trivia;

// Both pointers are borrowed for the duration of one parse. A null stream
// disables scan reporting even in an instrumented process.
struct ParseOptions {
  SyntaxLayout* layout = nullptr;
  std::ostream* scan_report = DefaultScanReport();
};
[[nodiscard]] bool TryParse(Source& source, const std::vector<Token>& tokens,
                            Module& out, ParseOptions options = {});
Module Parse(Source& source, const std::vector<Token>& tokens,
             ParseOptions options = {});
// Validate UTF-8/size, lex (optionally collecting trivia), and parse. Returns
// false if any stage stops with Stop; diagnostics remain on `source`.
bool TryValidateLexParse(Source& source, std::vector<Trivia>* trivia,
                         ParseOptions options, Module& out) noexcept;
// Parse declarations and retain body spans for eligible free functions.
[[nodiscard]] bool TryParseDeclOnly(Source& source,
                                    const std::vector<Token>& tokens,
                                    Module& out, ParseOptions options = {});
Module ParseDeclOnly(Source& source, const std::vector<Token>& tokens,
                     ParseOptions options = {});
// HX1.4 (L627): makes a counting `a..=b` loop stop at `b` without stepping past
// it (`b` = the type's max overflowed the step). `loop` = `for (; c <= e; c +=
// 1)`; it becomes `for (; flag && c <= e; if (c < e) { c += 1; } else { flag =
// false; })` and the `var flag = true;` binding to place before the loop is
// returned.
S InclusiveRangeStep(Stmt& loop, const std::function<E(Span)>& counter,
                     const std::function<E(Span)>& end, const std::string& flag,
                     Span head);

// The tokens of `source` with each span of `skips` (sorted, disjoint, each a
// `{..}`) replaced by one kLazyBodyText token; nothing when a span is out of
// order or bounds or does not end the tokens before it exactly (a comment or
// literal across its start).
inline constexpr std::string_view kLazyBodyText = "\x01{..}";
std::optional<std::vector<Token>> LexSkipping(Source& source,
                                              const std::vector<Span>& skips);
// Parses `f.lazy_body` into `f.body` (and clears it). False, with `f` and the
// source's diagnostics unchanged, unless the body parses alone, cleanly and
// portably.
bool ParseLazyBody(Source& source, Function& f);

}  // namespace Agni

#endif  // AGNI_SRC_SYNTAX_PARSER_H_
