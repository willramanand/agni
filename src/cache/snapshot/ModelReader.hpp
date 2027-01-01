#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/References.hpp"
#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni::SnapshotInternal
{

auto ResolveUnitIface(const Unit& u, const SnapIfaceRef& ref) -> const Interface*;
auto ResolveUnitFn(Unit& u, const SnapFnRef& ref) -> Function*;
auto ResolveUnitStruct(const Unit& u, const SnapStructRef& ref) -> const Structure*;
auto ResolveUnitEnum(const Unit& u, const SnapEnumRef& ref) -> const Enumeration*;
auto ResolveUnitConst(const Unit& u, const SnapConstRef& ref) -> const Constant*;

struct AstReader
{
    BinReader& m_R;
    StdSnapshotUnitFixups* m_Fixups = nullptr;
    // Direct resolver used when decoding Program-level tables (where all live
    // units already exist).
    const StringUnorderedMap<size_t>* m_LiveByMod = nullptr;
    Program* m_LiveProgram = nullptr;

    auto ReadUnitRef() -> SnapUnitRef;
    auto ReadIfaceRef() -> SnapIfaceRef;
    auto ReadFnRef(bool* wrapped = nullptr) -> SnapFnRef;
    auto ReadStructRef() -> SnapStructRef;
    auto ReadEnumRef() -> SnapEnumRef;
    auto ReadConstRef() -> SnapConstRef;

    [[nodiscard]]
    auto ResolveUnit(const SnapUnitRef& ref) const -> Unit*;
    [[nodiscard]]
    auto ResolveIface(const SnapIfaceRef& ref) const -> std::pair<Unit*, const Interface*>;
    [[nodiscard]]
    auto ResolveFn(const SnapFnRef& ref) const -> Function*;
    [[nodiscard]]
    auto ResolveStruct(const SnapStructRef& ref) const -> const Structure*;
    [[nodiscard]]
    auto ResolveEnum(const SnapEnumRef& ref) const -> const Enumeration*;
    [[nodiscard]]
    auto ResolveConst(const SnapConstRef& ref) const -> const Constant*;

    void ReadTargetPred(TargetPredicate& p);
    void ReadTargetPreds(std::vector<TargetPredicate>& v);
    void ReadBuiltinAnn(BuiltinAnnotation& a);
    void ReadBuiltinAnns(std::vector<BuiltinAnnotation>& v);
    void ReadUserAnn(UserAnnotation& u);
    void ReadUserAnns(std::vector<UserAnnotation>& v);

    void ReadTypeArg(TypeArgument& a);
    auto ReadTypeArgs() -> std::shared_ptr<const TypeArguments>;
    void ReadType(Type& t, bool ownTraits);
    void ReadOptType(OptionalType& ot);

    void ReadGenericParam(GenericParam& g);
    void ReadGenericParams(std::vector<GenericParam>& v);

    auto ReadStorePlan() -> StorePlan;

    auto ReadInstanceCallRaw() -> std::pair<SnapFnRef, std::vector<Type>>;

    auto ReadOptExpr() -> E;

    void ReadMatchValuePattern(MatchValuePattern& vp);

    auto ReadMatchPattern() -> std::shared_ptr<MatchPattern>;

    void ReadMatchArm(MatchArm& arm);

    void ReadExpr(Expr& e);

    auto ReadOptStmt() -> S;

    void ReadStmt(Stmt& s);

    void ReadReceiverView(ReceiverView& rv);

    // `as_poll`: `f` is an async fn's inline poll / next (write_function).
    void ReadFunction(Function& f, bool asPoll = false);

    void ReadField(Field& f);

    void ReadStructure(Structure& s, bool isProgramOwned, size_t structIdx, Unit* fallbackStdUnit = nullptr);

    void ReadCapFormulas(CapFormulas& f, size_t paramCount);

    void ReadEnumeration(Enumeration& e, bool isProgramOwned, size_t enumIdx);

    void ReadAssocType(AssociatedType& a);

    void ReadAssocConst(AssociatedConst& c);

    void ReadUnitBlob(Module& m, std::vector<Span>& inactiveSpans);
};

} // namespace Agni::SnapshotInternal
