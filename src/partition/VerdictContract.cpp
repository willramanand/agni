#include "partition/VerdictContract.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "base/Hash.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/VerdictFields.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace VerdictInternal
{
void HashWide(Hasher& h, Wide w)
{
    std::array<uint64_t, 4> words{};
    static_assert(sizeof(Wide) == sizeof(words));
    std::memcpy(words.data(), &w, sizeof(words));
    h.Update(words.data(), sizeof(words));
}

void HashWideConst(Hasher& h, const WideConstant& wc)
{
    VerdictU64(h, wc ? 1u : 0u);
    if (wc)
    {
        HashWide(h, *wc);
    }
}

void HashStorePlan(Hasher& h, const StorePlan& plan)
{
    VerdictU64(h, plan ? plan->size() : 0);
    if (plan)
    {
        for (const auto& si : *plan)
        {
            VerdictU64(h, si.m_Dest);
            VerdictU64(h, (si.m_Exact ? 1u : 0u) | (si.m_Whole ? 2u : 0u) | (si.m_Opaque ? 4u : 0u));
            VerdictU64(h, si.m_Sources.size());
            for (const auto& src : si.m_Sources)
            {
                VerdictU64(h, src.m_Index);
                VerdictU64(h, static_cast<uint64_t>(src.m_Kind));
            }
        }
    }
}

void HashTypeStructural(Hasher& h, const Type& t, int depth)
{
    if (depth > 32)
    {
        VerdictField(h, "#depth");
        return;
    }
    VerdictU64(h, static_cast<uint64_t>(t.m_Form));
    VerdictField(h, t.m_Name.Str());
    VerdictU64(h, t.m_Length);
    VerdictField(h, t.m_LengthText);
    VerdictU64(h, t.BorrowParameter() ? 1u : 0u);
    VerdictU64(h, t.Copyable() ? 1u : 0u);
    if (t.m_Traits)
    {
        uint64_t bits = 0;
        bits |= (t.m_Traits->m_Copyable ? 1ull : 0ull) << 0u;
        bits |= (t.m_Traits->m_Cleanup ? 1ull : 0ull) << 1u;
        bits |= (t.m_Traits->m_Destructor ? 1ull : 0ull) << 2u;
        bits |= (t.m_Traits->m_Enumeration ? 1ull : 0ull) << 3u;
        bits |= (t.m_Traits->m_Results ? 1ull : 0ull) << 4u;
        bits |= (t.m_Traits->m_Parametric ? 1ull : 0ull) << 5u;
        bits |= (t.m_Traits->m_NeverDrops ? 1ull : 0ull) << 6u;
        bits |= (t.m_Traits->m_InteriorRoot ? 1ull : 0ull) << 7u;
        bits |= (t.m_Traits->m_Interior ? 1ull : 0ull) << 8u;
        bits |= (t.m_Traits->m_Borrows ? 1ull : 0ull) << 9u;
        bits |= (t.m_Traits->m_MutableBorrows ? 1ull : 0ull) << 10u;
        bits |= (t.m_Traits->m_LoanDrop ? 1ull : 0ull) << 11u;
        bits |= (t.m_Traits->m_LinearRoot ? 1ull : 0ull) << 12u;
        bits |= (t.m_Traits->m_Linear ? 1ull : 0ull) << 13u;
        bits |= (t.m_Traits->m_ReleasedLinear ? 1ull : 0ull) << 14u;
        bits |= (t.m_Traits->m_Share ? 1ull : 0ull) << 15u;
        bits |= (t.m_Traits->m_Transfer ? 1ull : 0ull) << 16u;
        bits |= (t.m_Traits->m_ReloadSafe ? 1ull : 0ull) << 17u;
        bits |= (t.m_Traits->m_Plain ? 1ull : 0ull) << 18u;
        bits |= (t.m_Traits->m_ZeroValid ? 1ull : 0ull) << 19u;
        VerdictU64(h, bits);
    }
    if (t.m_Element)
    {
        HashTypeStructural(h, *t.m_Element, depth + 1);
    }
    if (t.m_Error)
    {
        HashTypeStructural(h, *t.m_Error, depth + 1);
    }
    if (t.m_Params)
    {
        VerdictU64(h, t.m_Params->size());
        for (const auto& p : *t.m_Params)
        {
            HashTypeStructural(h, p, depth + 1);
        }
    }
}

namespace
{
void HashAstStructural(Hasher& h, const Stmt& root)
{
    struct AstHasher
    {
        Hasher& m_H;
        void HashExpression(const Expr& e)
        {
            VerdictU64(m_H, static_cast<uint64_t>(e.m_Kind));
            VerdictField(m_H, e.m_Text);
            VerdictField(m_H, e.m_LinkName);
            VerdictField(m_H, e.m_Type.m_Name.Str());
            VerdictField(m_H, e.m_CastType->m_Name.Str());
            VerdictU64(m_H, static_cast<uint64_t>(e.m_Literal));
            VerdictU64(m_H, static_cast<uint64_t>(e.m_InferredCapture ? 1 : 0));
            VerdictU64(m_H, static_cast<uint64_t>(e.m_MutablePlace ? 1 : 0));
            HashWideConst(m_H, e.m_Constant);
            if (e.m_InstanceCall && e.m_InstanceCall->m_Generic)
            {
                VerdictField(m_H, e.m_InstanceCall->m_Generic->m_LinkName);
                VerdictU64(m_H, e.m_InstanceCall->m_Args.size());
                for (const auto& a : e.m_InstanceCall->m_Args)
                {
                    VerdictField(m_H, a.m_Name.Str());
                }
            }
            VerdictU64(m_H, e.m_Args.size());
            for (const auto& a : e.m_Args)
            {
                if (a)
                {
                    HashExpression(*a);
                }
            }
            VerdictU64(m_H, static_cast<uint64_t>(e.m_UpdateBase ? 1 : 0));
            if (e.m_UpdateBase)
            {
                HashExpression(*e.m_UpdateBase);
            }
            VerdictU64(m_H, e.m_Arms.size());
            for (const auto& arm : e.m_Arms)
            {
                if (arm)
                {
                    if (arm->m_Guard)
                    {
                        HashExpression(*arm->m_Guard);
                    }
                    if (arm->m_Expr)
                    {
                        HashExpression(*arm->m_Expr);
                    }
                    if (arm->m_Body)
                    {
                        HashStatement(*arm->m_Body);
                    }
                }
            }
        }
        void HashStatement(const Stmt& st)
        {
            VerdictU64(m_H, static_cast<uint64_t>(st.m_Kind));
            VerdictU64(m_H, st.m_MutableBinding ? 1u : 0u);
            VerdictField(m_H, st.m_Name.Str());
            VerdictField(m_H, st.m_Type.m_Name.Str());
            if (st.m_ConstFor)
            {
                VerdictU64(m_H, static_cast<uint64_t>(st.m_ConstFor->m_Kind));
                VerdictField(m_H, st.m_ConstFor->m_ParamName);
                VerdictField(m_H, st.m_ConstFor->m_TargetType.m_Name.Str());
            }
            if (st.m_Init)
            {
                HashStatement(*st.m_Init);
            }
            if (st.m_Condition)
            {
                HashExpression(*st.m_Condition);
            }
            if (st.m_Place)
            {
                HashExpression(*st.m_Place);
            }
            if (st.m_Expr)
            {
                HashExpression(*st.m_Expr);
            }
            if (st.m_Increment)
            {
                HashStatement(*st.m_Increment);
            }
            VerdictU64(m_H, st.m_Statements.size());
            for (const auto& ch : st.m_Statements)
            {
                if (ch)
                {
                    HashStatement(*ch);
                }
            }
            if (st.m_Body)
            {
                HashStatement(*st.m_Body);
            }
            if (st.m_Otherwise)
            {
                HashStatement(*st.m_Otherwise);
            }
        }
    } walker{h};
    walker.HashStatement(root);
}
} // namespace
void HashReceiverView(Hasher& h, const ReceiverView& rv)
{
    VerdictU64(h, rv.m_Active ? 1u : 0u);
    VerdictU64(h, rv.m_Entries.size());
    for (const auto& entry : rv.m_Entries)
    {
        VerdictU64(h, entry.m_Exclusive ? 1u : 0u);
        VerdictU64(h, entry.m_FieldIndices.size());
        for (const auto k_Fi : entry.m_FieldIndices)
        {
            VerdictU64(h, k_Fi);
        }
        VerdictU64(h, entry.m_FieldNames.size());
        for (const auto& fn : entry.m_FieldNames)
        {
            VerdictField(h, fn);
        }
    }
}

void HashFnContract(Hasher& h, const Function& f)
{
    VerdictField(h, f.m_LinkName);
    uint64_t flags = 0;
    flags |= (f.m_PublicSymbol ? 1ull : 0ull) << 0u;
    flags |= (f.m_Closure ? 1ull : 0ull) << 1u;
    flags |= (f.m_NeverResult ? 1ull : 0ull) << 2u;
    flags |= (f.m_UnsafeFunction ? 1ull : 0ull) << 3u;
    flags |= (f.m_AsyncFunction ? 1ull : 0ull) << 4u;
    flags |= (f.m_ConstFn ? 1ull : 0ull) << 5u;
    flags |= (f.m_FreshLoan ? 1ull : 0ull) << 6u;
    flags |= (f.m_CarriedView ? 1ull : 0ull) << 7u;
    flags |= (f.m_LinearConsumer ? 1ull : 0ull) << 8u;
    flags |= (f.m_ScopeBody ? 1ull : 0ull) << 9u;
    flags |= (f.m_Receiver ? 1ull : 0ull) << 10u;
    flags |= (f.m_ReceiverViewWritten ? 1ull : 0ull) << 11u;
    VerdictU64(h, flags);
    VerdictField(h, f.m_InlineHint);
    VerdictU64(h, static_cast<uint64_t>(f.m_Abi));
    VerdictU64(h, static_cast<uint64_t>(f.m_CAbi));
    VerdictField(h, f.m_BorrowFrom);
    VerdictU64(h, f.m_BorrowSource ? *f.m_BorrowSource + 1 : 0);
    VerdictU64(h, f.m_BorrowCarried ? 1u : 0u);
    VerdictU64(h, f.m_BorrowFromFields.size());
    for (const auto& bf : f.m_BorrowFromFields)
    {
        VerdictField(h, bf);
    }
    VerdictU64(h, f.m_BorrowField.size());
    for (const size_t k_Bf : f.m_BorrowField)
    {
        VerdictU64(h, k_Bf);
    }
    VerdictU64(h, f.m_BorrowFromMore.size());
    for (const auto& bm : f.m_BorrowFromMore)
    {
        VerdictField(h, bm);
    }
    VerdictU64(h, f.m_BorrowSourcesMore ? f.m_BorrowSourcesMore->size() : 0);
    if (f.m_BorrowSourcesMore)
    {
        for (const size_t k_Bs : *f.m_BorrowSourcesMore)
        {
            VerdictU64(h, k_Bs);
        }
    }
    HashStorePlan(h, f.m_StoreInto);
    VerdictU64(h, f.m_StoreResult ? 1u : 0u);
    VerdictU64(h, f.m_ReplacesParameters.size());
    for (const bool k_Bit : f.m_ReplacesParameters)
    {
        VerdictU64(h, k_Bit ? 1u : 0u);
    }
    VerdictU64(h, f.m_ReceiverViewEntries.size());
    for (const auto& rve : f.m_ReceiverViewEntries)
    {
        VerdictField(h, rve);
    }
    HashReceiverView(h, f.m_ExportedReceiverView);
    HashReceiverView(h, f.m_InferredReceiverView);
    HashTypeStructural(h, f.m_Result);
    VerdictU64(h, f.m_Parameters.size());
    for (const auto& p : f.m_Parameters)
    {
        VerdictField(h, p.m_Name);
        VerdictU64(h, p.m_MutableBinding ? 1u : 0u);
        HashTypeStructural(h, p.m_Type);
    }
    VerdictU64(h, f.m_Generics.size());
    for (const auto& gp : f.m_Generics)
    {
        VerdictField(h, gp.m_Name);
        VerdictU64(h, gp.m_CopyBound ? 1u : 0u);
        VerdictU64(h, gp.m_PlainBound ? 1u : 0u);
        VerdictU64(h, gp.m_ShareBound ? 1u : 0u);
        VerdictU64(h, gp.m_TransferBound ? 1u : 0u);
        VerdictU64(h, gp.m_ReloadSafeBound ? 1u : 0u);
        VerdictU64(h, gp.m_RecordBound ? 1u : 0u);
        VerdictU64(h, gp.m_EnumBound ? 1u : 0u);
        VerdictU64(h, gp.m_ConstType ? 1u : 0u);
        if (gp.m_ConstType)
        {
            HashTypeStructural(h, *gp.m_ConstType);
        }
        VerdictU64(h, gp.m_Interfaces.size());
        for (const auto& [k_Iu, k_Iface] : gp.m_Interfaces)
        {
            (void)k_Iu;
            if (k_Iface)
            {
                VerdictField(h, k_Iface->m_ModuleName);
                VerdictField(h, k_Iface->m_Name);
            }
        }
        if (gp.m_FnSignature)
        {
            HashTypeStructural(h, *gp.m_FnSignature);
        }
    }
}

void HashFnSourceOrAst(const Program& program, size_t unit, const Function& f, Hasher& h)
{
    bool hashedSource = false;
    if (unit < program.m_Units.size() && program.m_Units[unit]->m_Source && f.m_Span.m_Start < f.m_Span.m_End &&
        f.m_Span.m_End <= program.m_Units[unit]->m_Source->m_Text.size() && !f.m_Closure)
    {
        VerdictField(h, std::string_view(program.m_Units[unit]->m_Source->m_Text)
                            .substr(f.m_Span.m_Start, f.m_Span.m_End - f.m_Span.m_Start));
        hashedSource = true;
    }
    if (!hashedSource && f.m_Body)
    {
        HashAstStructural(h, *f.m_Body);
    }
    VerdictU64(h, f.m_ClosureCaptures.size());
    for (const auto& cap : f.m_ClosureCaptures)
    {
        VerdictField(h, cap.m_Name);
        VerdictField(h, cap.m_Path);
        VerdictU64(h, (cap.m_Moved ? 1u : 0u) | (cap.m_Consumed ? 2u : 0u));
        for (const auto& m : cap.m_Methods)
        {
            VerdictField(h, m);
        }
    }
    for (const auto& mv : f.m_ClosureMoves)
    {
        VerdictField(h, mv);
    }
}
} // namespace VerdictInternal

} // namespace Agni
