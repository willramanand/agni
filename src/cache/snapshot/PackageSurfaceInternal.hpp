#ifndef AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_INTERNAL_HPP_
#define AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_INTERNAL_HPP_

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelWriter.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni::snapshot_internal {

inline bool IsPkgExportedName(const Module& m, bool public_symbol,
                              std::string_view name) {
  return public_symbol && !m.IsPkgOnly(name);
}

inline bool IsPkgExportedFn(const Module& m, const Function& f) {
  return (f.m_PublicSymbol && !m.IsPkgOnly(f.m_Name)) ||
         f.m_ConformanceStatement.has_value();
}

inline bool FnContributesInlineBody(const Function& f) {
  return !f.m_InlineHint.empty() || f.m_ConstFn || !f.m_Generics.empty() ||
         f.m_DefaultBodyTemplate || f.m_HasDefaultBody || f.m_AsyncFunction;
}

void WriteFnDeclSignature(BinWriter& w, AstWriter& aw, const Function& f);
void WriteFnBorrowSurface(BinWriter& w, AstWriter& aw, const Function& f);
void WriteStructLayoutSurface(BinWriter& w, AstWriter& aw,
                              const Program& program, const Structure& s);
void WriteEnumLayoutSurface(BinWriter& w, AstWriter& aw, const Program& program,
                            const Enumeration& e);

// Reachability collector for `ComputePackageSplitSurface`: collects private
// types, constants, and private inline/generic callees referenced by exported
// types, field defaults, or inline/generic/const bodies of `package_id`.
struct PkgReachState {
  std::unordered_map<std::string, std::pair<const Structure*, const Module*>>
      structs_by_name;
  std::unordered_map<std::string, std::pair<const Enumeration*, const Module*>>
      enums_by_name;
  std::unordered_map<std::string, std::pair<const Function*, const Module*>>
      fns_by_link;
  std::unordered_map<const Function*, const Module*> owned_fn_modules;
  std::unordered_map<std::string, std::pair<const Constant*, const Module*>>
      consts_by_link;
  std::unordered_set<const Structure*> visited_structs;
  std::unordered_set<const Enumeration*> visited_enums;
  std::unordered_set<const Function*> visited_fns;
  std::unordered_set<const Constant*> visited_consts;
  std::vector<const Structure*> extra_private_structs;
  std::vector<const Enumeration*> extra_private_enums;
  std::vector<const Function*> extra_private_fns;
  std::vector<const Constant*> extra_private_consts;

  void MarkType(const Type& t);
  void MarkFn(const Function* f, const Module* m = nullptr);
  void MarkConst(const Constant* c, const Module* m);
  void MarkExpr(const Expr& e);
  void MarkStmt(const Stmt& s);
  void MarkStruct(const Structure* s, const Module* m = nullptr);
  void MarkEnum(const Enumeration* e, const Module* m = nullptr);
};

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_INTERNAL_HPP_
