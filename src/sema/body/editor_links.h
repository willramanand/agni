#ifndef AGNI_SRC_SEMA_BODY_EDITOR_LINKS_H_
#define AGNI_SRC_SEMA_BODY_EDITOR_LINKS_H_

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Enumeration;
struct Expr;
struct Field;
struct Function;
struct Interface;
struct Program;
struct Source;
struct Unit;
class BindingScopes;
class BodySymbols;

// Per-checker use-site links to declarations. The maps also track synthesized
// calls so editor navigation sees the original method or bound requirement.
class EditorLinks {
 public:
  EditorLinks(Program& program, Unit& unit, const Source& source,
              const BindingScopes& scopes, const BodySymbols& symbols)
      : program_(program),
        unit_(unit),
        source_(source),
        scopes_(scopes),
        symbols_(symbols) {}
  EditorLinks(const EditorLinks&) = delete;
  EditorLinks& operator=(const EditorLinks&) = delete;
  void RecordRequirement(const Function* method, const Unit* owner,
                         const Function* requirement);
  void RecordSyntheticCall(const Expr* call);
  void RecordDeref(const Expr& deref, const Expr* call_ptr, const Type& base);
  void RefreshDerefNotes(const Expr* call);
  void IndexName(const Expr& e);
  void IndexMember(const Expr& e, const Field& f);
  void IndexCall(const Expr& e, const Function& f, bool instance);
  void IndexInitializer(const Expr& e);
  void IndexVariant(const std::string& text, Span span,
                    const Enumeration& enumeration, size_t variant);
  Span OnTypeMember(Span span, const std::string& name) const;

 private:
  Program& program_;
  Unit& unit_;
  const Source& source_;
  const BindingScopes& scopes_;
  const BodySymbols& symbols_;
  // Each synthesized bound method's interface requirement + its unit, for the
  // editor index (c-static-assert-ed4: `x.m()` on a `T: I` goes to I's `fn m`).
  std::map<const Function*, std::pair<const Unit*, const Function*>>
      bound_requirements_;
  std::unordered_set<const Expr*> synthetic_deref_calls_;
  struct DerefHop {
    const Expr* call = nullptr;
    const Interface* read_iface = nullptr;
    const Interface* write_iface = nullptr;
    Type from;
    Type to;
  };
  struct DerefRefTrace {
    size_t ref_index = 0;
    std::vector<DerefHop> hops;
  };
  std::unordered_map<const Expr*, DerefHop> deref_hops_by_node_;
  std::unordered_map<const Expr*, std::vector<DerefRefTrace>>
      deref_traces_by_call_;

  std::optional<SymbolReference> IndexNominal(const std::string& name);
  std::vector<Span> IndexQualifiers(const std::string& name, Span span);
  void IndexGenericTypePath(const Expr& e);
  std::string FormatDerefNote(const std::vector<DerefHop>& hops) const;
  void AttachDerefTrace(std::optional<size_t> ref_index,
                        const Expr* receiver_expr);
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_EDITOR_LINKS_H_
