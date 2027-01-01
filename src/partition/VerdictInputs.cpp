#include "partition/VerdictInputs.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "partition/InstanceWalk.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "partition/VerdictContract.hpp"
#include "partition/VerdictDependencies.hpp"
#include "partition/VerdictFields.hpp"
#include "sema/Substitution.hpp"

namespace Agni
{

using VerdictInternal::HashConformanceFor;
using VerdictInternal::HashFnContract;
using VerdictInternal::HashFnSourceOrAst;
using VerdictInternal::HashLayoutAndCaps;
using VerdictInternal::HashReceiverView;
using VerdictInternal::HashStorePlan;
using VerdictInternal::HashTypeStructural;
using VerdictInternal::HashWide;
using VerdictInternal::HashWideConst;

namespace
{
auto SubstitutionDigest(const Program& program, const std::vector<Type>& args,
                        const std::unordered_map<std::string_view, size_t>& fnUnitMap, size_t tmplUnit) -> Digest
{
    Hasher h;
    h.Update("iver-sub-1\n");
    VerdictU64(h, args.size());
    for (const auto& arg : args)
    {
        VerdictField(h, EncodeMemoType(program, arg));
        HashTypeStructural(h, arg);
        if (arg.m_Form == Type::Form::Named && program.m_Structures)
        {
            if (const auto k_Sit = program.m_Structures->find(arg.m_Name);
                k_Sit != program.m_Structures->end() && k_Sit->second->m_Closure)
            {
                const Function& cf = *k_Sit->second->m_Closure;
                VerdictU64(h, k_Sit->second->m_ClosureMutable ? 1u : 0u);
                VerdictU64(h, k_Sit->second->m_ClosureOnce ? 1u : 0u);
                HashFnContract(h, cf);
                const auto k_CuIt = fnUnitMap.find(cf.m_LinkName);
                HashFnSourceOrAst(program, k_CuIt != fnUnitMap.end() ? k_CuIt->second : tmplUnit, cf, h);
            }
        }
    }
    return h.GetDigest();
}

auto LayoutDigest(const Program& program, const std::vector<Type>& args, const Function& f) -> Digest
{
    Hasher h;
    h.Update("iver-layout-1\n");
    std::unordered_set<std::string> seenNominals;
    for (const auto& arg : args)
    {
        HashLayoutAndCaps(program, h, arg, seenNominals);
    }
    HashLayoutAndCaps(program, h, f.m_Result, seenNominals);
    for (const auto& p : f.m_Parameters)
    {
        HashLayoutAndCaps(program, h, p.m_Type, seenNominals);
    }
    if (f.m_AsyncOp)
    {
        HashLayoutAndCaps(program, h, f.m_AsyncOp->m_Type, seenNominals);
    }
    if (f.m_Body)
    {
        struct NomVisit
        {
            const Program& m_Program;
            Hasher& m_H;
            std::unordered_set<std::string>& m_Seen;
            void operator()(const Expr& e)
            {
                HashLayoutAndCaps(m_Program, m_H, e.m_Type, m_Seen);
                if (e.m_Kind == Expr::Kind::Cast)
                {
                    HashLayoutAndCaps(m_Program, m_H, e.m_CastType, m_Seen);
                }
            }
            void operator()(const Stmt& st)
            {
                HashLayoutAndCaps(m_Program, m_H, st.m_Type, m_Seen);
            }
        } nv{program, h, seenNominals};
        WalkStmt(*f.m_Body, nv);
    }
    return h.GetDigest();
}

auto ImplementationDigest(const Program& program, const std::vector<Type>& args, const Function& f,
                          const Function& tmpl, const std::unordered_map<std::string_view, size_t>& fnUnitMap,
                          const Partition& result,
                          const std::unordered_map<std::string_view, const Function*>& nonInstFnMap,
                          const std::unordered_set<const Function*>& instanceFnSet) -> Digest
{
    Hasher h;
    h.Update("iver-impl-1\n");
    for (size_t gi = 0; gi < tmpl.m_Generics.size() && gi < args.size(); ++gi)
    {
        for (const auto& [k_Iu, k_Iface] : tmpl.m_Generics[gi].m_Interfaces)
        {
            (void)k_Iu;
            if (k_Iface)
            {
                HashConformanceFor(program, *k_Iface, args[gi], fnUnitMap, h);
            }
        }
    }
    if (f.m_Body)
    {
        struct ImplVisit
        {
            const Program& m_Program;
            const std::unordered_map<std::string_view, size_t>& m_FnUnitMap;
            const std::unordered_map<std::string_view, const Function*>& m_ResultFns;
            const std::unordered_map<std::string_view, const Function*>& m_NonInstFns;
            const std::unordered_set<const Function*>& m_InstanceFns;
            Hasher& m_H;
            std::set<std::string> m_SeenLinks;
            void operator()(const Expr& e)
            {
                if (!e.m_LinkName.Empty() && e.m_Kind != Expr::Kind::Cast &&
                    m_SeenLinks.insert(e.m_LinkName.Str()).second)
                {
                    VerdictField(m_H, e.m_LinkName.Str());
                    const Function* callee = nullptr;
                    if (const auto k_Rfit = m_ResultFns.find(e.m_LinkName);
                        k_Rfit != m_ResultFns.end() && k_Rfit->second)
                    {
                        callee = k_Rfit->second;
                    }
                    else if (const auto k_Nfit = m_NonInstFns.find(e.m_LinkName);
                             k_Nfit != m_NonInstFns.end() && k_Nfit->second)
                    {
                        callee = k_Nfit->second;
                    }
                    if (callee && !m_InstanceFns.contains(callee))
                    {
                        HashFnContract(m_H, *callee);
                    }
                }
                if (e.m_Kind == Expr::Kind::Cast && e.m_DynInterface)
                {
                    VerdictField(m_H, e.m_DynInterface->m_Name);
                    for (const auto& slot : e.m_FieldNames)
                    {
                        VerdictField(m_H, slot);
                    }
                    if (!e.m_Args.empty() && e.m_Args[0] && e.m_Args[0]->m_Type.m_Element)
                    {
                        HashConformanceFor(m_Program, *e.m_DynInterface, *e.m_Args[0]->m_Type.m_Element, m_FnUnitMap,
                                           m_H);
                    }
                }
            }
            void operator()(const Stmt&)
            {
            }
        } iv{program, fnUnitMap, result.m_Functions, nonInstFnMap, instanceFnSet, h, {}};
        WalkStmt(*f.m_Body, iv);
    }
    return h.GetDigest();
}

auto ConstantDigest(const std::vector<Type>& args, const Function& f) -> Digest
{
    Hasher h;
    h.Update("iver-const-2\n");
    for (size_t ai = 0; ai < args.size(); ++ai)
    {
        if (IsConstArgument(args[ai]))
        {
            VerdictU64(h, ai);
            VerdictField(h, args[ai].m_Name.Str());
            HashWide(h, ConstArgumentValue(args[ai]));
        }
    }
    if (f.m_Body)
    {
        struct ConstVisit
        {
            Hasher& m_H;
            void operator()(const Expr& e)
            {
                if (e.m_Kind == Expr::Kind::Integer || e.m_Kind == Expr::Kind::Boolean ||
                    (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "static_assert") || e.m_Constant ||
                    e.m_FloatingConstant)
                {
                    VerdictU64(m_H, static_cast<uint64_t>(e.m_Kind));
                    VerdictField(m_H, e.m_Text);
                    HashWideConst(m_H, e.m_Constant);
                    VerdictU64(m_H, e.m_FloatingConstant ? 1u : 0u);
                    if (e.m_FloatingConstant)
                    {
                        VerdictU64(m_H, std::bit_cast<uint64_t>(*e.m_FloatingConstant));
                    }
                }
                if (e.m_Type.m_Form == Type::Form::Array)
                {
                    VerdictU64(m_H, e.m_Type.m_Length);
                }
            }
            void operator()(const Stmt& st)
            {
                if (st.m_Type.m_Form == Type::Form::Array)
                {
                    VerdictU64(m_H, st.m_Type.m_Length);
                }
            }
        } cv{h};
        WalkStmt(*f.m_Body, cv);
    }
    return h.GetDigest();
}

auto ReceiverDigest(const Function& f) -> Digest
{
    Hasher h;
    h.Update("iver-recv-2\n");
    HashTypeStructural(h, f.m_Result);
    VerdictU64(h, f.m_Parameters.size());
    for (const auto& p : f.m_Parameters)
    {
        VerdictU64(h, p.m_MutableBinding ? 1u : 0u);
        HashTypeStructural(h, p.m_Type);
    }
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
    VerdictU64(h, f.m_LinearConsumer ? 1u : 0u);
    VerdictU64(h, f.m_FreshLoan ? 1u : 0u);
    VerdictU64(h, f.m_CarriedView ? 1u : 0u);
    HashReceiverView(h, f.m_ExportedReceiverView);
    HashReceiverView(h, f.m_InferredReceiverView);
    VerdictU64(h, f.m_AsyncFunction ? 1u : 0u);
    VerdictField(h, f.m_AsyncOp ? f.m_AsyncOp->m_Type.m_Name.Str() : std::string_view{});
    VerdictField(h, f.m_AsyncBody ? f.m_AsyncBody->m_LinkName : std::string_view{});
    return h.GetDigest();
}
} // namespace

auto BuildVerdictInputs(const Program& program, const Instantiator& inst, const Partition& result,
                        const Digest& slotKey) -> std::vector<InstanceVerdictKeyInputs>
{
    const size_t k_N = result.m_Instances.size();
    std::unordered_map<std::string_view, size_t> fnUnitMap;
    std::unordered_map<std::string_view, const Function*> nonInstFnMap;
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        for (const auto& fn : program.m_Units[u]->m_Module.m_Functions)
        {
            fnUnitMap.emplace(fn.m_LinkName, u);
            nonInstFnMap.emplace(fn.m_LinkName, &fn);
        }
        for (const auto& sfn : program.m_Units[u]->m_Module.m_SynthesizedMethods)
        {
            fnUnitMap.emplace(sfn->m_LinkName, u);
            nonInstFnMap.emplace(sfn->m_LinkName, sfn.get());
        }
    }
    std::unordered_set<const Function*> instanceFnSet;
    instanceFnSet.reserve(result.m_Instances.size());
    for (const auto& instFn : result.m_Instances)
    {
        if (instFn)
        {
            instanceFnSet.insert(instFn.get());
        }
    }

