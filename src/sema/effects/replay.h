#ifndef AGNI_SRC_SEMA_EFFECTS_REPLAY_H_
#define AGNI_SRC_SEMA_EFFECTS_REPLAY_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "model/Type.hpp"

namespace Agni {

struct Function;
struct InstanceCall;
struct Interface;
struct Program;
struct RecordedEffect;
struct Unit;

// Only these effects need registration by a live body checker. Return the
// resolved target and arguments so registration never repeats decoding.
struct ReplayGenericCall {
  const Function* callee;
  std::vector<Type> args;
  Unit* use;
};
struct ReplayAsyncOperation {
  size_t owner;
  const Function* target;
};
using ReplayAction =
    std::variant<bool, ReplayGenericCall, ReplayAsyncOperation>;

// One index per body phase. Replay mutates the live program and call lists
// in record order. The caller handles stale summaries and registration errors.
class EffectReplay {
 public:
  using Calls = std::vector<std::shared_ptr<const InstanceCall>>;
  using CallsByFunction = std::unordered_map<const Function*, Calls>;
  EffectReplay(Program& program, std::vector<Calls>& unit_calls,
               CallsByFunction& function_calls);
  ReplayAction Apply(const RecordedEffect& fx, size_t unit_idx);

 private:
  static std::optional<std::string_view> TakeLenPrefixed(std::string_view& cur);
  static std::optional<uint64_t> TakeLenU64(std::string_view& cur);
  std::optional<Type> DecodeType(std::string_view& cur, size_t depth);
  std::optional<std::vector<Type>> DecodeAllArgs(
      const std::vector<std::string>& encoded);
  std::pair<Function*, size_t> FindFn(const std::string& link_name);
  void PushReplayedCall(size_t unit_idx, const Function* caller,
                        const Function* callee, const std::vector<Type>& args);

  Program& program_;
  std::vector<Calls>& unit_calls_;
  CallsByFunction& function_calls_;
  std::unordered_map<std::string, std::pair<Function*, size_t>> fns_;
  std::unordered_map<std::string, const Interface*> ifaces_;
  size_t indexed_async_polls_ = 0;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_EFFECTS_REPLAY_H_
