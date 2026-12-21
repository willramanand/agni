#pragma once

#include <expected>
#include "model/SummaryStale.hpp"
#include "analysis/PassReport.hpp"
#include "analysis/Recheck.hpp"
#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "model/WideDecimal.hpp"
#include "syntax/Annotations.hpp"
#include "ArchIntrinsics.hpp"
#include "AsyncChecks.hpp"
#include "base/DepthLimits.hpp"
#include "base/Digest.hpp"
#include "base/Interner.hpp"
#include "base/OriginWork.hpp"
#include "base/StringHash.hpp"
#include "sema/body/Dispatch.hpp"
#include "sema/body/Merge.hpp"
#include "sema/body/Result.hpp"
#include "sema/body/TaskPlan.hpp"
#include "CapabilityGraph.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "ConstEval.hpp"
#include "DiagnosticRender.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/ItemPaths.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/CheckedShape.hpp"
#include "ir/TypeStorage.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/Capabilities.hpp"
#include "language/LangItems.hpp"
#include "ir/RecordLayout.hpp"
#include "ir/Reflection.hpp"
#include "ir/TypeShape.hpp"
#include "sema/GpuLayout.hpp"
#include "MemoryOps.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/BodyChecks.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Clone.hpp"
#include "model/Declarations.hpp"
#include "model/DeferredChecks.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Interface.hpp"
#include "model/LinkName.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/ReturnMove.hpp"
#include "model/StorageLayout.hpp"
#include "model/StorePlan.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeFacts.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "OwnedString.hpp"
#include "diagnostics/SemanticOptions.hpp"
#include "source/SourceOrigin.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/body/ClosureRewrite.hpp"
#include "sema/body/ClosureScan.hpp"
#include "sema/body/EditorLinks.hpp"
#include "sema/body/DeclarationOwner.hpp"
#include "sema/body/Completion.hpp"
#include "sema/body/Symbols.hpp"
#include "sema/body/Destructure.hpp"
#include "sema/body/LinearUse.hpp"
#include "sema/body/References.hpp"
#include "sema/body/LocalTypes.hpp"
#include "sema/body/MatchIntervals.hpp"
#include "sema/body/PatternValues.hpp"
#include "sema/body/ClosureScope.hpp"
#include "sema/body/FunctionContext.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/Exhaustiveness.hpp"
#include "sema/body/ClosureBorrows.hpp"
#include "sema/body/ClosureContext.hpp"
#include "sema/body/BorrowedResults.hpp"
#include "sema/body/AsyncOperations.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/body/IntegerFolding.hpp"
#include "sema/body/IntrinsicMethods.hpp"
#include "sema/body/Materialize.hpp"
#include "sema/body/NumericLiterals.hpp"
#include "sema/body/RunStats.hpp"
#include "sema/body/Schedule.hpp"
#include "sema/body/WaveDiagnostics.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/body/WorkerOutcome.hpp"
#include "sema/CheckProgram.hpp"
#include "sema/conformance/Registration.hpp"
#include "sema/conformance/AssociatedChecks.hpp"
#include "sema/conformance/DefaultMethods.hpp"
#include "sema/conformance/Requirements.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/Context.hpp"
#include "sema/DeclarationIndex.hpp"
#include "sema/effects/Capture.hpp"
#include "sema/effects/Record.hpp"
#include "sema/effects/Replay.hpp"
#include "sema/generics/Owner.hpp"
#include "sema/generics/InstanceBorrows.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/generics/SettleInstances.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/ConstArguments.hpp"
#include "sema/generics/ConstEvaluation.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/StorePlan.hpp"
#include "sema/generics/Bounds.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/generics/CallableBounds.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/BoundDiagnostics.hpp"
#include "sema/generics/MarkerBounds.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/StructuralBounds.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/incremental/CheckDirtyBodies.hpp"
#include "sema/incremental/StageBodies.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/Linear.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/LookupDiagnostics.hpp"
#include "sema/Visibility.hpp"
#include "sema/NameLookup.hpp"
#include "sema/passes/CSignatures.hpp"
#include "sema/passes/CSymbols.hpp"
#include "sema/passes/AnnotationDeclarations.hpp"
#include "sema/passes/BodySignatures.hpp"
#include "sema/passes/Declare.hpp"
#include "sema/passes/SignatureBounds.hpp"
#include "sema/passes/DistinctTypes.hpp"
#include "sema/passes/DeferredAssertions.hpp"
#include "sema/passes/TraitValidation.hpp"
#include "sema/passes/GlobalSignatures.hpp"
#include "sema/passes/FunctionSignatures.hpp"
#include "sema/passes/InterfaceSignatures.hpp"
#include "sema/passes/NominalSignatures.hpp"
#include "sema/passes/LayoutDirectives.hpp"
#include "sema/passes/TemplateSignatures.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/passes/ErrorWraps.hpp"
#include "sema/passes/Layouts.hpp"
#include "sema/passes/MarkerDeclarations.hpp"
#include "sema/passes/Prepare.hpp"
#include "sema/passes/Signatures.hpp"
#include "sema/passes/Units.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/Aliases.hpp"
#include "sema/types/Simd.hpp"
#include "sema/types/TemplateResolution.hpp"
#include "sema/types/LengthFolding.hpp"
#include "sema/types/FrameLayout.hpp"
#include "sema/types/LayoutQueries.hpp"
#include "sema/types/LanguageTypes.hpp"
#include "sema/types/ResolveAlias.hpp"
#include "sema/types/TypeLimits.hpp"
#include "sema/types/EnumBacking.hpp"
#include "sema/types/ArrayStorage.hpp"
#include "sema/types/CRepresentation.hpp"
#include "sema/types/Construction.hpp"
#include "sema/types/Facts.hpp"
#include "sema/types/NominalLayout.hpp"
#include "sema/types/Resolve.hpp"
#include "sema/types/ResultPositions.hpp"
#include "sema/types/VoidResult.hpp"
#include "sema/surface/Dependencies.hpp"
#include "source/PackageSpelling.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "support/StageTimer.hpp"
#include "model/BodySummaries.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Parser.hpp"
#include "syntax/PathSpans.hpp"
#include "syntax/Selection.hpp"
#include "Target.hpp"
#include "ValueRequirements.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace Agni
{

struct ExpectedType
{
    const Type* m_Ptr = nullptr;
    constexpr ExpectedType() noexcept : m_Ptr(nullptr)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    constexpr ExpectedType(std::nullopt_t) noexcept : m_Ptr(nullptr)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    constexpr ExpectedType(const Type* p) noexcept : m_Ptr(p)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    constexpr ExpectedType(const Type& t) noexcept : m_Ptr(&t)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    ExpectedType(const std::optional<Type>& o) noexcept : m_Ptr(o ? &*o : nullptr)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    ExpectedType(const OptionalType& o) noexcept : m_Ptr(o ? &*o : nullptr)
    {
    }
    constexpr explicit operator bool() const noexcept
    {
        return m_Ptr != nullptr;
    }
    [[nodiscard]]
    constexpr auto HasValue() const noexcept -> bool
    {
        return m_Ptr != nullptr;
    }
    constexpr auto operator*() const noexcept -> const Type&
    {
        return *m_Ptr;
    }
    constexpr auto operator->() const noexcept -> const Type*
    {
        return m_Ptr;
    }
    [[nodiscard]]
    auto ValueOr(const Type& fallback) const noexcept -> Type
    {
        return m_Ptr ? *m_Ptr : fallback;
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Matches OptionalType implicit conversion to std::optional<Type>.
    operator std::optional<Type>() const
    {
        return m_Ptr ? std::optional<Type>(*m_Ptr) : std::nullopt;
    }
};

// Non-replayable body effect (e.g. Closure) that still taints plain functions conservatively.
void RecordBodyEffect(Program& program, SummaryEffect effect);
// P2 b4: grows whenever a body check adds program-wide state (every registry a body may add to).
auto RegistryEffectMark(const Program& program) -> uint64_t;
// R4b b7 (D745): whether place `e` is reached through a shared reference (`self.m` with
// `self: &M`): a `&mut` field read there grants no write access (`&` of `&mut` is shared).
auto ThroughShared(const Expr& e) -> bool;
// L4: the type of `@build::embed(...)`: a shared view of static bytes.
auto EmbedBytesType() -> Type;
// L4: the type of `@build::embed_dir(...)`: `Slice<(StringView, Slice<u8>)>`.
auto EmbedDirType(Program& program, Unit& unit, Span span) -> Type;

class Checker : private FunctionContext
{
    const SemanticOptions k_Options;
    uint64_t* m_BodiesChecked;
    Source& m_S;
    Module& m_Module;
    Unit& m_Unit;
    Program& m_Program;
    // Expression diagnostics and local hover text can refer to inferred closure
    // and operation types even when no generic bound is involved. Keep that
    // context here; reflection and annotation values use the plain spelling.
    auto DisplayType(const Type& type) const -> std::string;
    auto Display(const Type& type) const -> std::string;
    StringUnorderedMap<Function*> m_Functions;
    std::unordered_set<std::string> m_CheckedClosures;
    std::vector<Module*> m_CachedReexportHomes;
    bool m_CachedReexportHomesReady = false;
    auto ReexportHomes() -> const std::vector<Module*>&;
    // D1106: a `pub(pkg)` method whose module belongs to another package than this unit's.
    auto ForeignPackageOnly(const Function& f, const Module& home) const -> bool;

    // D1105: a method found in `home` through a module import counts that import as used
    // (W0922), though the source may never spell its name.
    void NoteImportUse(const Module* home);
    BodySymbols m_Symbols{m_Program, m_Unit, m_S, m_Scopes};
    EditorLinks m_Links{m_Program, m_Unit, m_S, m_Scopes, m_Symbols};
    int m_IfFormLocals = 0; // D1121: `$ifN` locals of `return if ..;` statement forms

public:
    using BailKind = ThreadBailKind;

    auto Aborted() const noexcept -> bool
    {
        return HasThreadBail();
    }
    auto CurrentBail() const noexcept -> BailKind
    {
        return CurrentThreadBail();
    }
    void ClearBail() noexcept
    {
        ClearThreadBail();
    }
    void RecordStop(Source& source, Diagnostic diagnostic)
    {
        RecordThreadStop(source, std::move(diagnostic));
    }
    void FailNonthrowing(Source& source, std::string code, std::string msg, Span span)
    {
        RecordThreadStop(source, std::move(code), std::move(msg), span);
    }
    void RecordPoisoned() noexcept
    {
        RecordThreadPoisoned();
    }
    void RecordDeferred() noexcept
    {
        RecordThreadDeferred();
    }
    void RecordCancelled() noexcept
    {
        RecordThreadCancelled();
    }

    // Mirrors recover(source, body)'s error_limit(), E0002, last_failure(), and Poisoned
    // absorption semantics without throwing. A propagating stop (bare, foreign source, E0002),
    // deferred task, or cancellation leaves thread bail set for callers to check aborted().
    template <typename Body>
    auto RecoverNonthrowing(Source& source, Body&& body) -> bool
    {
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return false;
        }
        const auto k_Before = LastFailure().m_Count;
        const BailKind k_Saved = CurrentThreadBail();
        ClearThreadBail();
        body();
        const BailKind k_Bail = CurrentThreadBail();
        if (k_Bail == BailKind::None)
        {
            SetThreadBail(k_Saved);
            return true;
        }
        if (k_Bail == BailKind::Poisoned)
        {
            ClearThreadBail();
            return false;
        }
        if (k_Bail == BailKind::Stop)
        {
            const auto k_Mark = LastFailure();
            if (k_Mark.m_Count == k_Before || k_Mark.m_Source != &source || source.m_Diagnostics.empty() ||
                source.m_Diagnostics.back().m_Code == "E0002")
            {
                return false;
            }
            if (const size_t k_Limit = ErrorLimit(); k_Limit != 0 && source.m_Diagnostics.size() >= k_Limit)
            {
                FailNonthrowing(source, "E0002", ErrorLimitNote(k_Limit), source.m_Diagnostics.back().m_Span);
                return false;
            }
            ClearThreadBail();
            return false;
        }
        return false;
    }

    auto Symbols() -> BodySymbols&;

private:
    // UA.2 / UA.5 / M3: active `const for` handles (`std::meta::{Field,Variant,Method}`).
    enum class ConstForHandle : uint8_t
    {
        StructField,
        Variant,
        VariantField,
        Method
    };
    std::unordered_map<int, ConstForHandle> m_ConstForSymbols;
    std::unordered_map<int, Type> m_ConstForVariantEnums;
    std::unordered_map<int, Type> m_ConstForMethodTargets;
    bool m_UserAnnotationsChecked = false;
    bool m_AllowIndexWidening = false;

public:
    using ConstForReq = ProgramConstForReq;
    // UA2: a block `static_assert` in a generic / default body whose condition asks
    // `meta::has_hidden` about a type parameter; it holds per instance, so it is checked where the
    // body meets concrete types (a conformance using the default body, a concrete call).
    using StaticAssertReq = ProgramStaticAssertReq;
    using GenericCallEdge = ProgramGenericCallEdge;

private:
    std::vector<ConstForReq> m_FnConstForReqs;
    std::vector<StaticAssertReq> m_FnStaticAssertReqs;
    std::vector<ConcreteGenericCall> m_ConcreteGenericCalls;
    std::vector<GenericCallEdge> m_GenericCallEdges;

public:
    void ReplayConcreteGenericCall(const Function* fn, std::vector<Type> args, Unit* useUnit, Span callSpan);
    auto DefaultSelfHits() const -> const std::vector<std::pair<const Function*, std::string>>&;

private:
    std::vector<VoidCall> m_VoidCalls;
    ValueRequirements m_ValueRequirements;
    std::unordered_set<std::string> m_DefaultSelfEqParams;
    std::vector<std::pair<const Function*, std::string>> m_DefaultSelfEquatedHits;
    static auto DefaultInterfaceSelfParams(const Unit& u, const Function& fn) -> std::unordered_set<std::string>;
    static auto DefaultSelfTypesMatch(const Type& a, const Type& b, const std::unordered_set<std::string>& selfEqParams,
                                      std::vector<std::string>* matchedParams = nullptr) -> bool;
    auto MatchDefaultSelfTypes(const Type& a, const Type& b) -> bool;
    auto IsSelfRecordOk(const Type& t) -> bool;
    auto IsSelfEnumOk(const Type& t) -> bool;
    // The `extern C let / var` binding id at the root of place `e`, or -1.
    auto ForeignRoot(const Expr& e) const -> int;
    // The per-expression state a Stop can leave behind mid-expression, restored on scope exit
    // (a balanced expression already restored it, so restoring again is a no-op).
    class Unwind
    {
        Checker& m_Checker;
        size_t m_Depth, m_Loops;
        bool m_Constant, m_Unsized;

    public:
        explicit Unwind(Checker& owner)
            : m_Checker(owner), m_Depth(owner.m_Scopes.Size()), m_Loops(owner.m_LoopBreaks.size()),
              m_Constant(owner.m_ConstantInitializer), m_Unsized(owner.m_AllowUnsized)
        {
        }
        Unwind(const Unwind&) = delete;
        auto operator=(const Unwind&) -> Unwind& = delete;
        ~Unwind()
        {
            // pop_back, not resize: shrinking never allocates, and a destructor must not throw.
            while (m_Checker.m_Scopes.Size() > m_Depth)
            {
                m_Checker.m_Scopes.Pop();
            }
            while (m_Checker.m_LoopBreaks.size() > m_Loops)
            {
                m_Checker.m_LoopBreaks.pop_back();
            }
            m_Checker.m_ConstantInitializer = m_Constant;
            m_Checker.m_AllowUnsized = m_Unsized;
            m_Checker.ClearHintCache();
        }
    };
    // L10.6b: symbols bound by `async let` (mapped to their poll link_name).
    std::unordered_map<int, InternedString> m_AsyncLetPolls;
    // H7.4: E0802 for a `@codegen::target_feature` name the target's table lacks.
    void TargetFeatureDeclaration(const Function& f);
    // H7.4: E0851 unless every feature `f` needs is enabled here: an `unsafe { }` block, the
    // enclosing fn's own features (with what they imply), a has_feature guard, or the profile.
    auto EnabledTargetFeatures() const -> std::vector<std::string>;
    // H7.4 slice 2: a closure literal checked here inherits what this context enables. Sound
    // only because its body is checked right here at the literal (not when called), inside the
    // same guards, so the set it records is the one the body was checked under.
    void InheritTargetFeatures(Function& closure) const;
    void TargetFeatureUse(const Function& f, Span span, std::string_view use);
    // H7.5: the E0851 rule for `features` (a fn's own list or a vendor intrinsic's tag).
    void TargetFeatureNeed(const std::vector<std::string>& features, const std::string& callee, Span span,
                           std::string_view use);
    // H7.4: the literal names a has_feature `&&` chain proves (empty when it is no such chain).
    static void FeatureGuardNames(const Expr& e, std::vector<std::string>& names);
    // H7.4 slice 2: the names a false condition proves: `!chain` gives the chain's names, and
    // `a || b` false makes both false (their names joined). Anything else proves nothing.
    static void FeatureExitNames(const Expr& e, std::vector<std::string>& names);
    // H7.5 (spec 15 SIMD rule 9, D-H7.7): `x86_64::_mm_add_ps(a, b)`, a row of the generated
    // vendor table (arch_intrinsics.hpp) named through `std::arch::x86_64`, which declares only
    // the vendor vector types. Feature tags follow the E0851 rule; pointer parameters need
    // `unsafe` (E0830). Lowering replays the row's clang IR (lowering/arch.cpp).
    struct VendorRow
    {
        const Module& m_Owner;
        const ArchIntrinsic& m_Row;
    };
    auto FindVendorRow(const Expr& e) -> std::optional<VendorRow>;
    // A row's Agni spelling (`M128`, `const f32*`, `u32`, NEON `f32x4`) as a type.
    auto VendorType(const Module& owner, std::string_view spelled, Span span) -> Type;
    // H7.5 slice 4 (D-C395): an immediate operand (`_mm_shuffle_ps(a, b, 0x1B)`, NEON
    // `vgetq_lane_s32(v, 3)`) is a constant expression of a value clang accepts, else E0852;
    // lowering bakes it into a per-value thunk.
    void VendorImmediate(const ArchIntrinsic& row, const std::string& name, size_t index, const Expr& arg);
    auto VendorIntrinsic(E& e) -> bool;
    // H7.8 (D-H7.11): `fast::sin(x)` through `std::math::fast`, a compiler builtin
    // over `f32` / `Simd<f32, N>` (lowering/math_fast.cpp: inline polynomial IR, plain IEEE
    // mul / add, no FMA, so a lane equals the scalar result bit for bit).
    auto FindFastMathRole(const Expr& e) -> const FastMathRole*;
    static auto FastMathOperand(const Type& t) -> bool;
    // The operand type a fast call works in: the first argument's Simd<f32, N> hint, else f32
    // (an unsuffixed literal is f32 here).
    auto FastMathType(const E& e) -> Type;
    auto FastMathCall(E& e) -> bool;
    // H7.4 (spec 15 SIMD rule 8): `arch::has_feature("name")`, a literal name the target's table
    // knows (E0802); lowering folds profile features and reads the detected word otherwise.
    void HasFeatureCall(E& e);
    // `*p` nodes that are the projected root of a `&raw` operand: address only, no access.
    std::unordered_set<const Expr*> m_RawOperands;
    // A foreign name fails before its enclosing borrow or slice can run
    // foreign_root. Mark only the projected base, never an index or call argument.
    const Expr* m_BorrowedRoot = nullptr;
    struct BorrowRoot
    {
        const Expr*& m_Slot;
        const Expr* m_Saved;
        BorrowRoot(const Expr*& root, const Expr* place) : m_Slot(root), m_Saved(root)
        {
            while (place && (place->m_Kind == Expr::Kind::Member || place->m_Kind == Expr::Kind::Index) &&
                   !place->m_Args.empty())
            {
                place = place->m_Args[0].Get();
            }
            m_Slot = place;
        }
        BorrowRoot(const BorrowRoot&) = delete;
        auto operator=(const BorrowRoot&) -> BorrowRoot& = delete;
        ~BorrowRoot()
        {
            m_Slot = m_Saved;
        }
    };
    // D667: places checked as places, not read as values (assignment targets, borrow / `&raw`
    // operands, member / index bases); any other place rooted at a raw `*p` is a value read.
    std::unordered_set<const Expr*> m_PlaceOperands;
    struct PlaceMark
    {
        std::unordered_set<const Expr*>& m_Set;
        const Expr* m_Expr;
        PlaceMark(std::unordered_set<const Expr*>& marks, const Expr* marked) : m_Set(marks), m_Expr(marked)
        {
            m_Set.insert(m_Expr);
        }
        PlaceMark(const PlaceMark&) = delete;
        auto operator=(const PlaceMark&) -> PlaceMark& = delete;
        ~PlaceMark()
        {
            m_Set.erase(m_Expr);
        }
    };
    // D667: `let r = *p` copies the pointee out with no loan, like `p.read()` (D665): a value
    // read of a raw-rooted place whose type holds a borrow is E0102; `&*p` (D662) and writes
    // stay places. Generic instances re-check through `raw_value_read`.
    void RawValueCheck(Expr& e);
    struct DepthRestore
    {
        size_t& m_Depth;
        size_t m_Saved;
        DepthRestore(size_t& d, size_t value) : m_Depth(d), m_Saved(d)
        {
            m_Depth = value;
        }
        DepthRestore(const DepthRestore&) = delete;
        auto operator=(const DepthRestore&) -> DepthRestore& = delete;
        ~DepthRestore()
        {
            m_Depth = m_Saved;
        }
    };
    // D110: `move local.f..` of a field that needs cleanup -> record its path for lowering's
    // per-field drop flags. Whether the move is allowed is the borrow checker's call. In a
    // generic fn a field of a parameter type may need cleanup in some instance: record it too
    // (instances copy the paths; a flag whose field needs no cleanup there is never read).
    void RecordPartialMove(const Expr& moved);
    auto EnumNamed(const std::string& name, Span span, const std::shared_ptr<const TypeArguments>& args = nullptr)
        -> Enumeration*;
    auto VariantNamed(const std::string& name, Span span, ExpectedType expected = {}, const Expr* path = nullptr)
        -> std::optional<std::pair<Enumeration*, size_t>>;
    auto VariantField(const Enumeration& enumeration, size_t variant, const std::string& name, Span span)
        -> std::pair<const Field*, size_t>;
    auto ValidateSubpatternValues(const Type& type, std::vector<MatchValuePattern>& values)
        -> std::vector<MatchArm::FieldTest::Range>;
    void CheckMatchSubpattern(MatchArm& arm, MatchPattern& pat, const Type& expectedType, bool borrowed,
                              Type::Form refForm, const std::vector<size_t>& path, bool& refutable,
                              std::vector<std::string>& outBindings);
    // A variant sub-pattern (`.v`, `.v { f: p }`, `ok(p)`, `err(p)`): a tag test at `path`, then
    // its payload fields as sub-patterns below `path + [match_variant_step | v, field]`. The
    // rules of a variant arm apply (result form, destructor E0206, omitted payload fields).
    void CheckVariantSubpattern(MatchArm& arm, MatchPattern& pat, const Type& expectedType, bool borrowed,
                                Type::Form refForm, const std::vector<size_t>& path, bool& refutable,
                                std::vector<std::string>& outBindings);
    void CheckStructMatch(Expr& e, const Type& type, bool borrowed, const std::optional<Type>& expected,
                          bool statementContext);
    // D1107: `if c { a } else { b }` (parser if_expression, text "if") is a value match on the
    // bool c: the then arm matches 1 (true), the else arm is the catch-all. Arms follow the value
    // match rules (match_arm_body): one common type, `never` / leaving arms join any type.
    void CheckIfExpression(Expr& e, const std::optional<Type>& expected);
    // The end of an `if` expression's check: its type, and its statement form if it needs one.
    void IfArmsDone(Expr& e, const std::optional<Type>& common, bool allReturn, bool form);
    // D1120: `if let name = optional { a } else { b }` (parser if_expression: text "if let",
    // the then arm's one binding and no pattern) binds the payload like the `if let`
    // statement (spec l.263: a borrowed scrutinee binds `&T` / `&mut T`). It always takes the
    // statement form (`Stmt::Kind::IfLet` assigning the value).
    static auto IfLetName(const Expr& e) -> bool;
    void CheckIfLetName(Expr& e, const std::optional<Type>& expected);
    auto LocalName(const std::string& name, int symbol, const Type& type, Span span) const -> E;
    // What each arm of a statement-form `if` does with its value.
    struct ArmTarget
    {
        enum class Kind : uint8_t
        {
            Assign,
            Discard
        } m_Kind;
        std::string m_Name;
        int m_Symbol = -1;
        Type m_Type;
    };
    static auto IfForm(const Expr& e) -> bool;
    // An arm's statements followed by what it does with its value (a never call stays a call).
    auto ArmBlock(MatchArm& arm, const ArmTarget& target) -> S;
    // D1121: the statement form of the checked `if` expression `e`: an `if` / `if let`
    // statement (a `match` statement for an `if let` pattern) whose arms run their statements
    // and then assign or discard their value; an `else if` value nests the same way.
    auto IfStatement(Expr& e, const ArmTarget& target) -> S;
    // D1125: what the statement evaluates before a hoisted `if` must not observe its arms or
    // be observed by them: constants, reads of immutable locals (not through a `&mut` or a raw
    // pointer), member paths of those, and borrows of a local path (an address only).
    static auto InertPath(const Expr& e) -> bool;
    static auto InertOperand(const Expr& e) -> bool;
    // D1125: a statement-form `if` (registered) inside a larger expression of the statement at
    // `i` runs before the statement, into a fresh `$ifN` local read where it stood (`f(if ..)`,
    // `1 + if ..`, `let (a, b) = (if .., 2)`), when everything evaluated before it is inert
    // (inert_operand) and it runs on every path (not in a `match` arm or after `&&` / `||` /
    // `??`). Returns the statement's new index; what stays registered is E0901.
    template <class Registered>
    auto HoistStatementForms(Stmt& block, size_t i, const Registered& registered) -> size_t
    {
        Stmt& st = *block.m_Statements[i];
        std::vector<S> hoisted;
        bool blocked = false;
        auto hoist = [&](E& slot, bool borrowed)
        {
            const Type k_Type = slot->m_Type;
            const Span k_Span = slot->m_Span;
            const std::string k_Name = "$if" + std::to_string(++m_IfFormLocals);
            auto local = MakeStmt();
            local->m_Kind = Stmt::Kind::Binding;
            local->m_Span = k_Span;
            local->m_Name = k_Name;
            local->m_Type = k_Type;
            local->m_Annotation = k_Type;
            local->m_MutableBinding = true;
            local->m_Symbol = m_Symbols.Bind(k_Name, k_Type, true, k_Span);
            const ArmTarget k_Target{ArmTarget::Kind::Assign, k_Name, local->m_Symbol, k_Type};
            auto form = IfStatement(*slot, k_Target);
            E read = LocalName(k_Name, local->m_Symbol, k_Type, k_Span);
            if (!borrowed && (k_Type.NeedsCleanup() || !k_Type.Copyable()))
            {
                auto moved = MakeExpr();
                moved->m_Kind = Expr::Kind::Move;
                moved->m_Text = "move";
                moved->m_Type = k_Type;
                moved->m_Span = k_Span;
                moved->m_Args.push_back(std::move(read));
                read = std::move(moved);
            }
            slot = std::move(read);
            hoisted.push_back(std::move(local));
            hoisted.push_back(std::move(form));
        };
        auto visit = [&](auto& self, E& e, bool borrowed) -> void
        {
            if (!e || blocked)
            {
                return;
            }
            if (registered(e.Get()))
            {
                if (borrowed && e->m_Type.NeedsCleanup())
                {
                    // `&if ..` of an owner: the local would drop at the block end, not with the
                    // statement as a temporary does.
                    blocked = true;
                    return;
                }
                hoist(e, borrowed);
                return;
            }
            if (e->m_Kind == Expr::Kind::Match ||
                (e->m_Kind == Expr::Kind::Binary && (e->m_Text == "&&" || e->m_Text == "||" || e->m_Text == "??")))
            {
                if (!e->m_Args.empty())
                {
                    self(self, e->m_Args[0], false);
                }
                blocked = true;
                return;
            }
            if (e->m_Kind == Expr::Kind::Borrow && !e->m_Args.empty() && InertPath(*e->m_Args[0]))
            {
                return;
            }
            const bool k_Borrows = e->m_Kind == Expr::Kind::Borrow;
            const size_t k_N = e->m_Args.size();
            for (size_t step = 0; step < k_N; ++step)
            {
                const size_t k_K = e->m_OperandsFirst && k_N > 1 ? (step + 1) % k_N : step;
                self(self, e->m_Args[k_K], k_Borrows);
            }
            if (!InertOperand(*e))
            {
                blocked = true;
            }
        };
        switch (st.m_Kind)
        {
        case Stmt::Kind::Binding:
        case Stmt::Kind::Expression:
        case Stmt::Kind::Discard:
        case Stmt::Kind::Return:
            visit(visit, st.m_Expr, false);
            break;
        case Stmt::Kind::Assign:
            if (st.m_Op == "=" && st.m_Place && InertPath(*st.m_Place))
            {
                visit(visit, st.m_Expr, false);
            }
            break;
        case Stmt::Kind::If:
        case Stmt::Kind::IfLet:
            visit(visit, st.m_Condition, false);
            break;
        case Stmt::Kind::Match:
            if (st.m_Expr && st.m_Expr->m_Kind == Expr::Kind::Match && !st.m_Expr->m_Args.empty())
            {
                visit(visit, st.m_Expr->m_Args[0], false);
            }
            break;
        case Stmt::Kind::Block:
        case Stmt::Kind::While:
        case Stmt::Kind::For:
        case Stmt::Kind::Break:
        case Stmt::Kind::Continue:
        case Stmt::Kind::Defer:
        case Stmt::Kind::ConstFor:
            break;
        }
        const size_t k_Count = hoisted.size();
        block.m_Statements.insert(block.m_Statements.begin() + static_cast<std::ptrdiff_t>(i),
                                  std::make_move_iterator(hoisted.begin()), std::make_move_iterator(hoisted.end()));
        return i + k_Count;
    }
    // D1121: the block statement at `i` holds a statement-form `if` (registered past `mark`)
    // as its whole value: `let x = if ..;` becomes `let x;` (no initializer: the lowering and
    // the borrow check take it as moved out) then the `if` statement assigning x; `return if
    // ..;` assigns a fresh `$if` local first; `discard if ..;` discards in each arm; `x = if
    // ..;` assigns x. Returns the index of the last statement it made. Any other place stays
    // E0901.
    auto IfStatementForm(Stmt& block, size_t i, size_t mark) -> size_t;
    void CheckMatch(Expr& e, const std::optional<Type>& expected, bool statementContext);
    // L8 (D649): the guard runs with the arm's bindings in scope and must not move anything
    // (a failed guard re-dispatches to later arms, which still see the scrutinee whole).
    static auto GuardMove(const Expr& e) -> const Expr*;
    void MatchGuard(MatchArm& arm);
    // RF2.d.2 (P-011, D1068): a block yields no value (no implicit tail, explicit `return`), so
    // a block arm of a value-producing match must leave: it ends in `return` or a `never` call
    // (panic) on its one straight-line path. `break` / `continue` and nested control flow in
    // such an arm stay E0901 for now (the borrow checker walks the arm inside the expression).
    // D1107: an `if` expression arm `{ statements.. value }` (arm.expr after arm.body) takes the
    // same straight-line statements, and none may leave (the value would be unreachable).
    // D1121: an `if` expression arm may hold any statements: nested control flow, `break` /
    // `continue`, or `return` after it. Such an `if` takes its statement form once checked
    // (if_statement_form), so lowering and the borrow check see an `if` statement assigning
    // the value; `if_statement_form_needed` (member, beside allow_meta_receiver) tells
    // check_if_expression to register it.
    void ValueMatchBlockArm(MatchArm& arm, bool ifArm);
    // D1107: an expression arm (or an `if` arm's value) that calls a `never` fn (a panic,
    // `process::exit`) leaves: it joins any arm type, like a leaving block arm. Such a call's
    // natural type is void (Function::never_result), so a void call is checked without the
    // arms' expected type and leaves when the checked call terminates.
    auto VoidCallValue(const E& value) -> bool;
    void MatchArmBody(MatchArm& arm, std::optional<Type>& common, bool statementContext, bool& allReturn,
                      bool ifArm = false);
    // Integer / char match (R2.2, D539-D543): literal, inclusive-range and or-patterns. Patterns
    // never overlap (E0311), so lowering may test them in any order; without `_` the patterns
    // must cover the whole domain (E0310).
    void CheckValueMatch(Expr& e, const Type& type, const std::optional<Type>& expected, bool statementContext);
    // These shortcuts take one unqualified type and a member. The parser keeps
    // both separators as dots in text, but `::` always requires module lookup.
    static auto SimpleTypeMemberCall(const Expr& e) -> bool;
    auto CharFromU32(const Expr& e) const -> bool;
    // D687 (H2.5, was D556 std-only): `StringView.from_utf8_unchecked(bytes)` is an ordinary
    // unsafe operation (history.md#raw-memory list item 9) wherever `StringView` names the std
    // type: imported (any alias) or, inside the shipped std, by its bare name.
    auto RetypePrimitive(const Expr& e) const -> bool;
    // H2.2c (D573): `Slice.from_raw_parts(..)` / `SliceMut.from_raw_parts_mut(..)`; DF.3c
    // (D772): the split anchor `SliceMut.from_raw_parts_split(anchor, ..)`.
    // RF1.j (F-016): `Slice<u8>.from_raw_parts(..)` writes the element type on the type.
    auto RawViewCall(const Expr& e) const -> bool;
    void ExpandName(E& e);
    // R4c c5 (D472): `Pair<u8, u64> { .. }` / `new Pair<..> { .. }` (args on a struct
    // literal) and `Opt<u8>.some { .. }` / `Opt<u8>.none` (args on a generic enum's variant
    // path) name instances; other args on a type (`Pair<u8>.make()`) wait for slice 2.
    // A struct literal's written type: its args (`Pair<u8, u64> { .. }`), or for a bare
    // generic name the expected instance of that template (`let p: Pair<u8, u64> = Pair {..}`).
    // c5 slice 7 (D485): a bare generic literal (`Pair { a: 1u8, b: 2 }`) with no expected
    // instance infers the template's params from its field values like a generic call infers
    // from its args: a value that tells its type (name, borrow, typed literal) without being
    // checked binds first, anything else is checked alone (`2` -> i32) and coerced after.
    // `checked` marks the args already checked. Templates with const params need args.
    // `Opt.some { .. }` naming a generic enum template bare (no `Opt<u8>.some`).
    auto BareGenericVariant(const Expr& e) -> const Enumeration*;
    auto InferLiteral(E& e, const std::optional<Type>& expected, std::vector<bool>& checked) -> std::optional<Type>;
    auto LiteralType(const Expr& e, const std::optional<Type>& expected) -> Type;
    auto TemplatePath(const Expr& e) -> bool;
    // c5 slice 6 (D483): `Twin<u8>.make()` through a generic alias calls the target template's
    // method on the expanded instance (`Pair<u8, u8>.make()`). An alias whose target template
    // lives in another module keeps E0901.
    // The text naming `name` of module `module_name` from this unit (own module, an imported
    // symbol, or an imported module's alias), or "" when it has none.
    auto SpellingFromUnit(const std::string& moduleName, const std::string& name) -> std::string;
    // D476 + RF2.d.2 (F-031): `Alias<A>.m()` / `Alias.m()` through a type alias calls the
    // target's method: the text becomes the target's template (`Flags.empty`) and its args
    // move onto the type, as if written `Flags<Feature>.empty()`.
    void AliasOwnerCall(const E& e);
    // IS1 A6 slice 2 (D720): `Vec3.Mul<f32>.mul(v, x)` calls the qualified member declared as
    // `Vec3.Mul<f32>.mul` (the parser leaves `Vec3.Mul.mul` with the args on the type; a
    // non-generic qualifier `Sq.Score.score(s)` is already its key). The written spelling must
    // match the declaration's (D719); anything else keeps the generic-call path.
    // D726: `m::Vec3.Mul<f32>.mul`, `Vec3.Mul<F>.mul` (module path, import alias, type
    // alias): the qualified member of this module or an import whose owner and qualifier
    // read the same once canonical. Returns the callee text find_function reads (the key,
    // behind the import's alias when foreign), or "" (the generic-call path).
    // is1-a7b review: the caller's reading of the qualifier wins; the owner's module reads it
    // only when the caller names no interface by it (a local `interface Mul` shadows). Members
    // of one canonical owner + qualifier in two modules -> E0416.
    auto ResolvedQualifiedCall(const std::string& ownerText, const Type& qualifier, const std::string& method,
                               Span span) -> std::string;
    void QualifiedMemberCall(const E& e);
    // H4.3: `m::S.rest` / `m::S.rest(..)` with `S` another module's static -> a member /
    // method chain on the place `m::S` (a qualified constant's members stay a value path).
    void StaticPath(Expr& e);
    void ValidateQualification(const E& e);
    auto ModuleImport(const std::string& name) -> bool;
    void DereferenceOne(E& e);
    void Dereference(E& e);
    auto ResolveField(const Type& type, const std::string& name, Span span, bool failMissing = true)
        -> std::pair<const Field*, size_t>;
    // `m.C.x.y` (as `m::C.x.y` folds): where `m.C` ends when `m` is a module and `C` one of its
    // constants or statics while `C.x.y` is no member of it; else npos.
    auto QualifiedValueEnd(const std::string& name) -> size_t;
    auto Qualified(const std::string& name, Span span) -> std::pair<Module*, std::string>;
    // A failed signature makes every call silent (D201).
    auto Usable(Function* function) -> Function*;
    // R4-1 (D946): `T.name(..)` / `T.I.name(..)` with T a type parameter of the current fn
    // (owner params included): its bound param, else nullptr (a local `T` wins).
    auto StaticBoundParam(const std::string& name) const -> const GenericParam*;
    // R4-11 (D1011): `T.NAME` on a type parameter bounded by an interface declaring `const
    // NAME: X;` is an X whose value each instance takes from its conformance (instances.cpp
    // clone: bound_interface on a Name); `X.NAME` on a local type reads the conformance's
    // constant `X.NAME` like any constant. False when the name is neither. `index` = record
    // the name for the editor (false from hint(), which expression() follows).
    auto AssociatedConstant(Expr& e, bool index = true) -> bool;
    // D1113: `f32.from_bits(b)` = a static fn a module declares on a scalar type (`pub fn
    // f32.from_bits(..)` in std::math), found in this module or an imported one (as impl_method
    // scans); none -> nullptr and the dotted name stays a module path. Two homes = E0101.
    auto ScalarStatic(const std::string& name, Span span) -> Function*;
    auto FindFunction(const std::string& name, Span span) -> Function*;
    // R4c c3 (D115): `value.m(..)` on a type parameter: only its bounds give methods. The
    // requirement's signature with Self = the parameter, synthesized once per (param, name).
    std::map<std::pair<const GenericParam*, std::string>, std::unique_ptr<Function>> m_BoundMethods;
    std::vector<std::unique_ptr<Function>> m_DynMethods; // R4d d1: `&I` call callees
    auto BoundSignatureType(const Type& want, const Type& self, Unit& owner, Span span,
                            const Interface* bound = nullptr) -> Type;
    static auto MentionsRequirementSelf(const Type& t) -> bool;

    // A call through a requirement (generic bound or `&I`) returns a borrow from the inputs the
    // requirement's `from a[, b]` names (else the borrowed receiver, else the first borrowed
    // input), found on the synthesized parameters. Requirements carry only the written names,
    // never resolved indices, so the call site must resolve them or its loans fall on `self`.
    // D770: the result's only borrows are `ref` projections of `param` (`P.X` or `P.X?`).
    static auto CarriedProjection(const Type& result, const std::string& param) -> bool;
    static void RequirementBorrowSources(Function& f, const Function& requirement);
    // `qualified` = "I.name" for a static `T.I.name(..)` call (R4-1): only bound I counts,
    // and two bounds giving an unqualified `T.name` / `x.name` are E0416.
    auto BoundMethod(const Type& type, const std::string& name, Span span, const std::string* qualified = nullptr,
                     bool failMissing = true) -> Function*;
    // R4d d1 (spec 11 Object safety, D946): why requirement `r` is not callable through an
    // interface reference, or "" when it is. Callable = a `self: &Self` / `&mut Self`
    // receiver, no generics of its own, no other `Self` in the signature.
    static auto DynRefusal(const Function& r) -> std::string;
    auto InterfaceUnit(const Interface& interface) -> Unit&;
    // R4d d1: the synthetic callee of `r.m(..)` with `r: &I` / `&mut I` (a dynamic call through
    // the vtable slot of requirement `m`); its receiver parameter is the receiver's own type.
    auto DynMethod(const Type& receiver, const std::string& name, Span span) -> Function*;
    // A method call's callee: the vtable slot for an `&I` receiver, else find_method's.
    auto AnyMethod(const Type& receiver, const std::string& name, Span span) -> Function*;
    // CI.3 (D-CI3-2): `v.f(..)`'s callee: a method `f` first; with none, a field `f` of
    // fn-pointer type (`*field`, the call goes through it like `(v.f)(..)`).
    auto MethodOrField(const Type& receiver, const std::string& name, Span span, const struct Field** field,
                       bool failMissing = true) -> Function*;
    // R4d d3 slice 3 (D748): `&c` / `&mut c` of a capturing closure -> `&Fn(A): R` /
    // `&mut FnMut(A): R`: a d1 Cast whose one-slot vtable holds the closure's fn (it takes the
    // env pointer first, so the data pointer is its `$env`). Loans: the Cast passes its source's
    // through like any `&I` (src/borrow), so the env stays borrowed while the ref lives.
    void FnInterfaceCoercion(E& e, const Type& target);
    // R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` -> `own Env`, coerced to `own Fn(..)`
    // where one is expected. All-owned rule: an env holding a borrow cannot leave its frame, so
    // every capture must be a `[move x]` (or a copied value without loans).
    void BoxedClosure(E& e, ExpectedType expected, ExpectedType callbackResult = {});
    void OwnedInterfaceCoercion(E& e, const Type& target);
    // `own Env` -> `own Fn(..)`: the d1 vtable Cast of fn_interface_coercion over an owner (the
    // data pointer is the box); the source moves into the fat owner.
    void OwnedClosureCoercion(E& e, const Type& target);
    // R4d d1: `&T` / `&mut T` -> `&I` / `&mut I` for a T implementing I: a Cast carrying the
    // (T, I) vtable (link_name) and its slots in requirement order (field_names; "" = a
    // requirement not callable through `&I`, D946). Layout: notes history.md#r4-foundations d1.
    void InterfaceCoercion(E& e, const Type& target);
    // R4c c3 slice 2 (D115, D459-D461): a call to a generic fn. Each type parameter binds from
    // the explicit `f<..>` arguments, else the expected result type, else the arguments (left to
    // right); each binding must satisfy its bounds. Returns the substituted result type.
    static auto ParameterIndex(const Function& f, const Type& t) -> std::optional<size_t>;
    static auto LengthMentionsUnbound(const Function& f, const Expr& e, const Bindings& bound) -> bool;
    auto MentionsUnbound(const Function& f, const Type& t, const Bindings& bound) const -> bool;
    // R4c c5: an instance's template and arguments (null for any other type).
    auto InstanceParts(const Type& t) const -> std::pair<const void*, const std::vector<Type>*>;
    // Returns `T` when `t` is an instantiated `std::collection::array_list::ArrayList<T>`.
    auto ArrayListElement(const Type& t) const -> const Type*;
    // Binds the unbound parameters `pattern` mentions from `actual`; false on a shape clash or
    // a conflicting earlier binding. `&T` also matches `&mut X` (the call reborrows).
    auto Unify(const Function& f, const Type& pattern, const Type& actual, Bindings& bound) -> bool;
    // A `fn(A): R` bound signature with the call's inferred args substituted.
    auto SubstituteSignature(const Function& f, const Type& sig, const Bindings& bound) -> Type;
    // R4d d3 slice 2 (D747): `argument` meets `F: Fn(sig)` / `FnMut(sig)` when it is a closure
    // type of that signature (an FnMut closure only for FnMut), a plain `fn(sig)` pointer, or an
    // enclosing generic fn's own Fn-bounded parameter of the same signature.
    auto MeetsFnBound(const GenericParam& p, const Type& sig, const Type& argument) -> bool;
    // SA.9 (spec 11): the call-interface conformance of a concrete type. A closure type conforms
    // to `Fn` / `FnMut` / `FnOnce` by its body (D752); a native `fn(A): R` pointer conforms to
    // `Fn(A): R` (so to FnMut and FnOnce too): no conversion rule, the pointer is one more
    // conforming type. An `extern C fn(..)` pointer does not conform.
    auto ResolveFnConformance(const Type& argument) const -> std::optional<FnConformance>;
    // The native `fn(..)` signature a conforming closure type or fn pointer carries (D861).
    auto FnArgumentSignature(const Type& argument) const -> std::optional<Type>;
    // The enclosing generic fn's Fn-bounded parameter `t` names, else nullptr.
    auto FnBounded(const Type& t) const -> const GenericParam*;
    auto Substitute(const Function& f, const Type& t, const Bindings& bound) -> Type;
    static auto CallableArgumentSpan(const Expr& call, const Function& f, const GenericParam& p) -> std::optional<Span>;
    auto SubstituteCallResult(const Expr& call, const Function& f, const Bindings& bound) -> Type;
    auto Satisfies(const Type& type, const Interface* interface) -> bool;
    auto GenericCall(E& e, const Function& f, const std::optional<Type>& expected, bool instance) -> Type;
    // R4c c2 slice 4 (D570): every method of an enum or a primitive comes from an impl. Lookup
    // searches this module, the enum's module and this module's imports (coherence keeps each
    // impl in the interface's or the type's module), never other modules; two matches = E0101.
    auto ImplMethod(const Type& type, const std::string& name, Span span, bool allowMiss = false) -> Function*;
    // c5 slice 4: an inherent `fn Opt.m` of an enum (an instance's = its template's), in the
    // enum's module; nullptr when there is none (impl methods are impl_method's).
    auto EnumMethod(const Type& type, const std::string& name, Span span) -> Function*;
    // IS1 A6 (D719): the qualified members `fn T.I<A>.m` named `T.m` answer `v.m()` when one
    // distinct key is left (poisoned / duplicate-key members skipped); several -> E0416 naming
    // each qualified call. nullptr when there is none.
    auto QualifiedCandidate(const std::vector<Function*>& qualified, const Module& owner, const std::string& typeName,
                            const std::string& name, Span span) -> Function*;
    // R5c.1 (D-R5c.10): a sealed std method of a built-in receiver (`type` with references
    // stripped): a view (`Slice` / `SliceMut` methods both answer, the receiver's mutability
    // is checked as an argument), an int / float or StringView. Any loaded std unit counts
    // (D-C292); lookup goes through the signature pass's name index (`program.sealed_methods`).
    auto SealedMethod(const Type& type, const std::string& name) -> Function*;
    // D779 / sv-std3: whether the shipped std `module` (one of sealed_method_modules) declares
    // `fn <owner>.<name>` (a bounded owner `fn Slice<T: ops::Eq>.name` too), read from its source
    // on this error path only (the module is not loaded): the editor's open text first (the
    // loader's SourceProvider overlay), else the disk file.
    auto StdModuleDefines(std::string_view stdModule, std::string_view owner, std::string_view name) const -> bool;
    // D779: an unknown method on a sealed owner (the StringView lang item, a Slice / SliceMut
    // view). Its std methods are sealed (D778, R5c.1) and answer only once their module is
    // loaded (D-C292): a name the module declares gets the import hint, any other the plain
    // unknown method (a typo).
    void SealedMissingMethod(const std::string& shown, std::string_view stdModule,
                             std::initializer_list<std::string_view> owners, const std::string& name, Span span);
    auto FindMethod(const Type& receiverType, const std::string& name, Span span, bool failMissing = true) -> Function*;
    // H3.2a (history.md#layout-control "Packed", spec section 15 rule 2): a reference promises its
    // type's alignment, which a packed field place may not have.
    auto NaturalAlignment(const Type& type) -> uint64_t;
    // H3.3a (history.md#layout-control "Bitfields", L18): a constant written to a
    // `@layout::bits(W)` field must fit W bits (run-time values: P0004 in lowering).
    void BitConstant(uint64_t width, const Type& field, const Expr& value);
    // H3.3a (L19): a bitfield shares its storage unit's bytes, so it has no address.
    void RefuseBitfieldBorrow(const Expr& place, const std::string& what);
    void RefusePackedBorrow(const Expr& place, const std::string& what);
    void Receiver(E& e, const Type& expected);
    // SA.6 slice 3 (D-C296): an `@runtime::builtin` fn has no body and no symbol; the compiler
    // binds only a direct call (memory_intrinsic). A fn value or any other reference is refused.
    void RefuseBuiltinReference(const Function& f, Span span);
    // R4d d2 (spec 11 Function pointers): a non-local name that names a function (not a
    // constant) in a value position, else nullptr. Leaves every other name to lookup().
    auto NamedFunctionValue(const std::string& name, Span span) -> Function*;
    // D-C369 (H6.1b): a generic fn named with explicit type args (`f<u32>`, `Box<u8>.cb`) as
    // a value: the args bind as for a call with no arguments (generic_call records the
    // instance and its link name; bounds, arity and inference errors are the call's), and the
    // pointer type is the substituted signature.
    auto GenericFunctionValue(E& e, const Function& f) -> Type;
    // The `fn(..)` pointer type of `f` (E0901 for the forms a pointer cannot carry yet);
    // `bound` = a generic fn's instance args (D-C369).
    auto FunctionPointerOf(const Function& f, Span span, const Bindings* bound = nullptr) -> Type;
    // A Fn-family bound erases the closure's 'from' clause. The generic body must
    // hold every possible input until the result dies. Slot zero is the callee,
    // including when an instance will call through a borrowed closure.
    void CheckClosureBoundCall(E& e, const Type& sig, bool lending = false);
    // R4d d2: `f(x)` through a local fn pointer, `(e)(x)` / `a[i](x)` (parser: text "", args[0]
    // = the callee). False for every other call. `callee_checked`: args[0] is checked already
    // (CI.3: the Member a `v.f(x)` call through a fn-pointer field made).
    auto FnPointerCall(E& e, bool calleeChecked = false) -> bool;
    // H9.1a (spec 14 C variadic imports, D-C66): an argument in a `...` slot must already have a
    // C default-promoted type; Agni never promotes implicitly (E0870 names the explicit fix).
    void VariadicArgument(E& arg);
    auto Lookup(const std::string& name, Span span) -> Binding;
    // R4d d2: a name (or the root of `a.b`) inside a closure literal that names an enclosing
    // param / local and is not bound in the closure's own scopes. Checked before any module
    // constant / fn / import lookup, so a same-named module item cannot silently stand in for
    // the capture.
    void RefuseCapture(const std::string& name, Span span);
    // RF2.d.7 (Veyl): a non-capturing literal generic over the enclosing fn's parameters (the
    // parser gave it them, D755).
    auto ParametricClosure(const Function& f) const -> bool;
    // R4d d3: `$closure<N>` when it names a closure literal of this module that captures.
    auto CapturingClosure(const std::string& name, Span span) -> Function*;
    void InferClosure(Function& f, ExpectedType output, bool forceBody = false);
    // R4d d3 (D746): a capturing closure literal = an initializer of its anonymous ref struct
    // `mod.$closure<N>$env` whose fields borrow the captures (`&x`, or `&mut x` when the body
    // mutates x), so the b6 / b7 engine holds the loans to the value's last use. The closure fn
    // gets the hidden first param `$env: &Env` (Fn) / `&mut Env` (FnMut).
    void ClosureValue(E& e, Function& closure, const std::optional<Type>& expected, ExpectedType output);
    // D746: does `x.m(..)` on a T take `self: &mut T`? A method found on a struct decides; an
    // unknown one (enum, impl, interface, missing) is conservatively mutating.
    // H4.6: does `callee(..)` take argument `index` as `&mut`? A free function of this module by
    // name; a closure parameter (`$param.f`) or capture (`$outer.f`, ScanClosure) by its
    // `fn(..)` pointer type. Anything else (a body local, an Fn-bounded value) is unknown: no.
    template <typename Sources>
    auto PassesMutably(const Function& closure, const Sources& sources, const std::string& callee, size_t index) const
        -> bool
    {
        const auto k_MutableSlot = [&](const Type& held)
        {
            return held.m_Form == Type::Form::FnPointer && held.m_Params && index < held.m_Params->size() &&
                   (*held.m_Params)[index].m_Form == Type::Form::MutableReference;
        };
        if (callee.starts_with("$param."))
        {
            const auto k_Name = std::string_view(callee).substr(7);
            const auto k_At = std::ranges::find_if(closure.m_Parameters,
                                                   [&](const auto& p)
                                                   {
                                                       return p.m_Name == k_Name;
                                                   });
            return k_At != closure.m_Parameters.end() && k_MutableSlot(k_At->m_Type);
        }
        if (callee.starts_with("$outer."))
        {
            const auto k_Name = std::string_view(callee).substr(7);
            for (size_t i = 0; i < closure.m_ClosureCaptures.size() && i < sources.size(); ++i)
            {
                if (closure.m_ClosureCaptures[i].m_Name == k_Name)
                {
                    const Type& held = sources[i].m_Type;
                    return k_MutableSlot(held.Reference() && held.m_Element ? *held.m_Element : held);
                }
            }
            return false;
        }
        const auto k_Found = m_Functions.find(callee);
        if (callee.empty() || k_Found == m_Functions.end() || !k_Found->second ||
            index >= k_Found->second->m_Parameters.size())
        {
            return false;
        }
        return k_Found->second->m_Parameters[index].m_Type.m_Form == Type::Form::MutableReference;
    }
    auto MutatingMethod(const Type& type, const std::string& name) -> bool;
    auto EnvTypeFieldMutable(const Type& env, size_t i) -> bool;
    // Lossless widening is implicit: same signedness to wider, or unsigned to a wider signed
    // type (SO.2 D935: `u8` -> `i16`). Narrowing and signed -> unsigned keep `as`.
    static auto Widens(const Type& from, const Type& to) -> bool;
    static auto IndexWidens(const Type& from, const Type& to) -> bool;
    void CheckIndexOperand(E& idx);
    // This diagnostic precedes payload checking. Inspect literals and existing
    // bindings without invoking expression() or committing another diagnostic.
    auto FieldMayMatch(const Expr& value, const Type& field) const -> bool;
    // A qualified constructor has already resolved through its module or alias.
    // Only a contextual .tag can acquire different identities in the two arms.
    auto VariantPayload(const Expr& e, const Type& arm, const Enumeration* declared) const -> bool;
    static auto MatchesPayload(const Expr& e, const Type& arm) -> bool;
    static auto CastFits(const Expr& e, const Type& target) -> bool;
    // The checker can diagnose just an operand, e.g. the x in -x or x+1.
    // Never attach a conversion to that operand in place of the whole RHS.
    auto WholeConversion(Span span) const -> bool;
    auto ReturnBorrowInput(const Expr& e) const -> bool;
    void RejectMismatch(const E& value, const Type& target, const std::string& message, bool constructor = false,
                        const Enumeration* declared = nullptr);
    void Coerce(E& e, const Type& target);
    auto Integer(const Expr& e, const Type& t, bool negative = false) -> Wide;
    // c7 slice 5 (D738): may `e` be checked before its sibling literal, with no expected type?
    // Yes when it holds no untyped number literal, or when it is (a member of) a call to a
    // generic fn whose result is a projection `T.Output` (its type comes from a conformance,
    // never from literal defaulting; `scale(v, 3.0).x != 6.0`).
    auto CheckableFirst(const E& e) -> bool;
    auto Floating(const Expr& e, const Type& target) -> double;
    // H4.2 (history.md#memory-model B, D-H4.3): `Atomic<T>` from std::atomic (an instance), or
    // null.
    auto AtomicStructure(const Type& type) const -> const Structure*;
    // The result type of an Atomic<T> method (hints), or nothing.
    auto AtomicMethodType(const Type& receiver, const std::string& name, Span span) -> std::optional<Type>;
    // The type `MemoryOrder` (std::atomic), loaded whenever Atomic<T> / a fence is in use.
    auto MemoryOrderType(Span span) -> Type;
    // E0861: an ordering argument must be a `MemoryOrder` case written at the call
    // (`.acquire`, `MemoryOrder.acquire`) and valid for the operation (`role`).
    auto AtomicOrder(E& arg, std::string_view role) -> std::string;
    // E0860: only lock-free atomics exist (spec 12 Atomics rule 2, history.md#memory-model B
    // table). The type check runs where an `Atomic<T>` instance is made (`AtomicLockFree`), so
    // the operation check only has the operation / T match left.
    void AtomicWidth(const Type& value, const AtomicOperation& op, Span span);
    // `a.load()`, `a.store_explicit(v, .release)`, ..: rewritten to Expr::Kind::PointerMethod
    // `atomic.<op>` (args = `&Atomic<T>` + the values, link_name = the orderings `a[,b]`,
    // cast_type = T); false when `e` is no Atomic<T> method.
    auto AtomicMethod(E& e) -> bool;
    // `atomic::fence(.acquire)` / `atomic::compiler_fence(.seq_cst)`; false for any other call.
    // H4.2b (D867): also the bare `fence(..)` after `import std::atomic::fence;`.
    auto AtomicFence(E& e) -> bool;
    // Built-in array/view methods: `len()` gives usize; `slice(start, end)` gives a view that is
    // mutable when the receiver is a mutable reference (the checker refines this by expectation).
    static auto ArrayMethod(const Type& receiver, const std::string& name) -> std::optional<Type>;
    // H2.2a built-in methods on `T*` / `const T*` (history.md#raw-memory Provenance lowering,
    // Unsafe operations row 3; D588 for the `T*?` results).
    enum class PointerOperand : uint8_t
    {
        None,
        Count,
        Offset,
        Origin,
        Address,
        Value
    };
    struct PointerMethodInfo
    {
        bool m_Unsafe;
        bool m_Arithmetic; // needs a sized pointee (GEP element / size_of divisor)
        PointerOperand m_Operand;
    };
    static auto LookupPointerMethodInfo(const std::string& name) -> std::optional<PointerMethodInfo>;
    // The result type of `receiver.name(..)` (receiver a pointer, name in the table); nothing
    // when it depends on a missing or wrong `cast<U>` argument or a wrong cast direction.
    auto PointerMethodType(const Type& receiver, const std::string& name, const TypeArguments* typeArgs)
        -> std::optional<Type>;
    void PointerMethod(E& e);
    // R6a.7 slice 3: the `c enum` a path prefix names (`Status`, `m::Status`), else null. No
    // failure on a non-type prefix (`local.field`), so Name checking may ask first.
    auto CEnumNamed(const std::string& name) -> const Structure*;
    // The constant `E.member` (or `.member` against an expected E) of a c enum, else null.
    auto CEnumMember(const std::string& text, ExpectedType expected)
        -> std::pair<const Structure*, const Structure::CEnumMember*>;
    // The member's value as a checked literal of the representation (sign kept as a unary).
    auto CEnumLiteral(const Structure::CEnumMember& member, Span span) -> E;
    // `E.member` -> the identity "distinct_repr" over its literal (type E), like E.from_raw(v).
    auto CEnumConstant(E& e, ExpectedType expected) -> bool;
    // H3.1c (D-C63): `D.from_repr(t)` -> D and `d.repr()` -> T, the only conversions of a
    // `distinct D: T`. Both become the identity Expr::Kind::PointerMethod "distinct_repr" (args =
    // {operand}): D lowers to T, so lowering passes the value through.
    // The type a `D.from_repr(..)` / `d.repr()` call has (hint), else nullopt.
    // R6a.7 slice 3: a `c enum` also spells them `E.from_raw(t)` / `e.raw()` (spec 14); the
    // suffix length of a builder call `D.from_repr` / `D.from_raw`, else 0 (raw = c enum only).
    static auto FromSuffix(std::string_view text, bool& raw) -> size_t;
    static auto ReadSuffix(std::string_view text, bool& raw) -> size_t;
    static auto ConversionFits(const Structure* d, bool raw) -> bool;
    // `S.b.raw()` / `S.b.repr()`: the call path is a c enum constant plus the read suffix, so
    // the receiver is the constant, not a module alias (a local root is the usual receiver).
    // RF1.j (F-013): a Call `E.v.m` / `q::E.v.m` whose `E.v` is a payload-less variant of a
    // (non-generic) enum or a `c enum` member, and no function has that name.
    auto PayloadlessVariantReceiver(const Expr& e) -> bool;
    // Both `q::C.m(..)` and `C.m(..)` after an item import call m on the constant.
    // Explicit arguments can belong to m, but a constant cannot take type arguments.
    auto ImportedConstantReceiver(const Expr& e) -> bool;
    auto ConstantReceiver(const std::string& text) -> bool;
    auto DistinctConversionType(const Expr& e) -> std::optional<Type>;
    auto DistinctConversion(E& e) -> bool;
    // `X.eq(a, b)` may be a backed enum's static eq only when `X` can name a type: a module
    // function (`slice::eq(..)`, member without a dot) is an ordinary call, and resolving its
    // module alias as a type would fail E0100.
    auto StaticEqCandidate(const E& e) -> bool;
    auto BackedEnumEqMethod(E& e) -> bool;
    // `T.from_be(v)` / `T.from_le(v)` / `T.from_{le,be,ne}_bytes(b)` with T an integer type
    // name: {T, the member}, else nothing.
    auto IntStatic(const Expr& e) const -> std::optional<std::pair<Type, std::string>>;
    // A const initializer's `K.op(..)` / `(e).op(..)` with op an integer method: checked as
    // the method (its constant receiver folds); false leaves `e` untouched.
    auto IntConstantCall(E& e) -> bool;
    // `x.count_ones()` .. on an integer receiver (MethodCall) or `T.from_be(v)` .. (Call);
    // false when `e` is neither.
    // H7.1 (spec 5 SIMD and numeric hardware rule 6, D904): compiler-known bit / byte
    // methods on every integer type. `x.op(..)` and `T.from_*(v)` become Expr::Kind::PointerMethod
    // "int.<op>" (args = the integer or byte array [+ the u32 rotate count], cast_type = the
    // integer type T); a constant operand folds here, so constants and run time agree.
    auto IntMethod(E& e, const IntegerMethod* info = nullptr) -> bool;
    // H7.7 (D-H7.10, D920-D923): compiler-known math methods on `f32` / `f64`.
    // `x.op(..)` becomes Expr::Kind::PointerMethod "float.<op>" (args = the receiver + its operands,
    // cast_type = the float type). Transcendentals call the correctly-rounded agni_math_*
    // runtime members; the rest are exact IEEE operations. f16 / bf16 have none yet (debt).
    auto FloatMethodType(Type receiver, const FloatMethod& method, Span span = {}) -> Type;
    // `x.sqrt()` .. on an f32 / f64 receiver; false when `e` is not one.
    auto CheckFloatMethod(E& e) -> bool;
    // H7.3 (spec SIMD rule 3): a lane-wise binary operator on two values of one Simd type. No
    // `==` / `<` (vectors implement neither Eq nor Order): compares are `lanes_*` methods.
    void SimdBinary(E& e, bool logical, bool compare, bool shift);
    // H7.3 (spec 5 SIMD and numeric hardware rules 2-4, history.md#simd Lane semantics):
    // compiler-known methods of `Simd<T, N>`. `v.op(..)` and `X.splat(x)` / `X.from_array(a)` (X a
    // `TxN` alias) become Expr::Kind::PointerMethod "simd.<op>" (args = the receiver first, then the
    // arguments; cast_type = the receiver's Simd type). No constant folding: a Simd value is
    // never a constant (lowering builds it per lane, also at O0).
    static auto SimdReceiver(Type receiver) -> Type;
    // `f32x4.splat(x)` / `f32x4.from_array(a)` / `f32x4.load(xs, i)`: {the Simd type, the
    // member}, else nothing.
    auto SimdStatic(const Expr& e) const -> std::optional<std::pair<Type, std::string>>;
    void SimdArity(const E& e, size_t count, const std::string& what);
    void SimdLanesNeed(const E& e, const Type& t, bool ok, const std::string& what);
    // `v.op(..)` on a Simd receiver (MethodCall) or `X.splat(x)` / `X.from_array(a)` (Call);
    // false when `e` is neither.
    auto SimdMethod(E& e) -> bool;
    // `a.shuffle([i0, ..])` / `a.shuffle(b, [i0, ..])` (spec SIMD rule 4): a constant index
    // array of M = 1..64 entries, each < N (one input) or < 2N (lanes of a, then b), else
    // E0852. The two-input form keeps b; the one-input form passes a twice (lowering). The
    // indices land in the array literal's constants; `shuffled` becomes `Simd<T, M>`.
    void SimdShuffle(E& e, const Type& t, Type& shuffled);
    // H3.1c (D-C63): `a == b` / `a != b` on one distinct D compare the representations (both
    // operands wrapped in "distinct_repr", the T compare lowers as usual); any other operator
    // is refused: D inherits no arithmetic or ordering.
    void DistinctCompare(E& e, const Structure& d, const Type& type);
    void BackedEnumCompare(E& e, const Enumeration& en, const Type& type);
    // H2.2c (D573, D574, D660): `Slice.from_raw_parts([anchor,] p, len)` /
    // `SliceMut.from_raw_parts_mut([anchor,] p, len)`, unsafe. Rewritten to Expr::Kind::PointerMethod
    // (text = the method name, args as written). The view borrows the anchor reference when
    // given, else the pointer's own place (scoped like `&p`), so it never outlives either.
    // DF.3c (D772): `SliceMut.from_raw_parts_split(anchor, p, len)` is the split anchor: the
    // view holds the anchor's own loans (no new reborrow, anchor not moved), so several views
    // cut from one named `&mut` anchor are siblings that never conflict with each other; the
    // caller promises they are disjoint (the unsafe obligation).
    void RawView(E& e);
    // D869: an instance of a struct / enum declared `<linear T>` is Linear when T's argument
    // is, whether or not a field holds a T by value: the declaration says the type may own a T
    // (a `T*` field owning a heap T: `thread::JoinHandle<R>`).
    template <typename Declaration>
    auto LinearArgument(const Declaration& instance, std::optional<std::unordered_set<std::string_view>>& seen) const
        -> bool
    {
        if (!instance.m_InstanceOf)
        {
            return false;
        }
        const auto& declared = instance.m_InstanceOf->m_Generics;
        for (size_t i = 0; i < declared.size() && i < instance.m_InstanceArgs.size(); ++i)
        {
            if (declared[i].m_Linear && HoldsLinear(instance.m_InstanceArgs[i], seen))
            {
                return true;
            }
        }
        return false;
    }
    // D584 / D659: whether a value of `t` owns a Linear value: a `<linear T>` parameter, or an
    // aggregate (array, optional, result, `own`, struct field, enum payload) holding one, or
    // an instance whose `<linear T>` argument holds one (D869). Pointers and references never
    // own their referent. `seen` stops recursive instances.
    auto HoldsLinear(const Type& t, std::optional<std::unordered_set<std::string_view>>& seen) const -> bool;
    // D666 / D668: one layout walker (laid_out), the IrTypes kept for the folded answers.
    Lowering::IrTypes m_LayoutTypes;
    auto LayoutType(const Type& t, std::set<std::string>& open) -> std::optional<Lowering::IrType>;
    // H9.2b (D-C69): E0872 unless `t` is a table type (symbol_table_shape); `call` names
    // the call in the message.
    void LinkTableCheck(const Type& t, Span span, const std::string& call);
    // L-7 slice 1: E0102 unless `t` is a reflect struct (reflect_descriptor).
    void ReflectCheck(const Type& t, Span span);
    void ValidateMetaAnnotationType(const Type& ann, Span span);
    static auto MetaShortTypeName(const Program& program, const Type& t) -> std::string;
    void FoldMetaFnQuery(E& e, bool hasOnly, const Function& targetFn, const Type& annType);
    void FoldMetaTypeQuery(E& e, const std::string& method, const Type& target, const Type* annType);
    // std::reflect's builtins: `reflect_descriptor<T>(): StringView` (T's descriptor text) and
    // `reflect_kind<V>(): u32` (V's FieldKind code). PointerMethod lowering answers per
    // instance (cast_type = T, a parameter in a generic body); a concrete T is checked here.
    void ReflectBuiltin(E& e, const std::string& name);
    // UA.2 / UA.6: std::meta free builtins.
    auto MetaBuiltinName(const std::string& text) const -> std::optional<std::string>;
    auto MetaBuiltin(E& e) -> bool;
    // `memory::size_of<T>()` / `memory::align_of<T>()` (spec section 13 Static assertions and
    // layout queries): a usize constant when `T` is laid out here, else (a generic `T`) the
    // PointerMethod lowering answers per instance (cast_type = T). No unsafe needed.
    void LayoutQuery(E& e, const std::string& name);
    // c-static-assert-ed4: each `.f` of a checked offset_of path links to its field
    // declaration (go-to-def / hover / references), like `x.f` (EditorLinks::IndexMember); OffsetPath
    // already proved every step a visible struct field.
    void IndexOffsetPath(const Expr& path, const Type& at);
    // `memory::offset_of<T>(.field.path)`: a usize constant (OffsetPath, D669).
    void OffsetQuery(E& e);
    // `static_assert(condition, "message");` (spec section 13): a section 5 constant bool;
    // false or not constant = E0835 with the message. A block statement becomes the constant
    // `true` (no code); a module item is checked after the bodies' signatures resolve.
    // keep_operands: the checked condition stays so the LSP can hover the folded layout queries
    // inside it (c-static-assert-ed3 module items, c-raw-mem-ed4 block statements).
    // L3 (D638): `assert(cond)` / `assert(cond, "message")`, a builtin on in every profile:
    // false panics P0009 at the call with the message and the condition's source text. Becomes
    // Expr::Kind::PointerMethod "assert" (args = the condition); link_name carries the whole panic
    // text, fixed at compile time (a lazy `$"..."` message waits, hardening-debt L3).
    void Assertion(E& e);
    // RF2.d.6 (D1099): whether `e` reads a field / element of a literal aggregate (a composite
    // constant's copied tree: `P.x`, `ARR[1]`).
    static auto ReadsLiteralPart(const Expr& e) -> bool;
    // UA2 / P1: `e` asks `meta::has_hidden`, a `meta::Type` query, or a generic `const fn`
    // call about a type that mentions a type parameter, so it folds only per instance. A bare
    // generic layout query (`size_of<T>` etc.) stays E0835 (test_static_assert pins it).
    auto AsksGenericQuery(const Expr& e) const -> bool;
    void StaticAssertion(E& e, bool keepOperands = false);
    // H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): the byte-level operations, rewritten
    // to Expr::Kind::PointerMethod (text = the name, cast_type = the target / element type).
    // `bitcast<U>(v)` / `zeroed<T>()` / `bytes_of[_mut](&v)` / `read_from<T>(bytes, offset)`
    // are safe for Plain types only (E0832); `transmute<U>(v)` is unsafe (E0830) for any type.
    // A size mismatch is E0831; a generic side cannot be sized here, so it is E0831 too (D674).
    static auto ByteOperationName(std::string_view name) -> bool;
    void ByteOperation(E& e, const std::string& name);
    // H2.2a slice 2 + H2.2b: the compiler-provided `std::memory` functions (history.md#raw-memory
    // Unsafe operations rows 5 / 6, Provenance lowering). Rewritten to Expr::Kind::PointerMethod
    // (text = the function name, args as written); false for any other call.
    // SA.6 slice 3 (D-C296): calls bind by the `@runtime::builtin` declaration (std::memory::core
    // declares them bodiless; the facade re-exports them), not by a name list.
    auto MemoryIntrinsicDeclared(const Module& owner, const std::string& name) const -> bool;
    auto MemoryIntrinsicName(const std::string& text) -> std::optional<std::string>;
    // R5.1b (history.md#r5-alloc-collections): the raw allocation trio. `alloc(size, align): u8*?`
    // is safe (None on failure); `free(p, size, align)` / `realloc(p, old, align,
    // new): u8*?` are unsafe (p must come from this trio with the same size + align). A
    // constant align that is not a power of two is E0844; a runtime one panics P0010.
    void RawAllocation(E& e, const std::string& name);
    auto MemoryIntrinsic(E& e, const std::optional<Type>& expected = std::nullopt) -> bool;
    void InvalidateHint(const Expr* e) const;
    void InvalidateHintTree(const Expr& e) const;
    auto MakeExpr() const -> E;
    auto MakeCaller(Span span, const Type& callerType) const -> E;
    auto CloneConstant(const Expr& e, Span span) const -> E;
    void ClearHintCache();
    void ArrayBase(E& e);
    // Spec 15 Raw memory rule 10: no pointer operators (`p + n`, `p[i]`); one spelling.
    void PointerOperator(Span span);
    // `base.slice(start, end)`. A view operand keeps its mutability unless a Slice is expected
    // (shared reborrow); an array place gives a Slice unless a SliceMut is expected and the place
    // is mutable. Statically bad ranges on fixed arrays are E0501, others panic at run time.
    // L1 (D632): `xs[a..b]` (args base, start [, end]; no end = the length). `access`: -1 =
    // from the expected type, 0 = `&xs[..]` (shared), 1 = `&mut xs[..]` (exclusive).
    void Subslice(E& e, const std::optional<Type>& expected, int access = -1);
    static auto ViewedText(const Type& type) -> bool;
    // L1 slice 4 (D632, D-C267): `s[a..b]` on a `StringView` is a `StringView` of bytes
    // `a..b`. Checked as the byte view `s.bytes()[a..b]` (a Cast, as `bytes()` is) cast back to
    // text; the Subslice's `text` "utf8" makes lowering also check that both ends fall on a
    // scalar boundary (else P0006, like an out-of-range bound). Text views are read-only.
    void TextSlice(E& e, int access);
    // R5.8a (D615-D617, D-C208): a call to a `params` fn. One trailing argument
    // already a view (`Slice<T>`, or `T` unbound) or written `&arr` / `&[..]` passes through;
    // a bare `T[N]` is refused (a borrow is written, spec 4); otherwise every trailing argument
    // becomes an element of a caller temp array (`&[a, b, ..]`, typed in the Borrow case).
    void ParamsArguments(E& e, const Function& f);
    // R5.8a (D615, D617, D619): `&[a, b, ..]` of a `params` call. Each element is checked
    // against the view's element type like an array literal element (literal typing, no extra
    // conversions); with no expected element (a generic `T` still unbound) the first element
    // types the rest. The array is a caller temporary that lives for the call; the result is
    // always a `Slice<T>` view of it.
    void ParamsPack(E& e, const std::optional<Type>& expected);
    void ArrayPlace(E& e);
    // A generic method's result binds only at the checked call (D468): no hint when it
    // mentions the method's parameters.
    // A method of a generic struct (D476) whose only generics are the owner's: the receiver's
    // instance binds them, so `u.as_mut_ptr().cast<U>()` chains (h2-4a-checks).
    auto MethodHint(const Function* f, const std::optional<Type>& receiver = {},
                    const TypeArguments* typeArgs = nullptr) -> std::optional<Type>;
    // R4b b3 (spec 8): the variant of error enum `outer` declared `wraps inner` (exact nominal
    // type), else -1. One step only: a chain (`outer` wraps W, W wraps `inner`) is E0305.
    static auto DirectWrap(const Enumeration* enumeration, const Type& inner) -> int;
    auto WrapVariant(const Type& outer, const Type& inner, Span span) -> int;
    auto WrappingEnum(const Type& type) const -> const Enumeration*;
    // `return r;` / `=> r` with `r: Result<T, E>` in a `fails Outer` fn whose `Outer` wraps E
    // (D-C211: any such expression, not only calls) = `return ok(try r);` (void T: `try r;
    // return ok();`), so the wrap is the one `try` lowers.
    auto WrapReturn(Stmt& st) -> bool;
    // R4c c7 (spec 11 Operators): MethodCall nodes made from an operator on a user type, each
    // with the std::ops conformance method the operand types chose.
    std::unordered_map<const Expr*, Function*> m_OperatorMethods;
    // L-6 (D1045): the `Flags<E>` instance a `.a | ..` left variant literal is checked as.
    std::unordered_map<const Expr*, Type> m_FlagReceivers;
    void SiteExpression(E& e, const Type& type, const Function* callee = nullptr, size_t argument = 0);
    void CheckMove(Expr& move);
    // L-DX.2: only the value delivered to the caller moves. Check first, so a call named
    // ok or err stays a call and a copyable projection of an owner stays a copy.
    void MoveReturnValue(E& e);
    // R9 step 3 (docs/history.md#async 2.1): what an `async fn` may declare before the
    // transform handles it; its body checks like a sync body with `result` = the declared one.
    void AsyncSignature(const Function& f);
    // L10.6b: resolve an Operation type (`async fn` frame, generic instance, or
    // `std::task::Operation` impl) into its Output type, poll link_name, and optional InstanceCall.
    void ResolveOperation(const Type& op, Span exprSpan, Span errSpan, const char* construct, Type& outType,
                          InternedString& outLink, std::shared_ptr<const InstanceCall>& outCall);
    auto MakeAsyncLetCondition(Type outType, InternedString outLink, std::shared_ptr<const InstanceCall> outCall,
                               Span span) -> E;
    // `await op`: only in an `async fn` (E0920); `op` is an `async fn` call's operation or a
    // value whose type implements std::task::Operation (E0921); the result is the operation's
    // (`R fails E` stays a result: `try await`).
    void AwaitExpression(E& e);
    auto UserOperand(const Type& t) const -> bool;
    // A Binary / Unary whose left (only) operand is a user struct / enum becomes a call of its
    // std::ops conformance method (`a * b` -> `Vec3.Mul<f32>.mul(a, b)`): the left type selects
    // the conformances, the right operand's type picks among them. Returns false when the
    // operator stays built in. `!=` = `!a.eq(&b)`.
    // Search visible statement methods even when a private implementation was
    // rejected before registration, so the call retains its E0111 diagnostic.
    // Compare the resolved interface, including aliases and re-exports.
    auto StatementOperatorMethods(const Type& left, const Interface* interface, std::string_view method,
                                  const E& operand, Span span) -> std::vector<Function*>;
    // L-6: element enums already given their one Flags<E> E0102.
    std::unordered_set<const Enumeration*> m_FlagEnumsReported;
    // L-6 (D1045): the element enum `E` of an expected `std::flags::Flags<E>`, else null.
    auto FlagsElement(const Type& type) const -> const Type*;
    // L-6 (D1045, D1046): where a `Flags<E>` is expected, the variant literal `.v` / `E.v` of
    // a fieldless enum `E` is the one-bit set `{ bits: 1 << index }` (index = declaration
    // order, at most 32 variants). The node becomes that initializer; false = not a flags use.
    auto FlagLiteral(E& e, const Type& expected) -> bool;
    static auto OperatorInterfaceMethod(std::string_view op, bool isUnary, bool allowComparison)
        -> std::optional<std::pair<LangItem, std::string_view>>;
    auto OperatorCall(E& e, ExpectedType expected) -> bool;
    // c7 slice 4 (D736, spec 11 Operators): `a[i]` on a user type (or a type parameter bounded
    // by ops::Index) is the place `*a.index(i)`, a shared borrow of `a`. A mutable use
    // (assignment, compound assignment, `&mut`, a `&mut self` receiver) switches the node to
    // `*a.index_mut(i)` through `mutable_index`. The value is the IndexMut function or null.
    std::unordered_map<const Expr*, Function*> m_IndexPlaces;
    auto IndexMethod(const Type& base, LangItem role, std::string_view method, const E& index) -> Function*;
    auto IndexOperator(E& e, const std::optional<Type>& expected) -> bool;
    // A mutable use of `place` (assignment target, `&mut`, `&mut self` receiver): switch the
    // `*a.index(i)` it projects from (field / built-in element of it) to `*a.index_mut(i)`.
    // False when there is none or the base is not mutable (the caller reports E0104).
    auto MutableIndex(Expr& place) -> bool;

    static constexpr size_t k_MaxDerefSteps = 8;
    auto LookupDerefFn(const Type& base, LangItem role, std::string_view method, Span span, bool failAmbiguous = true)
        -> Function*;

    auto TryRawPointerDerefStep(E& expr, Span span, const std::string& context) -> bool;

    auto TryDerefStep(E& receiverExpr, Span span) -> bool;

    // Whether `place` projects from a `*a.index_mut(i)` (c7 slice 4): the write evaluates its
    // right side first (Stmt::value_first).
    static auto ThroughIndexMut(const Expr* place) -> bool;
    // RF2.d.3 (F-037, D1070): a call to a generic fn whose result is a bare type parameter
    // (`memory::replace<T>(..): T`) checks against the whole expected optional: `T` may be the
    // optional itself (`replace(&mut s.item, null)` on a `Token?` field), so peeling `T?` to `T`
    // first would bind `T` to the payload and clash with the arguments.
    auto ReturnsBareParameter(const E& e) -> bool;
    auto DerefStepHint(Type cur, Span span) -> std::optional<Type>;
    auto MethodCallHint(Type cur, const std::string& method, const TypeArguments* typeArgs, Span span)
        -> std::optional<Type>;
    auto MemberFieldHint(Type cur, const std::string& name, Span span) -> std::optional<Type>;
    auto Hint(const E& e) -> std::optional<Type>;
    auto HintUncached(const E& e) -> std::optional<Type>;
    // c7 slice 5 (D738): the hint of an operator on a user type is its std::ops method's result
    // (the conformance's Output, `v * 2.0` with `Mul<f32>.Output = W` -> W), not the left type.
    // The same choice as operator_call (left type's conformances, right operand picks among
    // several), without its diagnostics: no / several fits -> no hint. A scalar left with a
    // user right (`k * v`) takes the statement method's result.
    auto OperatorHint(std::string_view op, std::optional<Type> left, std::optional<Type> right, const E* rhs)
        -> std::optional<Type>;
    auto Fold(const std::string& op, Wide a, Wide b, Type t, Span span) -> Wide;
    static auto TextOperand(const Expr& e) -> bool;
    // D601 / D607 (history.md#string-format Typing): `+` on text and `$"..."` fold to one static
    // literal when every operand is constant text. Runtime text has no allocation-free value:
    // `+` refuses it for good (D601); interpolation waits for R5 handlers (D600, D562).
    void ConcatenateText(E& e);
    // A syntactic copy of a receiver path (`buf`, `self.buf`, `*p`), else nullptr: the handler
    // lowering names the receiver once per step, so only side-effect-free paths qualify.
    auto ReceiverPath(const Expr& e) const -> E;
    auto HandlerNumber(uint64_t value, Span span) const -> E;
    auto HandlerCast(E value, const char* type) const -> E;
    // `,alignment:format` of one hole (D605 / D611 / D614): alignment = a signed integer
    // literal, format = one of `D X x B` (integers) or `F` (floats, D1116) + optional digits
    // (<= the .NET cap).
    struct HoleFormat
    {
        int64_t m_Align = 0;
        char m_Spec = 0;
        uint64_t m_Digits = 0;
        bool m_HasDigits = false;
    };
    auto ParseHoleFormat(const Expr& join) -> HoleFormat;
    // R5.9a (history.md#string-format Handlers, D608 / D610 / D842): `buf.try_write($"a{x,4:X}b")`
    // on a `std::fmt::Buffer` becomes `buf.fmt_finish(buf.fmt_begin(), buf.fmt_literal("a"),
    // buf.fmt_unsigned(..), ..)`, a call whose `Slice<bool>` of steps all run left to right before
    // the receiver borrow (operands_first): every hole runs once even after an overflow. SA.6 slice
    // 2 (D-C295): std's `fmt::Handler` marker interface; null while std::fmt is not loaded (then no
    // type is a handler).
    auto HandlerMarker() const -> const Interface*;
    auto DescribeInterface() const -> const Interface*;
    auto InterpolationHandler(E& e) -> bool;
    // Only name the operand type once expression checking has resolved it. A missing
    // enclosing failure contract is diagnosed before inspecting the operand.
    void RejectTry(DiagnosticRules::Rule rule, const Expr& attempt, std::string message, std::string note,
                   const Expr* operand = nullptr);
    // Every value borrow analysis and lowering track spends its result positions here.
    void Expression(E& e, ExpectedType expected = {}, ExpectedType callbackResult = {});
    void ExpressionValue(E& e, ExpectedType expected, ExpectedType callbackResult = {});
    // R6a.4e (D850): the statement `[try] io::println($"..");` (any `@runtime::print` fn;
    // `discard`, `return` and a statement `match` scrutinee) becomes `{ var $printN =
    // $print_homeU.Printer.to(kind); [try] $printN.try_write($".."); }`: a hidden handler local
    // (the callee module's `fmt::Handler` type, SA.6 slice 2) takes the text through the handler
    // protocol (stack buffer, no heap). `$print_homeU` is a hidden alias of the callee's module,
    // so a bare `import std::io::println;` works too.
    size_t m_PrintHandlers = 0;
    // SA.6 slice 2 (D-C295): the stream kind fn `leaf` of `home` declares by
    // `@runtime::print("kind")` (the choice's index), none when it carries no such annotation.
    static auto PrintStream(const Module& home, const std::string& leaf) -> std::optional<uint64_t>;
    // SA.6 slice 2 (D-C295): the one type of `home` conforming to `fmt::Handler` (its leaf
    // name), empty when there is none or more than one.
    auto PrintHandlerType(const Module& home) const -> std::string;
    auto PrintStatement(Stmt& st) -> bool;
    // L1 slice 2: whether a struct type (an instance answers by its template) declares method
    // `name`, without the lookup's diagnostics.
    auto HasMethod(Type type, const std::string& name) -> bool;
    auto MethodCall(E receiver, const std::string& method, Span span) const -> E;
    // L1 slice 2 (D631, D-C265): the parser wrote `for (x in xs)` as the view index loop
    // `{ [let $aN = v;] let $sN = &xs[..]; var $iN: usize = 0; for (; $iN < $sN.len(); $iN += 1)
    // { let x = &$sN[$iN]; body } }`. `told` = the iterable's type. Arrays / views keep it. A
    // container with `as_slice()` (`as_mut_slice()` for `&mut xs`) keeps the index loop over
    // that view. Anything with `next()` (std::iter::Iterator), or with `iter()` / `iter_mut()`
    // giving one, becomes `{ .. var $sN = it; for (; true;) { if let x = $sN.next() { body }
    // else { break; } } }`, so labels / `continue` still target the loop.
    // L1 slice 5 (D631, D-C268): `for (x in r)` over a std::ops::Range / RangeInclusive value
    // counts a copy: `{ var $sN = r; for (; $sN.start < $sN.end; $sN.start += 1) { let x =
    // $sN.start; body } }` (`<=` for RangeInclusive), the same counting loop as `a..b`.
    void RangeValueForm(Stmt& st, size_t at, bool inclusive, bool borrowed);
    static void PromoteLoopElementBorrowMut(Stmt& st);
    void ForInForm(Stmt& st, size_t at, const std::optional<Type>& told);
    void RejectIgnoredResult(const Stmt& st, std::optional<size_t> tryGroupEnd = {});
    auto Statement(Stmt& st, bool ownScope = true) -> bool;

    // `base.field` once `base` is checked (the Member case; CI.3 a fn-pointer field callee).
    void MemberOfCheckedBase(E& e);
    // Signature help (D234) re-analyzes the text with the call being typed closed, so the outer
    // calls around it have too few arguments. In a probe analysis the arguments of a call with
    // the wrong argument count are still checked (their errors dropped), so a nested call is
    // indexed before the count error ends the declaration.
    void ProbeArguments(E& e, bool instance);

public:
    Checker(Program& program, Unit& unit, SemanticOptions options, const PassReport* report);
    Checker(Program& program, Unit& unit, SemanticOptions options, Source& sourceOverride, uint64_t* bodiesChecked);
    void InitWorkerFrom(Checker& parent);
    auto FocusedCursor() const noexcept -> bool;
    auto CanonicalCurrentFn(const Function* f) const noexcept -> const Function*;
    // Runs before signatures resolve (units deps first) so array lengths can name constants
    // declared anywhere in a module or in its imports. Forward const-to-const references stay
    // unsupported. Loop 1 (register_functions) runs first, apart, so the types dump can show its
    // diagnostics (P3.4b s8 L4).
    void RegisterFunctions();
    void Constants();
    void CheckConstant(Constant& c);
    // L-7 slice 3: const items calling a `const fn` (or naming such an item), checked in the
    // body pass after this unit's const fn bodies.
    std::vector<Constant*> m_CallConstants;
    std::unordered_set<std::string> m_CallNames;
    auto HoldsConstCall(const Expr& e) -> bool;
    auto ConstCallee(const Expr& call, bool any) const -> const Function*;
    // Runs a checked constant expression that did not fold through `const fn` calls; an
    // evaluation failure is E0835 naming `what` (the constant context).
    // `always`: a call constant reading another one's parts (`K.f + 1`) runs with no call.
    void RunConstCalls(E& e, const std::string& what, bool always = false);
    auto ConstGenerics() -> ConstEval::Generics;
    auto CallsConstFn(const Expr& e) const -> bool;
    // L-7 slice 3: a const fn's checked body within the v1 subset may run at compile time
    // (const_ready); anything else is E0901 naming the construct.
    void ConstFnSubset(Function& f);
    // Source names a tree calls / reads (unchecked: by spelling, shadowing over-approximates).
    static void Spelled(const Expr& e, std::vector<std::string>& calls, std::vector<std::string>& names);
    static void Spelled(const Stmt& st, std::vector<std::string>& calls, std::vector<std::string>& names);
    // L-7 slice 3 review: a const fn body may read a const item that itself calls a const fn
    // (`const S = sq(3); const fn g(x) { return x + S; }`), so bodies and call constants go in
    // dependency order: a body after the call constants it names, a constant after every
    // const fn its calls reach. What a cycle leaves keeps the old order (fns, then items).
    auto ConstOrder(const std::vector<Function*>& fns) -> std::vector<std::pair<Function*, Constant*>>;
    // D671: const items whose initializer holds memory::size_of / align_of / offset_of, checked
    // once struct fields and instances resolve (array lengths and signatures cannot name them).
    std::vector<Constant*> m_LateConstants;
    // A const naming a late const is late too, kept in module order (forward const-to-const
    // references stay unsupported), so a chain folds in dependency order.
    std::unordered_set<std::string> m_LateNames;
    // D690: a late const of an imported module (`d::SZ`, an item import) makes this one late
    // too; imports check first (constants() and layout_constants() run deps first).
    auto NamesImportedLateConstant(const Expr& e) -> bool;
    auto HoldsLayoutQuery(const Expr& e) -> bool;
    // HX1.5 (L621): every constant fits the representation at the declaration (E0501), used
    // or not (an unused `big = 300` on u8 passed before; uses check the same literal).
    void CEnumRanges(const Structure& d);
    static auto CloneParsedExpr(const Expr& src) -> E;
    void BackedEnumRanges(Enumeration& en);
    void LayoutConstants();
    static auto NamesPending(const Expr& e, const std::unordered_set<std::string>& pending, const std::string& self)
        -> bool;
    // H4.3 (spec 12 rule 8, history.md#memory-model F): T must be Share and the initializer
    // constant (E0862). Fills what lowering emits: the byte image (empty = all zero: .bss), size,
    // alignment (`@layout::align` raises it) and placement (an InteriorMut inside = writable).
    void StaticValue(GlobalDeclaration& g);
    // Returns the static aggregate form if `init` is an array / literal / optional / enum
    // constructor (every sub-value folded into `g.image` at `offset`), else false.
    auto StaticAggregate(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g, bool checkPrivacy = true)
        -> bool;
    // RF1.a (spec section 9): field `index` of `structure` has a default -> a Name expression
    // reading its hidden constant (checked in the struct's own module), else nullptr.
    auto FieldDefault(const Structure& structure, size_t index, Span span) -> E;
    // RF1.c (D1029): a use of a static view constant becomes its literal (a static-text loan in
    // the borrow checker, the shared text global in lowering).
    static void ViewConstantUse(Expr& e, const Constant& c);
    // PF1.c (P-007): the first element of a checked composite constant that is not a folded
    // scalar, `none` or a nested array / struct / enum literal of them; nullptr = all constant.
    static auto NonConstantElement(const Expr& e) -> const Expr*;
    // PF1.c: a use of a composite constant = a fresh copy of its checked tree at `span`. Scalar
    // leaves become bare folded literals (no symbol, no link name), so the copy refers to
    // nothing of the defining module and reads the same in any function or module.
    auto CompositeUse(const Expr& e, Span span) const -> E;
    // L-7 slice 4b: a const fn's result value of `type` as a checked composite constant tree
    // (ArrayLiteral / Initializer over folded leaves, the PF1.c form). A part the Machine
    // cannot express (an enum, a missing field) becomes a bare Name non_constant_element names.
    auto ConstantTree(const ConstEval::Value& v, const Type& type, Span span) -> E;
    void StaticConstValue(const ConstEval::Value& v, const Type& type, uint64_t offset, GlobalDeclaration& g,
                          Span span);
    // Writes the constant `init` of `type` into `g.image` at `offset`, evaluating literals,
    // composite constants, and checked `const fn` initializers uniformly via `const_eval`.
    void StaticImage(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g);
    void EvaluateConstant(Constant& c);
    auto ConstForReqs() const -> const std::vector<ConstForReq>&;
    auto StaticAssertReqs() const -> const std::vector<StaticAssertReq>&;
    auto ConcreteCalls() const -> const std::vector<ConcreteGenericCall>&;
    auto GenericEdges() const -> const std::vector<GenericCallEdge>&;
    void CheckVoidCalls();
    void CheckBenchSignature(const Function& f);
    auto RunSingleBodySerial(Function& f, bool focused) -> bool;

    void RunSerialPrefix(bool executable);

    void RunPostBodies(bool focused);

    void Run(bool executable);

    static auto RunSpeculativeWorker(Checker& parent, Function& orig, bool isSynthesized, BodyResult& br)
        -> WorkerOutcome;

    void CommitWorkerOutcome(Function& orig, WorkerOutcome& out, BodyResult& br, bool commitSummary);
    static void AnnotationValueText(const ConstEval::Value& v, const Type& type, const Program& program,
                                    std::ostringstream& out);
    static void AnnotationDisplayText(const ConstEval::Value& v, const Type& type, const Program& program,
                                      std::ostringstream& out);
    template <typename MaskText>
    void CheckUserAnnotations(const MaskText& maskText)
    {
        const auto k_CheckList = [&](std::vector<UserAnnotation>& list, uint8_t targetBit, std::string_view siteKind)
        {
            std::unordered_set<std::string> seen;
            for (auto& ua : list)
            {
                RecoverNonthrowing(
                    m_S,
                    [&]
                    {
                        auto selected = FindModuleMember(m_Program, m_Unit, ua.m_Path);
                        if (!selected)
                        {
                            FailNonthrowing(m_S, "E0801", "unknown annotation '@" + ua.m_Path + "'", ua.m_PathSpan);
                            return;
                        }
                        const Module* targetMod = selected->first;
                        const std::string& member = selected->second;
                        const Unit* targetUnit = FindUnitByModule(m_Program, targetMod->m_Name);
                        const Structure* targetStruct = nullptr;
                        for (const auto& st : targetMod->m_Structures)
                        {
                            if (st.m_Name == member)
                            {
                                targetStruct = &st;
                                break;
                            }
                        }
                        if (!targetStruct)
                        {
                            bool exists = false;
                            for (const auto& en : targetMod->m_Enumerations)
                            {
                                exists = exists || en.m_Name == member;
                            }
                            for (const auto& al : targetMod->m_Aliases)
                            {
                                exists = exists || al.m_Name == member;
                            }
                            for (const auto& c : targetMod->m_Constants)
                            {
                                exists = exists || c.m_Name == member;
                            }
                            FailNonthrowing(m_S, "E0801",
                                            exists ? "'@" + ua.m_Path + "' is not a `@meta::annotation` struct"
                                                   : "unknown annotation '@" + ua.m_Path + "'",
                                            ua.m_PathSpan);
                            return;
                        }
                        if (targetMod != &m_Module && !targetStruct->m_PublicSymbol)
                        {
                            FailNonthrowing(m_S, "E0111",
                                            "annotation struct '" + targetStruct->m_Name + "' is private to module " +
                                                targetMod->m_Name,
                                            ua.m_PathSpan);
                            return;
                        }
                        if (targetStruct->m_Poisoned)
                        {
                            RecordPoisoned();
                            return;
                        }
                        if (targetStruct->m_MetaAnnotationTargets == 0)
                        {
                            FailNonthrowing(m_S, "E0801",
                                            "'" + targetStruct->m_Name + "' is not declared with `@meta::annotation`",
                                            ua.m_PathSpan);
                            return;
                        }
                        if ((targetStruct->m_MetaAnnotationTargets & targetBit) == 0)
                        {
                            FailNonthrowing(m_S, "E0801",
                                            "'@" + ua.m_Path + "' attaches to " +
                                                maskText(targetStruct->m_MetaAnnotationTargets) + ", not this " +
                                                std::string(siteKind),
                                            ua.m_Span);
                            return;
                        }
                        const std::string k_Canonical = targetMod->m_Name + "." + targetStruct->m_Name;
                        if (!seen.insert(k_Canonical).second)
                        {
                            FailNonthrowing(m_S, "E0803",
                                            "repeated annotation '@" + ua.m_Path + "' on this " + std::string(siteKind),
                                            ua.m_Span);
                            return;
                        }
                        // Record LSP references for `@m::X` so definition/hover work even if init
                        // fails.
                        if (targetUnit && !ua.m_SegmentSpans.empty())
                        {
                            if (ua.m_SegmentSpans.size() >= 2)
                            {
                                const Span k_ModSpan{ua.m_SegmentSpans.front().m_Start,
                                                     ua.m_SegmentSpans[ua.m_SegmentSpans.size() - 2].m_End};
                                IndexLink(m_Program, m_S, k_ModSpan, DescribeModule(*targetUnit));
                            }
                            IndexLink(m_Program, m_S, ua.m_SegmentSpans.back(), Describe(*targetUnit, *targetStruct));
                        }
                        if (!ua.m_Init)
                        {
                            return;
                        }
                        const AstArenaPauseGuard k_Pause;
                        auto checkedExpr = Agni::MakeExpr(std::move(*ua.m_Init));
                        InvalidateHintTree(*checkedExpr);
                        const size_t k_Before = m_S.m_Diagnostics.size();
                        const Unwind k_Restore(*this);
                        const bool k_Ok = RecoverNonthrowing(m_S,
                                                             [&]
                                                             {
                                                                 Expression(checkedExpr, targetStruct->m_Type);
                                                             });
                        if (Aborted())
                        {
                            ua.m_Init = ToSharedExpr(std::move(checkedExpr));
                            return;
                        }
                        for (size_t di = k_Before; di < m_S.m_Diagnostics.size(); ++di)
                        {
                            if (m_S.m_Diagnostics[di].m_Code != "E0111")
                            {
                                m_S.m_Diagnostics[di].m_Code = "E0802";
                            }
                        }
                        ua.m_Init = ToSharedExpr(std::move(checkedExpr));
                        if (!k_Ok)
                        {
                            return;
                        }
                        const auto k_Hooks = ConstGenerics();
                        const auto k_Outcome = ConstEval::Expression(
                            *ua.m_Init,
                            [&](const Expr& call)
                            {
                                return ConstCallee(call, false);
                            },
                            &k_Hooks);
                        if (!k_Outcome.m_Error.empty() || !k_Outcome.m_Full)
                        {
                            FailNonthrowing(m_S, "E0802",
                                            "annotation '@" + ua.m_Path + "': " +
                                                (k_Outcome.m_Error.empty() ? "value is not a compile-time constant"
                                                                           : k_Outcome.m_Error),
                                            k_Outcome.m_At.m_End > k_Outcome.m_At.m_Start ? k_Outcome.m_At : ua.m_Span);
                            return;
                        }
                        E tree = ConstantTree(*k_Outcome.m_Full, targetStruct->m_Type, ua.m_Span);
                        if (const Expr* bad = NonConstantElement(*tree))
                        {
                            FailNonthrowing(m_S, "E0802",
                                            "annotation '@" + ua.m_Path +
                                                "' did not evaluate to a compile-time constant",
                                            bad->m_Span);
                            return;
                        }
                        std::ostringstream canonOut;
                        std::ostringstream dispOut;
                        AnnotationValueText(*k_Outcome.m_Full, targetStruct->m_Type, m_Program, canonOut);
                        AnnotationDisplayText(*k_Outcome.m_Full, targetStruct->m_Type, m_Program, dispOut);
                        ua.m_ResolvedStruct = k_Canonical;
                        ua.m_CanonicalValue = canonOut.str();
                        ua.m_DisplayValue = dispOut.str();
                        ua.m_Evaluated = ToSharedExpr(std::move(tree));
                    });
                if (Aborted())
                {
                    return;
                }
            }
        };
        for (auto& structure : m_Module.m_Structures)
        {
            if (!structure.m_UserAnnotations.empty())
            {
                k_CheckList(structure.m_UserAnnotations, 1U << 0U, "struct");
                if (Aborted())
                {
                    return;
                }
            }
            for (auto& f : structure.m_Fields)
            {
                if (!f.m_UserAnnotations.empty())
                {
                    k_CheckList(f.m_UserAnnotations, 1U << 2U, "field");
                    if (Aborted())
                    {
                        return;
                    }
                }
            }
        }
        for (auto& enumeration : m_Module.m_Enumerations)
        {
            if (!enumeration.m_UserAnnotations.empty())
            {
                k_CheckList(enumeration.m_UserAnnotations, 1U << 1U, "enum");
                if (Aborted())
                {
                    return;
                }
            }
            for (auto& variant : enumeration.m_Variants)
            {
                if (variant.m_Inactive)
                {
                    continue;
                }
                if (!variant.m_UserAnnotations.empty())
                {
                    k_CheckList(variant.m_UserAnnotations, 1U << 3U, "variant");
                    if (Aborted())
                    {
                        return;
                    }
                }
                for (auto& f : variant.m_Fields)
                {
                    if (!f.m_UserAnnotations.empty())
                    {
                        k_CheckList(f.m_UserAnnotations, 1U << 2U, "field");
                        if (Aborted())
                        {
                            return;
                        }
                    }
                }
            }
        }
        for (auto& f : m_Module.m_Functions)
        {
            if (!f.m_Poisoned && f.m_DestructorTarget.empty() && !f.m_UserAnnotations.empty())
            {
                k_CheckList(f.m_UserAnnotations, 1U << 4U, "fn");
                if (Aborted())
                {
                    return;
                }
            }
        }
    }
    void Body(Function& f);

public:
    // Phase 7A: Prepare a fresh Checker on an already-checked unit whose declarations, constants,
    // globals, and annotations are unchanged, so only its plain function bodies need rechecking.
    void PrepareForBodyRecheck();

    void CheckPlainBody(Function& f);
    [[nodiscard]]
    static auto ScheduleBodies(Program& program, const PhaseUnits& phaseUnits,
                               std::vector<std::unique_ptr<Checker>>& checkers, DeclarationRecovery& recovery,
                               AssociatedChecks& associatedChecks,
                               std::vector<DefaultConformanceUse>& defaultConformanceUses, CheckIndex& checkScope,
                               BodyCheckRunStats& totalStats, const PassReport* report, bool executable)
        -> std::expected<void, SummaryStale>;
};

} // namespace Agni
