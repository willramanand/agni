#pragma once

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

namespace Agni
{

struct Function;
struct InstanceCall;
struct Interface;
struct Program;
struct RecordedEffect;
struct Unit;

// Only these effects need registration by a live body checker. Return the
// resolved target and arguments so registration never repeats decoding.
struct ReplayGenericCall
{
    const Function* m_Callee;
    std::vector<Type> m_Args;
    Unit* m_Use;
};
struct ReplayAsyncOperation
{
    size_t m_Owner;
    const Function* m_Target;
};
using ReplayAction = std::variant<bool, ReplayGenericCall, ReplayAsyncOperation>;

// One index per body phase. Replay mutates the live program and call lists
// in record order. The caller handles stale summaries and registration errors.
class EffectReplay
{
public:
    using Calls = std::vector<std::shared_ptr<const InstanceCall>>;
    using CallsByFunction = std::unordered_map<const Function*, Calls>;
    EffectReplay(Program& program, std::vector<Calls>& unitCalls, CallsByFunction& functionCalls);
    auto Apply(const RecordedEffect& fx, size_t unitIdx) -> ReplayAction;

private:
    static auto TakeLenPrefixed(std::string_view& cur) -> std::optional<std::string_view>;
    static auto TakeLenU64(std::string_view& cur) -> std::optional<uint64_t>;
    auto DecodeType(std::string_view& cur, size_t depth) -> std::optional<Type>;
    auto DecodeAllArgs(const std::vector<std::string>& encoded) -> std::optional<std::vector<Type>>;
    auto FindFn(const std::string& linkName) -> std::pair<Function*, size_t>;
    void PushReplayedCall(size_t unitIdx, const Function* caller, const Function* callee,
                          const std::vector<Type>& args);

    Program& m_Program;
    std::vector<Calls>& m_UnitCalls;
    CallsByFunction& m_FunctionCalls;
    std::unordered_map<std::string, std::pair<Function*, size_t>> m_Fns;
    std::unordered_map<std::string, const Interface*> m_Ifaces;
    size_t m_IndexedAsyncPolls = 0;
};

} // namespace Agni
