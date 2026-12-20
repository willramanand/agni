#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "language/capabilities.h"
#include "model/ast.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/wide_constant.h"
#include "platform/subprocess.h"
#include "sema/check_program.h"
#include "source/package_plan.h"
#include "source/package_spelling.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/layout.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "syntax/token.h"
#include "syntax/trivia.h"

static_assert(
    alignof(decltype(crux::Expr::constant)) >= 16,
    "compiler constant storage must retain the alignment of its 128-bit value");

namespace {
using crux::Type;

void Require(bool value, const char* message) {
  if (!value) {
    throw std::runtime_error(message);
  }
}

Type ParseParameter(const std::string& spelling) {
  crux::Source source{
      "type-test.agni", "module types; fn f(value:" + spelling + "){}", {}};
  std::vector<crux::Token> tokens;
  crux::Module module;
  Require(crux::TryLex(source, tokens) &&
              crux::TryParse(source, tokens, module),
          "unexpected type parse error");
  Require(source.diagnostics.empty(), "unexpected type parse error");
  return module.functions.at(0).parameters.at(0).type;
}

// Reference: the original scan-from-start definition of Source::position.
std::pair<size_t, size_t> ScannedPosition(const std::string& text,
                                          size_t byte) {
  size_t line = 1, column = 1;
  for (size_t i = 0; i < std::min(byte, text.size()); ++i) {
    auto c = static_cast<unsigned char>(text[i]);
    if (c == '\n') {
      ++line;
      column = 1;
    } else if ((c & 0xc0) != 0x80) {
      ++column;
    }
  }
  return {line, column};
}

void RequireScanned(const crux::Source& source, const char* message) {
  // Every byte, including one just after each '\n' and positions past the end.
  for (size_t byte = 0; byte <= source.text.size() + 3; ++byte) {
    Require(source.position(byte) == ScannedPosition(source.text, byte),
            message);
  }
}

void SourcePositions() {
  const std::string first =
      "\n\nmodule caf\xc3\xa9;\r\n// \xe2\x82\xac x\n\nfn f(){}\n";
  crux::Source source{"positions.agni", first, {}};
  RequireScanned(source,
                 "unvalidated position must match a scan from the file start");
  Require(source.try_validate(), "validate positions fixture");
  Require(source.line_starts.size() == 7,
          "validate must index every line start");
  RequireScanned(source,
                 "indexed position must match a scan from the file start");
  Require(source.position(first.size() + 100) == source.position(first.size()),
          "positions past the end must clamp to the end");
  const crux::Source copy = source;
  RequireScanned(copy, "a copied source must keep a valid index");
  // Same-size replacement before validation (the entry's text is assigned, then
  // validated): the unindexed scan reads the current text, and re-validation
  // re-indexes it.
  crux::Source swapped{"swap.agni", "ab\ncd\nef", {}};
  RequireScanned(swapped, "unvalidated position must scan the current text");
  swapped.text = "a\nbcd\nef";
  RequireScanned(swapped,
                 "a same-size replacement must be scanned as it stands");
  Require(swapped.try_validate(), "validate swapped fixture");
  swapped.text = "abcd\ne\nf";
  Require(swapped.try_validate(), "re-validate swapped fixture");
  RequireScanned(swapped,
                 "re-validation must re-index a same-size replacement");
  // A size change after validation is detected and falls back to the scan.
  source.text = "module x;\nfn g(){}";
  RequireScanned(source, "position must not use an index built for other text");
  source.text.clear();
  Require(source.position(5) == std::pair<size_t, size_t>{1, 1},
          "empty text is line 1 column 1");
}

void DeclarationCaptureScopes() {
  crux::Source source{"closures.agni",
                      R"(module closures;
                           fn prior(stale: i32) {}
                           test "fresh" { discard fn(): i32 => 1; }
                           fn another(stale: i32) {}
                           bench "fresh" (b: &mut test::Bencher) { discard fn(): i32 => 2; })",
                      {}};
  std::vector<crux::Token> tokens;
  crux::Module module;
  Require(crux::TryLex(source, tokens) &&
              crux::TryParse(source, tokens, module),
          "unexpected closure parse error");
  Require(source.diagnostics.empty(), "unexpected closure parse error");
  const auto& test = module.functions.at(4);
  const auto& bench = module.functions.at(5);
  Require(test.closure && test.closure_outer.empty(),
          "test closure inherited a parameter from another declaration");
  Require(bench.closure && bench.closure_outer == std::vector<std::string>{"b"},
          "bench closure should see only the benchmark parameter");
}

