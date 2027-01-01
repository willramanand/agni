#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/StringHash.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/DeferredChecks.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/TypeFacts.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "source/InputProbe.hpp"
#include "Target.hpp"

namespace Agni
{

struct ResolutionIndex;
struct BodySummaries;
struct CheckIndex;
struct StdSnapshot;
struct StdSnapshotHydration;

// The implicit move can allocate for std::map and std::set on MSVC.
// NOLINTNEXTLINE(bugprone-exception-escape)
struct Program
{
    const TargetDescription* m_Target = &HostTarget();
    // H5.1: what conditions selected against (`build.target` == `target` after a
    // load).
    struct BuildConfig m_Build = {};
    std::vector<std::unique_ptr<Unit>> m_Units;
    std::vector<size_t> m_Order;
    std::unique_ptr<StringUnorderedMap<Structure*>> m_Structures;
    std::unique_ptr<StringUnorderedMap<Enumeration*>> m_Enumerations;

    // A generic enum bound alone does not identify a declaration.
    auto IsConcreteEnum(const Type& type) const -> bool
    {
        return type.m_Form == Type::Form::Named && m_Enumerations && m_Enumerations->contains(type.m_Name);
    }

    // Rebound from declarations on each check, including hydrated std units.
    std::array<const Structure*, k_LangItemSpecs.size()> m_LangStructs{};
    std::array<const Enumeration*, k_LangItemSpecs.size()> m_LangEnums{};
    std::array<const Interface*, k_LangItemSpecs.size()> m_LangInterfaces{};
    auto LangInterface(LangItem id) const -> const Interface*
    {
        return m_LangInterfaces[static_cast<size_t>(id)];
    }
    auto IsLangItem(LangItem id, const Interface* declaration) const -> bool
    {
        return declaration && LangInterface(id) == declaration;
    }
    auto OperatorRole(const Interface* declaration) const -> LangItem
    {
        if (declaration)
        {
            for (size_t i = static_cast<size_t>(LangItem::Add); i <= static_cast<size_t>(LangItem::IndexMut); ++i)
            {
                if (m_LangInterfaces[i] == declaration)
                {
                    return static_cast<LangItem>(i);
                }
            }
        }
        return LangItem::Count;
    }
    std::array<const Function*, k_ReflectItems.size()> m_ReflectDeclarations{};
    auto ReflectRole(const Function& f) const -> Agni::ReflectRole
    {
        return f.m_ReflectSlot < m_ReflectDeclarations.size() && m_ReflectDeclarations[f.m_ReflectSlot] == &f
                   ? k_ReflectItems[f.m_ReflectSlot].m_Role
                   : Agni::ReflectRole::None;
    }
    std::array<const Function*, k_ContractItems.size()> m_ContractDeclarations{};
    auto ContractRole(const Function& f) const -> Agni::ContractRole
    {
        return f.m_ContractSlot < m_ContractDeclarations.size() && m_ContractDeclarations[f.m_ContractSlot] == &f
                   ? k_ContractItems[f.m_ContractSlot].m_Role
                   : Agni::ContractRole::None;
    }
    std::array<const Function*, k_BuiltinRoles.size()> m_BuiltinDeclarations{};
    auto BuiltinFamily(const Function& function) const -> Agni::BuiltinFamily
    {
        return function.m_BuiltinSlot < m_BuiltinDeclarations.size() &&
                       m_BuiltinDeclarations[function.m_BuiltinSlot] == &function
                   ? function.BoundBuiltin()
                   : Agni::BuiltinFamily::None;
    }
    auto BuiltinFamily(const Module& owner, std::string_view name) const -> Agni::BuiltinFamily
    {
        for (const auto& function : owner.m_Functions)
        {
            if (function.m_Builtin && function.m_Name == name)
            {
                return BuiltinFamily(function);
            }
        }
        return Agni::BuiltinFamily::None;
    }
    auto LangStruct(LangItem id) const -> const Structure*
    {
        return m_LangStructs[static_cast<size_t>(id)];
    }
    auto LangEnum(LangItem id) const -> const Enumeration*
    {
        return m_LangEnums[static_cast<size_t>(id)];
    }
    auto IsLangItem(LangItem id, const Structure* declaration) const -> bool
    {
        return declaration && LangStruct(id) == (declaration->m_InstanceOf ? declaration->m_InstanceOf : declaration);
    }
    auto IsLangItem(LangItem id, const Type& type) const -> bool
    {
        if (type.m_Form != Type::Form::Named || type.m_Args || !LangStruct(id))
        {
            return false;
        }
        const auto k_Found = m_Structures->find(type.m_Name.Str());
        return k_Found != m_Structures->end() && IsLangItem(id, k_Found->second);
    }
    std::vector<std::unique_ptr<Enumeration>> m_ResultShapes;
    // R4c c5 (D471): generic struct / enum instances (`Pair<u8, u64>`), one per
    // name; each is an ordinary nominal type in `structures` / `enumerations`
    // under its instance name.
    std::vector<std::unique_ptr<Structure>> m_StructureInstances;
    // L2.1 (D633): canonical structural tuple structs `(A, B, ...)`, one per
    // distinct element tuple.
    std::vector<std::unique_ptr<Structure>> m_TupleStructures;
    std::vector<std::unique_ptr<Enumeration>> m_EnumerationInstances;
    // R4d d3: capturing closures' environment structs (`mod.$closure<N>$env`),
    // made in bodies.
    std::vector<std::unique_ptr<Structure>> m_ClosureEnvironments;
    // R9 step 4: the `poll` methods of `async fn` operation types
    // (Function::async_poll).
    std::vector<std::unique_ptr<Function>> m_AsyncPolls;
    // L-7 slice 3: every `const fn` by link name (registered when its unit's
    // bodies start), for the const_eval interpreter's calls; `const_ready` says
    // whether it may run.
    std::unordered_map<std::string, Function*> m_ConstFunctions;
    // P1c 15: every file-system probe the loader made (path, result), replayed by
    // the no-op fast path (D42): a probe whose answer changes would resolve the
    // build differently.
    std::vector<InputProbe> m_InputsLog;
    // D779 hint (sv-std3): the editor's open text (SourceProvider overlay) of
    // each unloaded sealed_method_modules file, keyed by module name; the hint
    // reads it before the disk file.
    std::map<std::string, std::string, std::less<>> m_StdOverlays;
    // Nominal copy/cleanup/result traits are settled; trait-dependent type checks
    // may run.
    bool m_TraitsFinal = false;
    // Nonzero (unique per process) while check_borrows runs: scopes the TypeFlags
    // memos.
    uint64_t m_BorrowRun = 0;
    // Per nominal type: exact storage, filled by the checker's layout pass before
    // traits_final, and (after traits_final) whether it holds an array by value.
    // Memoized because nested structs would otherwise be re-walked exponentially.
    std::unique_ptr<StringUnorderedMap<StorageLayout>> m_NominalLayouts;
    std::unique_ptr<StringUnorderedMap<bool>> m_NominalContainsArray;
    // Aggregate nesting depth per entry of nominal_layouts (the layout pass's
    // memo).
    std::unique_ptr<StringUnorderedMap<size_t>> m_NominalDepths;
    // The unit a check phase is visiting (null outside the phase loops): an
    // instance made while it is units[0] is the root's, even through another
    // unit's alias (root_made).
    const Unit* m_CheckingUnit = nullptr;
    // Editor root recheck (D241): every check phase ran over every unit /
    // the borrow pass ran over every unit's functions (their parameter
    // replacement bits are final). `checking_phase`: the phase resolving types
    // now (D242: constants run root last, signatures root first, bodies root
    // last, so phase + order say which unit resolves a shape first).
    // `root_rechecking`: recheck_root runs. `reclaim_failed`: the new root
    // resolved a shape a full check would have created otherwise (another creator
    // or spellings).
    static constexpr int k_PhaseConstants = 1, k_PhaseSignatures = 2, k_PhaseBodies = 3, k_PhaseOther = 4,
                         k_PhaseNever = 5;
    // R5c.1 (D-R5c.10): the sealed std methods on built-in types by method name,
    // filled by the signature pass (shipped std units only; they live as long as
    // the program).
    StringUnorderedMap<std::vector<Function*>> m_SealedMethods;
    bool m_PhasesComplete = false;
    bool m_BorrowsChecked = false;
    bool m_InstanceBoundsReady = false; // D478, see instance_bound_checks
    int m_CheckingPhase = k_PhaseOther;
    // R4c c5: instances made after traits_final (in a body) wait here for their
    // layout until the outermost one has all its fields resolved
    // (`instance_nesting` counts the field resolutions in progress); the storage
    // checks of the types resolved meanwhile wait with them.
    int m_InstanceNesting = 0;
    std::vector<std::string> m_UnsettledInstances;
    std::vector<DeferredStorageCheck> m_DeferredStorage;
    std::vector<DeferredCopyCheck> m_DeferredCopy;
    std::vector<DeferredBoundCheck> m_DeferredBounds;
    std::shared_ptr<CapFormulaGraph> m_CapFormulas;
    // R4c c5 slice 3 (D478): concrete instances of a template with bounded
    // params, written before every impl was seen (`instance_bounds_ready` false),
    // wait here (name, use unit, use span) for their bound check.
    std::vector<std::tuple<std::string, Unit*, Span>> m_InstanceBoundChecks;
    // RF2.d.6: the same for a bounded generic alias used with concrete args
    // before then (alias, args, use unit, use span); its own bounds check at the
    // use, like an instance's.
    std::vector<std::tuple<const TypeAlias*, std::vector<Type>, Unit*, Span>> m_AliasBoundChecks;
    // R4c c5: > 0 while a generic struct / enum template's own fields resolve
    // (instances over its parameters, `next: Opt<T>`, are check-only shapes
    // there).
    int m_TemplateFields = 0;
    bool m_RootRechecking = false;
    bool m_ReclaimFailed = false;
    // R4c c5: forget_root_checking dropped instances, so the root recheck asks
    // for a full check.
    bool m_InstancesForgotten = false;
    // R4c c3 (D115): the generic fn whose signature / body is being resolved; its
    // parameter names resolve to their opaque Type::Form::Parameter types before module
    // lookup.
    const std::vector<GenericParam>* m_TypeParameters = nullptr;
    // R4c c3 slice 2: each checked `impl I for T` as (interface, canonical target
    // name), for bound satisfaction at a generic call; and whether this check
    // builds an executable (a generic call then stays E0901 until c4 lowers
    // instances).
    std::set<std::pair<const Interface*, std::string>> m_Conformances;
    // R5c.1 slice 3 (D-C294): a conditional conformance's per-parameter bounds
    // (index = the template's parameter); an instance conforms only when each arg
    // meets them.
    struct ConformanceBound
    {
        const Interface* m_Iface = nullptr;
        std::vector<Type> m_Arguments;
    };
    using ConformanceConditions = std::vector<std::vector<ConformanceBound>>;
    // Key the head by the same interface argument text as conformance_methods. A
    // conditional Eq<i32> must neither restrict nor relax the default Eq<Self>.
    using ConformanceHeads = std::map<std::string, ConformanceConditions>;
    std::map<std::pair<const Interface*, std::string>, ConformanceHeads> m_ConformanceConditions;
    // The conformance / associated-type keys units[0]'s impls added: a root
    // recheck takes them back first (forget_root_checking), as it does the root
    // impls' methods.
    std::set<std::pair<const Interface*, std::string>> m_RootConformances, m_RootAssociatedTypes;
    // R4c c5 slice 2 (D475): each conformance's resolved associated types
    // (`T.Name` maps through these once T is concrete).
    std::map<std::pair<const Interface*, std::string>, std::map<std::string, Type>> m_AssociatedTypes;
    // R4-11 (D1011): each conformance's `const X.NAME` items (interface,
    // conformance key) -> name -> the constant; `T.NAME` in a generic body
    // resolves through it per instance.
    std::map<std::pair<const Interface*, std::string>, std::map<std::string, const Constant*>> m_AssociatedConsts;
    std::set<std::pair<const Interface*, std::string>> m_RootAssociatedConsts;
    // IS1 A2: the method that meets each requirement of a list-form conformance,
    // keyed by (interface, target key, interface type arguments as
    // written-resolved text, requirement); the value keeps the conformance's
    // module so a root recheck can drop its entries. Users: bound-call dispatch
    // (A6), LSP go-to-impl (C3), R4d vtables.
    std::map<std::tuple<const Interface*, std::string, std::string, std::string>, std::pair<Function*, const Module*>>
        m_ConformanceMethods;
    // IS1 A3 (E0418 across modules): the module declaring each (interface, target
    // key, interface args text) conformance, list or statement; pruned for the
    // root on recheck.
    std::map<std::tuple<const Interface*, std::string, std::string>, const Module*> m_ConformanceHomes;
    bool m_ExecutableBuild = false;
    bool m_LibraryBuild = false;
    // R6a.7 slice 3: the next resolve_type is the direct pointee of a raw
    // pointer, where a `c opaque` type is allowed (resolve_type consumes it).
    bool m_OpaquePointee = false;
    // Bounds for untrusted source (see resolve_type): resolve_type frames in
    // progress, and the deepest alias chain referenced by the alias being
    // resolved.
    size_t m_TypeNesting = 0;
    size_t m_AliasLevel = 0;
    // Distinct type names spell their whole tree, so doubling aliases (`type B =
    // Result<A, A>`) make short source name exponentially long types. Uses are
    // free (interned, shared); the text of distinct names this check creates
    // (interned_type_name_bytes past type_name_bytes_start) is bounded relative
    // to the program: check() sets 16 bytes per source byte, at least 64 MiB. It
    // bounds amplification, never program size. A root recheck (D243) resets the
    // table first and starts from what the last full check spent
    // (`type_name_bytes_prior` = `type_name_bytes_full`: the imports and the root
    // it replaces), so the spend does not add up over rechecks; every check
    // leaves its total in `type_name_bytes_spent`.
    size_t m_TypeNameBytesStart = 0;
    size_t m_TypeNameBytesPrior = 0;
    size_t m_TypeNameBytesSpent = 0;
    size_t m_TypeNameBytesFull = 0;
    static constexpr size_t k_MinimumTypeNameBudget = size_t{1} << 26u;
    static constexpr size_t k_TypeNameBytesPerSourceByte = 16;
    size_t m_TypeNameBudget = k_MinimumTypeNameBudget;
    // R4c c5: bytes of the generic instance names made so far (spent from the
    // same budget).
    size_t m_InstanceNameBytes = 0;
    // Per-use amplification of result tracking: borrow analysis and lowering
    // enumerate every nested result position of a value, and `type B = Result<A,
    // A>` (or a struct holding two fields of the previous level) doubles them per
    // level while storage stays small. One budget of one position per source byte
    // (at least 2^22) is spent by spelled alias uses (their structural
    // positions), spelled type uses (their nominal positions) and every checked
    // value and pattern binding (all positions, spelled or inferred). Uses inside
    // alias targets are not charged (only their final uses are expanded).
    // `root_result_positions`: the part units[0] spent, which a root recheck
    // gives back (D243).
    size_t m_AliasResultPositions = 0;
    size_t m_RootResultPositions = 0;
    size_t m_StdResultPositions = 0;
    size_t m_AliasTargetsResolving = 0;
    // Set only inside resolve_type_reference (editor navigation): type resolution
    // then returns poisoned nominal types instead of throwing Poisoned, so hover
    // / definition still reach them; checking never sees it set.
    bool m_Navigating = false;
    bool m_StrictCapabilityPromises = false;
    static constexpr size_t k_MinimumAliasResultBudget = size_t{1} << 22u;
    size_t m_AliasResultBudget = k_MinimumAliasResultBudget;
    // Result positions per distinct type, by TypeName::memo_key() (the TypeName
    // keeps LongTypeName* alive). Behind a pointer (created on first use), like
    // the maps above, so moving a Program cannot throw.
    std::unique_ptr<std::unordered_map<uint64_t, std::pair<TypeName, size_t>>> m_ResultPositionMemo;
    // Per distinct parameter-free type, after traits_final (a memo: filled
    // through const Program&).
    mutable std::unique_ptr<std::unordered_map<uint64_t, TypeFacts>> m_TypeFacts;
    // deep_interface_hash memo by unit index ("" = not yet computed); filled
    // through const Program&, so call it on one thread (before any worker pool
    // starts).
    mutable std::unique_ptr<std::vector<std::string>> m_DeepInterfaceHashes;
    // interface_surface_hash memo by unit index ("" = not yet computed) and the
    // units of each module name; same single-thread rule as
    // deep_interface_hashes.
    struct InterfaceSurfaces
    {
        std::vector<std::string> m_Hashes;
        // L4.4: 4-facet split hashes (`decl`, `layout`, `borrow_export`,
        // `inline_body`) and per-unit replace bits indexed alongside `hashes`.
        std::vector<SplitSurfaceHash> m_SplitHashes;
        std::vector<uint8_t> m_SplitReady;
        std::vector<uint8_t> m_ReplaceBits;
        std::vector<uint8_t> m_ReplaceReady;
        std::vector<Digest> m_UnitSurfaceKeys;
        std::vector<uint8_t> m_UnitSurfaceKeyReady;
        // P2 b1: fingerprint() of each hashed unit's interface_text and that text's
        // size
        // ("" = not computed), so metadata.json need not format the interfaces
        // again.
        std::vector<std::pair<std::string, size_t>> m_InterfaceFingerprints;
        StringUnorderedMap<std::vector<size_t>> m_UnitsByModule;
    };
    mutable std::unique_ptr<InterfaceSurfaces> m_InterfaceSurfaces;
    // L4.4: per-unit consumed facet masks (`consumed_surfaces[importer][imported]
    // -> bitmask`), persisted across `interface_surfaces.reset()` and populated
    // by checker/summary replay.
    mutable std::vector<std::unordered_map<size_t, uint8_t>> m_ConsumedSurfaces;
    // L-OWN.8: package-internal inferred receiver-view summary edges verified
    // across modules.
    mutable uint64_t m_SummaryViewEdges = 0;
    // L4.3 Part 2: checker-phase concrete generic instance verdict hits and
    // misses, and preloaded
    // `.iver` pass/fail verdicts (`instance_id -> verified digests`).
    struct VerifiedInstanceVerdict
    {
        Digest m_VerdictKey{};
        Digest m_TemplateDigest{};
        Digest m_LayoutDigest{};
        Digest m_ImplDigest{};
        Digest m_ConstDigest{};
        bool m_Passed = false;
        bool m_IsAsync = false;
    };
    mutable uint64_t m_InstanceVerdictCheckerHits = 0;
    mutable uint64_t m_InstanceVerdictCheckerMisses = 0;
    std::unordered_map<std::string, VerifiedInstanceVerdict> m_VerifiedInstanceVerdicts;
    // Unit-level summary predictions validated when `.iver` was written (U-021).
    std::unordered_map<std::string, Digest> m_VerifiedInstanceUnitPredictions;
    // P2 b4 (src/model/body_summaries.h): the build's module summaries (owned by the
    // driver; null = off) and a count of program-wide effects a body check made
    // (instances, closure environments, result shapes, async frames); a plain
    // body that changes it is never summarized.
    BodySummaries* m_BodySummaries = nullptr;
    uint64_t m_BodyEffects = 0;
    // Optional editor output: when set, checking records use-site -> declaration
    // links.
    ResolutionIndex* m_Resolutions = nullptr;
    // Phase 4A: storage of non-root units' const_for/generic_edges/static_assert
    // checks so daemon root-only rechecks and `std.agnimod` hydration still
    // validate user conformances against non-root defaults. When compiling a
    // dependency snapshot, its entry module is also a non-root unit from the
    // consuming project's perspective.
    std::shared_ptr<ProgramBodyChecks> m_NonRootBodyChecks;
    // Phase 4A: set when partition() mutates Program via async_instance /
    // RemeasureAsyncFrames (which store pointers into transient
    // Partition::instances), disqualifying WarmProgramCache.
    bool m_PartitionMutatedAsync = false;
    // Phase 5B: true if any unit's checked body contains a `Stmt::Kind::ConstFor`,
    // letting reachability skip whole-AST `contains_const_for` pre-scans on
    // programs without compile-time reflection loops.
    bool m_HasConstFor = false;
    // Phase 8A: true when >= 1 `shipped_std` unit in `program` was hydrated from
    // `std.agnimod`.
    bool m_HasSnapshotHydrated = false;
    // Phase 8A: set when a non-hydrated unit reuses a hydrated parametric stdlib
    // instance whose parameter traits differ from the requested arguments,
    // triggering a clean full-check fallback.
    bool m_SnapshotReclaimFailed = false;
    // Phase 8A: transient per-unit fixup data collected while hydrating units
    // from `std.agnimod` during `load_program` (cleared once
    // `HydrateStdSnapshotProgram` completes).
    std::shared_ptr<StdSnapshotHydration> m_SnapshotHydration;
    // Phase 5B: transient O(1) lookup index active only while run_phases()
    // executes (null outside).
    const CheckIndex* m_CheckIndex = nullptr;
};
// RF2.d.5 (F-038, D-C387): a library's C API = the `export C fn`s of the root
// package (the package of units[0]). A dependency package's `export C fn` keeps
// its C symbol and calling convention (C code in the program links to it) but
// is no DLL / .so export and stays out of
// `--emit-header`, so a dependency's C callbacks cannot leak their types into
// the header.
inline auto VerdictUnitKey(const Unit& unit) -> std::string
{
    std::string key = unit.m_PackageId;
    key.push_back('\0');
    if (unit.m_Source && !unit.m_Source->m_Path.empty())
    {
        key += unit.m_Source->m_Path;
    }
    else
    {
        key += "<module>:" + unit.m_Module.m_Name;
    }
    return key;
}

inline auto LibraryExport(const Program& program, const Unit& unit, const Function& f) -> bool
{
    return f.m_CAbi == Function::CAbi::Export && !f.m_Instance && !unit.m_ShippedStd &&
           (program.m_Units.empty() || unit.m_PackageId == program.m_Units[0]->m_PackageId);
}

} // namespace Agni
