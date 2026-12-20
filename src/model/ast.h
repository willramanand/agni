#ifndef AGNI_SRC_MODEL_AST_H_
#define AGNI_SRC_MODEL_AST_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/Interner.hpp"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/generic_param.h"
#include "model/store_plan.h"
#include "model/type.h"
#include "model/type_name.h"
#include "model/wide_constant.h"
#include "source/Span.hpp"

namespace Agni {

struct Source;
struct MatchArm;
struct Function;
struct Structure;
// R4c c4 (D116): a call to a generic fn and its bound type arguments (concrete
// outside generic bodies; inside one they may mention the caller's own
// parameters until the instance clone substitutes them).
struct InstanceCall {
  const Function* generic;
  std::vector<Type> args;
};

struct Expr {
  enum Kind {
    Integer,
    Float,
    Boolean,
    Name,
    Call,
    Unary,
    Binary,
    Cast,
    Initializer,
    Member,
    Null,
    Present,
    OptionalTest,
    Borrow,
    Dereference,
    Move,
    MethodCall,
    Temporary,
    PlaceValue,
    New,
    Variant,
    Match,
    Try,
    // R9 step 3: `await op`, args = {op}; the operation's result (`R` / `R
    // fails E`).
    Await,
    ArrayLiteral,
    ArrayRepeat,
    Index,
    Length,
    // `base.slice(start, end)`: args = {base place, start, end}; the result is
    // a view.
    Subslice,
    // `&raw place` / `&raw mut place` (spec 15 Raw memory rule 2): text "&raw"
    // or
    // "&raw mut"; args = {place}. The place's address as `const T*` / `T*`,
    // never a loan.
    RawAddress,
    // H2.2a built-in pointer method (history.md#raw-memory Provenance
    // lowering): text = the method
    // (`add`, `wrapping_sub`, `diff`, `addr`, `with_addr`, `expose_provenance`,
    // `cast`, ..); args = {receiver pointer, operand?}. Made by the checker
    // from a MethodCall.
    PointerMethod
  } kind;
  Span span;
  std::string text;
  std::vector<AstPtr<Expr>> args;
  std::vector<AstPtr<MatchArm>> arms;
  // `[v; count]` repeat count: a constant expression kept outside `args` so
  // value walkers (borrowing, liveness, lowering) never evaluate it.
  std::shared_ptr<const Expr> count;
  // cast_type: a Cast's target; on a `T.name(..)` bound Call (R4-1) the type
  // parameter T.
  Type type;
  CompactType cast_type;
  WideConstant constant;
  std::optional<double> floating_constant;
  int symbol = -1;
  int dyn_slot =
      -1;  // R4d d1: see dyn_interface; R4d d2: fn_pointer_slot below
  // R4d d2: dyn_slot == fn_pointer_slot marks a Name that is a named function's
  // address (link_name = the function, type = its `fn(..)` pointer type) and a
  // Call through a function pointer (args[0] = the pointer value, then the
  // arguments; link_name empty).
  static constexpr int fn_pointer_slot = -2;
  // (Small fields sit beside `symbol` so Expr carries no padding hole:
  // clang-analyzer Padding.)
  bool parenthesized = false;
  // D667: a value read of a place rooted at a raw `*p` (`let r = *p`, `(*p)[i]`
  // as a value); a generic instance re-checks that the copied type holds no
  // borrow.
  bool raw_value_read = false;
  // L1 (D632): an Index written with a range, `xs[a..b]` (args base, start [,
  // end]); the checker makes it a Subslice. Two args = no end (`xs[a..]`, to
  // the length).
  bool range_index = false;
  // RF1.a (D1026): an Initializer ending in `..` (`{ width: 1280, .. }`): every
  // omitted field takes its default (omission works without it too; `..`
  // documents it).
  bool rest_defaults = false;
  // Integer spelled as a char literal (`'a'`: char) or byte literal (`b'a'`:
  // u8); `text` is then the decimal scalar value. Text: a string literal
  // (`"..."`, R2 step 3) typed `StringView`; `text` holds the decoded UTF-8
  // bytes and there is no integer constant. `@build::embed_text` is one too.
  // Bytes: `@build::embed("file")` typed `Slice<u8>`; `text` holds the file's
  // bytes (L4). CText / WText: `c"..."` / `w"..."` (R6a.9f) typed CStr / WStr;
  // `text` holds the decoded UTF-8 bytes without the NUL (lowering appends it;
  // WText encodes UTF-16 there). DirEntries: `@build::embed_dir("dir")` typed
  // `Slice<(StringView, Slice<u8>)>`; `args` holds pairs of (Text path, Bytes
  // content) expressions populated by the loader.
  enum class Literal : uint8_t {
    Number,
    Char,
    Byte,
    Text,
    Bytes,
    CText,
    WText,
    DirEntries
  } literal = Literal::Number;
  // The `type_args` (below) were written before a later `.member`
  // (`Pair<u8>.make()`): they belong to the type, not to a generic method
  // (`Holder.pick<i32>()`, D468).
  bool type_args_on_type = false;
  // The parser wrote the impl target for `Self` here (impl method body): a
  // generic target becomes its parametric instance in adopt_owner_generics (c5
  // slice 7).
  bool self_spelled = false;
  // R5.8a (D615): a Borrow the checker built around an ArrayLiteral of a
  // `params` call's trailing arguments: the literal types itself from the
  // view's element and the result is always the `Slice<T>` view of a caller
  // temp array.
  bool params_pack = false;
  size_t tree_depth = 1;
  size_t module_segments = 0;
  // `size_of<T>()`, `ArrayList<u8>.create()`: explicit type arguments on a Name
  // (spec section 11 expression rule, D560); refused by the checker (E0901)
  // until generics are checked.
  std::shared_ptr<const TypeArguments> type_args;
  std::shared_ptr<const InstanceCall>
      instance_call;  // R4c c4: set on a generic fn's call
  // IS1 A6 slice 2: a bound call's interface (Function::bound_interface), else
  // nullptr.
  const Interface* bound_interface = nullptr;
  // R4d d1: a dynamic call through `&I` / `&mut I` (args[0] = the fat
  // receiver): the interface and the requirement's vtable slot; link_name is
  // empty. A coercion `&T` ->
  // `&I` is a Cast typed interface_reference() whose link_name = the vtable
  // symbol and field_names = the slot functions' link names ("" = a slot not
  // callable through `&I`). (dyn_slot sits beside `symbol` so Expr carries no
  // padding hole.)
  const Interface* dyn_interface = nullptr;
  // R4d d1b: on such a Cast from a generic instance, the instance each slot
  // links to (index-aligned with field_names; nullptr = a plain fn). A Cast
  // whose link_name is empty coerces a type parameter: the instance clone
  // resolves the vtable (codegen/instances.cpp).
  std::shared_ptr<const std::vector<std::shared_ptr<const InstanceCall>>>
      dyn_slot_calls;
  // c7 slice 5 (D737): the bound's written interface args
  // (Function::bound_arguments).
  std::shared_ptr<const std::vector<Type>> bound_arguments;
  std::optional<size_t> borrow_source;
  std::vector<size_t>
      borrow_field;  // R4b b7: `from p.field` path of the callee
  // R4-14 (D949): the callee's further `from a, b` sources
  // (Function::borrow_sources_more).
  std::shared_ptr<const std::vector<size_t>> borrow_sources_more;
  // H3.2a: a place inside a packed record whose guaranteed alignment is below
  // its type's natural one (0 = naturally aligned); a reference to it is E0833.
  uint64_t packed_align = 0;
  // H3.3a: a Member naming a `@layout::bits(W)` field: its W (0 = not a
  // bitfield); no
  // `&` / `&mut` / `&raw` (E0833).
  uint64_t bit_width = 0;
  // SA.12 (D-C314): the callee's store plan (Function::store_into) and its `T
  // from d` result (Function::store_result).
  StorePlan store_into;
  std::vector<std::string> field_names;
  std::vector<size_t> field_indices;
  // R4b b3 (spec 8): a `try` whose error becomes this variant (`cause`) of the
  // enclosing function's error enum; -1 = the error passes through unchanged.
  int wrap = -1;
  InternedString link_name;
  // Packed boolean flags (contiguous to eliminate padding holes).
  // L7.8: move synthetic node created for an inferred body-move closure
  // capture.
  bool inferred_capture = false;
  // L-OWN.8: implicit method receiver borrow (`&`/`&mut`) inserted by
  // checker::receiver().
  bool autoref = false;
  bool borrow_carried =
      false;  // DF.3b slice 8 (D770): Function::borrow_carried
  bool is_place = false, mutable_place = false;
  // SO.2 slice 2: a written `x as T` at a call argument / `return` that expects
  // T where x already is T or widens to it (D935); `agni check --lint` reports
  // it (W0921).
  bool redundant_cast = false;
  bool union_member =
      false;  // H3.1b3: Member of a `c union` (a borrow takes the whole union)
  bool terminates = false;
  bool statement_match = false;
  // R4c c7 slice 4 (D736): a call whose arguments after the first are evaluated
  // before the first: `a.index_mut(i)` (the index before the `&mut a` receiver
  // borrow, a two-phase borrow in effect) and the operator call of `a[i] op= v`
  // (the right side before the place).
  bool operands_first = false;
  // R5.6a (D838): a call to a sealed fresh-loan fn (Function::fresh_loan).
  bool fresh_loan = false;
  // R4-5 slice 3c (D1034): a call to the sealed `ArenaList.get`
  // (Function::carried_view).
  bool carried_view = false;
  bool store_result = false;
  // Checked Fn(T, .., T): T consuming only moves of the same opaque ref T.
  // An instance no longer has that bound or type parameter to inspect.
  bool moves_opaque_inputs = false;
  // R8.3 (history.md#concurrency S1-S2): a call to the shipped
  // `thread::Scope.start` (Function::scoped_spawn): its closure's loans must be
  // the scope body's inputs and stay live until the body ends.
  bool scoped_spawn = false;
  // Binary `+` built from `$"..."` (history.md#string-format F0): folded or
  // refused per D600 / D607.
  bool interpolation = false;
  // R5.9a: a hole the handler lowering already checked before placing it in a
  // step call; the step's own check takes it as is.
  bool prechecked = false;
  bool result_constructor = false;
  // The checker folded a `memory::size_of` / `align_of` / `offset_of` query
  // here (the LSP hovers its value; an offset_of becomes a plain Integer, so
  // the kind alone cannot tell).
  bool layout_query = false;
  // L4 (history.md#core-ergonomics section 4): a `@build::embed` /
  // `@build::embed_text` literal whose file the loader has not read yet; `text`
  // holds the written path until then.
  bool embed_pending = false;
};
using E = AstPtr<Expr>;

struct Stmt {
  enum Kind : uint8_t {
    Block,
    Binding,
    Expression,
    Assign,
    If,
    IfLet,
    While,
    For,
    Return,
    Break,
    Continue,
    Defer,
    Match,
    Discard,
    ConstFor
  } kind;
  bool mutable_binding = false;
  // R4c c7 slice 4 (D736): an assignment whose place holds an `a.index_mut(i)`
  // call: the right side is evaluated before the place (Rust's order for `a[i]
  // = v`), so the `&mut a` loan starts only after the operands are computed and
  // `b[0] = b[1]` borrow-checks.
  bool value_first = false;
  // `unsafe { ... }` (R2 step 5, D556): a Block whose statements may perform
  // unsafe operations.
  bool unsafe_block = false;
  // L8 (D-C221): a Match statement the parser built from `if let PATTERN = v {
  // } else { }`; the formatter lays it out as the `if` statement it was written
  // as.
  bool if_let_pattern = false;
  // L1: the Block a range `for` became (parser range_for): its second hidden
  // binding takes the first one's type, so `0..n` counts in n's type.
  bool range_for = false;
  // L1 slice 2: the Block a `for (x in xs)` became (view form); `for_exclusive`
  // = written
  // `&mut xs`. The checker swaps in the Iterator protocol form for a non-view
  // iterable.
  bool for_in = false;
  bool for_exclusive = false;
  bool for_enumerate = false;
  // R4-4: the statements a destructuring `let` became after its hidden binding
  // (one field binding per listed field, then the end marker: a Discard naming
  // the hidden binding that drops the rest fields and never runs the
  // destructor).
  bool destructure_part = false;
  bool destructure_end = false;
  bool consume_self = false;
  // L10.6b: `async let name = expr;` structured child operation pinned in the
  // parent frame.
  bool async_let = false;
  int symbol = -1;
  // L5: a labeled `break` / `continue`: the index of its target loop in the
  // enclosing-loop stack (0 = outermost loop of the function); -1 = the
  // innermost loop.
  int loop_depth = -1;
  Span span;
  InternedString name;
  CompactString op;
  // L5 (history.md#core-ergonomics section 5): `outer: while (...)` names its
  // loop; `break outer;` / `continue outer;` name their target. The checker
  // resolves a named jump to `loop_depth`.
  CompactString label;
  // R4-4: `let T { a, b: x, .. } = v;` is the hidden binding `let $dN = v;`
  // carrying the written pattern, then `let a = move $dN.a; let x = move
  // $dN.b;` and the end marker.
  struct Destructure {
    Type type;
    std::vector<std::string> fields, names;
    std::vector<Span> spans;
    std::vector<size_t> indices;
    size_t arity = 0;
    bool rest = false;
    bool tuple = false;
    bool allow_ref = false;
  };
  std::shared_ptr<const Destructure> destructure;
  // UA.2 / UA.5 / M3: `const for [<F: Bounds>] (f in meta::fields<T>() |
  // meta::variants<E>() | v.fields() | meta::methods<T>() | m.match_fn*<...>())
  // { body }`.
  struct ConstForInfo {
    enum class Kind : uint8_t {
      Fields,
      Variants,
      VariantFields,
      Methods,
      MethodSig
    };
    Kind kind = Kind::Fields;
    std::string var_name;
    Span var_span;
    std::string param_name;
    std::vector<GenericParam> bounds;
    std::vector<Type> prefix_types;
    Type target_type;
    Type field_type;
    int parent_variant_symbol = -1;
  };
  std::shared_ptr<ConstForInfo> const_for;
  OptionalType annotation;
  Type type;
  E expr, condition, place;
  std::vector<AstPtr<Stmt>> statements;
  AstPtr<Stmt> body, otherwise, init, increment;
};
using S = AstPtr<Stmt>;
// L8 (D-C220): value pattern range (inclusive or half-open).
struct MatchValuePattern {
  E low, high;
  Span span;
  bool exclusive = false;
  Wide last() const {
    return high ? Wide(*high->constant) - (exclusive ? 1 : 0)
                : Wide(*low->constant);
  }
};
// L2.2c: recursive tuple/struct/literal/bool pattern tree inside a `match` /
// `if let` arm. Variant (tuple-variant fix): `.v` / `.v { f: p, g }` / `ok(p)`
// / `err(p)` as a sub-pattern; `name` = the variant as written (`.v`, or `ok` /
// `err` without a dot = the positional result form); `entries` = the payload
// fields (`payload` for `ok` / `err`).
struct MatchPattern {
  enum class Kind { Wildcard, Binding, Tuple, Struct, Value, Bool, Variant };
  Kind kind = Kind::Wildcard;
  Span span;
  std::string name;
  OptionalType struct_type;
  struct Entry {
    std::string key;
    Span span;
    std::shared_ptr<MatchPattern> sub;
  };
  std::vector<Entry> entries;
  std::vector<MatchValuePattern> values;
  bool bool_val = false;
  size_t arity = 0;
  bool rest = false;
};
struct MatchArm {
  Span span;
  std::string variant;
  std::vector<std::string> fields, bindings;
  std::vector<size_t> field_indices;
  std::vector<int> symbols;
  std::vector<Type> types;
  size_t variant_index = 0;
  bool wildcard = false, terminates = false;
  bool positional = false;
  bool is_struct_pattern = false;
  uint32_t or_group = 0;
  struct PatternAlternative {
    Span span;
    std::string variant;
    std::vector<std::string> fields, bindings;
    std::vector<std::shared_ptr<MatchPattern>> payload_patterns;
    bool positional = false;
  };
  std::vector<PatternAlternative> alternatives;
  // Integer / char arm (R2.2): `low` alone = literal, `low..=high` = inclusive
  // range; several = an or-pattern. The checker folds both bounds into
  // `constant`. No bindings. L8 (D-C220): `low..high` is half-open
  // (`exclusive`); `last()` is the inclusive last matched value, so
  // exhaustiveness, overlap and lowering see an inclusive interval. The AST
  // keeps the written bound (no fold into `high->constant`), so a re-check of a
  // cloned instance is exact.
  using ValuePattern = MatchValuePattern;
  std::vector<ValuePattern> values;
  std::shared_ptr<MatchPattern> pattern;
  std::vector<std::shared_ptr<MatchPattern>> payload_patterns;
  std::vector<std::vector<size_t>> field_paths;
  struct FieldTest {
    struct Range {
      Wide low = 0;
      Wide high = 0;
    };
    std::vector<size_t> path;
    std::vector<Range> ranges;
    Type type;
    bool is_bool = false;
    bool bool_val = false;
    Span span;
    // A nested variant pattern: the enum at `path` holds variant `tag`.
    bool is_tag = false;
    size_t tag = 0;
  };
  // A path step `match_variant_step | v` followed by `i` = payload field `i` of
  // variant `v` of the enum reached so far (a variant sub-pattern inside a
  // tuple / struct / payload).
  static constexpr size_t match_variant_step = size_t{1}
                                               << (sizeof(size_t) * 8 - 1);
  std::vector<FieldTest> field_tests;
  std::vector<std::pair<std::vector<size_t>, Type>> drop_paths;
  // L8 (D649): `pattern if cond =>`; evaluated after the bindings, never counts
  // for exhaustiveness; a false guard re-dispatches to the later arms. No moves
  // (E0313).
  E guard;
  E expr;
  S body;
  // H5.4b: a gated arm (selection removes it when inactive); one naming a gated
  // variant repeats that variant's conditions (E0122, D-H5.11).
  std::vector<TargetPredicate> target_conditions = {};
};

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_AST_H_
