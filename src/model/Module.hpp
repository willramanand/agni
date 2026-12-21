#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LanguageMode.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Module
{
    // Declared FIRST so reverse member destruction frees ASTs BEFORE releasing
    // arenas.
    std::shared_ptr<AstArena> m_Arena;
    std::vector<std::shared_ptr<AstArena>> m_RetainedArenas;
    std::string m_Name;
    // Set on a written `module std[::...];` before package qualification.
    // Snapshots only hydrate shipped std, which never needs this diagnostic
    // location.
    Span m_DeclaredStdRoot;
    std::vector<Function> m_Functions;
    // UA.4: per-conformance forwarding methods synthesized for inherited
    // interface default bodies (heap-allocated so Function* never invalidates
    // after creation).
    std::vector<std::unique_ptr<Function>> m_SynthesizedMethods;
    // Edition 3 (§4.2, §8.2): provenance for synthesized field-delegated forwarders.
    struct DelegatedForwarder
    {
        const Function* m_Method = nullptr;
        std::string m_OwnerType;
        std::string m_FieldName;
        const Interface* m_Interface = nullptr;
        Span m_ConformanceSpan = {};
    };
    std::vector<DelegatedForwarder> m_DelegatedForwarders;
    std::vector<Constant> m_Constants;
    std::vector<TypeAlias> m_Aliases;
    std::vector<Import> m_Imports;
    std::vector<Structure> m_Structures;
    std::vector<Enumeration> m_Enumerations;
    std::vector<GlobalDeclaration> m_Globals;
    std::vector<Interface> m_Interfaces;
    // SO.2 D939: top-level names declared `pub(std)` (public to shipped std units
    // only) -> the written `pub(std)`. Other units naming one get E0111; only
    // shipped std may declare one. Sorted by name (a vector keeps Module's move
    // noexcept; std::map's is not on MSVC).
    std::vector<std::pair<std::string, Span>> m_StdOnly;
    // D1106: top-level names (and methods, `T.m`) declared `pub(pkg)`: public to
    // the modules of the defining package only (E0111 from any other package).
    // Sorted like std_only.
    std::vector<std::pair<std::string, Span>> m_PkgOnly;
    static auto Listed(const std::vector<std::pair<std::string, Span>>& names, std::string_view key) -> bool
    {
        const auto k_At = std::lower_bound(names.begin(), names.end(), key,
                                           [](const auto& e, std::string_view n)
                                           {
                                               return e.first < n;
                                           });
        return k_At != names.end() && k_At->first == key;
    }
    static void List(std::vector<std::pair<std::string, Span>>& names, const std::string& key, Span written)
    {
        const auto k_At = std::lower_bound(names.begin(), names.end(), key,
                                           [](const auto& e, const std::string& n)
                                           {
                                               return e.first < n;
                                           });
        if (k_At == names.end() || k_At->first != key)
        {
            names.emplace(k_At, key, written);
        }
    }
    [[nodiscard]]
    auto IsStdOnly(std::string_view key) const -> bool
    {
        return Listed(m_StdOnly, key);
    }
    void AddStdOnly(const std::string& key, Span written)
    {
        List(m_StdOnly, key, written);
    }
    [[nodiscard]]
    auto IsPkgOnly(std::string_view key) const -> bool
    {
        return !m_PkgOnly.empty() && Listed(m_PkgOnly, key);
    }
    std::vector<StatementRecord> m_StatementRecords;
    // IS1 A1: conformance list items + statements, and module-scope `type T.Name
    // = X;`.
    std::vector<ConformanceDecl> m_Conformances;
    std::vector<AssociatedDefinition> m_AssociatedDefinitions;
    // IS1 A8 (D727): `fn Holder<T>.I<A>.m` / `type Holder<T>.I<A>.Name` heads
    // (owner args skipped by the parser); the checker rejects each with E0419.
    struct ExplicitOwnerArgs
    {
        std::string m_Owner;      // as written: `Holder`, `q::Holder`
        std::string m_Suggestion; // the head without the args: `fn Holder.I<A>.m`
        Span m_Span;              // the written `<..>`
        // RF2.d.3 (D1071): a bare re-spell `fn Owner<T, U>.m` (names only):
        // accepted when the owner declares a `linear` param, as a member narrowed
        // to non-linear arguments.
        std::vector<std::string> m_Respell;
    };
    std::vector<ExplicitOwnerArgs> m_ExplicitOwnerArgs;
    // H2.3a: module-level `static_assert(cond, "msg");` items, each a Call the
    // checker folds.
    std::vector<StaticAssertion> m_StaticAsserts;
    // Name -> position in `constants` / `aliases`, filled by the checker's
    // declare pass so lookups stay logarithmic on large (untrusted) modules.
    // Boxed: Module moves stay noexcept.
    std::unique_ptr<StringUnorderedMap<size_t>> m_ConstantIndex, m_AliasIndex;
    Span m_Doc = {}; // `///` block directly above (doc::attach_doc_comments);
                     // empty = none
    // L4: every `@build::embed` / `@build::embed_text` literal the parser made
    // (embed_pending), in source order; load_program reads each file into its
    // node. `start` = the node's first byte: parser recovery drops the sites of
    // the nodes it discards, and the loader skips (never touches) a site inside
    // an inactive `@target` span, whose declaration SelectTarget freed.
    struct EmbedSite
    {
        Expr* m_Node;
        size_t m_Start;
    };
    std::vector<EmbedSite> m_Embeds = {};
    // H5.4: block statements (`@target::os("windows") { .. }`) and H5.4b match
    // arms under conditions, inner sites before the ones holding them;
    // SelectTarget empties inactive blocks and drops inactive arms (an arm's
    // conditions live on the arm).
    struct ConditionBlock
    {
        std::vector<TargetPredicate> m_Conditions;
        Stmt* m_Block = nullptr;
        Expr* m_Match = nullptr;
        MatchArm* m_Arm = nullptr;
        // Source start of the block / arm: parser recovery drops the sites of nodes
        // it frees.
        size_t m_Start = 0;
    };
    std::vector<ConditionBlock> m_ConditionBlocks = {};
    // H5.3a slice 2 (D-H5.8): set by SelectTarget: the sorted distinct build
    // evaluations this module's selection read (`feature:x=1`,
    // `profile:bench=0`); hashed into its CGU key, so a feature toggle rebuilds
    // only the units it gates. Target predicates are keyed by target.
    std::vector<std::string> m_ConditionInputs = {};
    // RF1.b (D1030): `@target::..` conditions before `module` gate the whole
    // module; false -> SelectTarget empties it (`inactive`: no declarations, no
    // imports opened).
    std::vector<TargetPredicate> m_TargetConditions = {};
    bool m_Inactive = false;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
};

} // namespace Agni