void SealedMethodClosureScopes() {
  crux::Source source{"sealed.agni",
                      R"(module sealed;
                           fn Slice<T: ops::Eq + ops::Order>.bounded(self: Self) {
                               discard fn(v: T): T => v;
                           }
                           fn SliceMut.generic<U>(self: Self) {
                               discard fn(v: T, other: U): U => other;
                           }
                           fn Option.plain(self: Self) {
                               discard fn(v: T): T => v;
                               discard fn(v: i32): i32 => v;
                           }
                           fn unrelated() { discard fn(v: T): T => v; })",
                      {}};
  std::vector<crux::Token> tokens;
  crux::Module module;
  Require(crux::TryLex(source, tokens) &&
              crux::TryParse(source, tokens, module),
          "unexpected sealed method parse error");
  Require(source.diagnostics.empty(), "unexpected sealed method parse error");
  const auto& bounded = module.functions.at(4).generics;
  Require(
      bounded.size() == 1 && bounded[0].name == "T" &&
          bounded[0].bounds == std::vector<std::string>{"ops.Eq", "ops.Order"},
      "Slice closure lost the owner's bounds");
  const auto& generic = module.functions.at(5).generics;
  Require(
      generic.size() == 2 && generic[0].name == "T" && generic[1].name == "U",
      "SliceMut closure needs the owner parameter before the method parameter");
  const auto& plain = module.functions.at(6).generics;
  Require(plain.size() == 1 && plain[0].name == "T" && plain[0].bounds.empty(),
          "Option closure should inherit only the unbounded element type");
  Require(
      module.functions.at(7).generics.empty() &&
          module.functions.at(8).generics.empty(),
      "owner parameter leaked into a concrete closure or the next declaration");
}

void StorageCapabilities() {
  Type parameter{"9"};
  parameter.form = Type::Parameter;
  Require(crux::IsConstArgument(Type{"-17"}) &&
              crux::IsConstArgument(Type{"0"}) &&
              !crux::IsConstArgument(Type{}) &&
              !crux::IsConstArgument(Type{"u32"}) &&
              !crux::IsConstArgument(parameter),
          "constant generic argument tag");
  const auto check = [](const Type& value, bool copyable, bool cleanup) {
    const auto both = value.caps();
    Require(both.copyable == copyable && both.cleanup == cleanup,
            "combined storage capabilities");
    Require(value.copyable() == copyable && value.needs_cleanup() == cleanup,
            "single-bit queries must agree with the combined query");
  };
  const auto item = Type{"Item"};
  const auto owner = Type::compose(Type::Owner, item);
  const auto exclusive = Type::compose(Type::MutableReference, item);
  check(item, true, false);
  check(owner, false, true);
  check(exclusive, false, false);
  check(Type::compose(Type::SharedReference, owner), true, false);
  check(Type::compose(Type::Pointer, owner), true, false);
  check(Type::compose(Type::ConstPointer, owner), true, false);
  check(Type::function_pointer({owner}, owner), true, false);
  check(Type::fn_interface_type("FnOnce", {item}, owner), true, false);
  const auto view = Type::array(item, Type::unsized);
  check(Type::compose(Type::SharedReference, view), true, false);
  check(Type::compose(Type::MutableReference, view), false, false);

  // Losing Copy in the first arm cannot suppress cleanup in the second.
  check(Type::result(exclusive, Type::compose(Type::Optional, owner)), false,
        true);
  check(Type::result(Type::array(owner, 2), item), false, true);
  check(Type::result(item, exclusive), false, false);
  auto aggregate = crux::Caps::aggregate(false, true);
  Require(!aggregate.copyable && !aggregate.cleanup,
          "linear root without a destructor");
  aggregate.include(owner);
  Require(!aggregate.copyable && aggregate.cleanup,
          "owner in a linear aggregate");
  aggregate = crux::Caps::aggregate(true, false);
  Require(!aggregate.copyable && aggregate.cleanup,
          "destructor on an empty aggregate");

  // A declaration can acquire a destructor after signature resolution.
  // Neither a previous query nor a different parameter scope supplies the
  // answer.
  Type pending{"Pending"};
  pending.traits = std::make_shared<crux::TypeTraits>();
  const auto nested = Type::array(Type::compose(Type::Optional, pending), 2);
  check(nested, true, false);
  pending.traits->copyable = false;
  pending.traits->cleanup = true;
  check(nested, false, true);
  Type opaque{"T"};
  opaque.form = Type::Parameter;
  opaque.parameter_scope = "first";
  auto bounded = opaque;
  bounded.parameter_scope = "second";
  bounded.traits = std::make_shared<crux::TypeTraits>();
  check(opaque, false, false);
  check(bounded, true, false);
  check(opaque, false, false);
}

