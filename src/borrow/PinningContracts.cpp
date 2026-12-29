#include "borrow/PinningInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni::Pinning::Detail
{

auto HasTaskFixedAnn(const std::vector<BuiltinAnnotation>& annotations) -> bool
{
    for (const auto& a : annotations)
    {
        if (a.m_Space == "task" && a.m_Name == "fixed")
        {
            return true;
        }
    }
    return false;
}

auto IsFixedStep(const Program& program, const std::unordered_set<const Structure*>& fixedStructs,
                 const std::unordered_set<const Enumeration*>& fixedEnums, const Type& t, size_t depth) -> bool
{
    if (depth > 128)
    {
        return false;
    }
    if (t.m_Traits && t.m_Traits->m_Fixed)
    {
        return true;
    }
    switch (t.m_Form)
    {
    case Type::Form::Named:
    {
        if (program.m_Structures)
        {
            if (const auto k_It = program.m_Structures->find(t.m_Name.Str());
                k_It != program.m_Structures->end() && k_It->second)
            {
                return fixedStructs.contains(k_It->second);
            }
        }
        if (program.m_Enumerations)
        {
            if (const auto k_It = program.m_Enumerations->find(t.m_Name.Str());
                k_It != program.m_Enumerations->end() && k_It->second)
            {
                return fixedEnums.contains(k_It->second);
            }
        }
        return false;
    }
    case Type::Form::Optional:
        return t.m_Element && IsFixedStep(program, fixedStructs, fixedEnums, *t.m_Element, depth + 1);
    case Type::Form::Array:
        if (t.m_Length == Type::k_Unsized || !t.m_Element)
        {
            return false;
        }
        return IsFixedStep(program, fixedStructs, fixedEnums, *t.m_Element, depth + 1);
    case Type::Form::Result:
        return (t.m_Element && IsFixedStep(program, fixedStructs, fixedEnums, *t.m_Element, depth + 1)) ||
               (t.m_Error && IsFixedStep(program, fixedStructs, fixedEnums, *t.m_Error, depth + 1));
    case Type::Form::Tuple:
        if (!t.m_Params)
        {
            return false;
        }
        return std::ranges::any_of(*t.m_Params,
                                   [&](const Type& elem)
                                   {
                                       return IsFixedStep(program, fixedStructs, fixedEnums, elem, depth + 1);
                                   });
    // Cut points: indirection, views, raw pointers, opaque generic params,
    // function pointers.
    case Type::Form::Owner:
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::Interface:
    case Type::Form::FnPointer:
    case Type::Form::Parameter:
        return false;
    }
    return false;
}

auto FindGenericParam(const Program& program, const Function* fn, std::string_view name) -> const GenericParam*
{
    if (!fn)
    {
        return nullptr;
    }
    for (const auto& g : fn->m_Generics)
    {
        if (g.m_Name == name)
        {
            return &g;
        }
    }
    const auto k_Dot = fn->m_Name.find('.');
    if (k_Dot != std::string::npos)
    {
        if (fn->m_Receiver && !fn->m_Parameters.empty())
        {
            const Type* recv = fn->m_Parameters[0].m_Type.m_Element ? fn->m_Parameters[0].m_Type.m_Element.get()
                                                                    : &fn->m_Parameters[0].m_Type;
            if (recv && recv->m_Form == Type::Form::Named)
            {
                const std::string k_Key = recv->m_Name.Str();
                if (program.m_Structures)
                {
                    if (const auto k_It = program.m_Structures->find(k_Key);
                        k_It != program.m_Structures->end() && k_It->second)
                    {
                        for (const auto& g : k_It->second->m_Generics)
                        {
                            if (g.m_Name == name)
                            {
                                return &g;
                            }
                        }
                    }
                }
                if (program.m_Enumerations)
                {
                    if (const auto k_It = program.m_Enumerations->find(k_Key);
                        k_It != program.m_Enumerations->end() && k_It->second)
                    {
                        for (const auto& g : k_It->second->m_Generics)
                        {
                            if (g.m_Name == name)
                            {
                                return &g;
                            }
                        }
                    }
                }
            }
        }
        const std::string k_ShortOwner = fn->m_Name.substr(0, k_Dot);
        for (const auto& u : program.m_Units)
        {
            if (!u)
            {
                continue;
            }
            const bool k_OwnsFn = std::ranges::any_of(u->m_Module.m_Functions,
                                                      [&](const Function& cand)
                                                      {
                                                          return &cand == fn;
                                                      });
            if (!k_OwnsFn)
            {
                continue;
            }
            for (const auto& st : u->m_Module.m_Structures)
            {
                if (st.m_Name == k_ShortOwner)
                {
                    for (const auto& g : st.m_Generics)
                    {
                        if (g.m_Name == name)
                        {
                            return &g;
                        }
                    }
                }
            }
            for (const auto& en : u->m_Module.m_Enumerations)
            {
                if (en.m_Name == k_ShortOwner)
                {
                    for (const auto& g : en.m_Generics)
                    {
                        if (g.m_Name == name)
                        {
                            return &g;
                        }
                    }
                }
            }
        }
    }
    return nullptr;
}

auto ContainsMaybeFixedParam(const Program& program, const FixedIndex& index, const Type& t, const Function* currentFn,
                             const std::vector<GenericParam>* declGenerics,
                             const std::unordered_map<std::string, Type>* subst,
                             std::unordered_set<const void*>& visiting, size_t depth, bool operationOnly) -> bool
{
    if (depth > 128)
    {
        return false;
    }
    switch (t.m_Form)
    {
    case Type::Form::Parameter:
    {
        const std::string k_Pname = t.m_Name.Str();
        if (k_Pname.ends_with(".Output"))
        {
            // Associated Operation.Output values are returned/moved out of
            // Poll::ready by value (e.g. Join/Join3/Select out_a replacement) and
            // never pinned inside the combinator.
            return false;
        }
        if (subst)
        {
            if (const auto k_Sit = subst->find(k_Pname); k_Sit != subst->end())
            {
                return IsFixedType(program, index, k_Sit->second) ||
                       ContainsMaybeFixedParam(program, index, k_Sit->second, currentFn, nullptr, nullptr, visiting,
                                               depth + 1, operationOnly);
            }
        }
        const GenericParam* param = nullptr;
        if (declGenerics)
        {
            for (const auto& g : *declGenerics)
            {
                if (g.m_Name == k_Pname)
                {
                    param = &g;
                    break;
                }
            }
        }
        if (!param && !declGenerics)
        {
            param = FindGenericParam(program, currentFn, k_Pname);
        }
        if (param && (param->m_CopyBound || param->m_PlainBound))
        {
            return false; // P5: Copy/Plain bound rules out any Fixed instantiation
        }
        if (operationOnly)
        {
            const Interface* opIface = program.LangInterface(LangItem::Operation);
            bool hasOp = false;
            if (param && opIface)
            {
                for (const auto& [k_UPtr, k_Iface] : param->m_Interfaces)
                {
                    (void)k_UPtr;
                    if (k_Iface == opIface)
                    {
                        hasOp = true;
                        break;
                    }
                }
            }
            return hasOp;
        }
        return true;
    }
    case Type::Form::Named:
    {
        if (program.m_Structures)
        {
            if (const auto k_It = program.m_Structures->find(t.m_Name.Str());
                k_It != program.m_Structures->end() && k_It->second)
            {
                const Structure* st = k_It->second;
                if (st->m_COpaque || !visiting.insert(st).second)
                {
                    return false;
                }
                std::unordered_map<std::string, Type> childSubst;
                const std::unordered_map<std::string, Type>* nextSubst = nullptr;
                const std::vector<GenericParam>* nextDeclGenerics = nullptr;
                if (t.m_Args && !t.m_Args->empty() && !st->m_Generics.empty() &&
                    t.m_Args->size() == st->m_Generics.size())
                {
                    for (size_t i = 0; i < st->m_Generics.size(); ++i)
                    {
                        childSubst.emplace(st->m_Generics[i].m_Name, (*t.m_Args)[i].m_Type);
                    }
                    nextSubst = &childSubst;
                    nextDeclGenerics = &st->m_Generics;
                }
                else if (!st->m_InstanceOf && !st->m_Generics.empty())
                {
                    nextDeclGenerics = &st->m_Generics;
                }
                const bool k_Hit = std::ranges::any_of(st->m_Fields,
                                                       [&](const Field& f)
                                                       {
                                                           return ContainsMaybeFixedParam(
                                                               program, index, f.m_Type, currentFn, nextDeclGenerics,
                                                               nextSubst, visiting, depth + 1, operationOnly);
                                                       });
                visiting.erase(st);
                return k_Hit;
            }
        }
        if (program.m_Enumerations)
        {
            if (const auto k_It = program.m_Enumerations->find(t.m_Name.Str());
                k_It != program.m_Enumerations->end() && k_It->second)
            {
                const Enumeration* en = k_It->second;
                if (!visiting.insert(en).second)
                {
                    return false;
                }
                std::unordered_map<std::string, Type> childSubst;
                const std::unordered_map<std::string, Type>* nextSubst = nullptr;
                const std::vector<GenericParam>* nextDeclGenerics = nullptr;
                if (t.m_Args && !t.m_Args->empty() && !en->m_Generics.empty() &&
                    t.m_Args->size() == en->m_Generics.size())
                {
                    for (size_t i = 0; i < en->m_Generics.size(); ++i)
                    {
                        childSubst.emplace(en->m_Generics[i].m_Name, (*t.m_Args)[i].m_Type);
                    }
                    nextSubst = &childSubst;
                    nextDeclGenerics = &en->m_Generics;
                }
                else if (!en->m_InstanceOf && !en->m_Generics.empty())
                {
                    nextDeclGenerics = &en->m_Generics;
                }
                bool hit = false;
                for (const auto& v : en->m_Variants)
                {
                    if (v.m_Inactive)
                    {
                        continue;
                    }
                    if (std::ranges::any_of(v.m_Fields,
                                            [&](const Field& f)
                                            {
                                                return ContainsMaybeFixedParam(program, index, f.m_Type, currentFn,
                                                                               nextDeclGenerics, nextSubst, visiting,
                                                                               depth + 1, operationOnly);
                                            }))
                    {
                        hit = true;
                        break;
                    }
                }
                visiting.erase(en);
                return hit;
            }
        }
        return false;
    }
    case Type::Form::Optional:
        return t.m_Element && ContainsMaybeFixedParam(program, index, *t.m_Element, currentFn, declGenerics, subst,
                                                      visiting, depth + 1, operationOnly);
    case Type::Form::Array:
        if (t.m_Length == Type::k_Unsized || !t.m_Element)
        {
            return false;
        }
        return ContainsMaybeFixedParam(program, index, *t.m_Element, currentFn, declGenerics, subst, visiting,
                                       depth + 1, operationOnly);
    case Type::Form::Result:
        return (t.m_Element && ContainsMaybeFixedParam(program, index, *t.m_Element, currentFn, declGenerics, subst,
                                                       visiting, depth + 1, operationOnly)) ||
               (t.m_Error && ContainsMaybeFixedParam(program, index, *t.m_Error, currentFn, declGenerics, subst,
                                                     visiting, depth + 1, operationOnly));
    case Type::Form::Tuple:
        if (!t.m_Params)
        {
            return false;
        }
        return std::ranges::any_of(*t.m_Params,
                                   [&](const Type& elem)
                                   {
                                       return ContainsMaybeFixedParam(program, index, elem, currentFn, declGenerics,
                                                                      subst, visiting, depth + 1, operationOnly);
                                   });
    case Type::Form::Owner:
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::Interface:
    case Type::Form::FnPointer:
        return false;
    }
    return false;
}

auto IsPinKindUnsafeForMove(PinKind kind) -> bool
{
    return kind != PinKind::NonFixed;
}

auto PlacesOverlap(const TrackedPlace& a, const TrackedPlace& b) -> bool
{
    if (a.m_Symbol < 0 || a.m_Symbol != b.m_Symbol)
    {
        return false;
    }
    const size_t k_N = std::min(a.m_Steps.size(), b.m_Steps.size());
    for (size_t i = 0; i < k_N; ++i)
    {
        if (a.m_Steps[i] != b.m_Steps[i])
        {
            return false;
        }
    }
    // An `own` heap dereference (`*b`) does not relocate when its owning stack
    // handle (`b`) moves.
    for (size_t i = k_N; i < a.m_Steps.size(); ++i)
    {
        if (a.m_Steps[i].m_Kind == PlaceStep::Kind::DerefOwn)
        {
            return false;
        }
    }
    for (size_t i = k_N; i < b.m_Steps.size(); ++i)
    {
        if (b.m_Steps[i].m_Kind == PlaceStep::Kind::DerefOwn)
        {
            return false;
        }
    }
    return true;
}

auto PlaceWithinOrEqual(const TrackedPlace& parent, const TrackedPlace& candidate) -> bool
{
    if (parent.m_Symbol < 0 || parent.m_Symbol != candidate.m_Symbol ||
        candidate.m_Steps.size() < parent.m_Steps.size())
    {
        return false;
    }
    for (size_t i = 0; i < parent.m_Steps.size(); ++i)
    {
        if (parent.m_Steps[i] != candidate.m_Steps[i])
        {
            return false;
        }
    }
    return true;
}

auto FlowState::OriginLess(const TrackedPlace& a, const TrackedPlace& b) -> bool
{
    if (a.m_Symbol != b.m_Symbol)
    {
        return a.m_Symbol < b.m_Symbol;
    }
    if (a.m_Steps.size() != b.m_Steps.size())
    {
        return a.m_Steps.size() < b.m_Steps.size();
    }
    for (size_t i = 0; i < a.m_Steps.size(); ++i)
    {
        if (a.m_Steps[i].m_Kind != b.m_Steps[i].m_Kind)
        {
            return static_cast<int>(a.m_Steps[i].m_Kind) < static_cast<int>(b.m_Steps[i].m_Kind);
        }
        if (a.m_Steps[i].m_Name != b.m_Steps[i].m_Name)
        {
            return a.m_Steps[i].m_Name < b.m_Steps[i].m_Name;
        }
    }
    return false;
}

auto FlowState::OriginListEq(const std::vector<TrackedPlace>& a, const std::vector<TrackedPlace>& b) -> bool
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].m_Symbol != b[i].m_Symbol || a[i].m_Steps != b[i].m_Steps)
        {
            return false;
        }
    }
    return true;
}

