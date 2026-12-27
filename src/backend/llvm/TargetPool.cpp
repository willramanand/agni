#include "backend/llvm/TargetPool.hpp"

#include <llvm-c/Transforms/PassBuilder.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Optimization.hpp"
#include "NativeTools.hpp"

namespace Agni
{

namespace LlvmInternal
{
namespace
{
void DisposeMachine(const LlvmApi& api, PooledMachine machine)
{
    if (machine.m_DataLayout)
    {
        api.m_LlvmDisposeTargetData(machine.m_DataLayout);
    }
    if (machine.m_Tm)
    {
        api.m_LlvmDisposeTargetMachine(machine.m_Tm);
    }
}
struct TargetMachinePool
{
    std::mutex m_Mu;
    std::unordered_map<std::string, std::vector<PooledMachine>> m_Buckets;
    std::array<std::vector<LLVMPassBuilderOptionsRef>, 16> m_PassOptions;
    size_t m_Total = 0;
    size_t m_TotalPassOpts = 0;
    static constexpr size_t k_MaxPerKey = 32;
    static constexpr size_t k_MaxTotal = 128;
    // Phase 8B: bound non-daemon CLI exit teardown to at most 16 pooled
    // machines/options while keeping the full 32/128 multi-target capacity in the
    // resident daemon.
    static constexpr size_t k_CliMaxTotal = 16;

    static auto EffectivePerKey(bool resident) noexcept -> size_t
    {
        return resident ? k_MaxPerKey : k_CliMaxTotal;
    }
    static auto EffectiveTotal(bool resident) noexcept -> size_t
    {
        return resident ? k_MaxTotal : k_CliMaxTotal;
    }

    static auto PassOptsKey(const OptRecipe& recipe) noexcept -> size_t
    {
        return (static_cast<size_t>(recipe.m_LoopVectorize) << 3U) |
               (static_cast<size_t>(recipe.m_SlpVectorize) << 2U) | (static_cast<size_t>(recipe.m_Interleave) << 1U) |
               static_cast<size_t>(recipe.m_Unroll);
    }

    auto Acquire(const std::string& key) -> PooledMachine
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        const auto k_It = m_Buckets.find(key);
        if (k_It == m_Buckets.end() || k_It->second.empty())
        {
            return {};
        }
        PooledMachine pm = k_It->second.back();
        k_It->second.pop_back();
        --m_Total;
        return pm;
    }
    void Release(const LlvmApi& llvm, const std::string& key, PooledMachine pm, bool resident)
    {
        if (!pm.m_Tm)
        {
            return;
        }
        {
            const std::lock_guard<std::mutex> k_Lock(m_Mu);
            if (m_Total < EffectiveTotal(resident))
            {
                auto& vec = m_Buckets[key];
                if (vec.size() < EffectivePerKey(resident))
                {
                    vec.push_back(pm);
                    ++m_Total;
                    return;
                }
            }
        }
        DisposeMachine(llvm, pm);
    }
    auto AcquirePassOptions(const OptRecipe& recipe) -> LLVMPassBuilderOptionsRef
    {
        const size_t k_K = PassOptsKey(recipe);
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        auto& vec = m_PassOptions[k_K];
        if (vec.empty())
        {
            return nullptr;
        }
        LLVMPassBuilderOptionsRef opts = vec.back();
        vec.pop_back();
        --m_TotalPassOpts;
        return opts;
    }
    void ReleasePassOptions(const LlvmApi& llvm, const OptRecipe& recipe, LLVMPassBuilderOptionsRef opts, bool resident)
    {
        if (!opts)
        {
            return;
        }
        const size_t k_K = PassOptsKey(recipe);
        {
            const std::lock_guard<std::mutex> k_Lock(m_Mu);
            auto& vec = m_PassOptions[k_K];
            if (vec.size() < EffectivePerKey(resident) && m_TotalPassOpts < EffectiveTotal(resident))
            {
                vec.push_back(opts);
                ++m_TotalPassOpts;
                return;
            }
        }
        llvm.m_LlvmDisposePassBuilderOptions(opts);
    }
    // Detach entries under the lock without allocating. Dispose outside the
    // lock so concurrent emitters can immediately start refilling the pool.
    void Evict()
    {
        decltype(m_Buckets) doomed;
        decltype(m_PassOptions) doomedOpts;
        {
            const std::lock_guard<std::mutex> k_Lock(m_Mu);
            if (m_Buckets.empty() && m_TotalPassOpts == 0)
            {
                return;
            }
            doomed.swap(m_Buckets);
            doomedOpts.swap(m_PassOptions);
            m_Total = 0;
            m_TotalPassOpts = 0;
        }
        if (NativeTools::IsLlvmMapped())
        {
            if (const auto k_Llvm = TryGetLlvmApi())
            {
                for (const auto& bucket : doomed)
                {
                    for (const auto& pm : bucket.second)
                    {
                        DisposeMachine(**k_Llvm, pm);
                    }
                }
                for (const auto& bucket : doomedOpts)
                {
                    for (auto* opts : bucket)
                    {
                        (*k_Llvm)->m_LlvmDisposePassBuilderOptions(opts);
                    }
                }
            }
        }
    }
    auto Stats() -> TargetPoolStats
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        const auto k_Machines = static_cast<uint64_t>(m_Total);
        const auto k_PassOpts = static_cast<uint64_t>(m_TotalPassOpts);
        return {k_Machines + k_PassOpts, k_Machines * (uint64_t{2} << 20U) + k_PassOpts * uint64_t{4096}};
    }
    ~TargetMachinePool()
    {
        Evict();
    }
};

auto Pool() -> TargetMachinePool&
{
    static TargetMachinePool pool;
    return pool;
}

struct RetentionState
{
    std::mutex m_Mu;
    std::unordered_set<const MachineLease*> m_BlockedMachines;
};

auto BlockedMachines() -> RetentionState&
{
    static RetentionState state;
    return state;
}

auto DisallowRetentionDepth() noexcept -> uint32_t&
{
    thread_local uint32_t depth = 0;
    return depth;
}
} // namespace
MachineLease::MachineLease(const LlvmApi& llvm, const std::string& identity, LlvmPoolPolicy policy)
    : m_Api(llvm), m_Key(identity), m_Resident(policy.m_Resident),
      m_Pm(policy.m_AllowRetention ? Pool().Acquire(m_Key) : PooledMachine{})
{
    if (!policy.m_AllowRetention)
    {
        const std::lock_guard<std::mutex> k_Lock(BlockedMachines().m_Mu);
        BlockedMachines().m_BlockedMachines.insert(this);
        ++DisallowRetentionDepth();
    }
    if (m_Pm.m_Tm && m_Resident && policy.m_NoteReuse)
    {
        policy.m_NoteReuse();
    }
}

