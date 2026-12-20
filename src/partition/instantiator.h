#ifndef AGNI_SRC_PARTITION_INSTANTIATOR_H_
#define AGNI_SRC_PARTITION_INSTANTIATOR_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/OriginWork.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "partition/instance_counters.h"
#include "partition/partition.h"
#include "source/Span.hpp"

namespace Agni {
// One pending instance: the call (args concrete), where its span lives, its
// chain depth.
struct InstantiationRequest {
  std::shared_ptr<const InstanceCall> call;
  Span span;
  size_t span_unit;
  size_t depth;
  // UA2: the concrete call outside every generic body that started this chain
  // (the site a deferred `static_assert` failure is reported at); unset = this
  // request is that call.
  std::optional<std::pair<Span, size_t>> root = std::nullopt;
};

class Instantiator {
 public:
  enum class Mode { kInstantiate, kReplay, kParallelReplay };
  Instantiator(Program& program, Partition& result, InstanceCounters counters,
               Mode mode = Mode::kInstantiate);
  [[nodiscard]] OriginCounters WorkCounters() const noexcept {
    return {counters_.user, counters_.standard};
  }
  void SetHasGenericFrames(bool v);
  bool GetHasGenericFrames() const;
  struct ParamWarmSpec {
    const Type* type = nullptr;
    const void* owner_decl = nullptr;
    int single_arg_idx = -1;
  };
  void PrewarmMemoTypes(
      const Function& g, const std::vector<Type>& args, size_t owner_unit,
      const std::vector<ParamWarmSpec>& specs,
      const std::vector<std::string>& encoded_args,
      std::unordered_map<const void*, std::unordered_set<std::string_view>>&
          warmed_single);
  const Structure* FindStructure(const TypeName& name) const;
  const Structure* FindStructureSv(std::string_view name) const;
  const Enumeration* FindEnumeration(const TypeName& name) const;
  const Enumeration* FindEnumerationSv(std::string_view name) const;
  std::optional<size_t> CreateMemoized(const Function* tmpl,
                                       std::vector<Type> args,
                                       size_t owner_unit,
                                       std::string_view expected_link);
  std::unique_ptr<Function> CreateMemoShell(const Function& g,
                                            const std::vector<Type>& args,
                                            size_t owner_unit,
                                            std::string_view link_name);
  void CloneMemoBody(Function& f, const Function& g,
                     const std::vector<Type>& args, size_t owner_unit,
                     int next_sym_val);
  [[nodiscard]] bool Bailed() const noexcept { return bail_why_ != nullptr; }
  [[nodiscard]] const char* BailReason() const noexcept { return bail_why_; }
  void ResetBail() noexcept { bail_why_ = nullptr; }
  void MergeStorage(const Instantiator& other);
  size_t Instantiate(const std::shared_ptr<const InstanceCall>& call, Span span,
                     size_t span_unit);
  std::vector<std::vector<size_t>>
      callees_;  // per instance: the instances it calls
  std::vector<std::set<size_t>>
      callee_units_;  // per instance: units of every function it calls
  std::vector<size_t> owners_;  // per instance: the unit declaring the generic
  std::vector<const Function*>
      templates_;  // per instance: the generic template Function*
  std::vector<std::vector<Type>>
      args_of_;  // per instance: its concrete type arguments
  size_t UnitDeclaring(const Function* f) const;
  std::optional<size_t> MaybeUnitOf(const Function* f) const;
  std::optional<size_t> MaybeUnitOfLink(std::string_view link) const;
  const Function* ExpandConcrete(const Function& g, size_t unit);

