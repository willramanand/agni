#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "diagnostic_render.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
struct Program;
}

namespace Agni::BorrowInternal
{

enum class TaskEffect
{
    None,
    Create,
    Spawn,
    Run,
    Take
};

struct ReceiverViewLookup
{
    explicit ReceiverViewLookup(const Program& program);
    // Shared by this check's units and replays only. Source text is immutable
    // during the check, but a later editor revision may reuse a Source address.
    mutable std::mutex m_EditHashLock;
    mutable std::unordered_map<const Source*, std::string> m_EditHashes;
    auto EditHash(const Source& source) const -> std::string
    {
        const std::lock_guard k_Guard(m_EditHashLock);
        const auto [k_Entry, k_Inserted] = m_EditHashes.try_emplace(&source);
        if (k_Inserted)
        {
            k_Entry->second = sha256_hex(source.m_Text);
        }
        return k_Entry->second;
    }
    std::unordered_map<std::string_view, std::pair<size_t, const Function*>> m_ByLink;
    std::unordered_map<const Function*, size_t> m_UnitOf;
    // Resolved anew from the sealed types in the current program, including on
    // a snapshot hit. No caller or cached body supplies an effect flag.
    const Function* m_TaskNew = nullptr;
    const Function* m_TaskSpawn = nullptr;
    const Function* m_TaskRun = nullptr;
    const Function* m_TaskTake = nullptr;

    auto Callee(const Expr& call) const -> std::pair<size_t, const Function*>
    {
        if (call.m_InstanceCall && call.m_InstanceCall->m_Generic)
        {
            const auto* generic = call.m_InstanceCall->m_Generic;
            if (const auto k_U = m_UnitOf.find(generic); k_U != m_UnitOf.end())
            {
                return {k_U->second, generic};
            }
        }
        else if (!call.m_LinkName.Empty())
        {
            if (const auto k_Found = m_ByLink.find(call.m_LinkName); k_Found != m_ByLink.end())
            {
                return k_Found->second;
            }
        }
        return {SIZE_MAX, nullptr};
    }

    auto TaskEffect(const Expr& e) const -> TaskEffect
    {
        if (!m_TaskNew || !m_TaskSpawn || !m_TaskRun || !m_TaskTake || e.m_Kind != Expr::Kind::Call ||
            e.m_DynSlot != -1 || e.m_Args.empty())
        {
            return TaskEffect::None;
        }
        if (e.m_InstanceCall)
        {
            const auto* callee = e.m_InstanceCall->m_Generic;
            if (callee == m_TaskNew)
            {
                return TaskEffect::Create;
            }
            if (callee == m_TaskSpawn)
            {
                return TaskEffect::Spawn;
            }
            if (callee == m_TaskTake)
            {
                return TaskEffect::Take;
            }
        }
        else if (!e.m_LinkName.Empty() && e.m_LinkName == m_TaskRun->m_LinkName)
        {
            const auto k_Found = m_ByLink.find(e.m_LinkName);
            if (k_Found != m_ByLink.end() && k_Found->second.second == m_TaskRun)
            {
                return TaskEffect::Run;
            }
        }
        return TaskEffect::None;
    }
};

struct ResolvedCallReceiverView
{
    const ReceiverView* m_View = nullptr;
    const Function* m_Callee = nullptr;
    size_t m_CalleeUnit = SIZE_MAX;
    bool m_SamePackage = false;
};

auto ResolveCallReceiverView(const Program& program, const ReceiverViewLookup* receiverViews, size_t currentUnit,
                             const Expr& call) -> ResolvedCallReceiverView;
void InferReceiverViews(Program& program, const ReceiverViewLookup& lookup, const std::vector<size_t>& order,
                        size_t workers);

} // namespace Agni::BorrowInternal
