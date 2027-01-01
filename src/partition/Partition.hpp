#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "partition/SpecializationStats.hpp"

namespace Agni
{

struct Function;
struct Structure;
struct Constant;
struct GlobalDeclaration;
struct PartitionQueryIndex;
struct CrossUnitCostShadow;

// Phase 3A: deterministic per-CGU clone budget & callee-size thresholds for O2
// `cross_unit_inline`. Prevents quadratic IR copy fanout across large
// multi-module `-O2` builds while preserving small helper inlining, stdlib
// iterator fusion, and explicit `inline` hints. G0.3 A2 (xpkg-inline.md §4.3,
// fair budget): a callee of at most tiny_callee_max_bytes is never counted nor
// refused by the per-CGU caps (a 72 B SipHash `rotl` behind them ran 8.9x
// slower), and explicit-`inline` copies draw from their own pool, so they
// cannot starve the plain ones. G0.3 A3 (§4.1 origin class): a callee's unit is
// std, a dependency (any package but the root, path deps included: C1) or the
// root package (units[0]'s). Each class has its own thresholds. The dependency
// budget is parked at the root one: the std 700 B / depth 6 for dependencies
// cost veyl hello_crux +8.7% IR / +16% obj CPU vs base (§10); a hot dep fn
// takes `inline` instead.
enum class CopyOrigin : uint8_t
{
    Standard,
    Dependency,
    Root
};
struct CrossUnitInlineBudget
{
    size_t m_StdCalleeMaxBytes = 700;       // stdlib small helper threshold (Map.find, SipHash13)
    size_t m_DepCalleeMaxBytes = 192;       // dependency threshold (parked = root, see above)
    size_t m_RootCalleeMaxBytes = 192;      // root-package small leaf helper threshold
    size_t m_ExplicitInlineMaxBytes = 4096; // cap on huge explicit `inline fn` cross-unit copies
    size_t m_LoopHotMaxBytes = 2048;        // G0.3 A4 (§4.2, C2): loop-called callee, depth 1 only
    size_t m_TinyCalleeMaxBytes = 96;       // exempt from every per-CGU cap below
                                            // (C3: 128 cost veyl +9.5% IR, 96 +4.7%)
    size_t m_MaxClonesPerCgu = 64;          // max plain optional cross-unit copies per CGU
    size_t m_MaxBytesPerCgu = 16384;        // max total plain optional copy source bytes per CGU
    size_t m_HotMaxClonesPerCgu = 128;      // own pool: explicit-`inline` copies per CGU
    size_t m_HotMaxBytesPerCgu = 32768;     // own pool: explicit-`inline` source bytes per CGU
    size_t m_StdMaxDepth = 6;               // transitive copy depth into stdlib
    size_t m_DepMaxDepth = 3;               // transitive copy depth into dependencies
    size_t m_RootMaxDepth = 3;              // transitive copy depth into root-package modules
    // O1 `--dev-shared-deps` border mode: copy only `@codegen::inline`/`always`
    // and small generic instances so hot helpers inline across shared-dep DLLs
    // without O2's broad cross-unit copy fanout.
    bool m_ExplicitInlineOnly = false;
    [[nodiscard]]
    constexpr auto CalleeMaxBytes(CopyOrigin origin) const noexcept -> size_t
    {
        return origin == CopyOrigin::Standard     ? m_StdCalleeMaxBytes
               : origin == CopyOrigin::Dependency ? m_DepCalleeMaxBytes
                                                  : m_RootCalleeMaxBytes;
    }
    [[nodiscard]]
    constexpr auto MaxDepth(CopyOrigin origin) const noexcept -> size_t
    {
        return origin == CopyOrigin::Standard     ? m_StdMaxDepth
               : origin == CopyOrigin::Dependency ? m_DepMaxDepth
                                                  : m_RootMaxDepth;
    }
};
// One function of a CGU and the unit (program.units index) that declares it.
struct CguFunction
{
    size_t m_Unit;
    const Function* m_Function;
};
struct Cgu
{
    // The unit the CGU lowers (0 for the whole-program CGU).
    size_t m_Unit = 0;
    // D36: a unit over 64 KB of source splits into `buckets` CGUs (this one is
    // number `bucket`; empty buckets are dropped, so the numbers may skip). All
    // its functions are `external hidden`.
    size_t m_Bucket = 0, m_Buckets = 1;
    // Holds the entry point and the IR fault hooks: the whole-program CGU, else
    // the first CGU of unit 0.
    bool m_Entry = false;
    // Every function of the program in one module (O2, D33): everything stays
    // `internal`, as before CGUs existed. Otherwise functions other CGUs call are
    // `external hidden` (D34).
    bool m_WholeProgram = false;
    // H4.3: this CGU defines the statics of `unit` (its first kept CGU; the
    // whole-program CGU defines every unit's).
    bool m_Statics = false;
    // P2 b7 (D-P2.49): an instance shard, the one owner of the program's generic
    // instances whose link-name hash lands in bucket `bucket` of `buckets`,
    // sorted by link name; `unit` = the lowest unit declaring one of them. Only
    // instances; every other CGU declares the ones it calls.
    bool m_Instances = false;
    // Phase 7B: a canonical pure-`shipped_std` generic instance shard (all
    // declaring units, provider units, callee units, and transitively referenced
    // nominal types belong strictly to `shipped_std` or built-in primitives).
    // Eligible for global `AGNI_STD_CACHE` sharing across unrelated projects; its
    // cache key is independent of shard ordinal / total shard count.
    bool m_StdInstances = false;
    // The functions this CGU defines, in program.order and declaration order,
    // then the generic instances it uses (R4c c4, D116).
    std::vector<CguFunction> m_Fns;
    // D116: the other units whose generic bodies (or the functions those call)
    // this CGU's instances clone (sorted, unique).
    std::vector<size_t> m_Providers;
    // Phase 3A: specific generic template functions (declaring unit, template
    // Function*) whose bodies this CGU's instances depend on (sorted by (unit,
    // link_name), unique).
    std::vector<std::pair<size_t, const Function*>> m_GenericProviders;
    // PF1.a (P-008): the nominal type names (sorted, unique) the instances' type
    // arguments mention; the key folds each one's transitive layout
    // (cache/cgu_keys.cc layout_text).
    std::vector<std::string> m_LayoutTypes;
};
// A program's CGUs in build order, plus the program-wide indexes lowering
// resolves references into other CGUs through (a call declares the callee's
// signature, an imported constant is copied). Built once per build; the indexes
// point into `program`, which must outlive them. The implicit move is noexcept
// while MSVC's unordered_map move may allocate (a sentinel node).
// NOLINTNEXTLINE(bugprone-exception-escape)
struct Partition
{
    // Tracks async operation Structures whose m_AsyncFn points into this
    // Partition's owned instance/expanded vectors so destruction or move
    // assignment restores/clears them without heap allocation. Declared FIRST
    // so defaulted move-assignment releases before m_Instances/m_ExpandedFunctions
    // are replaced; ~Partition() still releases before returning.
    struct BoundAsyncOps
    {
        struct Entry
        {
            Structure* m_Op = nullptr;
            const Function* m_PreviousAsyncFn = nullptr;
            void (*m_Release)(Structure*, const Function*) noexcept = nullptr;
        };
        std::vector<Entry> m_Entries;

