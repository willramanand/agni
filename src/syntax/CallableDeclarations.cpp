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
#include "target.hpp"

namespace Agni::syntax_internal {

void Parser::ParseCAbiPrefix(Function& f, bool& c_storage) {
  // R6a.1 (spec 14): `extern C fn f(..): R;` / `export C [unsafe] fn
  // f(..) {..}`. H6.1: `extern <abi> fn` / `export <abi> fn`, any ABI
  // name (spec 15).
  const auto keyword = Take();
  const auto abi_token = Take();
  f.abi = AbiWord(keyword.text, abi_token);
  if (stopped_) {
    return;
  }
  c_storage = keyword.text == "extern" && (At("let") || At("var"));
  if (c_storage && f.abi != Agni::Abi::C) {
    Fail("E0610",
         "C storage takes no calling convention: write `extern C " +
             Peek().text + "`",
         abi_token.span);
    return;
  }
  if (!c_storage && !At("fn") &&
      !(At("unsafe") && position_ + 1 < tokens_.size() &&
        tokens_[position_ + 1].text == "fn")) {
    Fail("E0610",
         "`" + keyword.text + ' ' + abi_token.text + ' ' + Peek().text +
             "` is not implemented; only C functions and `extern C let / var` "
             "are",
         Peek().span);
    return;
  }
  f.c_abi = keyword.text == "extern" ? Function::CAbi::Extern
                                     : Function::CAbi::Export;
  // Spec 14: an imported call needs an unsafe block, scalars included.
  f.unsafe_function = f.c_abi == Function::CAbi::Extern;
  if (!c_storage) {
    AttachBuiltins(f.annotations, annotations::kCFunction);  // R6a.8
    if (stopped_) {
      return;
    }
    AttachUserAnnotations(f.user_annotations);
  }
}

bool Parser::ParseGlobalDeclaration(Module& m, Function& f,
                                    size_t declaration_start, bool c_storage) {
  // R8.5 (spec 12 rule 8): `[pub] thread_local static NAME: T = init;`,
  // one copy per thread (T need not be Share; no cleanup, E0862).
  bool per_thread = false;
  if (At("thread_local") && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].text == "static" && !c_storage) {
    Take();
    per_thread = true;
  }
  if (At("static") && !c_storage) {
    // H4.3 (spec 12 rule 8): `[pub] static NAME: T = init;`, one global
    // the program shares; T Share + constant init are checked (E0862).
    GlobalDeclaration global;
    global.span.m_Start = declaration_start;
    Take();
    global.is_static = true;
    global.per_thread = per_thread;
    global.public_symbol = f.public_symbol;
    global.target_conditions = std::move(f.target_conditions);
    AttachBuiltins(global.annotations, annotations::kStatic);
    if (stopped_) {
      return true;
    }
    for (const auto& a : global.annotations) {
      if (a.space == "link") {
        Fail("E0901", "@link:: directives on a static are not implemented",
             a.span);
        return true;
      }
    }
    global.name = ParseIdentifier().text;
    Need(":");
    global.annotation = ParseType();
    Need("=");
    global.initializer = ParseExpression();
    global.span.m_End = Need(";").span.m_End;
    if (stopped_) {
      return true;
    }
    m.globals.push_back(std::move(global));
    return true;
  }
  if (At("var") || At("let")) {
    GlobalDeclaration global;
    global.span.m_Start = declaration_start;
    global.mutable_binding = Take().text == "var";
    global.public_symbol = f.public_symbol;
    global.target_conditions = std::move(f.target_conditions);
    AttachBuiltins(global.annotations, annotations::kStatic);
    if (stopped_) {
      return true;
    }
    for (const auto& a : global.annotations) {
      if (a.space == "layout" && a.name == "align") {
        // H4.3: only a `static` has storage to align.
        Fail("E0801",
             "'@layout::align' attaches to a `static`, not a module let / var",
             a.span);
        return true;
      }
      if (!c_storage && a.space == "link" && a.name == "name") {
        // Spec 15: `@link::name` only on `export` / `extern` items.
        Fail("E0801",
             "@link::name attaches to extern / export C fn, extern C let / var",
             a.span);
        return true;
      }
    }
    global.name = ParseIdentifier().text;
    if (stopped_) {
      return true;
    }
    if (Eat(":")) {
      global.annotation = ParseType();
      if (stopped_) {
        return true;
      }
    }
    global.c_extern = c_storage;
    if (c_storage) {
      // Spec 14: an imported declaration names its C type and has no
      // initializer (the storage is defined by the C side).
      if (!global.annotation) {
        Fail("E0603",
             "an `extern C " +
                 std::string(global.mutable_binding ? "var" : "let") +
                 "` needs its C type: `name: T;`",
             Peek().span);
        return true;
      }
      if (At("=")) {
        Fail("E0603",
             "an imported C global has no initializer; the C side defines it",
             Peek().span);
        return true;
      }
      global.span.m_End = Need(";").span.m_End;
      if (stopped_) {
        return true;
      }
      m.globals.push_back(std::move(global));
      return true;
    }
    Need("=");
    global.initializer = ParseExpression();
    global.span.m_End = Need(";").span.m_End;
    if (stopped_) {
      return true;
    }
    m.globals.push_back(std::move(global));
    return true;
  }
  return false;
}