 private:
  // Workers inspect the checked program. Only serial passes may extend its
  // type maps or create async frames. A worker encountering a missing type
  // falls back to the same serial replay path as any other deferred job.
  const Program& program_;
  Program* const writable_program_;
  Program& MutableProgram() const;
  Partition& result_;
  InstanceCounters counters_;
  std::unordered_set<const Function*> expanding_;
  std::unordered_map<const Function*, size_t> unit_of_;
  std::unordered_map<std::string_view, size_t> unit_of_link_;
  std::unordered_map<std::string, size_t> by_name_;
  std::vector<std::pair<size_t, InstantiationRequest>> pending_;
  // The instance being cloned (substitution context).
  const Function* generic_ = nullptr;
  const std::vector<Type>* arguments_ = nullptr;
  size_t current_ = 0, current_depth_ = 0, current_unit_ = 0;
  // The call site that asked for the instance being cloned (E0860 span).
  Span request_span_{};
  size_t request_unit_ = 0;
  std::pair<Span, size_t> root_request_{};
  bool expanding_concrete_ = false;
  bool memo_replay_ = false;
  bool preserve_place_ = false;
  bool in_unsafe_block_ = false;
  mutable const char* bail_why_ = nullptr;
  void RequestSerialBail(const char* why = "") const noexcept {
    if (!bail_why_) {
      bail_why_ = why;
    }
  }
  std::unordered_map<const Function*, int> max_sym_cache_;
  int CachedMaxSymbol(const Function& g);
  std::map<int, const Expr*> const_struct_bindings_;
  // UA.2 / UA.5 / M3: active `const for` expansion scopes and per-iteration
  // symbol remapping.
  struct MetaScope {
    enum class Kind : uint8_t {
      kStructField,
      kVariant,
      kVariantField,
      kMethod,
      kMethodSig
    };
    Kind kind = Kind::kStructField;
    int var_symbol = -1;
    std::string param_name;
    Type target_type;
    const Structure* structure = nullptr;
    const Enumeration* enumeration = nullptr;
    size_t variant_index = 0;
    size_t field_index = 0;
    Type field_type;
    std::string site_module;
    GenericParam bound_param;
    const Function* method = nullptr;
    size_t method_index = 0;
    std::string method_short_name;
    size_t method_unit = 0;
    std::vector<std::pair<std::string, Type>> type_bindings;
    std::vector<GenericParam> bound_params;
  };
  std::vector<MetaScope> meta_scopes_;
  std::vector<std::unordered_map<int, int>> symbol_remaps_;
  int next_symbol_ = 0;
  std::vector<std::pair<int, std::vector<size_t>>>* active_partial_moves_ =
      nullptr;
  std::vector<std::string> instantiation_stack_;

  int RemapSymbol(int sym) const;
  int DeclareRemappedSymbol(int sym);

  Type Substitute(const Type& t) const;
  // A standalone T[N] or T? has no entry in the nominal layout graph.
  // Retain one site per concrete type until generic frames have their fields.
  struct StructuralStorage {
    Type type;
    size_t unit;
    Span span;
  };
  mutable std::map<std::string, StructuralStorage> structural_storage_;
  bool has_generic_frames_ = false;
  void RememberStorage(const Type& type) const;
  void CheckStorage(const Type& type, size_t unit, Span span) const;
  Type SubstituteProjection(const GenericParam& owner, const Type& argument,
                            const Type& t, const std::string& path) const;
  Type SubstituteIn(const Type& t, const Function* g,
                    const std::vector<Type>* args, bool use_meta_scopes) const;
  void Fail(size_t unit, const std::string& code, const std::string& message,
            Span span) const;
  size_t Create(const InstantiationRequest& request);
  // R9 s5: an instance of a generic `async fn` constructs the instance of its
  // operation template (`run$op<Tag>`), whose frame the async transform lays
  // out from the substituted body, and gets a poll over that frame.
  std::unique_ptr<Function> MakeAsyncInstance(Function& f,
                                              const Structure& op_template,
                                              const Function& poll,
                                              const std::vector<Type>& args);

  std::vector<const Structure*>
      frames_;  // R9 s5: the operation instances laid out here

 public:
  void FinishFrameLayouts();

