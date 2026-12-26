#pragma once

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
#include "partition/InstanceCounters.hpp"
#include "partition/Partition.hpp"
#include "source/Span.hpp"

namespace Agni
{
// One pending instance: the call (args concrete), where its span lives, its
// chain depth.
struct InstantiationRequest
{
    std::shared_ptr<const InstanceCall> m_Call;
    Span m_Span;
    size_t m_SpanUnit;
    size_t m_Depth;
    // UA2: the concrete call outside every generic body that started this chain
    // (the site a deferred `static_assert` failure is reported at); unset = this
    // request is that call.
    std::optional<std::pair<Span, size_t>> m_Root = std::nullopt;
};

class Instantiator
{
public:
    enum class Mode
    {
        Instantiate,
        Replay,
        ParallelReplay
    };
    Instantiator(Program& program, Partition& result, InstanceCounters counters, Mode mode = Mode::Instantiate);
    ~Instantiator();
    [[nodiscard]]
    auto WorkCounters() const noexcept -> OriginCounters
    {
        return {m_Counters.m_User, m_Counters.m_Standard};
    }
    void SetHasGenericFrames(bool v);
    auto GetHasGenericFrames() const -> bool;
    struct ParamWarmSpec
    {
        const Type* m_Type = nullptr;
        const void* m_OwnerDecl = nullptr;
        int m_SingleArgIdx = -1;
    };
    void PrewarmMemoTypes(const Function& g, const std::vector<Type>& args, size_t ownerUnit,
                          const std::vector<ParamWarmSpec>& specs, const std::vector<std::string>& encodedArgs,
                          std::unordered_map<const void*, std::unordered_set<std::string_view>>& warmedSingle);
    auto FindStructure(const TypeName& name) const -> const Structure*;
    auto FindStructureSv(std::string_view name) const -> const Structure*;
    auto FindEnumeration(const TypeName& name) const -> const Enumeration*;
    auto FindEnumerationSv(std::string_view name) const -> const Enumeration*;
    auto CreateMemoized(const Function* tmpl, std::vector<Type> args, size_t ownerUnit, std::string_view expectedLink)
        -> std::optional<size_t>;
    auto CreateMemoShell(const Function& g, const std::vector<Type>& args, size_t ownerUnit, std::string_view linkName)
        -> std::unique_ptr<Function>;
    void CloneMemoBody(Function& f, const Function& g, const std::vector<Type>& args, size_t ownerUnit, int nextSymVal);
    [[nodiscard]]
    auto Bailed() const noexcept -> bool
    {
        return m_BailWhy != nullptr;
    }
    [[nodiscard]]
    auto BailReason() const noexcept -> const char*
    {
        return m_BailWhy;
    }
    void ResetBail() noexcept
    {
        m_BailWhy = nullptr;
    }
    void MergeStorage(const Instantiator& other);
    void MergeSpecStats(const Instantiator& other);
    void FlushSpecStats();
    auto Instantiate(const std::shared_ptr<const InstanceCall>& call, Span span, size_t spanUnit) -> size_t;
    std::vector<std::vector<size_t>> m_Callees;  // per instance: the instances it calls
    std::vector<std::set<size_t>> m_CalleeUnits; // per instance: units of every function it calls
    std::vector<size_t> m_Owners;                // per instance: the unit declaring the generic
    std::vector<const Function*> m_Templates;    // per instance: the generic template Function*
    std::vector<std::vector<Type>> m_ArgsOf;     // per instance: its concrete type arguments
    auto UnitDeclaring(const Function* f) const -> size_t;
    auto MaybeUnitOf(const Function* f) const -> std::optional<size_t>;
    auto MaybeUnitOfLink(std::string_view link) const -> std::optional<size_t>;
    auto ExpandConcrete(const Function& g, size_t unit) -> const Function*;

private:
    // Workers inspect the checked program. Only serial passes may extend its
    // type maps or create async frames. A worker encountering a missing type
    // falls back to the same serial replay path as any other deferred job.
    const Program& m_Program;
    Program* const k_WritableProgram;
    auto MutableProgram() const -> Program&;
    Partition& m_Result;
    InstanceCounters m_Counters;
    std::unordered_set<const Function*> m_Expanding;
    std::unordered_map<const Function*, size_t> m_UnitOf;
    std::unordered_map<std::string_view, size_t> m_UnitOfLink;
    std::unordered_map<std::string, size_t> m_ByName;
    std::vector<std::pair<size_t, InstantiationRequest>> m_Pending;
    // The instance being cloned (substitution context).
    const Function* m_Generic = nullptr;
    const std::vector<Type>* m_Arguments = nullptr;
    size_t m_Current = 0, m_CurrentDepth = 0, m_CurrentUnit = 0;
    // The call site that asked for the instance being cloned (E0860 span).
    Span m_RequestSpan{};
    size_t m_RequestUnit = 0;
    std::pair<Span, size_t> m_RootRequest{};
    bool m_ExpandingConcrete = false;
    bool m_MemoReplay = false;
    bool m_PreservePlace = false;
    bool m_InUnsafeBlock = false;
    mutable const char* m_BailWhy = nullptr;
    void RequestSerialBail(const char* why = "") const noexcept
    {
        if (!m_BailWhy)
        {
            m_BailWhy = why;
        }
    }
    std::unordered_map<const Function*, int> m_MaxSymCache;
    auto CachedMaxSymbol(const Function& g) -> int;
    std::map<int, const Expr*> m_ConstStructBindings;
    // UA.2 / UA.5 / M3: active `const for` expansion scopes and per-iteration
    // symbol remapping.
    struct MetaScope
    {
        enum class Kind : uint8_t
        {
            StructField,
            Variant,
            VariantField,
            Method,
            MethodSig
        };
        Kind m_Kind = Kind::StructField;
        int m_VarSymbol = -1;
        std::string m_ParamName;
        Type m_TargetType;
        const Structure* m_Structure = nullptr;
        const Enumeration* m_Enumeration = nullptr;
        size_t m_VariantIndex = 0;
        size_t m_FieldIndex = 0;
        Type m_FieldType;
        std::string m_SiteModule;
        GenericParam m_BoundParam;
        const Function* m_Method = nullptr;
        size_t m_MethodIndex = 0;
        std::string m_MethodShortName;
        size_t m_MethodUnit = 0;
        std::vector<std::pair<std::string, Type>> m_TypeBindings;
        std::vector<GenericParam> m_BoundParams;
    };
    std::vector<MetaScope> m_MetaScopes;
    std::vector<std::unordered_map<int, int>> m_SymbolRemaps;
    int m_NextSymbol = 0;
    std::vector<std::pair<int, std::vector<size_t>>>* m_ActivePartialMoves = nullptr;
    std::vector<std::string> m_InstantiationStack;