void FlowState::MergeOrigins(std::vector<TrackedPlace>& dst, const std::vector<TrackedPlace>& src)
{
    for (const auto& p : src)
    {
        const bool k_Dup = std::ranges::any_of(dst,
                                               [&](const TrackedPlace& ex)
                                               {
                                                   return ex.m_Symbol == p.m_Symbol && ex.m_Steps == p.m_Steps;
                                               });
        if (!k_Dup)
        {
            dst.push_back(p);
        }
    }
    std::sort(dst.begin(), dst.end(), OriginLess);
}

void FlowState::SetOrigins(int sym, const std::vector<TrackedPlace>& origins)
{
    if (origins.empty())
    {
        m_RefOrigins.erase(sym);
        return;
    }
    std::vector<TrackedPlace> deduped;
    MergeOrigins(deduped, origins);
    m_RefOrigins.insert_or_assign(sym, std::move(deduped));
}

auto FlowState::operator==(const FlowState& other) const -> bool
{
    if (m_UnsafeDepth != other.m_UnsafeDepth || m_PinnedPlaces.size() != other.m_PinnedPlaces.size() ||
        m_PinRefs.size() != other.m_PinRefs.size() || m_MustPinRefs.size() != other.m_MustPinRefs.size() ||
        m_RefOrigins.size() != other.m_RefOrigins.size())
    {
        return false;
    }
    for (const auto& [k_Sym, k_Info] : m_PinRefs)
    {
        if (!other.m_PinRefs.contains(k_Sym))
        {
            return false;
        }
        (void)k_Info;
    }
    for (const int k_Sym : m_MustPinRefs)
    {
        if (!other.m_MustPinRefs.contains(k_Sym))
        {
            return false;
        }
    }
    for (const auto& [k_Sym, k_Origs] : m_RefOrigins)
    {
        const auto k_It = other.m_RefOrigins.find(k_Sym);
        if (k_It == other.m_RefOrigins.end() || !OriginListEq(k_It->second, k_Origs))
        {
            return false;
        }
    }
    for (size_t i = 0; i < m_PinnedPlaces.size(); ++i)
    {
        if (m_PinnedPlaces[i].m_Symbol != other.m_PinnedPlaces[i].m_Symbol ||
            m_PinnedPlaces[i].m_Steps != other.m_PinnedPlaces[i].m_Steps)
        {
            return false;
        }
    }
    return true;
}