MachineLease::~MachineLease()
{
    bool blocked = false;
    if (DisallowRetentionDepth() > 0)
    {
        const std::lock_guard<std::mutex> k_Lock(BlockedMachines().m_Mu);
        blocked = BlockedMachines().m_BlockedMachines.erase(this) > 0;
        if (blocked)
        {
            --DisallowRetentionDepth();
        }
    }
    if (!m_Pm.m_Tm)
    {
        return;
    }
    if (m_Reusable && !blocked)
    {
        Pool().Release(m_Api, m_Key, m_Pm, m_Resident);
        return;
    }
    DisposeMachine(m_Api, m_Pm);
}

PassOptionsLease::PassOptionsLease(const LlvmApi& llvm, const OptRecipe& options, bool isResident)
    : m_Api(llvm), m_Recipe(options), m_Resident(isResident),
      m_Handle(DisallowRetentionDepth() == 0 ? Pool().AcquirePassOptions(m_Recipe) : nullptr)
{
    if (!m_Handle)
    {
        m_Handle = m_Api.m_LlvmCreatePassBuilderOptions();
        m_Api.m_LlvmPassBuilderOptionsSetLoopVectorization(m_Handle, m_Recipe.m_LoopVectorize);
        m_Api.m_LlvmPassBuilderOptionsSetSlpVectorization(m_Handle, m_Recipe.m_SlpVectorize);
        m_Api.m_LlvmPassBuilderOptionsSetLoopInterleaving(m_Handle, m_Recipe.m_Interleave);
        m_Api.m_LlvmPassBuilderOptionsSetLoopUnrolling(m_Handle, m_Recipe.m_Unroll);
    }
}

PassOptionsLease::~PassOptionsLease()
{
    if (m_Handle)
    {
        if (DisallowRetentionDepth() > 0)
        {
            m_Api.m_LlvmDisposePassBuilderOptions(m_Handle);
            return;
        }
        Pool().ReleasePassOptions(m_Api, m_Recipe, m_Handle, m_Resident);
    }
}
} // namespace LlvmInternal

void EvictTargetMachinePool()
{
    LlvmInternal::Pool().Evict();
}

auto GetTargetMachinePoolStats() -> TargetPoolStats
{
    return LlvmInternal::Pool().Stats();
}

} // namespace Agni