    auto RemapSymbol(int sym) const -> int;
    auto DeclareRemappedSymbol(int sym) -> int;

    auto Substitute(const Type& t) const -> Type;
    // A standalone T[N] or T? has no entry in the nominal layout graph.
    // Retain one site per concrete type until generic frames have their fields.
    struct StructuralStorage
    {
        Type m_Type;
        size_t m_Unit;
        Span m_Span;
    };
    mutable std::map<std::string, StructuralStorage> m_StructuralStorage;
    mutable std::unordered_map<std::string, Type> m_InstanceSubCache;
    mutable const Function* m_SubCacheGeneric = nullptr;
    mutable const std::vector<Type>* m_SubCacheArgs = nullptr;
    mutable std::unordered_map<std::string, Type> m_GenSubCache;
    mutable uint64_t m_Substitutions = 0;
    mutable uint64_t m_SubCacheHits = 0;
    std::unordered_map<std::string, uint64_t> m_TemplateFanOut;
    mutable bool m_FanOutDirty = false;
    bool m_HasGenericFrames = false;
    void RememberStorage(const Type& type) const;
    void CheckStorage(const Type& type, size_t unit, Span span) const;
    auto SubstituteProjection(const GenericParam& owner, const Type& argument, const Type& t,
                              const std::string& path) const -> Type;
    auto SubstituteIn(const Type& t, const Function* g, const std::vector<Type>* args, bool useMetaScopes) const
        -> Type;
    void Fail(size_t unit, const std::string& code, const std::string& message, Span span) const;
    auto Create(const InstantiationRequest& request) -> size_t;
    // R9 s5: an instance of a generic `async fn` constructs the instance of its
    // operation template (`run$op<Tag>`), whose frame the async transform lays
    // out from the substituted body, and gets a poll over that frame.
    auto MakeAsyncInstance(Function& f, const Structure& opTemplate, const Function& poll,
                           const std::vector<Type>& args) -> std::unique_ptr<Function>;