void FlowState::AddPinned(TrackedPlace p)
{
    for (const auto& existing : m_PinnedPlaces)
    {
        if (existing.m_Symbol == p.m_Symbol && existing.m_Steps == p.m_Steps)
        {
            return;
        }
    }
    m_PinnedPlaces.push_back(std::move(p));
}

void FlowState::JoinFrom(const FlowState& incoming)
{
    m_UnsafeDepth = std::min(m_UnsafeDepth, incoming.m_UnsafeDepth);
    for (const auto& p : incoming.m_PinnedPlaces)
    {
        AddPinned(p);
    }
    for (const auto& [k_Sym, k_Info] : incoming.m_PinRefs)
    {
        m_PinRefs.try_emplace(k_Sym, k_Info);
    }
    std::erase_if(m_MustPinRefs,
                  [&](int sym)
                  {
                      return !incoming.m_MustPinRefs.contains(sym);
                  });
    // Intersect tracked origin keys so an untracked path invalidates the ref's
    // origin; for keys tracked on all paths, unite origin targets so pinning
    // pins every possible target.
    for (auto it = m_RefOrigins.begin(); it != m_RefOrigins.end();)
    {
        const auto k_Inc = incoming.m_RefOrigins.find(it->first);
        if (k_Inc == incoming.m_RefOrigins.end())
        {
            it = m_RefOrigins.erase(it);
        }
        else
        {
            MergeOrigins(it->second, k_Inc->second);
            ++it;
        }
    }
}

auto FlowState::FindOverlap(const TrackedPlace& p) const -> const TrackedPlace*
{
    for (const auto& existing : m_PinnedPlaces)
    {
        if (PlacesOverlap(existing, p))
        {
            return &existing;
        }
    }
    return nullptr;
}

void FlowState::ClearPlace(const TrackedPlace& overwritten)
{
    if (std::ranges::any_of(overwritten.m_Steps,
                            [](const PlaceStep& s)
                            {
                                return s.m_Kind == PlaceStep::Kind::ArrayElem;
                            }))
    {
        // Writing to arr[i] leaves sibling elements arr[j] pinned.
        return;
    }
    std::erase_if(m_PinnedPlaces,
                  [&](const TrackedPlace& existing)
                  {
                      return PlaceWithinOrEqual(overwritten, existing);
                  });
}

void FlowState::EraseSymbol(int sym)
{
    if (sym < 0)
    {
        return;
    }
    std::erase_if(m_PinnedPlaces,
                  [&](const TrackedPlace& p)
                  {
                      return p.m_Symbol == sym;
                  });
    m_PinRefs.erase(sym);
    m_MustPinRefs.erase(sym);
    m_RefOrigins.erase(sym);
}

} // namespace Agni::Pinning::Detail
