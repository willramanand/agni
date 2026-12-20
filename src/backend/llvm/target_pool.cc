#include "backend/llvm/target_pool.h"

#include <llvm-c/Transforms/PassBuilder.h>

#include <array>
#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "backend/llvm/emit.h"
#include "backend/llvm/llvm_api.h"
#include "backend/llvm/optimization.h"
#include "native_tools.hpp"

namespace crux {

namespace llvm_internal {
namespace {
void DisposeMachine(const LlvmApi& api, PooledMachine machine) {
  if (machine.data_layout) {
    api.LLVMDisposeTargetData(machine.data_layout);
  }
  if (machine.tm) {
    api.LLVMDisposeTargetMachine(machine.tm);
  }
}
struct TargetMachinePool {
  std::mutex mu;
  std::unordered_map<std::string, std::vector<PooledMachine>> buckets;
  std::array<std::vector<LLVMPassBuilderOptionsRef>, 16> pass_options;
  size_t total = 0;
  size_t total_pass_opts = 0;
  static constexpr size_t kMaxPerKey = 32;
  static constexpr size_t kMaxTotal = 128;
  // Phase 8B: bound non-daemon CLI exit teardown to at most 16 pooled
  // machines/options while keeping the full 32/128 multi-target capacity in the
  // resident daemon.
  static constexpr size_t kCliMaxTotal = 16;

  static size_t EffectivePerKey(bool resident) noexcept {
    return resident ? kMaxPerKey : kCliMaxTotal;
  }
  static size_t EffectiveTotal(bool resident) noexcept {
    return resident ? kMaxTotal : kCliMaxTotal;
  }

  static size_t PassOptsKey(const OptRecipe& recipe) noexcept {
    return (static_cast<size_t>(recipe.loop_vectorize) << 3U) |
           (static_cast<size_t>(recipe.slp_vectorize) << 2U) |
           (static_cast<size_t>(recipe.interleave) << 1U) |
           static_cast<size_t>(recipe.unroll);
  }

  PooledMachine Acquire(const std::string& key) {
    const std::lock_guard<std::mutex> lock(mu);
    auto it = buckets.find(key);
    if (it == buckets.end() || it->second.empty()) {
      return {};
    }
    PooledMachine pm = it->second.back();
    it->second.pop_back();
    --total;
    return pm;
  }
  void Release(const LlvmApi& llvm, const std::string& key, PooledMachine pm,
               bool resident) {
    if (!pm.tm) {
      return;
    }
    {
      const std::lock_guard<std::mutex> lock(mu);
      if (total < EffectiveTotal(resident)) {
        auto& vec = buckets[key];
        if (vec.size() < EffectivePerKey(resident)) {
          vec.push_back(pm);
          ++total;
          return;
        }
      }
    }
    DisposeMachine(llvm, pm);
  }
  LLVMPassBuilderOptionsRef AcquirePassOptions(const OptRecipe& recipe) {
    const size_t k = PassOptsKey(recipe);
    const std::lock_guard<std::mutex> lock(mu);
    auto& vec = pass_options[k];
    if (vec.empty()) {
      return nullptr;
    }
    LLVMPassBuilderOptionsRef opts = vec.back();
    vec.pop_back();
    --total_pass_opts;
    return opts;
  }
  void ReleasePassOptions(const LlvmApi& llvm, const OptRecipe& recipe,
                          LLVMPassBuilderOptionsRef opts, bool resident) {
    if (!opts) {
      return;
    }
    const size_t k = PassOptsKey(recipe);
    {
      const std::lock_guard<std::mutex> lock(mu);
      auto& vec = pass_options[k];
      if (vec.size() < EffectivePerKey(resident) &&
          total_pass_opts < EffectiveTotal(resident)) {
        vec.push_back(opts);
        ++total_pass_opts;
        return;
      }
    }
    llvm.LLVMDisposePassBuilderOptions(opts);
  }
  // Detach entries under the lock without allocating. Dispose outside the
  // lock so concurrent emitters can immediately start refilling the pool.
  void Evict() {
    decltype(buckets) doomed;
    decltype(pass_options) doomed_opts;
    {
      const std::lock_guard<std::mutex> lock(mu);
      if (buckets.empty() && total_pass_opts == 0) {
        return;
      }
      doomed.swap(buckets);
      doomed_opts.swap(pass_options);
      total = 0;
      total_pass_opts = 0;
    }
    if (native_tools::IsLlvmMapped()) {
      const auto& llvm = GetLlvmApi();
      for (const auto& bucket : doomed) {
        for (const auto& pm : bucket.second) {
          DisposeMachine(llvm, pm);
        }
      }
      for (const auto& bucket : doomed_opts) {
        for (auto* opts : bucket) {
          llvm.LLVMDisposePassBuilderOptions(opts);
        }
      }
    }
  }
  ~TargetMachinePool() {
    try {
      Evict();
    } catch (...) {  // NOLINT(bugprone-empty-catch): destructor must not throw
    }
  }
};

TargetMachinePool& Pool() {
  static TargetMachinePool pool;
  return pool;
}
}  // namespace
MachineLease::MachineLease(const LlvmApi& llvm, const std::string& identity,
                           LlvmPoolPolicy policy)
    : api(llvm),
      key(identity),
      resident(policy.resident),
      pm(Pool().Acquire(key)) {
  if (pm.tm && resident && policy.note_reuse) {
    policy.note_reuse();
  }
}

MachineLease::~MachineLease() {
  if (!pm.tm) {
    return;
  }
  if (reusable) {
    try {
      Pool().Release(api, key, pm, resident);
      return;
    } catch (...) {
      // If growing the pool failed, the lease still owns both handles.
      DisposeMachine(api, pm);
      return;
    }
  }
  DisposeMachine(api, pm);
}

PassOptionsLease::PassOptionsLease(const LlvmApi& llvm,
                                   const OptRecipe& options, bool is_resident)
    : api(llvm),
      recipe(options),
      resident(is_resident),
      handle(Pool().AcquirePassOptions(recipe)) {
  if (!handle) {
    handle = api.LLVMCreatePassBuilderOptions();
    api.LLVMPassBuilderOptionsSetLoopVectorization(handle,
                                                   recipe.loop_vectorize);
    api.LLVMPassBuilderOptionsSetSLPVectorization(handle, recipe.slp_vectorize);
    api.LLVMPassBuilderOptionsSetLoopInterleaving(handle, recipe.interleave);
    api.LLVMPassBuilderOptionsSetLoopUnrolling(handle, recipe.unroll);
  }
}

PassOptionsLease::~PassOptionsLease() {
  if (handle) {
    try {
      Pool().ReleasePassOptions(api, recipe, handle, resident);
    } catch (...) {
      api.LLVMDisposePassBuilderOptions(handle);
    }
  }
}
}  // namespace llvm_internal

void EvictTargetMachinePool() { llvm_internal::Pool().Evict(); }

}  // namespace crux
