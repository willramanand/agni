#ifndef AGNI_SRC_BORROW_PINNING_INTERNAL_H_
#define AGNI_SRC_BORROW_PINNING_INTERNAL_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Pinning.hpp"
#include "diagnostic_rules.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::pinning::detail {

bool has_task_fixed_ann(const std::vector<BuiltinAnnotation>& annotations);

bool is_fixed_step(const Program& program,
                   const std::unordered_set<const Structure*>& fixed_structs,
                   const std::unordered_set<const Enumeration*>& fixed_enums,
                   const Type& t, size_t depth = 0);

const GenericParam* find_generic_param(const Program& program,
                                       const Function* fn,
                                       std::string_view name);

bool contains_maybe_fixed_param(
    const Program& program, const FixedIndex& index, const Type& t,
    const Function* current_fn, const std::vector<GenericParam>* decl_generics,
    const std::unordered_map<std::string, Type>* subst,
    std::unordered_set<const void*>& visiting, size_t depth,
    bool operation_only = false);

bool is_pin_kind_unsafe_for_move(PinKind kind);

struct PlaceStep {
  enum class Kind : uint8_t { Field, DerefOwn, DerefPinRef, ArrayElem };
  Kind kind;
  std::string name;

  bool operator==(const PlaceStep& other) const = default;
};

struct TrackedPlace {
  int symbol = -1;
  std::vector<PlaceStep> steps;
  Span pinned_at{};
};

bool places_overlap(const TrackedPlace& a, const TrackedPlace& b);

bool place_within_or_equal(const TrackedPlace& parent,
                           const TrackedPlace& candidate);

struct PinRefInfo {
  Span pinned_at{};
};

struct FlowState {
  std::vector<TrackedPlace> pinned_places;
  std::unordered_map<int, PinRefInfo> pin_refs;
  std::unordered_set<int> must_pin_refs;
  std::unordered_map<int, std::vector<TrackedPlace>> ref_origins;
  int unsafe_depth = 0;

  static bool origin_less(const TrackedPlace& a, const TrackedPlace& b);
  static bool origin_list_eq(const std::vector<TrackedPlace>& a,
                             const std::vector<TrackedPlace>& b);
  static void merge_origins(std::vector<TrackedPlace>& dst,
                            const std::vector<TrackedPlace>& src);

  void set_origins(int sym, const std::vector<TrackedPlace>& origins);
  bool operator==(const FlowState& other) const;
  void add_pinned(TrackedPlace p);
  void join_from(const FlowState& incoming);
  const TrackedPlace* find_overlap(const TrackedPlace& p) const;
  void clear_place(const TrackedPlace& overwritten);
  void erase_symbol(int sym);
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map/set move
// allocates on MSVC
struct FnLookup {
  std::unordered_map<std::string_view, const Function*> by_link;
  std::unordered_map<std::string_view, const Function*> by_name;
  const Interface* op_iface = nullptr;
  std::unordered_set<const Function*> op_poll_fns;
  std::unordered_map<const Function*, std::vector<const Function*>>
      conformance_impl_to_req;
  std::unordered_set<std::string> copy_or_plain_nominals;
};

const Function* find_iface_requirement(const Interface* iface,
                                       std::string_view name);

FnLookup build_fn_lookup(const Program& program);

bool is_operation_poll_fn(const Program& program, const FnLookup& lookup,
                          const Function* f);

bool is_pin_parameter(const Program& program, const FnLookup& lookup,
                      const PinParamOverride* overrides, const Function* callee,
                      size_t idx, const Expr* call_expr = nullptr);

class FunctionPinChecker {
 public:
  FunctionPinChecker(const Program& program, const FixedIndex& fixed,
                     const FnLookup& lookup, const PinParamOverride* overrides,
                     Source& source, const Function& fn);

  void run();

 private:
  struct ExprValue {
    bool is_pin_ref = false;
    bool must_pin_ref = false;
    std::vector<TrackedPlace> ref_origins;
  };

  const Program& program;
  const FixedIndex& fixed;
  const FnLookup& lookup;
  const PinParamOverride* overrides;
  Source& source;
  const Function& fn;

  std::unordered_map<int, Type> symbol_types;
  std::unordered_map<int, std::string> symbol_names;
  std::unordered_map<int, PinRefInfo> entry_pin_refs;
  std::unordered_set<int> entry_must_pin_refs;
  bool in_unsafe_block = false;
  bool last_match_scrutinee_pin = false;
  bool last_match_scrutinee_must_pin = false;
  std::vector<TrackedPlace> last_match_scrutinee_places;
  std::unordered_set<uint64_t> emitted_keys;

  void emit(const diagnostic_rules::Rule& rule, Span span, std::string msg,
            std::string op, std::string note, std::string place,
            Span origin_span = {}, std::string origin_msg = {});
  const Function* resolve_callee(const Expr& e) const;
  bool extract_tracked_place(const Expr& e, const FlowState& state,
                             TrackedPlace& out,
                             bool allow_unpinned_raw_in_unsafe,
                             bool allow_ref_origin = false) const;
  static std::vector<TrackedPlace> project_origins(
      const std::vector<TrackedPlace>& bases,
      const std::vector<PlaceStep>& tail);
  void record_pinning_place(TrackedPlace place, Span pinned_at,
                            FlowState& state) const;
  void check_tracked_place_move(const Expr& target, const TrackedPlace& p,
                                Span diag_span, const FlowState& state,
                                bool emit_diags);
  bool rooted_inside_own(const Expr& e) const;
  bool eval_expr(const Expr& e, FlowState& state, bool emit_diags);
  ExprValue eval_expr_ext(const Expr& e, FlowState& state, bool emit_diags);
  void resolve_match_scrutinee(const Expr& scrutinee, const FlowState& state,
                               const ExprValue& scrut_val, bool& scrut_pin,
                               bool& scrut_must_pin,
                               std::vector<TrackedPlace>& scrut_places) const;
  void apply_if_let_binding(const Stmt& st, bool scrutinee_pin,
                            bool scrutinee_must_pin,
                            const std::vector<TrackedPlace>& scrutinee_places,
                            FlowState& state);
  void bind_arm_patterns(const MatchArm& arm, bool scrutinee_pin,
                         bool scrutinee_must_pin,
                         const std::vector<TrackedPlace>& scrutinee_places,
                         FlowState& arm_state);
  void walk_stmt(const Stmt& st, FlowState& state, bool emit_diags);
  void run_block(const borrow_cfg::Forward& cfg,
                 const borrow_cfg::ForwardBlock& blk, FlowState& state,
                 bool emit_diags);
};

}  // namespace Agni::pinning::detail

#endif  // AGNI_SRC_BORROW_PINNING_INTERNAL_H_