void CheckTypeParser() {
  DeclarationCaptureScopes();
  SealedMethodClosureScopes();
  SourcePositions();
  crux::Source preserved{
      "syntax-layout.agni",
      "\xef\xbb\xbfmodule syntax; // café\r\n/* keep\n * text */\nfn "
      "f(x:Result<i32,Result<i32,i32>>){var y:Result<i32,i32>=ok(x);discard "
      "y;}\n",
      {}};
  std::vector<crux::Trivia> trivia;
  std::vector<crux::Token> original_tokens;
  Require(crux::TryLex(preserved, original_tokens, &trivia),
          "lex layout fixture");
  std::vector<crux::Span> pieces;
  for (const auto& token : original_tokens) {
    if (token.kind != crux::Token::kEnd) {
      pieces.push_back(token.span);
    }
  }
  for (const auto& part : trivia) {
    pieces.push_back(part.span);
  }
  std::sort(pieces.begin(), pieces.end(),
            [](auto left, auto right) { return left.start < right.start; });
  size_t position = 0;
  for (auto part : pieces) {
    Require(
        part.start == position && part.end > part.start,
        "tokens and trivia must partition every original byte exactly once");
    position = part.end;
  }
  Require(position == preserved.text.size(),
          "lossless token stream must include trailing trivia");
  crux::SyntaxLayout layout;
  crux::Module parsed_layout;
  Require(crux::TryParse(preserved, original_tokens, parsed_layout,
                         {.layout = &layout}),
          "layout collection must preserve parser acceptance");
  Require(preserved.diagnostics.empty(),
          "layout collection must preserve parser acceptance");
  size_t previous = 0;
  for (const auto& token : layout.tokens) {
    Require(token.span.start >= previous && token.span.end > token.span.start,
            "logical syntax tokens must occur once in source order");
    Require(
        preserved.text.substr(token.span.start,
                              token.span.end - token.span.start) == token.text,
        "logical tokens must retain exact source spans");
    previous = token.span.end;
  }
  Require(
      std::count_if(layout.tokens.begin(), layout.tokens.end(),
                    [](const auto& token) { return token.text == ">"; }) == 3,
      "generic closers must expose parser token splits");
  struct PaddedConstant {
    char prefix = 0;
    crux::WideConstant constant;
  };
  static_assert(offsetof(PaddedConstant, constant) % 16 == 0);
  static_assert(sizeof(PaddedConstant) % 16 == 0);
  std::vector<PaddedConstant> constants(32);
  const auto large = crux::Wide{1} << 100;
  for (size_t i = 0; i < constants.size(); ++i) {
    constants[i].constant = i % 2 ? large : -large;
  }
  for (size_t i = 0; i < constants.size(); ++i) {
    Require(static_cast<bool>(constants[i].constant) &&
                *constants[i].constant == (i % 2 ? large : -large),
            "wide constants must survive aligned aggregate/array storage");
    constants[i].constant.reset();
    Require(!constants[i].constant, "wide constant reset must clear presence");
  }
  // D44: the host integer holds far past u128 (fold intermediates), both signs.
  for (const auto huge : {crux::Wide{1} << 200, -(crux::Wide{1} << 254) * 2}) {
    constants[0].constant = huge;
    Require(*constants[0].constant == huge &&
                (huge > 0 ? huge >> 200 == 1 : huge >> 255 == -1),
            "wide constants must keep 2^200 and -2^255");
  }
  auto resource = Type{"Resource"};
  resource.traits = std::make_shared<crux::TypeTraits>();
  resource.traits->copyable = false;
  resource.traits->cleanup = true;
  auto unwrapped = Type::compose(Type::Owner, resource);
  unwrapped = *unwrapped.element;
  Require(
      unwrapped == resource && !unwrapped.copyable() &&
          unwrapped.needs_cleanup(),
      "assigning from an owned child must preserve its lifetime and traits");
  auto optional_reference = ParseParameter("&Enemy?");
  Require(optional_reference.form == Type::Optional &&
              optional_reference.element->form == Type::SharedReference &&
              optional_reference.element->element->name == "Enemy",
          "&T? must be an optional reference");
  Require(optional_reference == ParseParameter("(&Enemy)?"),
          "parenthesized reference identity");
  auto reference_to_optional = ParseParameter("&(Enemy?)");
  Require(reference_to_optional.form == Type::SharedReference &&
              reference_to_optional.element->form == Type::Optional,
          "&(T?) must borrow optional storage");
  Require(reference_to_optional != optional_reference,
          "reference/optional grouping is nominally distinct");
  auto mutable_reference = ParseParameter("&mut Enemy?");
  Require(mutable_reference.form == Type::Optional &&
              mutable_reference.element->form == Type::MutableReference,
          "&mut T? must be an optional exclusive reference");
  auto mutable_optional = ParseParameter("&mut (Enemy?)");
  Require(mutable_optional.form == Type::MutableReference &&
              mutable_optional.element->form == Type::Optional,
          "&mut (T?) must borrow optional storage exclusively");
  auto optional_owner = ParseParameter("own Image?");
  Require(optional_owner.form == Type::Optional &&
              optional_owner.element->form == Type::Owner,
          "own T? must be an optional owner");
  Require(optional_owner == ParseParameter("(own Image)?"),
          "optional owner identity");
  auto owner_of_optional = ParseParameter("own (Image?)");
  Require(owner_of_optional.form == Type::Owner &&
              owner_of_optional.element->form == Type::Optional,
          "own (T?) must own optional storage");
  Require(owner_of_optional != optional_owner,
          "owner/optional grouping differs");
  Require(ParseParameter("(((i32)))") == Type{"i32"},
          "grouping must preserve scalar identity");
  Require(ParseParameter("(game::Value)?") == ParseParameter("game::Value?"),
          "qualified optional identity");
  auto nested = ParseParameter("(i32?)?");
  Require(
      nested.form == Type::Optional && nested.element->form == Type::Optional,
      "explicit grouping preserves nested optional layers");
  Require(ParseParameter(nested.name) == nested,
          "rendered nested type must preserve grouping");
  auto result = ParseParameter("Result<i32, Error>");
  Require(result.form == Type::Result && *result.element == Type{"i32"} &&
              *result.error == Type{"Error"},
          "Result preserves distinct success and error types");
  Require(ParseParameter(result.name) == result,
          "rendered result must preserve type identity");
  Require(ParseParameter("Result<Result<void,E>,E>").element->element->name ==
              "void",
          "adjacent closing angles must parse nested result types");
  auto owned_result = Type::result(resource, Type{"i32"});
  Require(!owned_result.copyable() && owned_result.needs_cleanup(),
          "Result propagates payload resource traits");
  Require(Type::result(Type{"i32"}, resource).needs_cleanup(),
          "Result error payload also participates in cleanup");
  auto nested_result =
      Type::result(Type::result(resource, Type{"i32"}), Type{"bool"});
  Require(!nested_result.copyable() && nested_result.needs_cleanup(),
          "nested results propagate resource traits through success and error "
          "layers");
  Require(Type::compose(Type::Optional, nested_result).contains_result(),
          "optional result storage retains handling obligations");
  auto container = Type{"Container"};
  container.traits = std::make_shared<crux::TypeTraits>();
  auto reference = Type::compose(Type::SharedReference, container);
  auto owner = Type::compose(Type::Owner, container);
  container.traits->results = true;
  // R4a.7 (D148): an owner carries its payload's obligations, a reference
  // carries none.
  Require(container.contains_result() && !reference.contains_result() &&
              owner.contains_result(),
          "forward nominal traits must expose result storage through owners, "
          "not references");
  auto error_child = Type::result(Type{"i32"}, resource);
  error_child = *error_child.error;
  Require(error_child == resource && error_child.needs_cleanup(),
          "assignment from result error child retains descendant lifetime");
  Require(Type::result(Type::compose(Type::SharedReference, Type{"i32"}),
                       Type{"Error"})
              .contains_borrow(),
          "Result exposes borrowed payload storage to escape checking");
  for (const auto& spelling : {"i32??", "i32? ?", "(i32?)??"}) {
    crux::Source source{
        "type-test.agni",
        "module types; fn f(value:" + std::string(spelling) + "){}",
        {}};
    std::vector<crux::Token> tokens;
    crux::Module module;
    Require(crux::TryLex(source, tokens) &&
                crux::TryParse(source, tokens, module),
            "repeated optional suffixes must parse with diagnostics");
    Require(
        !source.diagnostics.empty() && source.diagnostics[0].code == "E0003",
        "repeated optional suffixes must be diagnosed");
  }
  // Interning lives for one compilation: a reset drops the table, and types
  // built before it stay valid (they own their names) and compare equal to the
  // same type built after it.
  auto kept = Type::array(Type::result(Type{"i32"}, Type{"Error"}), 4);
  Require(crux::interned_type_name_bytes() > 0, "composites are interned");
  crux::reset_type_interning();
  Require(crux::interned_type_name_bytes() == 0,
          "reset drops every interned name");
  auto rebuilt = Type::array(Type::result(Type{"i32"}, Type{"Error"}), 4);
  Require(kept == rebuilt && kept.name.str() == rebuilt.name.str(),
          "types built before a reset stay valid and equal to rebuilt ones");
}
// D237: the entry package differs per plan (the editor makes the open file's
// package the entry), so package spellings are bound per plan and never leak
// between plans or scopes.
std::unique_ptr<crux::SourcePlan> SpellingPlan(const std::string& entry) {
  auto plan = std::make_unique<crux::SourcePlan>();
  plan->entry_package = entry;
  for (const auto& [id, name] :
       {std::pair{"p_app", "app"}, std::pair{"p_lib", "lib"}}) {
    crux::CompilerPackage package;
    package.name = package.label = name;
    plan->packages.emplace(id, package);
  }
  return plan;
}
void PackageSpellingsFollowTheirPlan() {
  const auto app_entry = SpellingPlan("p_app");
  const auto lib_entry = SpellingPlan("p_lib");
  const auto app_spellings = crux::BuildPackageSpellings(*app_entry);
  const auto lib_spellings = crux::BuildPackageSpellings(*lib_entry);
  const auto message =
      std::string("expected p_lib.lib.Point, found p_app.main.Mine");
  // No plan bound and none registered: identities pass through untouched.
  Require(crux::display_name("p_lib.lib.Point") == "p_lib::lib::Point",
          "unbound names stay as is");
  {
    const crux::PackageSpellingScope scope(app_spellings);
    Require(crux::display_name("p_lib.lib.Point") == "lib::lib::Point",
            "dependency spells by label");
    Require(crux::display_name("p_app.main.Mine") == "main::Mine",
            "entry package spells bare");
    Require(
        crux::user_text(message) == "expected lib::lib.Point, found main.Mine",
        "diagnostic text uses the bound plan");
    {
      // Another plan is bound for its own work, then the first binding is back.
      const crux::PackageSpellingScope inner(lib_spellings);
      Require(crux::display_name("p_lib.lib.Point") == "lib::Point",
              "inner scope: lib is the entry");
      Require(crux::display_name("p_app.main.Mine") == "app::main::Mine",
              "inner scope: app is a dependency");
      Require(crux::user_text(message) ==
                  "expected lib.Point, found app::main.Mine",
              "inner scope diagnostic text");
    }
    Require(crux::display_name("p_lib.lib.Point") == "lib::lib::Point",
            "scope restores the outer plan");
    crux::SetPackageSpellings(
        lib_spellings);  // a request re-binds after re-analysis
    Require(crux::display_name("p_lib.lib.Point") == "lib::Point",
            "set_package_spellings rebinds");
  }
  Require(crux::display_name("p_lib.lib.Point") == "p_lib::lib::Point",
          "leaving a scope unbinds");
  // The process default (CLI) applies only while nothing is bound, and a scope
  // beats it.
  crux::RegisterPackageNames(*lib_entry);
  Require(crux::display_name("p_app.main.Mine") == "app::main::Mine",
          "default spells the CLI plan");
  {
    const crux::PackageSpellingScope scope(app_spellings);
    Require(crux::display_name("p_app.main.Mine") == "main::Mine",
            "a bound plan beats the default");
  }
  Require(crux::display_name("p_app.main.Mine") == "app::main::Mine",
          "default is back after the scope");
}
// HX1.5 (alias-perf nit): a multi-unit pass moves each unit's new diagnostics
// to the root source on success and on Stop alike (instance placement used to
// merge on Stop only).
void MergedDiagnosticsOnBothPaths() {
  struct Unit {
    crux::Source* source;
  };
  crux::Source root{"root.agni", "module root;", {}};
  crux::Source other{"other.agni", "module other;", {}};
  std::vector<std::unique_ptr<Unit>> units;
  units.push_back(std::make_unique<Unit>(Unit{&root}));
  units.push_back(std::make_unique<Unit>(Unit{&other}));
  other.diagnostics.push_back({"E0100", "before the pass", {}, {}});
  crux::with_merged_diagnostics(root, units, [&] {
    crux::Diagnostic recorded{"E0102", "recorded, no stop", {}, {}};
    recorded.sequence = 1;
    other.diagnostics.push_back(recorded);
  });
  Require(root.diagnostics.size() == 1 &&
              root.diagnostics[0].message == "recorded, no stop",
          "a diagnostic recorded without a Stop must reach the root source");
  bool stopped = false;
  try {
    crux::with_merged_diagnostics(
        root, units, [&] { other.fail("E0103", "stopped", crux::Span{}); });
  } catch (const crux::Stop&) {
    stopped = true;
  }
  Require(stopped, "a Stop must be rethrown after the merge");
  Require(
      root.diagnostics.size() == 2 && root.diagnostics[1].message == "stopped",
      "a diagnostic that stops the pass must reach the root source");
}

