#pragma once

// Internal to src/lowering: the typed LLVM IR emitter behind crux::llvm_ir().
#include "ArchIntrinsics.hpp"
#include "base/StringHash.hpp"
#include "partition/Partition.hpp"
#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/SafeOptConfig.hpp"
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Agni::Lowering
{
// The IR type of an Agni type, interned in `types`.
auto LowerIrType(IrTypes& types, const Program& program, const Type& t) -> IrType;
// A runtime allocation (agni_allocate / agni_try_allocate) is untyped memory that now holds
// the payload: the one escape both `new` paths share.
auto Allocation(IrTypes& types, const Value& pointer, class IrType payload) -> Addr;

// Lowers one CGU (partition/partition.h): its functions, the drop helpers they need, the named types,
// constants and external declarations they touch, and the entry point when the CGU holds unit 0.
class Backend
{
    Source* m_Source = nullptr;
    const Program& m_Program;
    const Partition& m_Partition;
    const Cgu& m_Cgu;
    Type m_CurrentResult;
    std::string m_CurrentFunctionName{};
    LoweringOptions m_Options;
    const Function* m_CurrentFunction = nullptr;
    std::unordered_set<int> m_ProvenInBoundsContainers;
    std::unordered_set<const Expr*> m_ProvenNoOverflowExprs;
    // The current unit's path, for panics.
    Addr m_SourceGlobal;
    // The module's types, the sink the instructions go to (textual IR or LLVM objects), the
    // module level of the builder, and the function being emitted (block, labels, entry-block
    // slots).
    IrTypes& m_Types;
    Sink& m_Sink;
    ModuleBuilder m_Module{m_Types, m_Sink};
    FunctionBuilder m_Fn{m_Types, m_Module};
    // One panic message global per category per module (`@.panic.Pxxxx`).
    std::unordered_map<std::string, Addr, StringHash, std::equal_to<>> m_PanicMessages;
    // D931: target features asked by float_rounding / float_fma, cached per CGU.
    std::unordered_map<std::string, bool, StringHash, std::equal_to<>> m_NativeFeatures;
    // L3 (D638): `@.assert.<n>` message globals, one per assert site in the CGU.
    size_t m_AssertMessages = 0;
    size_t m_RefOnceCounter = 0;
    struct LoopTarget
    {
        std::string m_Exit, m_Next;
        bool* m_ExitUsed = nullptr;
        bool* m_NextUsed = nullptr;
    };
    std::vector<LoopTarget> m_Loops;
    // D110: drop flags of the fields move local.f.. can take out of a local, by field path;
    // a set flag means moved out (they start clear, as fn.flag() slots do).
    using MovedFlags = std::vector<std::pair<std::vector<size_t>, Addr>>;
    struct ResourceSlot
    {
        Addr m_Pointer, m_Flag;
        Type m_Type;
        MovedFlags m_Moved = {};
    };
    struct CleanupAction
    {
        ResourceSlot m_Resource;
        const Stmt* m_Deferred = nullptr;
        int m_AsyncLetSymbol = -1;
        explicit CleanupAction(ResourceSlot resource) : m_Resource(std::move(resource))
        {
        }
        explicit CleanupAction(const Stmt* deferred) : m_Deferred(deferred)
        {
        }
        static auto ForAsyncLet(int symbol) -> CleanupAction
        {
            CleanupAction action(nullptr);
            action.m_AsyncLetSymbol = symbol;
            return action;
        }
    };
    struct DeferredSlot
    {
        Addr m_Flag;
        std::vector<Addr> m_Arguments;
        // Where an Indirect result without cleanup lands, shared by every exit's emission.
        Addr m_Result;
    };
    // A local symbol's slot (its own `%sN`, a pooled statement slot, or an Indirect parameter)
    // and, when it needs cleanup, its drop flag.
    struct Local
    {
        Addr m_Slot, m_Live;
        MovedFlags m_Moved = {};
    };
    // The function being lowered's partial-move paths (Function::partial_moves).
    const std::vector<std::pair<int, std::vector<size_t>>>* m_PartialMoves = nullptr;
    std::unordered_map<int, Local> m_Locals;
    std::vector<std::vector<CleanupAction>> m_Scopes;
    std::unordered_map<const Stmt*, DeferredSlot> m_DeferredCalls;
    struct MatchSlot
    {
        Addr m_Pointer, m_Flag;
        std::vector<std::vector<Addr>> m_Fields;
    };
    std::unordered_map<const Expr*, MatchSlot> m_Matches;
    std::vector<size_t> m_LoopScopes;
    std::unordered_map<const Expr*, ResourceSlot> m_OwnedTemporaries;
    std::vector<ResourceSlot> m_PendingTemporaries;
    std::unordered_map<std::string, std::string, StringHash, std::equal_to<>> m_DropNames;
    // RF2.d.6 F-044 (D1092): per unit index, the path global the drop glue's linear-field check
    // names (drop glue lowers outside any function's unit).
    std::unordered_map<size_t, Addr> m_DropSources;
    size_t m_LinearChecks = 0;
    void CheckLinearFields(const Structure& structure, const Addr& object);
    // Resource type name -> its label global (`@.resource_type.N`).
    std::unordered_map<std::string, Addr, StringHash, std::equal_to<>> m_TypeLabels;
    // Names of the program's structs and enums: the Named types memory() keeps in memory.
    // Shared read-only from Partition::memory_names (built once per program in partition()).
    const std::unordered_set<std::string_view>& m_MemoryNames;
    // Phase 7B: per-CGU memo for Named types (keyed by canonical TypeName string, transparent
    // lookup).
    std::unordered_map<std::string, IrType, StringHash, std::equal_to<>> m_IrNamedCache;
    mutable std::unordered_map<std::string, uint8_t, StringHash, std::equal_to<>> m_PassingNamedCache;
    std::vector<Type> m_DropTypes;
    // d3 slice 6 (D754): `fn(A): R` -> `&Fn` thunk names, each emitted once per module (queue).
    std::set<std::string> m_FnThunks;
    std::vector<std::pair<std::string, Callee>> m_FnThunkQueue;
    // H7.5: vendor intrinsic thunks (lowering/arch.cpp), each emitted once per module (queue).
    std::set<std::string> m_VendorThunks;
    std::vector<std::pair<const ArchIntrinsic*, long long>> m_VendorQueue; // row, immediate
    // d4 slice 4 (D756): `own FnOnce` slot-0 thunks: name -> (closure fn, env type).
    struct OnceThunk
    {
        std::string m_Name, m_Closure;
        Type m_Env;
    };
    std::set<std::string> m_OnceThunks;
    std::vector<OnceThunk> m_OnceThunkQueue;
    // RF1.i (D-C376): the whole-program (O2) CGU lowers a function only once something reaches
    // it. Not yet reached: link name -> cgu.fns index; the first reference (a ModuleBuilder::callee
    // miss) declares it and appends it to lower_queue, which EmitDefinitions() drains to a fixed point.
    std::unordered_map<std::string_view, size_t> m_LazyPending;
    // lower_queue indexes cgu.fns, then imports (at cgu.fns.size() + i).
    std::vector<size_t> m_LowerQueue;
    // P2 a3 (D-P2.30, Partition::cross_unit_inline): bodies of other CGUs this one lowers too, on
    // first reference: a small callee as an `internal` copy (`copies`; LLVM drops it once
    // inlined), a generic instance no own function placed as its own `linkonce_odr` copy (its
    // owner may have inlined and dropped it).
    std::vector<CguFunction> m_Imports;
    std::unordered_set<const Function*> m_Copies;
    // During definition emission a nested call inherits its caller's import
    // depth. Each CGU carries this context through its own resolver.
    [[nodiscard]]
    auto ResolveCallee(const std::string& name, bool loopHot, size_t depth) -> std::optional<Callee>;
    [[nodiscard]]
    auto ImportBody(const Function& f, bool loopHot, size_t depth) -> bool;
    // R4d d2 / G0.3 A3 (xpkg-inline.md C5): the address of `name` as a `fn(..)` pointer. An
    // optional copy (a visible function copied for inlining) is emitted under its own symbol, so
    // the pointer names the original definition: the same in every CGU.
    [[nodiscard]]
    auto FunctionPointer(const std::string& name) -> Value;
    // P2 a4: the link name of each function of another unit a reference resolved to (copied or
    // called), in first-use order. The build cache keys the CGU on what partition/cross_unit.h
    // CopiedFrom answers for each (cache/cgu_keys.h copy_key).
    std::vector<std::string> m_CrossUnitCallees;
    uint64_t m_OwnedTemporaryId = 0, m_ScratchId = 0; // per function; 64-bit, cannot overflow
    // Scratch slots by IR type that hold nothing live: free for the next scratch().
    std::unordered_map<IrType, std::vector<Addr>, IrTypeHash> m_SpareScratch;
    // Scratch slots in use, in the order taken. A statement or a scalar expression hands back
    // every slot taken since it began (release_scratch), since nothing reads a scratch copy after
    // its statement ends or its scalar result is computed.
    std::vector<Addr> m_TakenScratch;
    // Pooled memory slots that live until the end of the statement that took them: match
    // scrutinees, `if let` and arm bindings, checker temporaries. A scalar expression never
    // frees them early, since its result may point into one. They share the scratch spare pool.
    std::vector<Addr> m_StatementSlots;
    // Constant array literals by type + value text, each emitted once per module.
    std::unordered_map<std::string, Addr, StringHash, std::equal_to<>> m_ArrayConstants;
    // String literal bytes (NUL-terminated globals), each emitted once per module (R2 step 3),
    // alongside their global symbol name (VG G4 Caller records).
    std::unordered_map<std::string, std::pair<Addr, std::string>, StringHash, std::equal_to<>> m_TextConstants;
    // VG G4 (std::source::Caller): distinct static call-site records emitted per site.
    size_t m_CallerCounter = 0;
    // UA-11: runtime reflection annotation tables emitted only for queried (T, A) pairs.
    size_t m_ReflectAnnCounter = 0;
    // R6a.9f `w"..."` literals by UTF-8 text: the UTF-16 global + its unit count.
    std::unordered_map<std::string, std::pair<Addr, size_t>, StringHash, std::equal_to<>> m_WideConstants;
    // L4 `@build::embed_dir`: empty slice backing global + emitted array table counter.
    std::optional<Addr> m_EmbedDirEmpty;
    size_t m_EmbedDirConstants = 0;
    // R4d d1: the `&T` -> `&I` vtables by symbol, each emitted once per module.
    std::unordered_map<std::string, Addr, StringHash, std::equal_to<>> m_Vtables;
    // Module constants by link name: the CGU's own units' (internal), then imported ones copied
    // on first use (private, D34).
    std::unordered_map<std::string, Addr, StringHash, std::equal_to<>> m_Constants;

    // ir.cpp: function framing, labels, runtime guards, memory helpers. All IR goes through `fn`
    // and `module`, which check every operand's type.
    void CloseFunction();
    auto Label() -> std::string;
    void Begin(const std::string& name);
    void Jump(const std::string& target);
    void Guard(const Value& failure, const std::string& category, Span span);
    // H3.3a: P0004 when `value` does not fit the bitfield place `dest` (no-op elsewhere).
    void BitRange(const Value& value, const Addr& dest, Span span);
    // H2.4a (D581): P0008 checks, emitted only with options.unsafe_checks. `aligned` panics when
    // `pointer` is not aligned for `pointee` (no IR when its alignment is 1); `nonzero` when the
    // address is 0 (pointer makers into `T*`).
    void Aligned(const Value& pointer, const Type& pointee, Span span);
    void Nonzero(const Value& pointer, Span span);
    // H2.4b (D686): address overflow of `op` (add / sub / offset) by `count` elements, overlap
    // of copy_nonoverlapping, view length beyond isize::MAX bytes.
    void OffsetChecked(const Value& base, class IrType element, const Value& count, const std::string& op, Span span);
    void Disjoint(const Value& origin, const Value& dest, const Value& bytes, Span span);
    // `count` elements of `element` span more than isize::MAX bytes -> trap `category`: a view
    // length (H2.4b, D587: "P0008.slice") or a copy / fill count (H2.6, D688: "P0008.overflow").
    void ByteSpanChecked(const Value& count, class IrType element, const std::string& category, Span span);
    // Set while lowering a `&raw` operand: no access, so `*p` there is not alignment-checked.
    // Every value sub-expression (expression() / into()) clears it for its own extent.
    // R4c c7: the target of `a op= b` lowered as an operator method call; its PlaceValue
    // operand (the old value of `a`) reads here.
    std::optional<Addr> m_CompoundPlace;
    // c7 slice 4: the place of a value-first `a[i] op= b` (Stmt::value_first); its address is taken
    // when the PlaceValue operand is first read, after the right operand ran.
    const Expr* m_CompoundLate = nullptr;
    struct ValueScope
    {
        bool& m_Flag;
        bool m_Saved;
        explicit ValueScope(bool& f) : m_Flag(f), m_Saved(f)
        {
            m_Flag = false;
        }
        ~ValueScope()
        {
            m_Flag = m_Saved;
        }
        ValueScope(const ValueScope&) = delete;
        auto operator=(const ValueScope&) -> ValueScope& = delete;
    };
    // Debug info (H1.1): the instructions that follow come from the byte `at`; a no-op when
    // debug is off. Returns the position it replaced (restore with locate()).
    auto LocateAt(size_t at) -> std::pair<size_t, size_t>;
    void Locate(std::pair<size_t, size_t> position);
    bool m_RawPlace = false;
    bool m_InArtificial = false;
    bool m_InAsyncDrop = false;
    bool m_ElideCurrentIncrementOverflow = false;
    SafeOptConfig m_SafeOpt;
    int m_NrvoSymbol = -1;
    int m_ActiveLoopIndexSymbol = -1;
    const Function* m_LoweringFn = nullptr;
    std::unordered_set<const Function*> m_DropCopiedFns;
    auto Debug() const -> bool
    {
        return m_Options.m_Debug != LoweringOptions::Debug::None && !m_InArtificial;
    }
    // The current debug position (0, 0 = none yet in this function).
    std::pair<size_t, size_t> m_DebugPosition{0, 0};
    // Restores the enclosing position when an expression's lowering returns, so an operation
    // after its operands carries its own position, not its last operand's.
    struct DebugRestore
    {
        Backend& m_Backend;
        std::pair<size_t, size_t> m_Saved;
        bool m_Active;
        DebugRestore(Backend& b, size_t at) : m_Backend(b), m_Saved(b.m_DebugPosition), m_Active(b.Debug())
        {
            if (m_Active)
            {
                b.LocateAt(at);
            }
        }
        ~DebugRestore()
        {
            if (m_Active)
            {
                m_Backend.Locate(m_Saved);
            }
        }
        DebugRestore(const DebugRestore&) = delete;
        auto operator=(const DebugRestore&) -> DebugRestore& = delete;
    };
    // H1.2a (debug_types.cpp): the debug description of `type` (cached per CGU by identity;
    // aliases keep their spelling), and the record of a parameter (`argument` 1-based) or local
    // (0) declared at byte `at`, living at `storage`. No-op below debug = full.
    auto DebugType(const Type& type) -> std::shared_ptr<const DebugType>;
    void DebugVariable(const std::string& name, size_t at, const Type& type, Ref storage, unsigned argument);
    std::map<std::string, std::shared_ptr<const struct DebugType>> m_DebugTypes;
    // Structs / enums being described (H1.2b): a recursive use becomes a Forward to the entry.
    std::map<std::string, const struct DebugType*> m_DebugTypesOpen;
    void Copy(const Addr& dest, const Addr& from);
    void Zero(const Addr& dest);
    void Transfer(const Addr& dest, const Addr& from, const Type& type);
    auto Scratch(const Type& type) -> Addr;
    // Returns the scratch slots taken after the first `mark` to the spare pool.
    void ReleaseScratch(size_t mark);
    auto SpareSlot(class IrType type) -> Addr;
    auto StatementSlot(const Type& type) -> Addr;
    mutable LowerFailureKind m_FailureKind = LowerFailureKind::None;
    mutable std::string m_FailureMessage;
    mutable std::optional<LowerDiagnostic> m_FailureDiagnostic;
    [[nodiscard]]
    auto HasFailure() const noexcept -> bool
    {
        return m_FailureKind != LowerFailureKind::None || m_Types.HasError();
    }
    [[nodiscard]]
    auto SummaryStale() const noexcept -> bool
    {
        return m_FailureKind == LowerFailureKind::SummaryStale;
    }
    [[nodiscard]]
    auto InternalError() const noexcept -> bool
    {
        return m_FailureKind == LowerFailureKind::InternalError ||
               (m_FailureKind == LowerFailureKind::None && m_Types.HasError());
    }
    void FailInternal(const std::string& message) const
    {
        if (HasFailure())
        {
            return;
        }
        m_FailureKind = LowerFailureKind::InternalError;
        m_FailureMessage = message;
        m_Types.Fail(m_FailureMessage);
    }
    void FailDiagnostic(const std::string& code, const std::string& message, Span span) const
    {
        if (HasFailure())
        {
            return;
        }
        m_FailureKind = LowerFailureKind::Diagnostic;
        m_FailureMessage = message;
        m_FailureDiagnostic = LowerDiagnostic{m_Source, code, message, span};
        m_Types.Fail(m_FailureMessage);
    }
    void FailSummaryStale() const
    {
        if (HasFailure())
        {
            return;
        }
        m_FailureKind = LowerFailureKind::SummaryStale;
        m_FailureMessage = "summary stale";
        m_Types.Fail("summary stale");
    }

    // Returns the statement slots taken after the first `mark`; fails if a drop still reads one
    // or any pointer derived from one (same root).
    void ReleaseStatementSlots(size_t mark);
    // The slot of a local symbol: pooled for statement-scoped memory locals, else `%sN`.
    auto Place(int symbol) const -> const Addr&;

    // types.cpp: named type declarations, constants, resource labels.
    // The label global a resource's allocation / drop notes carry (its type name as bytes).
    auto TypeLabel(const Type& type) -> Addr;
    auto DropName(const Type& type) -> std::string;
    // types.cpp: the IR type of an Agni type and its spelling.
    auto Ir(const Type& t) -> class IrType;
    auto Ty(const Type& t) -> std::string;
    // IrTypes::on_named: registers and declares the body of a struct or enum the CGU touches
    // (an enum is `{ i32, {variant 0 fields}, ... }`, a struct `{field, ...}`).
    void DefineNamed(class IrType named);
    void DeclareConstants(const Unit& unit);
    // H4.3: defines the statics of every unit this CGU owns (Cgu::statics).
    void DefineStatics();
    auto StaticStorage(const GlobalDeclaration& g, bool define) -> Addr;
    // The global of the module constant `link_name`; an imported one is copied into this CGU
    // as a `private constant` on first use.
    auto Constant(const std::string& linkName) -> const Addr&;
    // D34: `hidden` (external) for a function other CGUs may call (`pub` or a destructor), else
    // `internal`; everything is `internal` in the whole-program CGU.
    [[nodiscard]]
    auto Linkage(const Function& f) const -> std::string;

    // abi.cpp: internal calling convention, signatures, prologue, calls, returns, entry point.
    // Scalars pass as SSA values. Memory values without an array inside and at most
    // `direct_limit` bytes of storage_layout() pass Direct: one scalar parameter per leaf
    // (IrTypes::leaves; same registers LLVM gives a first-class aggregate), results as a
    // first-class SSA value;
    // every other memory value passes Indirect: a `ptr noalias` to a fresh caller copy the callee
    // owns, and results through a first `ptr noalias sret` parameter. An Indirect parameter the
    // callee cannot write (immutable binding, nothing to drop) is also `readonly captures(none)`.
    // 32 bytes measured best on the aggregate kernels (A/B of 0 / 16 / 32, history.md#performance).
    enum class Passing
    {
        Scalar,
        Direct,
        Indirect
    };
    static constexpr uint64_t k_DirectLimit = 32;
    auto ClassifyPassing(const Type& type) const -> Passing;
    // How a result of `type` returns: Direct ones needing more than `direct_result_leaves`
    // 8-byte register words go Indirect (sret); a leaf takes ceil(size / 8) words, so an i128
    // leaf counts 2 (D47). x86-64 returns at most 3 integer registers and LLVM demotes a
    // larger first-class result to a hidden sret pointer anyway; spelling it out keeps the
    // call and the `ret` FastISel-selectable (fast-builds step 6 (d)). 3 is the x86-64 integer
    // case only: AArch64 returns up to 8 leaves in x0-x7 and float leaves in XMM / v registers,
    // so the limit should become per target (fast-builds step 6 follow-ups).
    // x86-64 returns at most 3 integer registers and 2 XMM floating-point registers (XMM0/XMM1);
    // a 3rd/4th floating leaf spills to the x87 FP stack (ST0/ST1), where LLVM tail-call
    // optimization leaks the x87 stack on partial-field projections (FR-633). Demoting >2
    // floating/vector leaves to sret keeps every direct return in GPR/XMM registers only.
    static constexpr size_t k_DirectResultLeaves = 3;
    static constexpr size_t k_DirectFloatResultLeaves = 2;
    auto Returning(const Type& type) -> Passing;
    // Where the current function builds its result: `%ret` (sret) or `%retslot` (Direct).
    Addr m_ResultSlot;
    // Logical return type of the current function (used by optional `try` early returns).
    Type m_CurrentReturnType;
    // The result goes through the sret pointer `%ret` (result_slot) rather than `%retslot`.
    bool m_ResultIndirect = false;
    // The IR signature of `f`; EmitDefinitions() registers the CGU's own before any body is lowered, and a
    // call into another CGU registers its callee's on first use (ModuleBuilder::resolve).
    // A bool parameter (a Scalar one or an `i1` leaf of a Direct one) passes as `i8 zeroext`
    // and a bool result returns as `zeroext i1`: the register contract of C `bool` (clang:
    // `i1 zeroext` both ways, Windows and Linux x86-64), but FastISel cannot lower an `i1`
    // call argument even with `zeroext` and misses a plain `ret i1` (fast-builds step 6b).
    auto Signature(const Function& f) -> Callee;
    // R6a.1: an `extern C` / `export C` fn's C-convention signature (c_abi.cpp).
    auto CSignature(const Function& f) -> Callee;
    auto CVariadicCall(const Callee& declared, const Expr& call, size_t firstExtra) -> Callee;
    // R6a.6 (c_abi.cpp): how a C parameter / result of `type` crosses on this target.
    // `registers` (SysV only): the argument registers still free, consumed by this element.
    struct CRegisters
    {
        unsigned m_Integer = 0, m_Sse = 0;
    };
    // H6.1: `rule` = the signature's ABI rule (c_aggregate_rule(target, abi)).
    auto ClassifyCPass(const Type& type, bool result, CRegisters* registers, CAggregateRule rule) -> struct CPass;
    auto SysvPass(const Type& type, bool result, CRegisters* registers) -> struct CPass;
    auto Aapcs64Pass(const Type& type, bool result) -> struct CPass;
    // clang isHomogeneousAggregate over a record: 1-4 members of one floating / vector base
    // (`x86` = Windows x64 vectorcall bases: f16 / bf16 / f32 / f64, 128 / 256 / 512-bit Simd;
    // else AAPCS64: floats, 64 / 128-bit Simd). `fields` = the literal shape, one per member.
    struct Homogeneous
    {
        class IrType m_Base;
        uint64_t m_Members = 0;
        std::vector<IrType> m_Fields;
    };
    auto FindHomogeneous(const Type& type, bool x86) -> std::optional<Homogeneous>;
    auto VectorcallParams(const Function& f) -> std::vector<CPass>; // H6.1b, per parameter
    auto CLoadCoerced(const struct CPass& how, const Value& base, unsigned align) -> Value;
    void CStoreCoerced(const struct CPass& how, const Value& value, const Value& base, unsigned align);
    // The callee of a direct call to an `extern C` / `export C` fn, else null.
    auto CCallee(const Expr& call) -> const Callee*;
    // R6a.7: the C signature of each `extern C fn(..)` pointer type a call goes through, keyed
    // by the type's display (HX1.5: not by the call `Expr*`, which a freed and reused node or a
    // shared generic body could alias).
    std::unordered_map<std::string, Callee> m_CPointerCallees;
    // H9.1a: the own signature of each variadic C call (its extra arguments differ per call).
    std::unordered_map<const Expr*, Callee> m_CVariadicCallees;
    auto CHighHalf(const Value& base) -> Value;
    void CArguments(const struct CPass& how, const Addr& copy, std::vector<Arg>& out);
    void CStoreParts(const struct CPass& how, const Value& lo, const Value* hi, const Addr& dest);
    void CStoreResult(const struct CPass& how, const Value& value, const Addr& dest);
    auto CLoadResult(const struct CPass& how, const Addr& slot) -> Value;
    // R6a.6: the current function's C result rule (Coerce -> `%retslot` loaded as the integer).
    struct CPass m_CResult = {};
    // A bool argument widened for the call: `i8 0` / `i8 1` for a constant, else a `zext`.
    auto WidenBool(const Value& value) -> Value;
    void BeginFunction(const Function& f);
    // Calls `f` with arguments already evaluated to IR operands; an Indirect result is
    // written into `dest`, otherwise the SSA result (or nothing for void) is returned.
    auto Invoke(const Expr& f, const std::vector<Arg>& operands, const Addr& dest) -> Value;
    // Evaluates the arguments of `call` in order (a Direct load or an Indirect copy each), then
    // consumes them.
    auto Operands(const Expr& call) -> std::vector<Arg>;
    // operands() + invoke() for a call expression; the Indirect argument copies, owned by the
    // callee and dead once it returns, become spare scratch.
    auto CallValue(const Expr& call, const Addr& dest) -> Value;
    // D787: a call of a projection (inline_projection) whose callee unit is the caller's or one
    // it imports (so the CGU key covers the body): the arguments in order, then the body read
    // from them in place, no call. nullopt = an ordinary call.
    auto InlineCall(const Expr& call) -> std::optional<Value>;
    auto ProjectionCallee(const std::string& linkName) -> const Function*;
    // The unit whose function is being lowered, the projections reachable from it by link
    // name (nullptr = none; reset per unit) and the inline nesting (no debug locations inside:
    // the body's spans index another file).
    size_t m_CurrentUnit = SIZE_MAX;
    std::unordered_map<std::string, const Function*> m_Projections;
    int m_Inlining = 0;
    // Flushes temporaries, runs every cleanup, and returns the value built in `result_slot`.
    void FinishReturn();
    // The value finish_return() returns from `%retslot` (Direct results only).
    auto DirectResult() -> Value;
    void EmitEntryPoint();

    // statements.cpp: local slots, scopes, cleanup, defer, statements.
    static auto Live(int symbol) -> std::string;
    auto LocalResource(int symbol, const Type& type) -> ResourceSlot;
    void LocalSlot(int symbol, const Type& type);
    void StatementLocal(int symbol, const Type& type);
    auto OwnedTemporary(const Expr& e, bool pooled = true) -> const ResourceSlot&;
    void DropAt(const Type& type, const Addr& pointer);
    void GuardedDrop(const ResourceSlot& resource);
    void DestructuredDrop(int symbol, const Type& type);
    // D110: per-field drop flags for a local some move local.f.. takes fields out of.
    void MovedSlots(int symbol);
    // Drops the value at pointer (the local's subvalue at prefix), skipping fields moved out.
    void PartialDrop(const Type& type, const Addr& pointer, std::vector<size_t>& prefix, const MovedFlags& moved);
    // The fields at or below prefix are initialised again: their moved flags clear.
    void ResetMoved(int symbol, const std::vector<size_t>& prefix = {});
    // `move place`: the source local, or the moved field's flag, no longer owns the value.
    void MovedOut(const Expr& place);
    // `local.f..` (field accesses only, from a local) -> the local and the field path.
    static auto FieldChain(const Expr& place, int& symbol, std::vector<size_t>& path) -> bool;
    void CleanupFrom(size_t depth);
    void CleanupDeferred(const Stmt& st);
    void FlushTemporaries();
    void Consume(const Expr& e);
    void Discard(const Expr& e);
    // Lowers `st` (lower_statement), then frees the scratch slots it took.
    void Statement(const Stmt& st);
    void LowerStatement(const Stmt& st);

    // async.cpp (R9 steps 4 + 6): the operation constructor, the state-machine poll and the
    // frame's flagged drop glue.
    struct AsyncFrame
    {
        AsyncFrame() = default;
        AsyncFrame(const AsyncFrame&) = delete;
        auto operator=(const AsyncFrame&) -> AsyncFrame& = delete;
        AsyncFrame(AsyncFrame&&) = delete;
        auto operator=(AsyncFrame&&) -> AsyncFrame& = delete;
        ~AsyncFrame() = default;
        const Function* m_Body = nullptr;
        Addr m_State, m_PollSlot;
        Value m_Cx;
        Ref m_SelfSlot;
        Type m_OpType;
        std::unordered_map<const void*, size_t> m_SlotFieldIndices;
        Passing m_Passing = Passing::Scalar;
        std::map<int, Local> m_Slots;
        std::vector<std::string> m_Resumes;
        std::vector<bool> m_Begun;
        struct Declared
        {
            std::string m_Name;
            size_t m_At = 0;
            Type m_Type;
            Ref m_Storage;
            std::optional<uint64_t> m_DerefOffset;
        };
        std::vector<Declared> m_Declared;
        std::unordered_map<const Stmt*, Addr> m_DeferFlags;
        Addr m_DeferCont;
        Addr m_ResultBuf, m_ResultLive, m_PollPayload;
        struct AsyncDeferContinuation
        {
            uint32_t m_Id = 0;
            std::string m_ContLabel;
        };
        struct AsyncDeferTarget
        {
            const Stmt* m_DeferStmt = nullptr;
            std::string m_EntryLabel;
            std::vector<AsyncDeferContinuation> m_Continuations;
        };
        std::vector<AsyncDeferTarget> m_AsyncDeferOrder;
        std::unordered_map<const Stmt*, size_t> m_AsyncDeferIndex;
        struct AsyncLetTarget
        {
            int m_Symbol = -1;
            Type m_ChildType;
            Type m_OutType;
            std::string m_PollLink;
            std::string m_CancelNewLink;
            Type m_CancelScopeType;
            std::string m_CancelScopeLink;
            Addr m_StateSlot;
            Addr m_ResSlot, m_ResLive;
            std::string m_DrainEntry;
            std::vector<AsyncDeferContinuation> m_Continuations;
        };
        std::unordered_map<int, AsyncLetTarget> m_AsyncLets;
        std::vector<int> m_AsyncLetOrder;
        uint32_t m_NextDeferCont = 1;
        size_t m_NextState = 0;
        bool m_Done = false;
    };
    struct AsyncFrameSlot
    {
        std::unique_ptr<AsyncFrame> m_Ptr;
        auto Emplace() -> AsyncFrame&
        {
            m_Ptr = std::make_unique<AsyncFrame>();
            return *m_Ptr;
        }
        void Reset() noexcept
        {
            m_Ptr.reset();
        }
        explicit operator bool() const noexcept
        {
            return static_cast<bool>(m_Ptr);
        }
        auto operator*() noexcept -> AsyncFrame&
        {
            return *m_Ptr;
        }
        auto operator*() const noexcept -> const AsyncFrame&
        {
            return *m_Ptr;
        }
        auto operator->() noexcept -> AsyncFrame*
        {
            return m_Ptr.get();
        }
        auto operator->() const noexcept -> const AsyncFrame*
        {
            return m_Ptr.get();
        }
    };
    AsyncFrameSlot m_AsyncFrame;
    // The IR result of `f`: an async fn returns its operation.
    static auto LoweredResult(const Function& f) -> const Type&;
    static auto IsAsyncDefer(const Stmt& st) -> bool;
    void LowerAsyncConstructor(const Function& f);
    void LowerAsyncPoll(const Function& p);
    // A body local the frame holds: binds locals[symbol] to its frame slot.
    auto AsyncLocal(int symbol) -> bool;
    void AsyncReturn();
    void AsyncComplete();
    void AsyncReturnStatement(const Stmt& st);
    void AwaitBinding(const Stmt& st, bool shielded = false);
    void EmitAsyncDefers();
    auto FrameCxAddr(const Structure& cxStruct) -> Addr;
    void CallIntoSlot(const std::string& linkName, const std::vector<Arg>& args, const Addr& dest);
    void InitAsyncLet(const Stmt& st);
    void PollAsyncLetStep(int symbol);
    void PollActiveAsyncLets(int skipSymbol);
    void CleanupAsyncLet(int symbol);
    void EmitAsyncLets();
    void DropAsyncFrame(const Structure& op, const Addr& object);

    // expressions.cpp: places, values, casts, arithmetic, match.
    // Sized arrays, structs, enums, results and optionals live in memory: built in place,
    // copied with memcpy.
    auto Memory(const Type& type) const -> bool;
    auto View(const Expr& e) -> Addr;
    auto Field(const Expr& e) -> Addr;
    void Into(const Expr& e, const Addr& dest);
    void Construct(const Expr& e, const Addr& dest);
    void Repeat(const Expr& e, const Addr& dest);
    auto ConstantInit(const Expr& e) -> std::optional<Init>;
    // The shared read-only global of a non-zero constant array literal, else nullopt.
    auto ArrayConstant(const Expr& e) -> std::optional<Addr>;
    auto Address(const Expr& e) -> Addr;
    // The referent of reference expression `reference`, typed `type` (the IR erases it).
    auto Referent(const Expr& reference, const Type& type) -> Addr;
    auto ArrayStorage(const Expr& base) -> std::pair<Addr, Value>;
    // An optional of `type` at `optional`: {i1 tag, payload}, or one pointer word with a null
    // niche (H4.2c, D889, Type::null_niche: the payload is the word itself, None = null).
    auto OptionalPresent(const Addr& optional, const Type& type) -> Value;
    auto OptionalPayload(const Addr& optional, const Type& type) -> Addr;
    // Stores None, or Some(`pointer`) when `present` (a niche optional stores null for None).
    void OptionalNone(const Addr& dest, const Type& type);
    void OptionalPointer(const Addr& dest, const Type& type, const Value& present, const Value& pointer);
    auto ConstAnnotationInit(const Expr& e) -> std::optional<Init>;
    auto Subslice(const Expr& e) -> Value;
    // H2.2a `p.add(n)` .. `p.cast<U>()` (Expr::Kind::PointerMethod). `present`: the D588 null test of a
    // `T*?` result (wrapping_* / with_addr), set when non-null.
    auto PointerMethod(const Expr& e, Value* present) -> Value;
    // H4.2 `Atomic<T>` ops / fences (text `atomic.<op>`, link_name the orderings, cast_type T):
    // one atomic instruction. compare_exchange* writes its `T fails T` into `dest`.
    auto AtomicOperation(const Expr& e, const Addr* dest) -> Value;
    // H7.1 integer bit / byte methods (text `int.<op>`, cast_type the integer type): LLVM
    // ctpop / ctlz / cttz / fshl / fshr / bswap / bitreverse; `*_bytes` go through memory.
    auto IntMethod(const Expr& e) -> Value;
    auto FloatMethod(const Expr& e) -> Value;
    void FloatSinCos(const Expr& e, const Addr& dest);
    // H7.8 `std::math::fast` (src/lowering/math_fast.cpp; text `fast.<op>`, cast_type f32 or
    // Simd<f32, N>): inline polynomial IR, no FMA, no libm. `cosine` receives sin_cos's cos.
    auto FastMath(const Expr& e, Value* cosine = nullptr) -> Value;
    void FastSinCos(const Expr& e, const Addr& dest);
    // H7.8 float Simd `v.sin()` ..: the scalar correctly rounded agni_math_* call per lane.
    auto SimdLaneMath(const Expr& e, std::string_view op, const Value& v) -> Value;
    static auto SimdLaneMathOp(std::string_view op) -> bool;
    // D931: floor / ceil / trunc / round and fma of an f32 / f64 scalar or `<N x T>` without a
    // libm call (x86-64 below SSE4.1 / FMA lowers the llvm intrinsics to `floor` / `fma`).
    auto TargetNative(std::string_view feature) -> bool;
    auto FloatRounding(std::string_view op, const Value& x) -> Value;
    auto FloatFma(const Value& a, const Value& b, const Value& c) -> Value;
    // H7.3 Simd<T, N> (src/lowering/simd.cpp): lane-wise operators, `simd.<op>` methods, the
    // expected-type literal and `to_array` into an array place.
    auto SimdArithmetic(const Expr& e, const Value& x, const Value& y) -> Value;
    auto SimdUnary(const Expr& e, const Value& a) -> Value;
    auto SimdLiteral(const Expr& e) -> Value;
    auto SimdMethod(const Expr& e) -> Value;
    void SimdToArray(const Expr& e, const Addr& dest);
    auto LaneInteger(class IrType type, const std::string& digits) -> Value;
    auto AnyLane(const Value& mask) -> Value;
    auto LanesWide(const Value& v, const Type& t) -> Value;
    auto LanesNarrow(const Value& v, const Type& t) -> Value;
    auto LaneIntrinsic(const std::string& name, const std::vector<Value>& arguments) -> Value;
    auto LaneFold(const Expr& e, const Value& v, const std::string& op) -> Value;
    auto CheckedReduceAdd(const Expr& e, const Value& v) -> Value;
    auto SimdMemory(const Expr& e, const Value* stored) -> Value;
    // H2.3b: memory::bitcast / transmute / zeroed / read_from (the value, an SSA load of the
    // target IR type) and bytes_of[_mut] (a {ptr, len} view); empty when `e` is none of them.
    auto ByteOperation(const Expr& e) -> std::optional<Value>;
    // Producers return the value with the IR type of the instruction that made it; expression()
    // checks it against the Agni type (void: no value).
    // `bound`: the operand is known to lie in [0, bound] (known_bound); a target holding
    // that range needs no P0004 check.
    auto Cast(const Value& v, const Type& from, const Type& to, Span span, std::optional<Wide> bound = std::nullopt)
        -> Value;
    // R4d d1: `&T` -> `&I` (a Cast with dyn_interface): {data pointer, this module's vtable}.
    auto InterfaceReference(const Expr& coercion) -> Value;
    // R4d d4 slice 3 (D753): frees an `own Fn(..)` {env, vtable}: the vtable drop slot (null =
    // no cleanup) on the env, then agni_deallocate by the size / align slots (D828 layout).
    // d4 slice 4 (D756): `drop` false after an `own FnOnce(..)` call (slot 0 consumed the env):
    // free only.
    void ReleaseOwnedClosure(const Value& fat, bool drop = true, std::size_t methodSlots = 1,
                             const Type* labelType = nullptr);
    // d4 slice 4 (D756): vtable slot 0 of a closure as `own FnOnce(..)`: `(ptr env, A..): R`
    // that consumes the env behind the pointer. A body-FnOnce closure fn (env by value) gets
    // the env loaded from the box (an Indirect env is passed as the box itself); an Fn / FnMut
    // one is called with the pointer, then the env is dropped in place. Either way the caller
    // only frees the box after the call.
    [[nodiscard]]
    auto GetOnceThunk(const Type& env, const std::string& closure) -> std::string;
    void EmitOnceThunk(const OnceThunk& thunk);
    // d3 slice 6 (D754): the `(ptr env, A..): R` thunk that calls the `fn(A): R` pointer stored
    // at env (vtable slot 0 of `&p` as `&Fn`); named after the IR signature, defined once.
    [[nodiscard]]
    auto GetPointerThunk(const Type& pointer) -> std::string;
    void EmitPointerThunk(const std::string& name, const Callee& target);
    auto VendorThunk(const ArchIntrinsic& row, long long immediate) -> const Callee&;
    void EmitVendorThunk(const ArchIntrinsic& row, long long immediate);
    auto VendorCall(const Expr& e) -> Value;
    // Slot `index` of a `count`-slot vtable `table` (`&I` / `&Fn(..)` / `own Fn(..)`).
    auto VtableSlot(const Value& table, std::size_t count, std::size_t index) -> Value;
    // The trace label of a `new` block of `payload`: its type, or one shared `closure` label for
    // a closure env (an `own Fn(..)` frees it without knowing the env type).
    auto BoxLabel(const Type& payload) -> Addr;
    // R4d d1: a call through vtable slot `call.dyn_slot` of its `&I` receiver.
    auto DynamicCall(const Expr& call, const std::vector<Arg>& operands, const Addr& dest) -> Value;
    // R4d d2: a call through the `fn(..)` pointer args[0].
    auto PointerCall(const Expr& call, const std::vector<Arg>& operands, const Addr& dest) -> Value;
    auto Arithmetic(const Expr& e, const Value& x, const Value& y) -> Value;
    auto Expression(const Expr& e) -> Value;
    auto ExpressionValue(const Expr& e) -> Value;
    // A string literal as a StringView {ptr, len} over a private constant (R2 step 3),
    // and its cached @.text.N global name / caller location global (VG G4).
    auto TextGlobalName(const std::string& bytes) -> std::string;
    auto CallerLocation(const Expr& e) -> Addr;
    auto TextView(const std::string& bytes) -> Value;
    auto WideTextView(const std::string& bytes) -> Value;
    auto EmbedDirView(const Expr& e) -> Value;
    auto AllocateMatchSlot(const Expr& e, const Enumeration& enumeration) -> const MatchSlot&;
    // Branching values: a memory-typed result is written into `dest`; otherwise the SSA value
    // (a phi for `match` and `??`) is returned.
    auto MatchExpression(const Expr& e, const Addr& dest = {}) -> Value;
    auto Matching(const Expr& e, const Addr& dest = {}) -> Value;
    auto MatchingStruct(const Expr& e, const Addr& dest = {}) -> Value;
    auto MatchingValues(const Expr& e, const Addr& dest = {}) -> Value;
    auto TextMatch(const Expr& e, const Addr& dest = {}) -> Value;
    void ArmStatements(const MatchArm& arm);
    void NeverArm(const Expr& value);
    auto MatchFieldPath(Addr base, const std::vector<size_t>& path, size_t from = 0) -> Addr;
    void TestMatchFields(const MatchArm& arm, const Addr& base, bool variantPayload, const std::string& passLabel,
                         const std::string& failLabel);
    void MatchGuard(const MatchArm& arm, size_t armIndex, const std::vector<ResourceSlot>& outerTemporaries,
                    std::map<size_t, std::string>& retries);
    auto Coalesce(const Expr& e, const Addr& dest = {}) -> Value;
    auto Attempt(const Expr& e, const Addr& dest = {}) -> Value;
    auto AttemptOptional(const Expr& e, const Addr& dest) -> Value;
    // `try new T { .. }` (RF1.l): agni_try_allocate; null -> drop the payload, return the error.
    auto AttemptNew(const Expr& e, const Addr& dest) -> Value;
    void RecordErrorTrace(uint32_t kind, size_t offset);

    // DropHelpers.cpp: drop helper synthesis.
    void EmitDrop(const Type& type);

    struct DefinitionState;
    void DeclareInputs(DefinitionState& state);
    [[nodiscard]]
    auto ResolveImport(DefinitionState& state, const std::string& name) -> std::optional<Callee>;
    void SelectSourceUnit(DefinitionState& state, size_t index);
    void EmitDefinition(DefinitionState& state, size_t i);
    void DrainDefinitions(DefinitionState& state);
    void EmitFaults();

    void EmitDefinitions();
    // P2 a4: every function of another unit this CGU referenced (cross_unit_callees), sorted.
    [[nodiscard]]
    auto TakeCrossUnitCallees() -> std::vector<std::string>;

public:
    Backend(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options,
            IrTypes& types, Sink& sink);
    ~Backend();
    Backend(const Backend&) = delete;
    auto operator=(const Backend&) -> Backend& = delete;
    [[nodiscard]]
    auto Emit() && -> LowerOutcome;
};
} // namespace Agni::Lowering