    std::vector<const Structure*> m_Frames; // R9 s5: the operation instances laid out here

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
    auto TemplateMethod(const Expr& e, const Type& receiver) const -> std::shared_ptr<InstanceCall>;
    // R4-11 (D1011): `T.NAME` in an instance = the constant T's argument's
    // conformance gives (checker check_associated_consts), folded like any
    // constant read.
    void AssociatedConstant(Expr& c) const;
    auto ConcreteMethod(const Expr& e, const Type& receiver) const -> std::string;
    // R4d d1b: a `&T` -> `&I` Cast in an instance. One the checker left open (T
    // mentioned a type parameter: empty link_name, "?" slots) takes the
    // substituted type's vtable: its conformance methods, or a generic instance's
    // template methods instantiated with the instance's args. Every slot instance
    // is requested (placed with this instance).
    void DynVtable(Expr& c);
    // c4 slice 2 (D467): an enum's or a primitive's methods all come from impls
    // (D570), written in the type's or the interface's module (coherence) and
    // linked `agni_fn_<module>$<T>.<m>`. The one whose receiver is this type is
    // the method (D118: one name per receiver type).
    auto ImplMethod(const Expr& e, const Type& type) const -> std::string;
    // c7 slice 3 (D735): an operator on a type parameter became a bound std::ops
    // call
    // (`a + b` -> `T.add(a, b)`, `a == b` -> `T.eq(&a, &b)`, `a < b` ->
    // `is_lt(T.compare(&a, &b))`); with a builtin scalar for T it turns back into
    // the built-in operator.
    auto StdOpsCall(const Expr& e) const -> bool;
    static auto ScalarReceiver(const Expr& c) -> bool;
    // c7 slice 5 review: a scalar T under a bound with args naming another type
    // (`T: ops::Mul<V>` met by `f32 impl ops::Mul<V>;`) calls that conformance's
    // method, not the built-in operator.
    static auto StatementConformance(const Expr& e, const Expr& c) -> bool;
    // The operand value of a by-reference operator argument (`&a` / a borrowed
    // temporary).
    static auto OperandValue(E e) -> E;
    static auto BuiltinOperator(E& call, const std::string& op, bool compare) -> E;
    // The `compare` call an ordering test (`is_lt` ..) of this clone wraps, if
    // any.
    const Expr* m_OrderingCompare = nullptr;
    auto FindMetaScope(int symbol) const -> const MetaScope*;
    auto RewriteMetaVariantCall(const Expr& e, const std::string& method, const MetaScope& scope) -> E;
    auto RewriteMetaFieldCall(const Expr& e, const std::string& method, const MetaScope& scope) -> E;
    void ResolveMetaMethodSig(const MetaScope& scope, std::vector<Type>& outParams, Type& outRet,
                              std::shared_ptr<const InstanceCall>& outCall);
    auto MakeFunctionPointer(const MetaScope& scope, const Type& fnPtrType,
                             const std::shared_ptr<const InstanceCall>& call, Span span) -> E;
    auto MethodCanBecomeFnPtr(const Function& fn, const Type& ret) const -> bool;
    auto RewriteMetaMethodCall(const Expr& e, const std::string& method, const MetaScope& scope) -> E;
    // UA2 / P1: a block `static_assert` the checker deferred (its condition asks
    // `meta::has_hidden`, a `meta::Type` query, or a generic `const fn` call over
    // a type parameter) holds per instance: the cloned condition folds here with
    // a real callee resolver and generic hooks, however the instance was reached
    // (a generic conformance, a generic caller forwarding its parameter, an
    // interface call through a bound). A failure is reported at the concrete call
    // that started the chain.
    void CheckDeferredAssert(const Expr& e);
    auto Clone(const Expr& e) -> E;
    // R4d d3 slice 2 (D747): `f(a)` on a Fn-bounded `f: F` (args[0] = `&f` /
    // `&mut f`) with F substituted: a closure type -> a direct call of its fn
    // with the env reference (static dispatch, inlinable); a `fn(A): R` -> a call
    // through the pointer value.
    void ClosureCall(Expr& c, Span span);
    // d3 slice 7 (D755): the closure fn of a (substituted) env: a closure of a
    // generic fn is generic over its parameters, so its env instance's args name
    // the fn instance (queued).
    auto ClosureLink(const Structure& env, Span span, Expr* callSite = nullptr) -> std::string;
    // d3 slice 6 (D754): a bounded `&F` -> `&Fn(A): R` Cast the checker left
    // open, with F substituted: a closure env -> its one-slot vtable (as the
    // checker builds it); a `fn(A): R`
    // -> the lowering thunk vtable; F = the same `&Fn` / `&mut FnMut` -> `*f`
    // itself.
    auto FnVtable(E c) -> E;
    static auto CloneNode(const Expr& e) -> E;
    // The rest of a clone once its args are cloned into `c`.
    auto FinishClone(const Expr& e, E c) -> E;
    static auto ClonePattern(const std::shared_ptr<MatchPattern>& pat, const std::function<Type(const Type&)>& sub,
                             const std::function<E(const Expr&)>& cloneExpr) -> std::shared_ptr<MatchPattern>;
    auto Clone(const MatchArm& arm) -> AstPtr<MatchArm>;
    auto Clone(const Stmt& s) -> S;
};

} // namespace Agni
