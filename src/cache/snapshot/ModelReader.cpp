#include "cache/snapshot/ModelReader.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/ModelReaderInternal.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/References.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni::SnapshotInternal
{

namespace
{
template <typename Vec, typename MatchFn, typename GetPtrFn>
auto ResolveUniqueByIdentity(Vec& vec, std::string_view name, const MatchFn& matches, const GetPtrFn& getPtr)
    -> decltype(getPtr(vec[0]))
{
    if (name.empty())
    {
        return nullptr;
    }
    decltype(getPtr(vec[0])) found = nullptr;
    size_t matchCount = 0;
    for (size_t i = 0; i < vec.size(); ++i)
    {
        if (matches(vec[i], name))
        {
            ++matchCount;
            if (matchCount > 1)
            {
                return nullptr;
            }
            found = getPtr(vec[i]);
        }
    }
    return matchCount == 1 ? found : nullptr;
}

auto ExpectedLinkName(const Unit& u, const Function& fn) -> std::string
{
    if (!fn.m_LinkName.empty())
    {
        return fn.m_LinkName;
    }
    if (fn.m_CAbi == Function::CAbi::Extern || (fn.m_CAbi == Function::CAbi::Export && fn.m_Generics.empty()))
    {
        for (const auto& a : fn.m_Annotations)
        {
            if (a.m_Space == "link" && a.m_Name == "name" && a.m_Text)
            {
                return *a.m_Text;
            }
        }
        return fn.m_Name;
    }
    if (u.m_Module.m_Name.empty())
    {
        return fn.m_Name;
    }
    return "agni_fn_" + u.m_Module.m_Name + '$' + (fn.m_ConformanceQualifier ? QualifiedMemberName(fn) : fn.m_Name);
}

auto MatchesFnIdentity(const Unit& u, const Function& fn, std::string_view name) -> bool
{
    if (!fn.m_LinkName.empty())
    {
        return fn.m_LinkName == name;
    }
    return ExpectedLinkName(u, fn) == name || fn.m_Name == name;
}
} // namespace

auto ResolveUnitIface(const Unit& u, const SnapIfaceRef& ref) -> const Interface*
{
    return ResolveUniqueByIdentity(
        u.m_Module.m_Interfaces, ref.m_Name,
        [](const Interface& iface, std::string_view name)
        {
            return iface.m_Name == name;
        },
        [](const Interface& iface)
        {
            return &iface;
        });
}

// A live unit's function named by `ref` (kind 1 / 2 / 3), else null. Kind 3 =
// the poll of `module.functions[fn_idx]` (G5.0), attached by hydration before
// any ref resolves.
auto ResolveUnitFn(Unit& u, const SnapFnRef& ref) -> Function*
{
    const auto k_Match = [&](const Function& fn, std::string_view name)
    {
        return MatchesFnIdentity(u, fn, name);
    };
    if (ref.m_Kind == 1)
    {
        return ResolveUniqueByIdentity(u.m_Module.m_Functions, ref.m_Name, k_Match,
                                       [](Function& fn)
                                       {
                                           return &fn;
                                       });
    }
    if (ref.m_Kind == 2)
    {
        return ResolveUniqueByIdentity(
            u.m_Module.m_SynthesizedMethods, ref.m_Name,
            [&](const std::unique_ptr<Function>& fn, std::string_view name)
            {
                return fn && k_Match(*fn, name);
            },
            [](const std::unique_ptr<Function>& fn)
            {
                return fn.get();
            });
    }
    if (ref.m_Kind == 3)
    {
        return ResolveUniqueByIdentity(u.m_Module.m_Functions, ref.m_Name, k_Match,
                                       [](Function& fn)
                                       {
                                           return fn.m_AsyncPoll;
                                       });
    }
    return nullptr;
}

auto ResolveUnitStruct(const Unit& u, const SnapStructRef& ref) -> const Structure*
{
    return ResolveUniqueByIdentity(
        u.m_Module.m_Structures, ref.m_Name,
        [&](const Structure& st, std::string_view name)
        {
            if (!st.m_ModuleName.empty() && !st.m_Type.m_Name.Empty() && st.m_Type.m_Name != "void")
            {
                return st.m_Type.m_Name.Str() == name;
            }
            if (!u.m_Module.m_Name.empty() && (u.m_Module.m_Name + '.' + st.m_Name) == name)
            {
                return true;
            }
            return st.m_Name == name;
        },
        [](const Structure& st)
        {
            return &st;
        });
}

auto ResolveUnitEnum(const Unit& u, const SnapEnumRef& ref) -> const Enumeration*
{
    return ResolveUniqueByIdentity(
        u.m_Module.m_Enumerations, ref.m_Name,
        [&](const Enumeration& en, std::string_view name)
        {
            if (!en.m_ModuleName.empty() && !en.m_Type.m_Name.Empty() && en.m_Type.m_Name != "void")
            {
                return en.m_Type.m_Name.Str() == name;
            }
            if (!u.m_Module.m_Name.empty() && (u.m_Module.m_Name + '.' + en.m_Name) == name)
            {
                return true;
            }
            return en.m_Name == name;
        },
        [](const Enumeration& en)
        {
            return &en;
        });
}

auto ResolveUnitConst(const Unit& u, const SnapConstRef& ref) -> const Constant*
{
    return ResolveUniqueByIdentity(
        u.m_Module.m_Constants, ref.m_Name,
        [&](const Constant& c, std::string_view name)
        {
            if (!c.m_LinkName.empty())
            {
                return c.m_LinkName == name;
            }
            if (!u.m_Module.m_Name.empty() && ("agni_const_" + u.m_Module.m_Name + '$' + c.m_Name) == name)
            {
                return true;
            }
            return c.m_Name == name;
        },
        [](const Constant& c)
        {
            return &c;
        });
}

auto AstReader::ReadUnitRef() -> SnapUnitRef
{
    return SnapUnitRef{m_R.ReadString()};
}

namespace
{
auto ReadIndexU32(BinReader& r, uint32_t& out) -> bool
{
    const uint64_t k_Raw = r.ReadVarUint();
    if (r.m_Failed || k_Raw > std::numeric_limits<uint32_t>::max())
    {
        r.Fail();
        return false;
    }
    out = static_cast<uint32_t>(k_Raw);
    return true;
}
} // namespace

auto AstReader::ReadIfaceRef() -> SnapIfaceRef
{
    const uint8_t k_Present = m_R.ReadU8();
    if (m_R.m_Failed || k_Present == 0)
    {
        return {};
    }
    if (k_Present != 1)
    {
        m_R.Fail();
        return {};
    }
    SnapIfaceRef ref;
    ref.m_ModuleName = m_R.ReadString();
    if (!ReadIndexU32(m_R, ref.m_IfaceIdx))
    {
        return {};
    }
    ref.m_Name = m_R.ReadString();
    if (m_R.m_Failed)
    {
        return {};
    }
    return ref;
}

auto AstReader::ReadFnRef(bool* wrapped) -> SnapFnRef
{
    auto kind = m_R.ReadU8();
    if (kind == 4 && wrapped)
    {
        *wrapped = true;
        kind = m_R.ReadU8();
        if (kind == 0)
        {
            m_R.Fail();
        }
    }
    if (m_R.m_Failed || kind == 0)
    {
        return {};
    }
    if (kind != 1 && kind != 2 && kind != 3)
    {
        m_R.Fail();
        return {};
    }
    SnapFnRef ref;
    ref.m_Kind = kind;
    ref.m_ModuleName = m_R.ReadString();
    if (!ReadIndexU32(m_R, ref.m_FnIdx))
    {
        return {};
    }
    ref.m_Name = m_R.ReadString();
    if (m_R.m_Failed)
    {
        return {};
    }
    return ref;
}

auto AstReader::ReadStructRef() -> SnapStructRef
{
    const uint8_t k_Present = m_R.ReadU8();
    if (m_R.m_Failed || k_Present == 0)
    {
        return {};
    }
    if (k_Present != 1 && k_Present != 2)
    {
        m_R.Fail();
        return {};
    }
    SnapStructRef ref;
    ref.m_ModuleName = m_R.ReadString();
    if (k_Present == 2)
    {
        ref.m_EnvName = m_R.ReadString();
        if (!m_R.m_Failed && (ref.m_ModuleName.empty() || ref.m_EnvName.empty()))
        {
            m_R.Fail();
        }
        return ref;
    }
    if (!ReadIndexU32(m_R, ref.m_StructIdx))
    {
        return {};
    }
    ref.m_Name = m_R.ReadString();
    if (m_R.m_Failed)
    {
        return {};
    }
    return ref;
}

auto AstReader::ReadEnumRef() -> SnapEnumRef
{
    const uint8_t k_Present = m_R.ReadU8();
    if (m_R.m_Failed || k_Present == 0)
    {
        return {};
    }
    if (k_Present != 1)
    {
        m_R.Fail();
        return {};
    }
    SnapEnumRef ref;
    ref.m_ModuleName = m_R.ReadString();
    if (!ReadIndexU32(m_R, ref.m_EnumIdx))
    {
        return {};
    }
    ref.m_Name = m_R.ReadString();
    if (m_R.m_Failed)
    {
        return {};
    }
    return ref;
}

auto AstReader::ReadConstRef() -> SnapConstRef
{
    const uint8_t k_Present = m_R.ReadU8();
    if (m_R.m_Failed || k_Present == 0)
    {
        return {};
    }
    if (k_Present != 1)
    {
        m_R.Fail();
        return {};
    }
    SnapConstRef ref;
    ref.m_ModuleName = m_R.ReadString();
    if (!ReadIndexU32(m_R, ref.m_ConstIdx))
    {
        return {};
    }
    ref.m_Name = m_R.ReadString();
    if (m_R.m_Failed)
    {
        return {};
    }
    return ref;
}

auto AstReader::ResolveUnit(const SnapUnitRef& ref) const -> Unit*
{
    if (ref.m_ModuleName.empty() || !m_LiveByMod || !m_LiveProgram)
    {
        return nullptr;
    }
    const auto k_It = m_LiveByMod->find(ref.m_ModuleName);
    if (k_It == m_LiveByMod->end())
    {
        return nullptr;
    }
    return m_LiveProgram->m_Units[k_It->second].get();
}

auto AstReader::ResolveIface(const SnapIfaceRef& ref) const -> std::pair<Unit*, const Interface*>
{
    if (ref.m_ModuleName.empty() || !m_LiveByMod || !m_LiveProgram)
    {
        return {nullptr, nullptr};
    }
    const auto k_It = m_LiveByMod->find(ref.m_ModuleName);
    if (k_It == m_LiveByMod->end())
    {
        return {nullptr, nullptr};
    }
    Unit* u = m_LiveProgram->m_Units[k_It->second].get();
    const Interface* iface = ResolveUnitIface(*u, ref);
    if (!iface)
    {
        return {nullptr, nullptr};
    }
    return {u, iface};
}

auto AstReader::ResolveFn(const SnapFnRef& ref) const -> Function*
{
    if (ref.m_Kind == 0 || ref.m_ModuleName.empty() || !m_LiveByMod || !m_LiveProgram)
    {
        return nullptr;
    }
    const auto k_It = m_LiveByMod->find(ref.m_ModuleName);
    if (k_It == m_LiveByMod->end())
    {
        return nullptr;
    }
    Unit* u = m_LiveProgram->m_Units[k_It->second].get();
    return ResolveUnitFn(*u, ref);
}

auto AstReader::ResolveStruct(const SnapStructRef& ref) const -> const Structure*
{
    if (ref.m_ModuleName.empty() || !m_LiveByMod || !m_LiveProgram)
    {
        return nullptr;
    }
    const auto k_It = m_LiveByMod->find(ref.m_ModuleName);
    if (k_It == m_LiveByMod->end())
    {
        return nullptr;
    }
    if (!ref.m_EnvName.empty())
    {
        // A closure env template hydrated from `closure_environments` (decoded
        // first): only a non-instance env of the named module resolves.
        const auto k_Found = m_LiveProgram->m_Structures->find(ref.m_EnvName);
        if (k_Found == m_LiveProgram->m_Structures->end())
        {
            return nullptr;
        }
        const Structure* env = k_Found->second;
        return env && (env->m_Closure || env->m_AsyncFn) && !env->m_InstanceOf && env->m_ModuleName == ref.m_ModuleName
                   ? env
                   : nullptr;
    }
    const Unit& u = *m_LiveProgram->m_Units[k_It->second];
    return ResolveUnitStruct(u, ref);
}

auto AstReader::ResolveEnum(const SnapEnumRef& ref) const -> const Enumeration*
{
    if (ref.m_ModuleName.empty() || !m_LiveByMod || !m_LiveProgram)
    {
        return nullptr;
    }
    const auto k_It = m_LiveByMod->find(ref.m_ModuleName);
    if (k_It == m_LiveByMod->end())
    {
        return nullptr;
    }
    const Unit& u = *m_LiveProgram->m_Units[k_It->second];
    return ResolveUnitEnum(u, ref);
}

auto AstReader::ResolveConst(const SnapConstRef& ref) const -> const Constant*
{
    if (ref.m_ModuleName.empty() || !m_LiveByMod || !m_LiveProgram)
    {
        return nullptr;
    }
    const auto k_It = m_LiveByMod->find(ref.m_ModuleName);
    if (k_It == m_LiveByMod->end())
    {
        return nullptr;
    }
    const Unit& u = *m_LiveProgram->m_Units[k_It->second];
    return ResolveUnitConst(u, ref);
}

void AstReader::ReadTargetPred(TargetPredicate& p)
{
    const DepthGuard k_Dg(m_R);
    if (!k_Dg.m_Ok)
    {
        return;
    }
    const uint8_t k_K = m_R.ReadU8();
    if (k_K > static_cast<uint8_t>(TargetPredicate::Kind::Not))
    {
        m_R.Fail();
        return;
    }
    p.m_Kind = static_cast<TargetPredicate::Kind>(k_K);
    p.m_Predicate = m_R.ReadString();
    p.m_Value = m_R.ReadString();
    p.m_Span = m_R.ReadSpan();
    const size_t k_N = m_R.Count(k_MaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    p.m_Children.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadTargetPred(p.m_Children[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

void AstReader::ReadTargetPreds(std::vector<TargetPredicate>& v)
{
    const size_t k_N = m_R.Count(k_MaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    v.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadTargetPred(v[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

void AstReader::ReadBuiltinAnn(BuiltinAnnotation& a)
{
    a.m_Space = m_R.ReadString();
    a.m_Name = m_R.ReadString();
    if (m_R.ReadBool())
    {
        a.m_Number = static_cast<unsigned long long>(m_R.ReadVarUint());
    }
    if (m_R.ReadBool())
    {
        a.m_Text = m_R.ReadString();
    }
    a.m_Span = m_R.ReadSpan();
    const size_t k_N = m_R.Count(k_MaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    a.m_MoreTexts.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        a.m_MoreTexts[i] = m_R.ReadString();
    }
    if (m_R.ReadBool())
    {
        a.m_Constant = m_R.ReadString();
    }
    a.m_ConstantSpan = m_R.ReadSpan();
}

void AstReader::ReadBuiltinAnns(std::vector<BuiltinAnnotation>& v)
{
    const size_t k_N = m_R.Count(k_MaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    v.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadBuiltinAnn(v[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

void AstReader::ReadUserAnn(UserAnnotation& u)
{
    u.m_Path = m_R.ReadString();
    const size_t k_N = m_R.Count(k_MaxVecItems, 2);
    if (m_R.m_Failed)
    {
        return;
    }
    u.m_SegmentSpans.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        u.m_SegmentSpans[i] = m_R.ReadSpan();
    }
    u.m_PathSpan = m_R.ReadSpan();
    u.m_Span = m_R.ReadSpan();
    if (auto e =
            [&]
        {
            const AstArenaPauseGuard k_Pause;
            return ReadOptExpr();
        }())
    {
        u.m_Init = ToSharedExpr(std::move(e));
    }
    u.m_ResolvedStruct = m_R.ReadString();
    u.m_CanonicalValue = m_R.ReadString();
    u.m_DisplayValue = m_R.ReadString();
    if (auto e =
            [&]
        {
            const AstArenaPauseGuard k_Pause;
            return ReadOptExpr();
        }())
    {
        u.m_Evaluated = ToSharedExpr(std::move(e));
    }
}

void AstReader::ReadUserAnns(std::vector<UserAnnotation>& v)
{
    const size_t k_N = m_R.Count(k_MaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    v.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        ReadUserAnn(v[i]);
        if (m_R.m_Failed)
        {
            return;
        }
    }
}

void AstReader::ReadUnitBlob(Module& m, std::vector<Span>& inactiveSpans)
{
    m.m_Name = m_R.ReadString();
    m.m_Doc = m_R.ReadSpan();
    m.m_Inactive = m_R.ReadBool();
    ReadTargetPreds(m.m_TargetConditions);
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_ConditionInputs.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            m.m_ConditionInputs[i] = m_R.ReadString();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 2);
        if (m_R.m_Failed)
        {
            return;
        }
        inactiveSpans.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            inactiveSpans[i] = m_R.ReadSpan();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        if (m_Fixups)
        {
            m_Fixups->m_ImplicitImportModules.resize(k_N);
            for (size_t i = 0; i < k_N; ++i)
            {
                m_Fixups->m_ImplicitImportModules[i] = m_R.ReadString();
            }
        }
        else
        {
            for (size_t i = 0; i < k_N; ++i)
            {
                (void)m_R.ReadString();
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 4);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_Imports.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& imp = m.m_Imports[i];
            imp.m_Path = m_R.ReadString();
            imp.m_Alias = m_R.ReadString();
            imp.m_Span = m_R.ReadSpan();
            ReadTargetPreds(imp.m_TargetConditions);
            imp.m_PublicSymbol = m_R.ReadBool();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_StdOnly.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            m.m_StdOnly[i].first = m_R.ReadString();
            m.m_StdOnly[i].second = m_R.ReadSpan();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_PkgOnly.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            m.m_PkgOnly[i].first = m_R.ReadString();
            m.m_PkgOnly[i].second = m_R.ReadSpan();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_Structures.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadStructure(m.m_Structures[i], false, i);
            if (m_R.m_Failed)
            {
                return;
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_Enumerations.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadEnumeration(m.m_Enumerations[i], false, i);
            if (m_R.m_Failed)
            {
                return;
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_Interfaces.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& iface = m.m_Interfaces[i];
            iface.m_Name = m_R.ReadString();
            iface.m_ModuleName = m_R.ReadString();
            iface.m_Span = m_R.ReadSpan();
            iface.m_PublicSymbol = m_R.ReadBool();
            ReadGenericParams(iface.m_Generics);
            const size_t k_Rn = m_R.Count(k_MaxVecItems, 8);
            if (m_R.m_Failed)
            {
                return;
            }
            iface.m_Requirements.resize(k_Rn);
            for (size_t j = 0; j < k_Rn; ++j)
            {
                ReadFunction(iface.m_Requirements[j]);
                if (m_R.m_Failed)
                {
                    return;
                }
            }
            const size_t k_Tn = m_R.Count(k_MaxVecItems, 4);
            if (m_R.m_Failed)
            {
                return;
            }
            iface.m_Types.resize(k_Tn);
            for (size_t j = 0; j < k_Tn; ++j)
            {
                ReadAssocType(iface.m_Types[j]);
                if (m_R.m_Failed)
                {
                    return;
                }
            }
            const size_t k_Cn = m_R.Count(k_MaxVecItems, 4);
            if (m_R.m_Failed)
            {
                return;
            }
            iface.m_Constants.resize(k_Cn);
            for (size_t j = 0; j < k_Cn; ++j)
            {
                ReadAssocConst(iface.m_Constants[j]);
                if (m_R.m_Failed)
                {
                    return;
                }
            }
            ReadTargetPreds(iface.m_TargetConditions);
            iface.m_Poisoned = m_R.ReadBool();
            iface.m_Placeholder = m_R.ReadBool();
            const uint8_t k_IfaceFlags = m_R.ReadU8();
            if (m_R.m_Failed || (static_cast<unsigned>(k_IfaceFlags) & ~3u) != 0u)
            {
                m_R.Fail();
                return;
            }
            iface.m_UnsafeInterface = (k_IfaceFlags & 1u) != 0;
            const bool k_HasParents = (k_IfaceFlags & 2u) != 0;
            iface.m_Doc = m_R.ReadSpan();
            ReadBuiltinAnns(iface.m_Annotations);
            if (k_HasParents)
            {
                const size_t k_Pn = m_R.Count(k_MaxVecItems, 4);
                if (m_R.m_Failed)
                {
                    return;
                }
                iface.m_Parents.resize(k_Pn);
                for (size_t j = 0; j < k_Pn; ++j)
                {
                    ReadType(iface.m_Parents[j].m_Type, false);
                    iface.m_Parents[j].m_Span = m_R.ReadSpan();
                    auto resolved = ReadIfaceRef();
                    if (!resolved.m_ModuleName.empty())
                    {
                        if (m_Fixups)
                        {
                            m_Fixups->m_IfaceParentFixups.push_back({i, j, std::move(resolved)});
                        }
                        else
                        {
                            iface.m_Parents[j].m_Resolved = ResolveIface(resolved).second;
                            if (!iface.m_Parents[j].m_Resolved)
                            {
                                m_R.Fail();
                                return;
                            }
                        }
                    }
                    const size_t k_An = m_R.Count(k_MaxVecItems, 3);
                    if (m_R.m_Failed)
                    {
                        return;
                    }
                    iface.m_Parents[j].m_Args.resize(k_An);
                    for (size_t k = 0; k < k_An; ++k)
                    {
                        ReadType(iface.m_Parents[j].m_Args[k], false);
                    }
                    if (m_R.m_Failed)
                    {
                        return;
                    }
                }
                const size_t k_Sn = m_R.Count(k_MaxVecItems, 3);
                if (m_R.m_Failed)
                {
                    return;
                }
                iface.m_EffectiveSlots.resize(k_Sn);
                for (size_t j = 0; j < k_Sn; ++j)
                {
                    auto slotIface = ReadIfaceRef();
                    const uint64_t k_ReqIdx = m_R.ReadVarUint();
                    if (m_R.m_Failed || slotIface.m_ModuleName.empty() || k_ReqIdx > k_MaxVecItems)
                    {
                        m_R.Fail();
                        return;
                    }
                    iface.m_EffectiveSlots[j].m_RequirementIndex = static_cast<size_t>(k_ReqIdx);
                    const size_t k_SAn = m_R.Count(k_MaxVecItems, 3);
                    if (m_R.m_Failed)
                    {
                        return;
                    }
                    iface.m_EffectiveSlots[j].m_Args.resize(k_SAn);
                    for (size_t k = 0; k < k_SAn; ++k)
                    {
                        ReadType(iface.m_EffectiveSlots[j].m_Args[k], false);
                    }
                    if (m_R.m_Failed)
                    {
                        return;
                    }
                    if (m_Fixups)
                    {
                        m_Fixups->m_IfaceSlotFixups.push_back({i, j, std::move(slotIface)});
                    }
                    else
                    {
                        const Interface* resolved = ResolveIface(slotIface).second;
                        if (!resolved ||
                            iface.m_EffectiveSlots[j].m_RequirementIndex >= resolved->m_Requirements.size())
                        {
                            m_R.Fail();
                            return;
                        }
                        iface.m_EffectiveSlots[j].m_Interface = resolved;
                    }
                }
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_Functions.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadFunction(m.m_Functions[i]);
            if (m_R.m_Failed)
            {
                return;
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_SynthesizedMethods.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            if (m_R.ReadBool())
            {
                m.m_SynthesizedMethods[i] = std::make_unique<Function>();
                ReadFunction(*m.m_SynthesizedMethods[i]);
                if (m_R.m_Failed)
                {
                    return;
                }
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_Constants.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& c = m.m_Constants[i];
            c.m_Name = m_R.ReadString();
            c.m_LinkName = m_R.ReadString();
            ReadType(c.m_Type, false);
            c.m_Expr = ReadOptExpr();
            c.m_Span = m_R.ReadSpan();
            c.m_PublicSymbol = m_R.ReadBool();
            c.m_Symbol = static_cast<int>(m_R.ReadVarInt());
            ReadTargetPreds(c.m_TargetConditions);
            c.m_Poisoned = m_R.ReadBool();
            c.m_Placeholder = m_R.ReadBool();
            c.m_Late = m_R.ReadBool();
            c.m_Doc = m_R.ReadSpan();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_Aliases.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& al = m.m_Aliases[i];
            al.m_Name = m_R.ReadString();
            ReadType(al.m_Target, false);
            al.m_Span = m_R.ReadSpan();
            al.m_PublicSymbol = m_R.ReadBool();
            ReadTargetPreds(al.m_TargetConditions);
            ReadGenericParams(al.m_Generics);
            ReadOptType(al.m_Resolved);
            al.m_Active = m_R.ReadBool();
            al.m_Level = static_cast<size_t>(m_R.ReadVarUint());
            al.m_Depth = static_cast<size_t>(m_R.ReadVarUint());
            al.m_ResultPositions = static_cast<size_t>(m_R.ReadVarUint());
            al.m_Poisoned = m_R.ReadBool();
            al.m_Placeholder = m_R.ReadBool();
            al.m_Doc = m_R.ReadSpan();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_Globals.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& g = m.m_Globals[i];
            g.m_Name = m_R.ReadString();
            g.m_Span = m_R.ReadSpan();
            ReadOptType(g.m_Annotation);
            g.m_Initializer = ReadOptExpr();
            ReadType(g.m_Type, false);
            g.m_LinkName = m_R.ReadString();
            ReadTargetPreds(g.m_TargetConditions);
            ReadBuiltinAnns(g.m_Annotations);
            ReadUserAnns(g.m_UserAnnotations);
            g.m_MetaAnnotationTargets = m_R.ReadU8();
            g.m_Doc = m_R.ReadSpan();
            const uint16_t k_Gflags = m_R.ReadU16();
            g.m_MutableBinding = (k_Gflags & (1u << 0u)) != 0;
            g.m_PublicSymbol = (k_Gflags & (1u << 1u)) != 0;
            g.m_CExtern = (k_Gflags & (1u << 2u)) != 0;
            g.m_Dllimport = (k_Gflags & (1u << 3u)) != 0;
            g.m_Poisoned = (k_Gflags & (1u << 4u)) != 0;
            g.m_IsStatic = (k_Gflags & (1u << 5u)) != 0;
            g.m_Writable = (k_Gflags & (1u << 6u)) != 0;
            g.m_PerThread = (k_Gflags & (1u << 7u)) != 0;
            g.m_Size = m_R.ReadVarUint();
            g.m_Align = m_R.ReadVarUint();
            g.m_Image = m_R.ReadRawString();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_StatementRecords.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& sr = m.m_StatementRecords[i];
            ReadType(sr.m_InterfaceType, false);
            ReadType(sr.m_Target, false);
            sr.m_Span = m_R.ReadSpan();
            sr.m_InterfaceSpan = m_R.ReadSpan();
            sr.m_TargetSpan = m_R.ReadSpan();
            const size_t k_Tn = m_R.Count(k_MaxVecItems, 4);
            if (m_R.m_Failed)
            {
                return;
            }
            sr.m_Types.resize(k_Tn);
            for (size_t j = 0; j < k_Tn; ++j)
            {
                ReadAssocType(sr.m_Types[j]);
            }
            ReadTargetPreds(sr.m_TargetConditions);
            ReadGenericParams(sr.m_StatementGenerics);
            ReadOptType(sr.m_ResolvedTarget);
            sr.m_Poisoned = m_R.ReadBool();
            sr.m_UnsafeMarker = m_R.ReadBool();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_Conformances.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& cd = m.m_Conformances[i];
            ReadType(cd.m_InterfaceType, false);
            ReadType(cd.m_Target, false);
            cd.m_Span = m_R.ReadSpan();
            cd.m_InterfaceSpan = m_R.ReadSpan();
            cd.m_TargetSpan = m_R.ReadSpan();
            cd.m_UnsafeMarker = m_R.ReadBool();
            cd.m_Negated = m_R.ReadBool();
            cd.m_StatementSpan = m_R.ReadSpan();
            cd.m_Statement = m_R.ReadBool();
            ReadTargetPreds(cd.m_TargetConditions);
            ReadGenericParams(cd.m_StatementGenerics);
            cd.m_Doc = m_R.ReadSpan();
            ReadOptType(cd.m_ResolvedTarget);
            if (m_R.ReadBool())
            {
                cd.m_StatementRecord = static_cast<size_t>(m_R.ReadVarUint());
            }
            if (m_R.ReadBool())
            {
                cd.m_Owner = static_cast<size_t>(m_R.ReadVarUint());
            }
            cd.m_OwnerEnumeration = m_R.ReadBool();
            const uint8_t k_CdFlags = m_R.ReadU8();
            if (m_R.m_Failed || (static_cast<unsigned>(k_CdFlags) & ~3u) != 0u)
            {
                m_R.Fail();
                return;
            }
            cd.m_Poisoned = (k_CdFlags & 1u) != 0;
            if ((k_CdFlags & 2u) != 0)
            {
                cd.m_DelegateField = m_R.ReadString();
                cd.m_DelegateSpan = m_R.ReadSpan();
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 8);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_AssociatedDefinitions.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& ad = m.m_AssociatedDefinitions[i];
            ReadType(ad.m_Owner, false);
            ReadOptType(ad.m_Interface);
            ad.m_Name = m_R.ReadString();
            ReadType(ad.m_Type, false);
            ad.m_Span = m_R.ReadSpan();
            ReadTargetPreds(ad.m_TargetConditions);
            ReadOptType(ad.m_Resolved);
            ad.m_Statement = m_R.ReadBool();
            ad.m_Poisoned = m_R.ReadBool();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 4);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_ExplicitOwnerArgs.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& eo = m.m_ExplicitOwnerArgs[i];
            eo.m_Owner = m_R.ReadString();
            eo.m_Suggestion = m_R.ReadString();
            eo.m_Span = m_R.ReadSpan();
            const size_t k_Rn = m_R.Count(k_MaxVecItems, 1);
            if (m_R.m_Failed)
            {
                return;
            }
            eo.m_Respell.resize(k_Rn);
            for (size_t j = 0; j < k_Rn; ++j)
            {
                eo.m_Respell[j] = m_R.ReadString();
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        m.m_StaticAsserts.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            m.m_StaticAsserts[i].m_Expr = ReadOptExpr();
            m.m_StaticAsserts[i].m_Span = m_R.ReadSpan();
            ReadTargetPreds(m.m_StaticAsserts[i].m_TargetConditions);
        }
    }
}

} // namespace Agni::SnapshotInternal
