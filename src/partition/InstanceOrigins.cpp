#include "partition/InstanceOrigins.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/StringHash.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/InstanceWalk.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"

namespace Agni
{

namespace
{
// A single placement borrows the program and instance graph while building
// indexes for symbols and memoizing nominal type queries.
class OriginIndex
{
public:
    OriginIndex(const Program& program, const Instantiator& instantiator, const Partition& result);
    auto IsStandardInstance(size_t i, std::vector<size_t>& edges) -> bool;

private:
    [[nodiscard]]
    auto IsStandardUnit(size_t u) const -> bool
    {
        return u != 0 && u < m_Program.m_Units.size() && m_Program.m_Units[u]->m_ShippedStd;
    }
    auto IsStandardType(const Type& t) -> bool;
    auto IsStandardNominal(const Type& t) -> bool;
    auto IsStandardCall(const InstanceCall& call) -> bool;
    auto IsStandardNode(const Stmt& stmt, std::vector<size_t>&) -> bool;
    auto IsStandardNode(const Expr& e, std::vector<size_t>& edges) -> bool;
    enum class SymbolKind
    {
        Link,
        VtableSlot
    };
    auto IsStandardSymbol(std::string_view name, std::vector<size_t>& edges, SymbolKind kind) const -> bool;
    const Program& m_Program;
    const Instantiator& m_Instantiator;
    const Partition& m_Result;
    std::unordered_set<const Structure*> m_StdStructs;
    std::unordered_set<const Enumeration*> m_StdEnums;
    std::unordered_set<const Interface*> m_StdIfaces;
    std::unordered_set<std::string, StringHash, std::equal_to<>> m_StdIfaceNames;
    std::unordered_map<std::string_view, size_t> m_ConstUnits;
    std::unordered_map<std::string_view, size_t> m_StaticUnits;
    std::unordered_map<std::string_view, size_t> m_ForeignGlobalUnits;
    std::unordered_map<std::string_view, size_t> m_InstanceByLink;

    enum class TypeOrigin : uint8_t
    {
        Visiting,
        User,
        Standard
    };
    std::unordered_map<std::string, TypeOrigin, StringHash, std::equal_to<>> m_TypeMemo;
};

OriginIndex::OriginIndex(const Program& program, const Instantiator& instantiator, const Partition& result)
    : m_Program(program), m_Instantiator(instantiator), m_Result(result)
{
    const size_t k_Count = m_Result.m_Instances.size();
    m_InstanceByLink.reserve(k_Count);
    for (size_t i = 0; i < k_Count; ++i)
    {
        m_InstanceByLink.emplace(m_Result.m_Instances[i]->m_LinkName, i);
    }
    for (size_t u = 0; u < m_Program.m_Units.size(); ++u)
    {
        const auto& mod = m_Program.m_Units[u]->m_Module;
        if (IsStandardUnit(u))
        {
            for (const auto& s : mod.m_Structures)
            {
                m_StdStructs.insert(&s);
            }
            for (const auto& en : mod.m_Enumerations)
            {
                m_StdEnums.insert(&en);
            }
            for (const auto& iface : mod.m_Interfaces)
            {
                m_StdIfaces.insert(&iface);
                m_StdIfaceNames.insert(iface.m_ModuleName.empty() ? iface.m_Name
                                                                  : iface.m_ModuleName + "." + iface.m_Name);
            }
        }
        for (const auto& c : mod.m_Constants)
        {
            m_ConstUnits.emplace(c.m_LinkName, u);
        }
        for (const auto& g : mod.m_Globals)
        {
            if (g.m_IsStatic)
            {
                m_StaticUnits.emplace(g.m_LinkName, u);
            }
            if (g.m_CExtern)
            {
                m_ForeignGlobalUnits.emplace(g.m_LinkName.empty() ? g.m_Name : g.m_LinkName, u);
            }
        }
    }
}

auto OriginIndex::IsStandardType(const Type& t) -> bool
{
    if (t.m_Form == Type::Form::Parameter)
    {
        return false;
    }
    if (t.m_Element && !IsStandardType(*t.m_Element))
    {
        return false;
    }
    if (t.m_Error && !IsStandardType(*t.m_Error))
    {
        return false;
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            if (!IsStandardType(p))
            {
                return false;
            }
        }
    }
    if (t.m_Args)
    {
        for (const auto& a : *t.m_Args)
        {
            if (!a.m_Value && !IsStandardType(a.m_Type))
            {
                return false;
            }
        }
    }
    if (t.m_Form == Type::Form::Interface)
    {
        if (t.FnInterface())
        {
            // `Fn` / `FnMut` / `FnOnce` — element and params were already checked
            // above.
            return true;
        }
        return m_StdIfaceNames.contains(t.m_Name.Str());
    }
    if (t.m_Form != Type::Form::Named)
    {
        return true;
    }
    const std::string_view k_Name = t.m_Name.Str();
    if (k_Name == "void" || k_Name == "bool" || k_Name == "char" || k_Name == "never" || k_Name == "f16" ||
        k_Name == "bf16" || k_Name == "f32" || k_Name == "f64" || t.Bits() != 0 || t.Simd())
    {
        return true;
    }