void OptionalTypeValueContracts(const char* self_path) {
  crux::OptionalType empty;
  static_assert(noexcept(empty.value()));
  static_assert(noexcept(std::as_const(empty).value()));
  crux::OptionalType present{Type{"i32"}};
  Require(present.value() == Type{"i32"},
          "OptionalType::value() must return the stored type");
  present.value() = Type{"u64"};
  Require(std::as_const(present).value() == Type{"u64"},
          "const OptionalType::value() must observe mutations");
  for (const char* flag : {"--expect-empty-optional-type-value",
                           "--expect-empty-const-optional-type-value"}) {
    const auto out = crux::TryCaptureProcess({self_path, flag});
    Require(out.has_value(), out ? "" : out.error().c_str());
    Require(out->exit_code != 0,
            "empty OptionalType::value() must abort with a non-zero exit code");
    Require(out->err.find("OptionalType::value() on empty value") !=
                std::string::npos,
            "empty OptionalType::value() must report the fatal invariant");
  }
}

void WideRangeContracts(const char* self_path) {
  Require(crux::minimum(Type{"bool"}) == 0 && crux::maximum(Type{"bool"}) == 1,
          "bool range mismatch");
  Require(crux::minimum(Type{"i8"}) == -128 && crux::maximum(Type{"i8"}) == 127,
          "i8 range mismatch");
  Require(crux::minimum(Type{"u8"}) == 0 && crux::maximum(Type{"u8"}) == 255,
          "u8 range mismatch");
  for (const char* flag : {"--expect-non-integer-min",
                           "--expect-non-integer-max"}) {
    const auto out = crux::TryCaptureProcess({self_path, flag});
    Require(out.has_value(), out ? "" : out.error().c_str());
    Require(out->exit_code != 0,
            "non-integer range query must abort with a non-zero exit code");
    Require(out->err.find("integer range queried for a non-integer type") !=
                std::string::npos,
            "non-integer range query must report the fatal invariant");
  }
}