void Parser::ParseConformanceStatement(Module& m, const Function& f) {
  // IS1 A1 (spec 20 `conformance_stmt`): `T impl I<..>;` at module scope.
  // An item that starts with a type name: a type, then keyword `impl`.
  const Span start = Peek().span;
  // H4.1b (D-H4.2): `Name<T: B, ..>` = a bounded head (marker
  // conditions); the checker refuses it on any interface but Share /
  // Transfer.
  std::vector<GenericParam> bounded;
  Type target;
  if (BoundedStatementHead()) {
    target = Type{ParsePath()};
    bounded = ParseGenericParams();
  } else {
    target = ParseType();
  }
  if (stopped_) {
    return;
  }
  const Span target_span{start.m_Start, tokens_[position_ - 1].span.m_End};
  if (!Eat("impl")) {
    Fail("E0003", "expected function or constant declaration", start);
    return;
  }
  if (f.public_symbol) {
    Fail("E0003", "a conformance statement has no 'pub'", f.span);
    return;
  }
  const size_t first = m.conformances.size();
  ParseConformanceList(m, target, target_span, true, f.target_conditions);
  if (stopped_) {
    return;
  }
  for (size_t k = first; k < m.conformances.size(); ++k) {
    m.conformances[k].statement_generics = bounded;
  }
  const auto semi = Need(";");
  if (stopped_) {
    return;
  }
  if (m.conformances.size() == first + 1) {
    m.conformances[first].statement_span = {start.m_Start, semi.span.m_End};
  }
}