        BoundAsyncOps() = default;
        BoundAsyncOps(const BoundAsyncOps&) = delete;
        auto operator=(const BoundAsyncOps&) -> BoundAsyncOps& = delete;
        BoundAsyncOps(BoundAsyncOps&& other) noexcept : m_Entries(std::move(other.m_Entries))
        {
            other.m_Entries.clear();
        }
        auto operator=(BoundAsyncOps&& other) noexcept -> BoundAsyncOps&
        {
            if (this != &other)
            {
                Release();
                m_Entries = std::move(other.m_Entries);
                other.m_Entries.clear();
            }
            return *this;
        }
        ~BoundAsyncOps()
        {
            Release();
        }
        void Record(Structure* op, const Function* previousAsyncFn,
                    void (*release)(Structure*, const Function*) noexcept)
        {
            if (op && release)
            {
                m_Entries.push_back({op, previousAsyncFn, release});
            }
        }
        void Release() noexcept
        {
            for (auto it = m_Entries.rbegin(); it != m_Entries.rend(); ++it)
            {
                if (it->m_Op && it->m_Release)
                {
                    it->m_Release(it->m_Op, it->m_PreviousAsyncFn);
                }
            }
            m_Entries.clear();
        }
    };
    BoundAsyncOps m_BoundAsyncOps;
    // Declared before AST-owning containers so reverse member destruction frees
    // ASTs BEFORE releasing arenas.
    std::shared_ptr<AstArena> m_Arena;
    std::vector<std::shared_ptr<AstArena>> m_RetainedArenas;
    std::vector<Cgu> m_Cgus;
    std::unordered_map<std::string_view, const Function*> m_Functions;
    std::unordered_map<std::string_view, const Constant*> m_Constants;
    // R6a.7 slice 4: `extern C let / var` by C symbol, declared external on first
    // use.
    std::unordered_map<std::string_view, const GlobalDeclaration*> m_ForeignGlobals;
    // H4.3: `static` items by global name. The first CGU of the defining unit
    // (`Cgu::statics`) defines one; every other CGU declares it external hidden
    // on first use.
    std::unordered_map<std::string_view, const GlobalDeclaration*> m_Statics;
    // R4c c4 (D116): the monomorphized instances (owned here; CGUs point into
    // them) and the unit declaring each one's generic fn.
    std::vector<std::unique_ptr<Function>> m_Instances;
    std::vector<size_t> m_InstanceUnits;
    // UA.2: expanded non-generic functions containing `const for` (CGUs point
    // into them).
    std::vector<std::unique_ptr<Function>> m_ExpandedFunctions;
    std::vector<size_t> m_ExpandedUnits;
    // P2 b7 (D-P2.49): each instance is defined once, in its instance shard CGU
    // (`hidden`), instead of a `linkonce_odr` copy in every CGU using it. Set by
    // the planner for per-unit CGUs (`O0`, `O1`, and `O2` per-module); never for
    // the whole-program CGU. A/B hook: AGNI_INTERNAL_INSTANCES=copies.
    bool m_InstancesOwned = false;
    // P2 b7: instance definitions placed across all CGUs (copies count once per
    // CGU).
    size_t m_InstancesPlaced = 0;
    // These stay zero for plans that skip verdict evaluation entirely.
    std::uint64_t m_InstanceVerdictHits = 0;
    std::uint64_t m_InstanceVerdictMisses = 0;
    SpecializationStats m_SpecStats;
    // Non-generic functions of units declaring a generic fn: `hidden`, since an
    // instance placed in another CGU may call them (D116).
    std::unordered_set<const Function*> m_Exported;
    // P2 a3 (D-P2.30): O2 per-module CGUs. A call into another unit lowers a
    // small callee's body as an `internal` copy beside it (cross-module inlining
    // without one whole-program CGU), and with it every private function that
    // body reaches (lowering/CallResolution.cpp ImportBody).
    bool m_CrossUnitInline = false;
    CrossUnitInlineBudget m_CrossUnitBudget;
    // With cross_unit_inline: the unit (program.units index) declaring each
    // non-generic function and instance, and each unit's bucket count (D36).
    std::unordered_map<const Function*, size_t> m_FunctionUnits;
    std::vector<size_t> m_UnitBuckets;
    // G0.3 A3: per unit, the copy class of its functions (CopyOrigin).
    std::vector<CopyOrigin> m_UnitOrigins;
    // P2 a4: per instance (index of `instances`) the nominal types its type
    // arguments name (PF1.a layout roots; cache/cgu_keys.cc copy_key keys an
    // imported instance on their layout), and with cross_unit_inline each
    // instance's index.
    std::vector<std::vector<std::string>> m_InstanceLayoutTypes;
    std::unordered_map<const Function*, size_t> m_InstanceIndices;
    // Phase 2: whether whole-program reachability pruning was applied when
    // partitioning.
    bool m_ReachabilityPruned = false;
    // L5.1b: reached extern C declarations (or all extern C decls when
    // !reachability_pruned), paired with their declaring unit index in
    // `program.units`.
    std::vector<std::pair<size_t, const Function*>> m_ReachedExternFunctions;
    std::vector<std::pair<size_t, const GlobalDeclaration*>> m_ReachedExternGlobals;
    // Phase 7B: precomputed set of nominal struct/enum names that live in memory
    // (shared read-only by every CGU's lowering Backend instead of rebuilding per
    // CGU).
    std::unordered_set<std::string_view> m_MemoryNames;
    std::shared_ptr<const PartitionQueryIndex> m_QueryIndex;
    std::shared_ptr<const CrossUnitCostShadow> m_CostShadow;
};

} // namespace Agni
