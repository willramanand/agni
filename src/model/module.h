#ifndef AGNI_SRC_MODEL_MODULE_H_
#define AGNI_SRC_MODEL_MODULE_H_

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/string_hash.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "source/span.h"

namespace crux {

struct Module {
  // Declared FIRST so reverse member destruction frees ASTs BEFORE releasing
  // arenas.
  std::shared_ptr<AstArena> arena;
  std::vector<std::shared_ptr<AstArena>> retained_arenas;
  std::string name;
  // Set on a written `module std[::...];` before package qualification.
  // Snapshots only hydrate shipped std, which never needs this diagnostic
  // location.
  Span declared_std_root;
  std::vector<Function> functions;
  // UA.4: per-conformance forwarding methods synthesized for inherited
  // interface default bodies (heap-allocated so Function* never invalidates
  // after creation).
  std::vector<std::unique_ptr<Function>> synthesized_methods;
  std::vector<Constant> constants;
  std::vector<TypeAlias> aliases;
  std::vector<Import> imports;
  std::vector<Structure> structures;
  std::vector<Enumeration> enumerations;
  std::vector<GlobalDeclaration> globals;
  std::vector<Interface> interfaces;
  // SO.2 D939: top-level names declared `pub(std)` (public to shipped std units
  // only) -> the written `pub(std)`. Other units naming one get E0111; only
  // shipped std may declare one. Sorted by name (a vector keeps Module's move
  // noexcept; std::map's is not on MSVC).
  std::vector<std::pair<std::string, Span>> std_only;
  // D1106: top-level names (and methods, `T.m`) declared `pub(pkg)`: public to
  // the modules of the defining package only (E0111 from any other package).
  // Sorted like std_only.
  std::vector<std::pair<std::string, Span>> pkg_only;
  static bool listed(const std::vector<std::pair<std::string, Span>>& names,
                     std::string_view key) {
    auto at = std::lower_bound(
        names.begin(), names.end(), key,
        [](const auto& e, std::string_view n) { return e.first < n; });
    return at != names.end() && at->first == key;
  }
  static void list(std::vector<std::pair<std::string, Span>>& names,
                   const std::string& key, Span written) {
    auto at = std::lower_bound(
        names.begin(), names.end(), key,
        [](const auto& e, const std::string& n) { return e.first < n; });
    if (at == names.end() || at->first != key) {
      names.emplace(at, key, written);
    }
  }
  bool is_std_only(std::string_view key) const { return listed(std_only, key); }
  void add_std_only(const std::string& key, Span written) {
    list(std_only, key, written);
  }
  bool is_pkg_only(std::string_view key) const {
    return !pkg_only.empty() && listed(pkg_only, key);
  }
  std::vector<StatementRecord> statement_records;
  // IS1 A1: conformance list items + statements, and module-scope `type T.Name
  // = X;`.
  std::vector<ConformanceDecl> conformances;
  std::vector<AssociatedDefinition> associated_definitions;
  // IS1 A8 (D727): `fn Holder<T>.I<A>.m` / `type Holder<T>.I<A>.Name` heads
  // (owner args skipped by the parser); the checker rejects each with E0419.
  struct ExplicitOwnerArgs {
    std::string owner;       // as written: `Holder`, `q::Holder`
    std::string suggestion;  // the head without the args: `fn Holder.I<A>.m`
    Span span;               // the written `<..>`
    // RF2.d.3 (D1071): a bare re-spell `fn Owner<T, U>.m` (names only):
    // accepted when the owner declares a `linear` param, as a member narrowed
    // to non-linear arguments.
    std::vector<std::string> respell;
  };
  std::vector<ExplicitOwnerArgs> explicit_owner_args;
  // H2.3a: module-level `static_assert(cond, "msg");` items, each a Call the
  // checker folds.
  std::vector<StaticAssertion> static_asserts;
  // Name -> position in `constants` / `aliases`, filled by the checker's
  // declare pass so lookups stay logarithmic on large (untrusted) modules.
  // Boxed: Module moves stay noexcept.
  std::unique_ptr<StringUnorderedMap<size_t>> constant_index, alias_index;
  Span doc = {};  // `///` block directly above (doc::attach_doc_comments);
                  // empty = none
  // L4: every `@build::embed` / `@build::embed_text` literal the parser made
  // (embed_pending), in source order; load_program reads each file into its
  // node. `start` = the node's first byte: parser recovery drops the sites of
  // the nodes it discards, and the loader skips (never touches) a site inside
  // an inactive `@target` span, whose declaration select_target freed.
  struct EmbedSite {
    Expr* node;
    size_t start;
  };
  std::vector<EmbedSite> embeds = {};
  // H5.4: block statements (`@target::os("windows") { .. }`) and H5.4b match
  // arms under conditions, inner sites before the ones holding them;
  // select_target empties inactive blocks and drops inactive arms (an arm's
  // conditions live on the arm).
  struct ConditionBlock {
    std::vector<TargetPredicate> conditions;
    Stmt* block = nullptr;
    Expr* match = nullptr;
    MatchArm* arm = nullptr;
    // Source start of the block / arm: parser recovery drops the sites of nodes
    // it frees.
    size_t start = 0;
  };
  std::vector<ConditionBlock> condition_blocks = {};
  // H5.3a slice 2 (D-H5.8): set by select_target: the sorted distinct build
  // evaluations this module's selection read (`feature:x=1`,
  // `profile:bench=0`); hashed into its CGU key, so a feature toggle rebuilds
  // only the units it gates. Target predicates are keyed by target.
  std::vector<std::string> condition_inputs = {};
  // RF1.b (D1030): `@target::..` conditions before `module` gate the whole
  // module; false -> select_target empties it (`inactive`: no declarations, no
  // imports opened).
  std::vector<TargetPredicate> target_conditions = {};
  bool inactive = false;
};

}  // namespace crux

#endif  // AGNI_SRC_MODEL_MODULE_H_
