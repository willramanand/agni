#include "partition/Instantiator.hpp"

#ifdef _MSVC_STL_VERSION
#include <yvals.h>
#endif

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "partition/ExpandingGenerics.hpp"
#include "partition/Partition.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni
{

// HX1.4 (L924 / L878): `Instantiator::Clone` copies Expr / Stmt fields by hand
// and `create` copies the generic's Function fields, so a new field silently
// drops from every instance (fresh_loan did: L1437). The sizes pin the field
// lists on the Windows x64 Debug MSVC STL build (the dev / gate host; other
// layouts skip the pin): a size change fails here, so the new field gets copied
// (or knowingly skipped) and the size updated.
#if defined(_MSVC_STL_VERSION) && defined(_WIN64) && _ITERATOR_DEBUG_LEVEL == 2
// Phase 9: hybrid 8-byte TypeName, 4-byte CompactString/InternedString,
// link_name/Stmt::name
// -> 4-byte InternedString, and E/S -> 8-byte AstPtr (Expr 672 -> 624, Stmt 368
// -> 312, Function 1512 -> 1496). Expr::m_NodeId (+8B, 16B-aligned -> 672) is
// intentionally NOT copied in Instantiator::Clone so every cloned Expr receives
// a fresh unique identity.
static_assert(sizeof(Expr) == 672, "Expr changed: copy the new field in Instantiator::Clone");
static_assert(sizeof(Stmt) == 312, "Stmt changed: copy the new field in Instantiator::Clone");
// H7.4 slice 2: inherited_target_features is checker-only (skipped). R9 s5:
// async_function / async_op / async_poll are set per instance by async_instance
// (async_body on its poll). P2 b4 slice 2: lazy_body / body_portable are
// skipped (a generic body is never lazy). D1106: package_only is checker-only
// visibility (skipped, like public_symbol). UA.1: user_annotations (+32 bytes)
// copied in create(). test_serial / test_tags (+32 bytes) are only on
// non-generic `test` declarations (skipped). GE.2: receiver_view_* +
// exported/inferred_receiver_view copied in create() (+128 bytes). LC2:
// builtin_slot belongs to the declaration. create() rejects bodiless builtins,
// so instances keep the unbound sentinel. reflect_slot is also
// declaration-only.
static_assert(sizeof(Function) == 1504, "Function changed: copy the new field in Instantiator::Create if "
                                        "the borrow "
                                        "check or lowering reads it on instances");
#endif
auto Instantiator::MutableProgram() const -> Program&
{
    if (!k_WritableProgram)
    {
        std::fputs("internal error: MutableProgram called during parallel replay\n", stderr);
        std::abort();
    }
    return *k_WritableProgram;
}

Instantiator::Instantiator(Program& program, Partition& result, InstanceCounters counters, Mode mode)
    : m_Program(program), k_WritableProgram(mode == Mode::ParallelReplay ? nullptr : &program), m_Result(result),
      m_Counters(counters),
      m_Expanding(mode == Mode::Instantiate ? ExpandingGenerics(program) : std::unordered_set<const Function*>{}),
      m_MemoReplay(mode != Mode::Instantiate)
{
    if (m_MemoReplay)
    {
        return;
    }
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        const auto k_RegisterFn = [&](const Function& f)
        {
            m_UnitOf.emplace(&f, u);
            m_UnitOfLink.emplace(f.m_LinkName, u);
            if (f.m_AsyncPoll)
            {
                // R9 step 4: an async fn's poll belongs to the fn's unit.
                m_HasGenericFrames = m_HasGenericFrames || !f.m_Generics.empty();
                m_UnitOf.emplace(f.m_AsyncPoll, u);
                m_UnitOfLink.emplace(f.m_AsyncPoll->m_LinkName, u);
            }
        };
        for (const auto& f : program.m_Units[u]->m_Module.m_Functions)
        {
            k_RegisterFn(f);
        }
        for (const auto& fp : program.m_Units[u]->m_Module.m_SynthesizedMethods)
        {
            k_RegisterFn(*fp);
        }
    }
}

Instantiator::~Instantiator()
{
    if (k_WritableProgram != nullptr)
    {
        FlushSpecStats();
    }
}

void Instantiator::MergeSpecStats(const Instantiator& other)
{
    m_Substitutions += other.m_Substitutions;
    m_SubCacheHits += other.m_SubCacheHits;
    for (const auto& [k_Id, k_Count] : other.m_TemplateFanOut)
    {
        m_TemplateFanOut[k_Id] += k_Count;
        m_FanOutDirty = true;
    }
}

void Instantiator::FlushSpecStats()
{
    m_Result.m_SpecStats.m_Substitutions += m_Substitutions;
    m_Result.m_SpecStats.m_SubstitutionCacheHits += m_SubCacheHits;
    m_Substitutions = 0;
    m_SubCacheHits = 0;
    if (m_FanOutDirty)
    {
        m_Result.m_SpecStats.RecordTemplateFanOut(m_TemplateFanOut);
        m_FanOutDirty = false;
    }
}

void Instantiator::SetHasGenericFrames(bool v)
{
    m_HasGenericFrames = v;
}

auto Instantiator::GetHasGenericFrames() const -> bool
{
    return m_HasGenericFrames;
}

auto Instantiator::Instantiate(const std::shared_ptr<const InstanceCall>& call, Span span, size_t spanUnit) -> size_t
{
    const size_t k_Index = Create({call, span, spanUnit, 1});
    while (!m_Pending.empty() && !Bailed())
    {
        auto [parent, request] = std::move(m_Pending.back());
        m_Pending.pop_back();
        const size_t k_Callee = Create(request);
        if (Bailed())
        {
            break;
        }
        m_Callees[parent].push_back(k_Callee);
    }
    return k_Index;
}

auto Instantiator::UnitDeclaring(const Function* f) const -> size_t
{
    return m_UnitOf.at(f);
}

auto Instantiator::MaybeUnitOf(const Function* f) const -> std::optional<size_t>
{
    if (const auto k_It = m_UnitOf.find(f); k_It != m_UnitOf.end())
    {
        return k_It->second;
    }
    return std::nullopt;
}

auto Instantiator::MaybeUnitOfLink(std::string_view link) const -> std::optional<size_t>
{
    if (const auto k_It = m_UnitOfLink.find(link); k_It != m_UnitOfLink.end())
    {
        return k_It->second;
    }
    return std::nullopt;
}

} // namespace Agni
