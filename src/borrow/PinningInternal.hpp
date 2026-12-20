#ifndef AGNI_SRC_BORROW_PINNING_INTERNAL_H_
#define AGNI_SRC_BORROW_PINNING_INTERNAL_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Pinning.hpp"
#include "diagnostic_rules.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::Pinning::Detail
{

auto HasTaskFixedAnn(const std::vector<BuiltinAnnotation>& annotations) -> bool;

auto IsFixedStep(const Program& program, const std::unordered_set<const Structure*>& fixedStructs,
                 const std::unordered_set<const Enumeration*>& fixedEnums, const Type& t, size_t depth = 0) -> bool;

auto FindGenericParam(const Program& program, const Function* fn, std::string_view name) -> const GenericParam*;

auto ContainsMaybeFixedParam(const Program& program, const FixedIndex& index, const Type& t, const Function* currentFn,
                             const std::vector<GenericParam>* declGenerics,
                             const std::unordered_map<std::string, Type>* subst,
                             std::unordered_set<const void*>& visiting, size_t depth, bool operationOnly = false)
    -> bool;

auto IsPinKindUnsafeForMove(PinKind kind) -> bool;

struct PlaceStep
{
    enum class Kind : uint8_t
    {
        Field,
        DerefOwn,
        DerefPinRef,
        ArrayElem
    };
    Kind m_Kind;
    std::string m_Name;

    auto operator==(const PlaceStep& other) const -> bool = default;
};

struct TrackedPlace
{
    int m_Symbol = -1;
    std::vector<PlaceStep> m_Steps;
    Span m_PinnedAt{};
};

auto PlacesOverlap(const TrackedPlace& a, const TrackedPlace& b) -> bool;

auto PlaceWithinOrEqual(const TrackedPlace& parent, const TrackedPlace& candidate) -> bool;

struct PinRefInfo
{
    Span m_PinnedAt{};
};

struct FlowState
{
    std::vector<TrackedPlace> m_PinnedPlaces;
    std::unordered_map<int, PinRefInfo> m_PinRefs;
    std::unordered_set<int> m_MustPinRefs;
    std::unordered_map<int, std::vector<TrackedPlace>> m_RefOrigins;
    int m_UnsafeDepth = 0;

    static auto OriginLess(const TrackedPlace& a, const TrackedPlace& b) -> bool;
    static auto OriginListEq(const std::vector<TrackedPlace>& a, const std::vector<TrackedPlace>& b) -> bool;
    static void MergeOrigins(std::vector<TrackedPlace>& dst, const std::vector<TrackedPlace>& src);

    void SetOrigins(int sym, const std::vector<TrackedPlace>& origins);
    auto operator==(const FlowState& other) const -> bool;
    void AddPinned(TrackedPlace p);
    void JoinFrom(const FlowState& incoming);
    [[nodiscard]]
    auto FindOverlap(const TrackedPlace& p) const -> const TrackedPlace*;
    void ClearPlace(const TrackedPlace& overwritten);
    void EraseSymbol(int sym);
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map/set move
// allocates on MSVC
struct FnLookup
{
    std::unordered_map<std::string_view, const Function*> m_ByLink;
    std::unordered_map<std::string_view, const Function*> m_ByName;
    const Interface* m_OpIface = nullptr;
    std::unordered_set<const Function*> m_OpPollFns;
    std::unordered_map<const Function*, std::vector<const Function*>> m_ConformanceImplToReq;
    std::unordered_set<std::string> m_CopyOrPlainNominals;
};

auto FindIfaceRequirement(const Interface* iface, std::string_view name) -> const Function*;

auto BuildFnLookup(const Program& program) -> FnLookup;

auto IsOperationPollFn(const Program& program, const FnLookup& lookup, const Function* f) -> bool;

auto IsPinParameter(const Program& program, const FnLookup& lookup, const PinParamOverride* overrides,
                    const Function* callee, size_t idx, const Expr* callExpr = nullptr) -> bool;

class FunctionPinChecker
{
public:
    FunctionPinChecker(const Program& program, const FixedIndex& fixed, const FnLookup& lookup,
                       const PinParamOverride* overrides, Source& source, const Function& fn);

    void Run();

private:
    struct ExprValue
    {
        bool m_IsPinRef = false;
        bool m_MustPinRef = false;
        std::vector<TrackedPlace> m_RefOrigins;
    };

    const Program& m_Program;
    const FixedIndex& m_Fixed;
    const FnLookup& m_Lookup;
    const PinParamOverride* m_Overrides;
    Source& m_Source;
    const Function& m_Fn;

    std::unordered_map<int, Type> m_SymbolTypes;
    std::unordered_map<int, std::string> m_SymbolNames;
    std::unordered_map<int, PinRefInfo> m_EntryPinRefs;
    std::unordered_set<int> m_EntryMustPinRefs;
    bool m_InUnsafeBlock = false;
    bool m_LastMatchScrutineePin = false;
    bool m_LastMatchScrutineeMustPin = false;
    std::vector<TrackedPlace> m_LastMatchScrutineePlaces;
    std::unordered_set<uint64_t> m_EmittedKeys;

    void Emit(const diagnostic_rules::Rule& rule, Span span, std::string msg, std::string op, std::string note,
              std::string place, Span originSpan = {}, std::string originMsg = {});
    [[nodiscard]]
    auto ResolveCallee(const Expr& e) const -> const Function*;
    auto ExtractTrackedPlace(const Expr& e, const FlowState& state, TrackedPlace& out, bool allowUnpinnedRawInUnsafe,
                             bool allowRefOrigin = false) const -> bool;
    static auto ProjectOrigins(const std::vector<TrackedPlace>& bases, const std::vector<PlaceStep>& tail)
        -> std::vector<TrackedPlace>;
    void RecordPinningPlace(TrackedPlace place, Span pinnedAt, FlowState& state) const;
    void CheckTrackedPlaceMove(const Expr& target, const TrackedPlace& p, Span diagSpan, const FlowState& state,
                               bool emitDiags);
    [[nodiscard]]
    auto RootedInsideOwn(const Expr& e) const -> bool;
    auto EvalExpr(const Expr& e, FlowState& state, bool emitDiags) -> bool;
    auto EvalExprExt(const Expr& e, FlowState& state, bool emitDiags) -> ExprValue;
    void ResolveMatchScrutinee(const Expr& scrutinee, const FlowState& state, const ExprValue& scrutVal, bool& scrutPin,
                               bool& scrutMustPin, std::vector<TrackedPlace>& scrutPlaces) const;
    void ApplyIfLetBinding(const Stmt& st, bool scrutineePin, bool scrutineeMustPin,
                           const std::vector<TrackedPlace>& scrutineePlaces, FlowState& state);
    void BindArmPatterns(const MatchArm& arm, bool scrutineePin, bool scrutineeMustPin,
                         const std::vector<TrackedPlace>& scrutineePlaces, FlowState& armState);
    void WalkStmt(const Stmt& st, FlowState& state, bool emitDiags);
    void RunBlock(const BorrowCfg::Forward& cfg, const BorrowCfg::ForwardBlock& blk, FlowState& state, bool emitDiags);
};

} // namespace Agni::Pinning::Detail

#endif // AGNI_SRC_BORROW_PINNING_INTERNAL_H_