void Parser::ParseFunctionDeclaration(Module& m, Function& f,
                                      bool written_unsafe) {
  if (f.c_abi == Function::CAbi::None) {
    // SA.6 slice 3 (D-C296): `@runtime::builtin` on a plain fn.
    AttachBuiltins(f.annotations, annotations::kFunction);
    if (stopped_) {
      return;
    }
    if (!f.destructor_target.empty()) {
      RefuseUnattached();
      if (stopped_) {
        return;
      }
    } else {
      AttachUserAnnotations(f.user_annotations);
    }
    f.builtin = std::ranges::any_of(f.annotations, [](const auto& a) {
      return a.space == "runtime" && a.name == "builtin";
    });
    bool task_policy = false;
    for (const auto& a : f.annotations) {
      if (a.space == "task") {
        if (!f.async_function) {
          Fail("E0801", DirectiveName(a) + " attaches to an async fn", a.span);
          return;
        }
        if (task_policy) {
          Fail("E0803", "choose either @task::local or @task::no_share",
               a.span);
          return;
        }
        task_policy = true;
      }
      if (a.space == "codegen" &&
          (a.name == "inline" || a.name == "noinline")) {
        if (!f.inline_hint.empty() && f.inline_hint != a.name) {
          Fail("E0803", "choose either @codegen::inline or @codegen::noinline",
               a.span);
          return;
        }
        f.inline_hint = a.name;
      }
      if (a.space == "codegen" && a.name == "target_feature" && a.text) {
        f.target_features.push_back(*a.text);
        f.target_features.insert(f.target_features.end(), a.more_texts.begin(),
                                 a.more_texts.end());
      }
    }
  }
  Need("fn");
  size_t definition_qualifiers = 0;
  f.name = ParsePath(&definition_qualifiers);
  if (stopped_) {
    return;
  }
  const size_t owner_start = position_;
  auto owner_args = SkipOwnerArgs();
  std::vector<std::string> respell;
  if (owner_args && !layout_ && ParseBareOwnerParams(owner_start, respell)) {
    // RF2.d.3 (D1071): `fn List<T>.clear` on `struct List<linear T>`
    // narrows the member to non-linear T; the checker keeps E0419 for any
    // other owner.
    const size_t after = position_;
    position_ = owner_start;
    f.owner_bounds_span = Peek().span;
    f.owner_bounds = ParseGenericParams();
    if (stopped_) {
      return;
    }
    position_ = after;
  } else if (owner_args && BoundedOwnerArgs(owner_start)) {
    // R5c.1 (D-R5c.11): `fn Slice<T: ops::Eq>.contains` re-spells the
    // owner's params to add bounds; the checker matches them against the
    // owner.
    position_ = owner_start;
    f.owner_bounds_span = Peek().span;
    f.owner_bounds = ParseGenericParams();
    if (stopped_) {
      return;
    }
    owner_args.reset();
  } else if (owner_args && layout_) {
    // R5c.1 slice 3: the formatter keeps a plain `fn Owner<T>.m` (E0419 in
    // the checker) as written, so its tokens go through the layout as type
    // args (fmt-cx `type_arguments`).
    position_ = owner_start;
    ParseTypeArguments();
    if (stopped_) {
      return;
    }
  }
  if (At(".")) {
    // IS1 A1: `fn q::Sq.m` (module-qualified receiver) and
    // `fn Vec3.Mul<f32>.mul` (interface qualifier) keep their paths.
    const size_t tail_start = position_;
    auto tail = ParseReceiverTail();
    if (stopped_) {
      return;
    }
    RecordOwnerArgs(m, owner_args, "fn", f.name, tail_start);
    if (owner_args && !respell.empty()) {
      m.explicit_owner_args.back().respell = std::move(respell);
    }
    if (definition_qualifiers || tail.qualifier) {
      f.receiver_path = Type{f.name};
      f.conformance_qualifier = std::move(tail.qualifier);
    }
    f.name += '.' + tail.name.text;
  } else if (definition_qualifiers) {
    Fail("E0003",
         "define functions inside their module; members use 'Type.member'",
         {f.span.m_Start, tokens_[position_ - 1].span.m_End});
    return;
  }
  if (At(".") || At("::")) {
    Fail("E0003", "define a member with 'fn Type.member', inside its module",
         Peek().span);
    return;
  }
  if (!f.destructor_target.empty()) {
    f.destructor_target = f.name;
    f.name = "$drop." + f.name;
  } else {
    Expect(Pending::Kind::kFunction, f.name);  // destructors are never named
  }
  ParseSignature(f);
  if (stopped_) {
    return;
  }
  for (const auto& p : f.parameters) {
    local_names_.push_back(p.name);
  }
  if (f.c_abi == Function::CAbi::Extern && (At("{") || At("=>"))) {
    // H6.1 (spec 15): the body form `extern <abi> fn f(..) {..}` is a local
    // Agni fn with a foreign convention (a callback / thunk), safe to call
    // unless written `unsafe`.
    f.c_abi = Function::CAbi::Local;
    f.unsafe_function = written_unsafe;
  }
  if (f.c_abi == Function::CAbi::Extern || f.builtin) {
    // No body: the symbol comes from another object / library (or the
    // compiler,
    // `@runtime::builtin`). An empty block keeps passes that walk bodies
    // uniform; checker + lowering skip it.
    if (At("{") || At("=>")) {
      Fail("E0603", "a `@runtime::builtin` fn has no body; end it with ';'",
           Peek().span);
      return;
    }
    auto end = Need(";");
    if (stopped_) {
      return;
    }
    auto empty = make_stmt();
    empty->kind = Stmt::Block;
    empty->span = end.span;
    f.body = std::move(empty);
    type_parameter_names_.clear();
    f.span.m_End = end.span.m_End;
    m.functions.push_back(std::move(f));
    return;
  }
  const size_t resyncs_before = resyncs_;
  if (AtLazyBody() && PortableSignature(f)) {
    // P2 b4 slice 2: a body the lexer skipped (LexSkipping).
    const auto skipped = Take();
    auto empty = make_stmt();
    empty->kind = Stmt::Block;
    empty->span = skipped.span;
    f.body = std::move(empty);
    f.lazy_body = skipped.span;
    f.body_portable = true;
  } else if (DeclOnlySkippable(f) && TrySkipDeclOnlyBody(f)) {
    // L5.3 Part 1: declaration-only std parse skips balanced `{..}`
    // bodies.
  } else if (At("=>")) {
    f.body = ParseExpressionBody(f);
  } else {
    const auto mark = SaveBodyMark();
    f.body = ParseBlock();
    if (!stopped_) {
      f.body_portable = PortableSignature(f) && BodyUnchanged(mark);
    }
  }
  if (stopped_) {
    type_parameter_names_.clear();
    if (f.destructor_target.empty()) {
      partial_ = std::move(f);
    }
    return;
  }
  type_parameter_names_.clear();
  f.partial_body = resyncs_ != resyncs_before;
  f.span.m_End = f.body->span.m_End;
  m.functions.push_back(std::move(f));
}