    std::unordered_map<const Function*, Digest> tmplDigestCache;
    const auto k_ComputeTmplDigest = [&](const Function& tmpl, size_t unit, bool isPoll) -> Digest
    {
        if (!isPoll)
        {
            if (const auto k_It = tmplDigestCache.find(&tmpl); k_It != tmplDigestCache.end())
            {
                return k_It->second;
            }
        }
        Hasher h;
        h.Update("iver-tmpl-1\n");
        VerdictU64(h, isPoll ? 1u : 0u);
        HashFnContract(h, tmpl);
        HashFnSourceOrAst(program, unit, tmpl, h);
        const Digest k_D = h.GetDigest();
        if (!isPoll)
        {
            tmplDigestCache.emplace(&tmpl, k_D);
        }
        return k_D;
    };

    std::vector<InstanceVerdictKeyInputs> keyInputs(k_N);

    for (size_t i = 0; i < k_N; ++i)
    {
        const auto& f = *result.m_Instances[i];
        const Function* tmpl = i < inst.m_Templates.size() && inst.m_Templates[i] ? inst.m_Templates[i] : &f;
        const size_t k_TmplUnit = i < inst.m_Owners.size() ? inst.m_Owners[i] : result.m_InstanceUnits[i];
        static const std::vector<Type> k_EmptyArgs;
        const auto& args = i < inst.m_ArgsOf.size() ? inst.m_ArgsOf[i] : k_EmptyArgs;
        const bool k_IsPoll = f.m_AsyncBody != nullptr;

        auto& ki = keyInputs[i];
        ki.m_SlotDigest = slotKey;
        ki.m_InstanceId = tmpl->m_LinkName + (k_IsPoll ? "$poll(" : "(");
        for (size_t ai = 0; ai < args.size(); ++ai)
        {
            if (ai > 0)
            {
                ki.m_InstanceId.push_back(',');
            }
            const std::string k_Enc = EncodeMemoType(program, args[ai]);
            ki.m_InstanceId += k_Enc.empty() ? args[ai].m_Name.Str() : k_Enc;
        }
        ki.m_InstanceId.push_back(')');

        // 1. Template fingerprint
        ki.m_TemplateDigest = k_ComputeTmplDigest(*tmpl, k_TmplUnit, k_IsPoll);

        ki.m_SubstitutionDigest = SubstitutionDigest(program, args, fnUnitMap, k_TmplUnit);
        ki.m_LayoutDigest = LayoutDigest(program, args, f);
        ki.m_ImplDigest = ImplementationDigest(program, args, f, *tmpl, fnUnitMap, result, nonInstFnMap, instanceFnSet);
        ki.m_ConstDigest = ConstantDigest(args, f);
        ki.m_ReceiverResultDigest = ReceiverDigest(f);
    }
    return keyInputs;
}

} // namespace Agni
