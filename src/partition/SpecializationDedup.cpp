#include "partition/SpecializationDedup.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- Thread-local active recursion stack.
thread_local std::vector<std::pair<const SpecializationDedup*, std::string>> g_ActiveSpecKeys;

auto IsActiveOnCurrentThread(const SpecializationDedup* self, std::string_view key) noexcept -> bool
{
    for (auto it = g_ActiveSpecKeys.rbegin(); it != g_ActiveSpecKeys.rend(); ++it)
    {
        if (it->first == self && it->second == key)
        {
            return true;
        }
    }
    return false;
}

void PopActiveKey(const SpecializationDedup* self, std::string_view key) noexcept
{
    for (size_t i = g_ActiveSpecKeys.size(); i > 0; --i)
    {
        const auto& entry = g_ActiveSpecKeys[i - 1];
        if (entry.first == self && entry.second == key)
        {
            g_ActiveSpecKeys.erase(g_ActiveSpecKeys.begin() + static_cast<std::ptrdiff_t>(i - 1));
            return;
        }
    }
}
} // namespace

auto SpecializationDedup::Claim(std::string_view key) -> SpecClaimResult
{
    if (IsActiveOnCurrentThread(this, key))
    {
        const std::scoped_lock k_Lock(m_RegistryMu);
        ++m_Cycles;
        return SpecClaimResult{SpecClaimStatus::CycleDetected, 0};
    }

    std::shared_ptr<Slot> slot;
    {
        const std::scoped_lock k_Lock(m_RegistryMu);
        const std::string k_Key(key);
        const auto k_It = m_Slots.find(k_Key);
        if (k_It == m_Slots.end())
        {
            auto created = std::make_shared<Slot>();
            m_Slots.emplace(k_Key, std::move(created));
            g_ActiveSpecKeys.emplace_back(this, k_Key);
            return SpecClaimResult{SpecClaimStatus::ComputeOwner, 0};
        }
        slot = k_It->second;
    }

    SlotState state = SlotState::InProgress;
    size_t index = 0;
    {
        std::unique_lock<std::mutex> slotLock(slot->m_Mu);
        slot->m_Cv.wait(slotLock,
                        [&]
                        {
                            return slot->m_State != SlotState::InProgress;
                        });
        state = slot->m_State;
        index = slot->m_Index;
    }

    switch (state)
    {
    case SlotState::Ready:
    {
        const std::scoped_lock k_Lock(m_RegistryMu);
        ++m_DedupHits;
        return SpecClaimResult{SpecClaimStatus::ReusedReady, index};
    }
    case SlotState::Failed:
        return SpecClaimResult{SpecClaimStatus::Failed, 0};
    case SlotState::InProgress:
        return SpecClaimResult{SpecClaimStatus::Failed, 0};
    }
    return SpecClaimResult{SpecClaimStatus::Failed, 0};
}

void SpecializationDedup::FinishSuccess(std::string_view key, size_t index)
{
    PopActiveKey(this, key);
    std::shared_ptr<Slot> slot;
    {
        const std::scoped_lock k_Lock(m_RegistryMu);
        const auto k_It = m_Slots.find(std::string(key));
        if (k_It == m_Slots.end())
        {
            return;
        }
        slot = k_It->second;
        const std::scoped_lock k_SlotLock(slot->m_Mu);
        if (slot->m_State == SlotState::InProgress)
        {
            slot->m_State = SlotState::Ready;
            slot->m_Index = index;
            ++m_Completed;
        }
    }
    slot->m_Cv.notify_all();
}

void SpecializationDedup::FinishFailure(std::string_view key)
{
    PopActiveKey(this, key);
    std::shared_ptr<Slot> slot;
    {
        const std::scoped_lock k_Lock(m_RegistryMu);
        const auto k_It = m_Slots.find(std::string(key));
        if (k_It == m_Slots.end())
        {
            return;
        }
        slot = k_It->second;
        const std::scoped_lock k_SlotLock(slot->m_Mu);
        if (slot->m_State == SlotState::InProgress)
        {
            slot->m_State = SlotState::Failed;
            slot->m_Index = 0;
            ++m_Failures;
        }
    }
    slot->m_Cv.notify_all();
}

void SpecializationDedup::Clear()
{
    const std::scoped_lock k_Lock(m_RegistryMu);
    m_Slots.clear();
    m_DedupHits = 0;
    m_Cycles = 0;
    m_Failures = 0;
    m_Completed = 0;
}

auto SpecializationDedup::DedupHitCount() const noexcept -> uint64_t
{
    const std::scoped_lock k_Lock(m_RegistryMu);
    return m_DedupHits;
}

auto SpecializationDedup::CycleCount() const noexcept -> uint64_t
{
    const std::scoped_lock k_Lock(m_RegistryMu);
    return m_Cycles;
}

auto SpecializationDedup::FailureCount() const noexcept -> uint64_t
{
    const std::scoped_lock k_Lock(m_RegistryMu);
    return m_Failures;
}

auto SpecializationDedup::UniqueCompletedCount() const noexcept -> uint64_t
{
    const std::scoped_lock k_Lock(m_RegistryMu);
    return m_Completed;
}

} // namespace Agni