Function Parser::ParseTestDeclaration(const Module& m, size_t start,
                                      std::vector<TargetPredicate> conditions) {
  Function f;
  f.test = true;
  f.span = {start, start};
  f.target_conditions = std::move(conditions);
  AttachBuiltins(f.annotations, annotations::kTest);
  if (stopped_) {
    return f;
  }
  for (const auto& a : f.annotations) {
    if (a.space == "test" && a.name == "serial") {
      f.test_serial = true;
    } else if (a.space == "test" && a.name == "tag" && a.text) {
      f.test_tags.push_back(*a.text);
      f.test_tags.insert(f.test_tags.end(), a.more_texts.begin(),
                         a.more_texts.end());
    }
  }
  Take();  // `test`
  const auto literal = Take();
  if (!TryDecodeText(source_, literal, f.test_name)) {
    stopped_ = true;
    return f;
  }
  if (f.test_name.empty() || std::ranges::any_of(f.test_name, [](char c) {
        return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
      })) {
    Fail("E0880",
         "a test name is a non-empty string without control characters",
         literal.span);
    return f;
  }
  if (Eat("panics")) {
    const auto code = Take();
    const bool valid = code.kind == Token::kWord && code.text.size() == 5 &&
                       code.text[0] == 'P' &&
                       std::all_of(code.text.begin() + 1, code.text.end(),
                                   [](char c) { return c >= '0' && c <= '9'; });
    if (!valid) {
      Fail("E0880", "expected a panic code such as P0001 after 'panics'",
           code.span);
      return f;
    }
    f.test_panics = code.text;
  }
  size_t tests = 0;
  for (const auto& other : m.functions) {
    tests += other.test ? 1 : 0;
    if (other.test && other.test_name == f.test_name) {
      Fail("E0880", "duplicate test name '" + f.test_name + "' in this module",
           literal.span);
      return f;
    }
  }
  f.name = "$test" + std::to_string(tests);
  const size_t resyncs_before = resyncs_;
  f.body = ParseBlock();
  if (stopped_) {
    return f;
  }
  f.partial_body = resyncs_ != resyncs_before;
  f.span.m_End = f.body->span.m_End;
  return f;
}

Function Parser::BenchDeclaration(const Module& m, size_t start,
                                  std::vector<TargetPredicate> conditions) {
  Function f;
  f.bench = true;
  f.span = {start, start};
  f.target_conditions = std::move(conditions);
  Take();  // `bench`
  const auto literal = Take();
  if (!TryDecodeText(source_, literal, f.test_name)) {
    stopped_ = true;
    return f;
  }
  if (f.test_name.empty() || std::ranges::any_of(f.test_name, [](char c) {
        return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
      })) {
    Fail("E0880",
         "a bench name is a non-empty string without control characters",
         literal.span);
    return f;
  }
  size_t benches = 0;
  for (const auto& other : m.functions) {
    benches += other.bench ? 1 : 0;
    if (other.bench && other.test_name == f.test_name) {
      Fail("E0880", "duplicate bench name '" + f.test_name + "' in this module",
           literal.span);
      return f;
    }
  }
  f.name = "$bench" + std::to_string(benches);
  ParseSignature(f);
  if (stopped_) {
    return f;
  }
  if (!f.generics.empty() || f.parameters.size() != 1 ||
      f.result.form != Type::Named || f.result.name != "void") {
    Fail("E0880",
         "a bench takes one parameter `(b: &mut test::Bencher)` and returns "
         "void",
         literal.span);
    return f;
  }
  const size_t resyncs_before = resyncs_;
  {
    // Keep the parameter visible only inside the bench. Restoring the
    // previous vector must not allocate while unwinding a failed body.
    struct BenchScope {
      Parser& parser;
      std::vector<std::string> saved;
      ~BenchScope() {
        parser.local_names_ = std::move(saved);
        parser.type_parameter_names_.clear();
      }
    } scope{*this, local_names_};
    local_names_.push_back(f.parameters[0].name);
    f.body = ParseBlock();
  }
  if (stopped_) {
    return f;
  }
  f.partial_body = resyncs_ != resyncs_before;
  f.span.m_End = f.body->span.m_End;
  return f;
}

}  // namespace Agni::syntax_internal