void SuppressAbortDialogForProbe() {
#ifdef _WIN32
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
}
}  // namespace

void CheckBuiltinAnnotations();
void CheckParserContracts();
void CheckPathSpans();
void CheckDepthLimits();

int main(int argc, char** argv) {
  if (argc == 2) {
    const std::string_view mode = argv[1];
    if (mode == "--expect-empty-optional-type-value") {
      SuppressAbortDialogForProbe();
      crux::OptionalType empty;
      (void)empty.value();
      return 0;
    }
    if (mode == "--expect-empty-const-optional-type-value") {
      SuppressAbortDialogForProbe();
      const crux::OptionalType empty;
      (void)empty.value();
      return 0;
    }
    if (mode == "--expect-non-integer-min") {
      SuppressAbortDialogForProbe();
      (void)crux::minimum(Type{"f64"});
      return 0;
    }
    if (mode == "--expect-non-integer-max") {
      SuppressAbortDialogForProbe();
      (void)crux::maximum(Type{"f64"});
      return 0;
    }
  }
  try {
    CheckDepthLimits();
    CheckBuiltinAnnotations();
    CheckParserContracts();
    CheckPathSpans();
    CheckTypeParser();
    StorageCapabilities();
    PackageSpellingsFollowTheirPlan();
    MergedDiagnosticsOnBothPaths();
    OptionalTypeValueContracts(argv[0]);
    WideRangeContracts(argv[0]);
    std::puts("Type and compiler-storage tests passed.");
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "Type grouping test failed: %s\n", error.what());
    return 1;
  }
}