    // A recursive query may rehash the map. References to entries stay valid.
    if (const auto k_It = m_TypeMemo.find(k_Name); k_It != m_TypeMemo.end())
    {
        return k_It->second != TypeOrigin::User;
    }
    TypeOrigin& state = m_TypeMemo.emplace(std::string(k_Name), TypeOrigin::Visiting).first->second;
    const bool k_Ok = IsStandardNominal(t);
    state = k_Ok ? TypeOrigin::Standard : TypeOrigin::User;
    return k_Ok;
}

auto OriginIndex::IsStandardNominal(const Type& t) -> bool
{
    bool ok = false;
    if (m_Program.m_Structures)
    {
        if (const auto k_SIt = m_Program.m_Structures->find(t.m_Name.Str()); k_SIt != m_Program.m_Structures->end())
        {
            const Structure* s = k_SIt->second;
            ok = !s->m_Poisoned && !s->m_Placeholder;
            if (ok)
            {
                if (s->m_Tuple)
                {
                    // Structural tuple: pure iff every field is pure.
                }
                else if (s->m_Closure != nullptr)
                {
                    const auto k_U = m_Instantiator.MaybeUnitOf(s->m_Closure);
                    ok = k_U && IsStandardUnit(*k_U);
                }
                else if (s->m_InstanceOf != nullptr)
                {
                    ok = m_StdStructs.contains(s->m_InstanceOf);
                    for (const auto& arg : s->m_InstanceArgs)
                    {
                        if (!ok)
                        {
                            break;
                        }
                        ok = IsStandardType(arg);
                    }
                }
                else if (s->m_AsyncFn != nullptr)
                {
                    ok = s->m_GenericUnit != nullptr && s->m_GenericUnit->m_ShippedStd && !m_Program.m_Units.empty() &&
                         s->m_GenericUnit != m_Program.m_Units[0].get();
                }
                else
                {
                    ok = m_StdStructs.contains(s);
                }
            }
            if (ok && s->m_Destructor)
            {
                const auto k_U = m_Instantiator.MaybeUnitOf(s->m_Destructor);
                ok = k_U && IsStandardUnit(*k_U);
            }
            if (ok)
            {
                for (const auto& field : s->m_Fields)
                {
                    if (!IsStandardType(field.m_Type))
                    {
                        ok = false;
                        break;
                    }
                }
            }
            return ok;
        }
    }
    if (m_Program.m_Enumerations)
    {
        if (const auto k_EIt = m_Program.m_Enumerations->find(t.m_Name.Str()); k_EIt != m_Program.m_Enumerations->end())
        {
            const Enumeration* en = k_EIt->second;
            ok = !en->m_Poisoned && !en->m_Placeholder;
            if (ok)
            {
                if (en->m_InstanceOf != nullptr)
                {
                    ok = m_StdEnums.contains(en->m_InstanceOf);
                    for (const auto& arg : en->m_InstanceArgs)
                    {
                        if (!ok)
                        {
                            break;
                        }
                        ok = IsStandardType(arg);
                    }
                }
                else if (en->m_ModuleName.empty())
                {
                    // Structural Result shape: pure iff every payload is pure.
                }
                else
                {
                    ok = m_StdEnums.contains(en);
                }
            }
            if (ok && en->m_ReprType)
            {
                ok = IsStandardType(*en->m_ReprType);
            }
            if (ok && en->m_Destructor)
            {
                const auto k_U = m_Instantiator.MaybeUnitOf(en->m_Destructor);
                ok = k_U && IsStandardUnit(*k_U);
            }
            if (ok)
            {
                for (const auto& variant : en->m_Variants)
                {
                    for (const auto& field : variant.m_Fields)
                    {
                        if (!IsStandardType(field.m_Type))
                        {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok)
                    {
                        break;
                    }
                }
            }
            return ok;
        }
    }

    return m_StdIfaceNames.contains(t.m_Name.Str());
}

auto OriginIndex::IsStandardCall(const InstanceCall& call) -> bool
{
    if (!call.m_Generic)
    {
        return true;
    }
    const auto k_U = m_Instantiator.MaybeUnitOf(call.m_Generic);
    if (!k_U || !IsStandardUnit(*k_U))
    {
        return false;
    }
    for (const auto& arg : call.m_Args)
    {
        if (!IsStandardType(arg))
        {
            return false;
        }
    }
    return true;
}

auto OriginIndex::IsStandardSymbol(std::string_view name, std::vector<size_t>& edges, SymbolKind kind) const -> bool
{
    if (name.empty())
    {
        return true;
    }
    if (const auto k_Unit = m_Instantiator.MaybeUnitOfLink(name))
    {
        return IsStandardUnit(*k_Unit);
    }
    if (const auto k_It = m_InstanceByLink.find(name); k_It != m_InstanceByLink.end())
    {
        edges.push_back(k_It->second);
        return true;
    }
    // A vtable slot must name a known function or instance.
    if (kind == SymbolKind::VtableSlot)
    {
        return false;
    }
    for (const auto* symbols : {&m_ConstUnits, &m_StaticUnits, &m_ForeignGlobalUnits})
    {
        if (const auto k_It = symbols->find(name); k_It != symbols->end())
        {
            return IsStandardUnit(k_It->second);
        }
    }
    return name.starts_with("crux_rt_") || name.starts_with("crux_math_") || name.starts_with("crux_cpu_") ||
           name.starts_with("crux_try_") || name == "crux_panic" || name == "crux_allocate" ||
           name == "crux_deallocate" || name == "crux_note_drop";
}

auto OriginIndex::IsStandardNode(const Stmt& stmt, std::vector<size_t>&) -> bool
{
    return IsStandardType(stmt.m_Type) && (!stmt.m_Annotation || IsStandardType(*stmt.m_Annotation)) &&
           (!stmt.m_Destructure || IsStandardType(stmt.m_Destructure->m_Type));
}

auto OriginIndex::IsStandardNode(const Expr& e, std::vector<size_t>& edges) -> bool
{
    if (!IsStandardType(e.m_Type))
    {
        return false;
    }
    if ((e.m_Kind == Expr::Kind::Cast || e.m_Kind == Expr::Kind::PointerMethod) &&
        (e.m_CastType->m_Form != Type::Form::Named || !e.m_CastType->m_Name.Empty()) && !IsStandardType(e.m_CastType))
    {
        return false;
    }
    if (e.m_DynInterface && !m_StdIfaces.contains(e.m_DynInterface))
    {
        return false;
    }
    if (e.m_InstanceCall && !IsStandardCall(*e.m_InstanceCall))
    {
        return false;
    }
    if (e.m_DynSlotCalls)
    {
        for (const auto& call : *e.m_DynSlotCalls)
        {
            if (call && !IsStandardCall(*call))
            {
                return false;
            }
        }
    }
    // Interface casts carry a vtable name. Check the slot symbols instead.
    if (e.m_Kind == Expr::Kind::Cast && (e.m_DynInterface != nullptr || e.m_LinkName.StartsWith("crux_vt$")))
    {
        for (const auto& slot : e.m_FieldNames)
        {
            if (!IsStandardSymbol(slot, edges, SymbolKind::VtableSlot))
            {
                return false;
            }
        }
        return true;
    }
    // These pointer methods carry payload text in link_name.
    if (e.m_Kind == Expr::Kind::PointerMethod &&
        (e.m_Text == "assert" || e.m_Text.starts_with("atomic.") || e.m_Text == "caller_location"))
    {
        return true;
    }
    return IsStandardSymbol(e.m_LinkName, edges, SymbolKind::Link);
}

auto OriginIndex::IsStandardInstance(size_t i, std::vector<size_t>& edges) -> bool
{
    if (!IsStandardUnit(m_Result.m_InstanceUnits[i]) || i >= m_Instantiator.m_Templates.size() ||
        !m_Instantiator.m_Templates[i])
    {
        return false;
    }

    for (const size_t k_Unit : m_Instantiator.m_CalleeUnits[i])
    {
        if (!IsStandardUnit(k_Unit))
        {
            return false;
        }
    }
    if (i < m_Instantiator.m_ArgsOf.size())
    {
        for (const auto& arg : m_Instantiator.m_ArgsOf[i])
        {
            if (!IsStandardType(arg))
            {
                return false;
            }
        }
    }
    const Function& f = *m_Result.m_Instances[i];
    if (!IsStandardType(f.m_Result))
    {
        return false;
    }
    for (const auto& param : f.m_Parameters)
    {
        if (!IsStandardType(param.m_Type))
        {
            return false;
        }
    }
    if (f.m_AsyncOp && !IsStandardType(f.m_AsyncOp->m_Type))
    {
        return false;
    }
    bool ok = true;
    if (f.m_Body)
    {
        auto visit = [&](const auto& node)
        {
            ok = ok && IsStandardNode(node, edges);
        };
        WalkStmt(*f.m_Body, visit);
    }
    return ok;
}
} // namespace

auto ClassifyStandardInstances(const Program& program, const Instantiator& instantiator, const Partition& result)
    -> std::vector<bool>
{
    const size_t k_Count = result.m_Instances.size();
    std::vector<bool> pure(k_Count, false);
    if (k_Count == 0)
    {
        return pure;
    }
    bool anyStdUnit = false;
    for (size_t u = 1; u < program.m_Units.size(); ++u)
    {
        if (program.m_Units[u]->m_ShippedStd)
        {
            anyStdUnit = true;
            break;
        }
    }
    if (!anyStdUnit)
    {
        return pure;
    }

    OriginIndex index(program, instantiator, result);
    std::vector<std::vector<size_t>> extraEdges(k_Count);
    for (size_t i = 0; i < k_Count; ++i)
    {
        pure[i] = index.IsStandardInstance(i, extraEdges[i]);
    }

    // Propagate non-std taint transitively across instance call edges until fixed
    // point.
    for (bool changed = true; changed;)
    {
        changed = false;
        for (size_t i = 0; i < k_Count; ++i)
        {
            if (!pure[i])
            {
                continue;
            }
            for (const size_t k_Callee : instantiator.m_Callees[i])
            {
                if (k_Callee >= k_Count || !pure[k_Callee])
                {
                    pure[i] = false;
                    changed = true;
                    break;
                }
            }
            if (!pure[i])
            {
                continue;
            }
            for (const size_t k_Callee : extraEdges[i])
            {
                if (k_Callee >= k_Count || !pure[k_Callee])
                {
                    pure[i] = false;
                    changed = true;
                    break;
                }
            }
        }
    }
    return pure;
}

} // namespace Agni
