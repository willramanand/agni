#include "partition/MemoTemplate.hpp"

#include <cstddef>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/Instantiator.hpp"
#include "sema/Reflection.hpp"

namespace Agni
{

namespace
{
// Preserve first use of each parametric name. The serial phase resolves
// these identities before workers can read the checked type maps.
class TemplateScan
{
public:
    TemplateScan(const Instantiator& instantiator, const Function& tmpl, MemoTemplate& meta)
        : m_Instantiator(instantiator), m_Tmpl(tmpl), m_Meta(meta)
    {
    }
    void Run()
    {
        RecordType(m_Tmpl.m_Result);
        for (const auto& p : m_Tmpl.m_Parameters)
        {
            RecordType(p.m_Type);
        }

        m_Meta.m_Parallel = true;
        Inspect(*m_Tmpl.m_Body);
    }

private:
    void RecordType(const Type& t)
    {
        if (((t.m_Traits && t.m_Traits->m_Parametric) || t.m_Form == Type::Form::Result) && !t.m_Name.Empty() &&
            m_SeenTypes.insert(t.m_Name.Str()).second)
        {
            Instantiator::ParamWarmSpec spec{&t, nullptr, -1};
            if (t.m_Traits && t.m_Traits->m_Parametric)
            {
                const void* ownerDecl = nullptr;
                const std::vector<Type>* instArgs = nullptr;
                if (const Structure* st = m_Instantiator.FindStructure(t.m_Name); st && st->m_InstanceOf)
                {
                    ownerDecl = st->m_InstanceOf;
                    instArgs = &st->m_InstanceArgs;
                }
                else if (const Enumeration* en = m_Instantiator.FindEnumeration(t.m_Name); en && en->m_InstanceOf)
                {
                    ownerDecl = en->m_InstanceOf;
                    instArgs = &en->m_InstanceArgs;
                }
                if (ownerDecl && instArgs && instArgs->size() == 1 && (*instArgs)[0].m_Form == Type::Form::Parameter)
                {
                    for (size_t gi = 0; gi < m_Tmpl.m_Generics.size(); ++gi)
                    {
                        if (m_Tmpl.m_Generics[gi].m_Name == (*instArgs)[0].m_Name)
                        {
                            spec.m_OwnerDecl = ownerDecl;
                            spec.m_SingleArgIdx = static_cast<int>(gi);
                            break;
                        }
                    }
                }
            }
            m_Meta.m_ParamTypes.push_back(spec);
        }
        if (t.m_Element)
        {
            RecordType(*t.m_Element);
        }
        if (t.m_Error)
        {
            RecordType(*t.m_Error);
        }
        if (t.m_Params)
        {
            for (const auto& p : *t.m_Params)
            {
                RecordType(p);
            }
        }
    }
    void Inspect(const Expr& e)
    {
        if (e.m_Kind == Expr::Kind::Boolean && e.m_LinkName == k_DeferredStaticAssertMark)
        {
            m_Meta.m_Parallel = false;
        }
        RecordType(e.m_Type);
        RecordType(e.m_CastType);
        for (const auto& a : e.m_Args)
        {
            if (a)
            {
                Inspect(*a);
            }
        }
        if (e.m_UpdateBase)
        {
            Inspect(*e.m_UpdateBase);
        }
        for (const auto& arm : e.m_Arms)
        {
            if (arm)
            {
                if (arm->m_Guard)
                {
                    Inspect(*arm->m_Guard);
                }
                if (arm->m_Expr)
                {
                    Inspect(*arm->m_Expr);
                }
                if (arm->m_Body)
                {
                    Inspect(*arm->m_Body);
                }
            }
        }
    }
    void Inspect(const Stmt& st)
    {
        if (st.m_Kind == Stmt::Kind::ConstFor)
        {
            m_Meta.m_Parallel = false;
        }
        RecordType(st.m_Type);
        if (st.m_Destructure)
        {
            RecordType(st.m_Destructure->m_Type);
        }
        if (st.m_Init)
        {
            Inspect(*st.m_Init);
        }
        if (st.m_Condition)
        {
            Inspect(*st.m_Condition);
        }
        if (st.m_Place)
        {
            Inspect(*st.m_Place);
        }
        if (st.m_Expr)
        {
            Inspect(*st.m_Expr);
        }
        if (st.m_Increment)
        {
            Inspect(*st.m_Increment);
        }
        for (const auto& ch : st.m_Statements)
        {
            if (ch)
            {
                Inspect(*ch);
            }
        }
        if (st.m_Body)
        {
            Inspect(*st.m_Body);
        }
        if (st.m_Otherwise)
        {
            Inspect(*st.m_Otherwise);
        }
    }
    const Instantiator& m_Instantiator;
    const Function& m_Tmpl;
    MemoTemplate& m_Meta;
    std::unordered_set<std::string_view> m_SeenTypes;
};
} // namespace

auto AnalyzeMemoTemplate(const Instantiator& instantiator, const Function& tmpl) -> MemoTemplate
{
    MemoTemplate meta;
    meta.m_NextSym = MaxSymbolInFn(tmpl) + 1;
    if (tmpl.m_Body)
    {
        TemplateScan(instantiator, tmpl, meta).Run();
    }
    return meta;
}

} // namespace Agni
