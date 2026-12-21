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

namespace Agni::SnapshotInternal
{

inline auto IsPkgExportedName(const Module& m, bool publicSymbol, std::string_view name) -> bool
{
    return publicSymbol && !m.IsPkgOnly(name);
}

inline auto IsPkgExportedFn(const Module& m, const Function& f) -> bool
{
    return (f.m_PublicSymbol && !m.IsPkgOnly(f.m_Name)) || f.m_ConformanceStatement.has_value();
}

inline auto FnContributesInlineBody(const Function& f) -> bool
{
    return !f.m_InlineHint.empty() || f.m_ConstFn || !f.m_Generics.empty() || f.m_DefaultBodyTemplate ||
           f.m_HasDefaultBody || f.m_AsyncFunction;
}

void WriteFnDeclSignature(BinWriter& w, AstWriter& aw, const Function& f);
void WriteFnBorrowSurface(BinWriter& w, AstWriter& aw, const Function& f);
void WriteStructLayoutSurface(BinWriter& w, AstWriter& aw, const Program& program, const Structure& s);
void WriteEnumLayoutSurface(BinWriter& w, AstWriter& aw, const Program& program, const Enumeration& e);

// Reachability collector for `ComputePackageSplitSurface`: collects private
// types, constants, and private inline/generic callees referenced by exported
// types, field defaults, or inline/generic/const bodies of `package_id`.
struct PkgReachState
{
    std::unordered_map<std::string, std::pair<const Structure*, const Module*>> m_StructsByName;
    std::unordered_map<std::string, std::pair<const Enumeration*, const Module*>> m_EnumsByName;
    std::unordered_map<std::string, std::pair<const Function*, const Module*>> m_FnsByLink;
    std::unordered_map<const Function*, const Module*> m_OwnedFnModules;
    std::unordered_map<std::string, std::pair<const Constant*, const Module*>> m_ConstsByLink;
    std::unordered_set<const Structure*> m_VisitedStructs;
    std::unordered_set<const Enumeration*> m_VisitedEnums;
    std::unordered_set<const Function*> m_VisitedFns;
    std::unordered_set<const Constant*> m_VisitedConsts;
    std::vector<const Structure*> m_ExtraPrivateStructs;
    std::vector<const Enumeration*> m_ExtraPrivateEnums;
    std::vector<const Function*> m_ExtraPrivateFns;
    std::vector<const Constant*> m_ExtraPrivateConsts;

    void MarkType(const Type& t);
    void MarkFn(const Function* f, const Module* m = nullptr);
    void MarkConst(const Constant* c, const Module* m);
    void MarkExpr(const Expr& e);
    void MarkStmt(const Stmt& s);
    void MarkStruct(const Structure* s, const Module* m = nullptr);
    void MarkEnum(const Enumeration* e, const Module* m = nullptr);
};

} // namespace Agni::SnapshotInternal

#endif // AGNI_SRC_CACHE_SNAPSHOT_PACKAGE_SURFACE_INTERNAL_HPP_
