#include "sema/body/WorkerOutcome.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include "model/Ast.hpp"
#include "model/Clone.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni
{

namespace
{
class SymbolRemapper
{
public:
    SymbolRemapper(int32_t oldBase, int32_t allocated, int32_t newBase)
        : m_OldBase(oldBase), m_OldEnd(static_cast<int64_t>(oldBase) + static_cast<int64_t>(allocated)),
          m_NewBase(newBase)
    {
    }
    void Apply(Function& fn) const
    {
        if (m_OldBase == m_NewBase)
        {
            return;
        }
        for (auto& p : fn.m_Parameters)
        {
            Shift(p.m_Symbol);
        }
        for (auto& pm : fn.m_PartialMoves)
        {
            Shift(pm.first);
        }
        if (fn.m_Body)
        {
            Walk(*fn.m_Body);
        }
    }

private:
    void Shift(int& id) const
    {
        if (id >= m_OldBase && static_cast<int64_t>(id) < m_OldEnd)
        {
            id = m_NewBase + (id - m_OldBase);
        }
    }
    void Walk(Expr& e) const
    {
        if (e.m_Kind == Expr::Kind::Name || e.m_Kind == Expr::Kind::Temporary || e.m_Kind == Expr::Kind::PlaceValue)
        {
            Shift(e.m_Symbol);
        }
        for (auto& a : e.m_Args)
        {
            if (a)
            {
                Walk(*a);
            }
        }
        if (e.m_UpdateBase)
        {
            Walk(*e.m_UpdateBase);
        }
        for (auto& arm : e.m_Arms)
        {
            if (!arm)
            {
                continue;
            }
            for (int& s : arm->m_Symbols)
            {
                Shift(s);
            }
            if (arm->m_Guard)
            {
                Walk(*arm->m_Guard);
            }
            if (arm->m_Expr)
            {
                Walk(*arm->m_Expr);
            }
            if (arm->m_Body)
            {
                Walk(*arm->m_Body);
            }
        }
    }
    void Walk(Stmt& st) const
    {
        Shift(st.m_Symbol);
        if (st.m_ConstFor && st.m_ConstFor->m_ParentVariantSymbol >= m_OldBase &&
            static_cast<int64_t>(st.m_ConstFor->m_ParentVariantSymbol) < m_OldEnd)
        {
            auto cf = std::make_shared<Stmt::ConstForInfo>(*st.m_ConstFor);
            Shift(cf->m_ParentVariantSymbol);
            st.m_ConstFor = std::move(cf);
        }
        if (st.m_Expr)
        {
            Walk(*st.m_Expr);
        }
        if (st.m_Condition)
        {
            Walk(*st.m_Condition);
        }
        if (st.m_Place)
        {
            Walk(*st.m_Place);
        }
        for (auto& sub : st.m_Statements)
        {
            if (sub)
            {
                Walk(*sub);
            }
        }
        if (st.m_Body)
        {
            Walk(*st.m_Body);
        }
        if (st.m_Otherwise)
        {
            Walk(*st.m_Otherwise);
        }
        if (st.m_Init)
        {
            Walk(*st.m_Init);
        }
        if (st.m_Increment)
        {
            Walk(*st.m_Increment);
        }
    }
    int32_t m_OldBase;
    int64_t m_OldEnd;
    int32_t m_NewBase;
};
} // namespace

auto CloneFunctionForBody(const Function& f) -> std::unique_ptr<Function>
{
    auto out = std::make_unique<Function>();
    out->m_Name = f.m_Name;
    out->m_LinkName = f.m_LinkName;
    out->m_Annotations = f.m_Annotations;
    out->m_UserAnnotations = f.m_UserAnnotations;
    out->m_InlineHint = f.m_InlineHint;
    out->m_DestructorTarget = f.m_DestructorTarget;
    out->m_BorrowFrom = f.m_BorrowFrom;
    out->m_BorrowFromFields = f.m_BorrowFromFields;
    out->m_BorrowField = f.m_BorrowField;
    out->m_BorrowCarried = f.m_BorrowCarried;
    out->m_CVariadic = f.m_CVariadic;
    out->m_Abi = f.m_Abi;
    out->m_DynSlot = f.m_DynSlot;
    out->m_BorrowSource = f.m_BorrowSource;
    out->m_BorrowFromMore = f.m_BorrowFromMore;
    out->m_BorrowSourcesMore = f.m_BorrowSourcesMore;
    out->m_ReceiverViewSpan = f.m_ReceiverViewSpan;
    out->m_ReceiverViewEntries = f.m_ReceiverViewEntries;
    out->m_ExportedReceiverView = f.m_ExportedReceiverView;
    out->m_InferredReceiverView = f.m_InferredReceiverView;
    out->m_Span = f.m_Span;
    out->m_PublicSymbol = f.m_PublicSymbol;
    out->m_Receiver = f.m_Receiver;
    out->m_LinearConsumer = f.m_LinearConsumer;
    out->m_FreshLoan = f.m_FreshLoan;
    out->m_CarriedView = f.m_CarriedView;
    out->m_ForeignSymbol = f.m_ForeignSymbol;
    out->m_ForeignTable = f.m_ForeignTable;
    out->m_ReflectSlot = f.m_ReflectSlot;
    out->m_ContractSlot = f.m_ContractSlot;
    out->m_StoreInto = f.m_StoreInto;
    out->m_StoreResult = f.m_StoreResult;
    out->m_ScopedSpawn = f.m_ScopedSpawn;
    out->m_ScopeEntry = f.m_ScopeEntry;
    out->m_ScopeBody = f.m_ScopeBody;
    out->m_UnsafeFunction = f.m_UnsafeFunction;
    out->m_ConstFn = f.m_ConstFn;
    out->m_ConstReady = f.m_ConstReady;
    out->m_PackageOnly = f.m_PackageOnly;
    out->m_TargetFeatures = f.m_TargetFeatures;
    out->m_InheritedTargetFeatures = f.m_InheritedTargetFeatures;
    out->m_CAbi = f.m_CAbi;
    out->m_NeverResult = f.m_NeverResult;
    out->m_Instance = f.m_Instance;
    out->m_AsyncFunction = f.m_AsyncFunction;
    out->m_Generics = f.m_Generics;
    out->m_OwnerBounds = f.m_OwnerBounds;
    out->m_OwnerBoundsSpan = f.m_OwnerBoundsSpan;
    out->m_OwnerGenerics = f.m_OwnerGenerics;
    out->m_MethodType = f.m_MethodType;
    out->m_ConformanceStatement = f.m_ConformanceStatement;
    out->m_AlsoImplements = f.m_AlsoImplements;
    out->m_ReceiverPath = f.m_ReceiverPath;
    out->m_ConformanceQualifier = f.m_ConformanceQualifier;
    out->m_BoundInterface = f.m_BoundInterface;
    out->m_DynInterface = f.m_DynInterface;
    out->m_AsyncOp = f.m_AsyncOp;
    out->m_AsyncPoll = f.m_AsyncPoll;
    out->m_AsyncBody = f.m_AsyncBody;
    out->m_BoundArguments = f.m_BoundArguments;
    out->m_Result = f.m_Result;
    out->m_Parameters = f.m_Parameters;
    out->m_ReplacesParameters = f.m_ReplacesParameters;
    out->m_ReplacementSpans = f.m_ReplacementSpans;
    out->m_ReplacementCalls = f.m_ReplacementCalls;
    out->m_LazyBody = f.m_LazyBody;
    out->m_BodyPortable = f.m_BodyPortable;
    out->m_SummarySkipped = f.m_SummarySkipped;
    out->m_TargetConditions = f.m_TargetConditions;
    out->m_Poisoned = f.m_Poisoned;
    out->m_SealedBuiltin = f.m_SealedBuiltin;
    out->m_Builtin = f.m_Builtin;
    out->m_BuiltinSlot = f.m_BuiltinSlot;
    out->m_DefaultBodyTemplate = f.m_DefaultBodyTemplate;
    out->m_DefaultNeedsRecord = f.m_DefaultNeedsRecord;
    out->m_DefaultNeedsEnum = f.m_DefaultNeedsEnum;
    out->m_HasDefaultBody = f.m_HasDefaultBody;
    out->m_DefaultTemplate = f.m_DefaultTemplate;
    out->m_Placeholder = f.m_Placeholder;
    out->m_PartialBody = f.m_PartialBody;
    out->m_ExpressionBody = f.m_ExpressionBody;
    out->m_InferClosureResult = f.m_InferClosureResult;
    out->m_Closure = f.m_Closure;
    out->m_ClosureOuter = f.m_ClosureOuter;
    out->m_ClosureMoves = f.m_ClosureMoves;
    out->m_ClosureCaptures = f.m_ClosureCaptures;
    out->m_ClosureScanned = f.m_ClosureScanned;
    out->m_ClosureRewritten = f.m_ClosureRewritten;
    out->m_ReceiverViewWritten = f.m_ReceiverViewWritten;
    out->m_PartialMoves = f.m_PartialMoves;
    out->m_Doc = f.m_Doc;
    out->m_Test = f.m_Test;
    out->m_TestSerial = f.m_TestSerial;
    out->m_Bench = f.m_Bench;
    out->m_PanicHook = f.m_PanicHook;
    out->m_WrittenReceiverMode = f.m_WrittenReceiverMode;
    out->m_AssociatedSyntax = f.m_AssociatedSyntax;
    out->m_AmbiguousColonQualifier = f.m_AmbiguousColonQualifier;
    out->m_TestName = f.m_TestName;
    out->m_TestPanics = f.m_TestPanics;
    out->m_TestTags = f.m_TestTags;
    if (f.m_Body)
    {
        out->m_Body = CloneEditorBody(*f.m_Body);
    }
    return out;
}

void CommitFunctionDraft(Function& orig, Function& draft, int32_t oldBase, int32_t nextLocalSymbol, int& nextId)
{
    orig.m_Body = std::move(draft.m_Body);
    orig.m_Parameters = std::move(draft.m_Parameters);
    orig.m_Result = std::move(draft.m_Result);
    orig.m_PartialMoves = std::move(draft.m_PartialMoves);
    orig.m_DefaultNeedsRecord = draft.m_DefaultNeedsRecord;
    orig.m_DefaultNeedsEnum = draft.m_DefaultNeedsEnum;
    for (size_t gi = 0; gi < orig.m_Generics.size() && gi < draft.m_Generics.size(); ++gi)
    {
        orig.m_Generics[gi].m_RequiresValue = draft.m_Generics[gi].m_RequiresValue;
    }

    const int32_t k_Allocated = (oldBase >= 0 && nextLocalSymbol > oldBase) ? (nextLocalSymbol - oldBase) : 0;
    if (k_Allocated > 0 && nextId <= INT32_MAX - k_Allocated)
    {
        SymbolRemapper(oldBase, k_Allocated, nextId).Apply(orig);
        nextId += k_Allocated;
    }
}
void ApplyWorkerState(Program& program, Unit& unit, const WorkerOutcome& out)
{
    const auto k_AddSat = [](size_t& dst, size_t delta)
    {
        dst = delta > SIZE_MAX - dst ? SIZE_MAX : dst + delta;
    };
    k_AddSat(program.m_AliasResultPositions, out.m_DeltaAliasResultPositions);
    k_AddSat(program.m_RootResultPositions, out.m_DeltaRootResultPositions);
    k_AddSat(program.m_StdResultPositions, out.m_DeltaStdResultPositions);
    if (!unit.m_ShippedStd)
    {
        k_AddSat(unit.m_PackageResultPositions, out.m_DeltaAliasResultPositions);
    }
    if (out.m_HasConstFor)
    {
        program.m_HasConstFor = true;
    }
    if (out.m_ReclaimFailed)
    {
        program.m_ReclaimFailed = true;
    }
    if (out.m_SnapshotReclaimFailed)
    {
        program.m_SnapshotReclaimFailed = true;
    }
    for (Structure* st : out.m_TouchedNonRootStructs)
    {
        if (st)
        {
            st->m_NonRootUsed = true;
        }
    }
    for (Enumeration* en : out.m_TouchedNonRootEnums)
    {
        if (en)
        {
            en->m_NonRootUsed = true;
        }
    }
}

} // namespace Agni