 private:
  void NoteCallee(const std::string& link);
  void QueueCallee(const std::shared_ptr<const InstanceCall>& call, Span span);
  // A bound method (`x.area()` on `x: &T`, D455) on the substituted receiver:
  // the concrete type's method of that name (inherent or impl, D118: one name
  // per receiver type). A bound method on a generic struct / enum instance: its
  // template's method (inherent or local impl, D479) with the instance's args;
  // nullptr for any other receiver.
  std::shared_ptr<InstanceCall> TemplateMethod(const Expr& e,
                                               const Type& receiver) const;
  // R4-11 (D1011): `T.NAME` in an instance = the constant T's argument's
  // conformance gives (checker check_associated_consts), folded like any
  // constant read.
  void AssociatedConstant(Expr& c) const;
  std::string ConcreteMethod(const Expr& e, const Type& receiver) const;
  // R4d d1b: a `&T` -> `&I` Cast in an instance. One the checker left open (T
  // mentioned a type parameter: empty link_name, "?" slots) takes the
  // substituted type's vtable: its conformance methods, or a generic instance's
  // template methods instantiated with the instance's args. Every slot instance
  // is requested (placed with this instance).
  void DynVtable(Expr& c);
  // c4 slice 2 (D467): an enum's or a primitive's methods all come from impls
  // (D570), written in the type's or the interface's module (coherence) and
  // linked `crux_fn_<module>$<T>.<m>`. The one whose receiver is this type is
  // the method (D118: one name per receiver type).
  std::string ImplMethod(const Expr& e, const Type& type) const;
  // c7 slice 3 (D735): an operator on a type parameter became a bound std::ops
  // call
  // (`a + b` -> `T.add(a, b)`, `a == b` -> `T.eq(&a, &b)`, `a < b` ->
  // `is_lt(T.compare(&a, &b))`); with a builtin scalar for T it turns back into
  // the built-in operator.
  bool StdOpsCall(const Expr& e) const;
  static bool ScalarReceiver(const Expr& c);
  // c7 slice 5 review: a scalar T under a bound with args naming another type
  // (`T: ops::Mul<V>` met by `f32 impl ops::Mul<V>;`) calls that conformance's
  // method, not the built-in operator.
  static bool StatementConformance(const Expr& e, const Expr& c);
  // The operand value of a by-reference operator argument (`&a` / a borrowed
  // temporary).
  static E OperandValue(E e);
  static E BuiltinOperator(E& call, const std::string& op, bool compare);
  // The `compare` call an ordering test (`is_lt` ..) of this clone wraps, if
  // any.
  const Expr* ordering_compare_ = nullptr;
  const MetaScope* FindMetaScope(int symbol) const;
  E RewriteMetaVariantCall(const Expr& e, const std::string& method,
                           const MetaScope& scope);
  E RewriteMetaFieldCall(const Expr& e, const std::string& method,
                         const MetaScope& scope);
  void ResolveMetaMethodSig(const MetaScope& scope,
                            std::vector<Type>& out_params, Type& out_ret,
                            std::shared_ptr<const InstanceCall>& out_call);
  E MakeFunctionPointer(const MetaScope& scope, const Type& fn_ptr_type,
                        const std::shared_ptr<const InstanceCall>& call,
                        Span span);
  bool MethodCanBecomeFnPtr(const Function& fn, const Type& ret) const;
  E RewriteMetaMethodCall(const Expr& e, const std::string& method,
                          const MetaScope& scope);
  // UA2 / P1: a block `static_assert` the checker deferred (its condition asks
  // `meta::has_hidden`, a `meta::Type` query, or a generic `const fn` call over
  // a type parameter) holds per instance: the cloned condition folds here with
  // a real callee resolver and generic hooks, however the instance was reached
  // (a generic conformance, a generic caller forwarding its parameter, an
  // interface call through a bound). A failure is reported at the concrete call
  // that started the chain.
  void CheckDeferredAssert(const Expr& e);
  E Clone(const Expr& e);
  // R4d d3 slice 2 (D747): `f(a)` on a Fn-bounded `f: F` (args[0] = `&f` /
  // `&mut f`) with F substituted: a closure type -> a direct call of its fn
  // with the env reference (static dispatch, inlinable); a `fn(A): R` -> a call
  // through the pointer value.
  void ClosureCall(Expr& c, Span span);
  // d3 slice 7 (D755): the closure fn of a (substituted) env: a closure of a
  // generic fn is generic over its parameters, so its env instance's args name
  // the fn instance (queued).
  std::string ClosureLink(const Structure& env, Span span,
                          Expr* call_site = nullptr);
  // d3 slice 6 (D754): a bounded `&F` -> `&Fn(A): R` Cast the checker left
  // open, with F substituted: a closure env -> its one-slot vtable (as the
  // checker builds it); a `fn(A): R`
  // -> the lowering thunk vtable; F = the same `&Fn` / `&mut FnMut` -> `*f`
  // itself.
  E FnVtable(E c);
  static E CloneNode(const Expr& e);
  // The rest of a clone once its args are cloned into `c`.
  E FinishClone(const Expr& e, E c);
  static std::shared_ptr<MatchPattern> ClonePattern(
      const std::shared_ptr<MatchPattern>& pat,
      const std::function<Type(const Type&)>& sub,
      const std::function<E(const Expr&)>& clone_expr);
  AstPtr<MatchArm> Clone(const MatchArm& arm);
  S Clone(const Stmt& s);
};

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_INSTANTIATOR_H_
