#pragma once

#include <optional>

#include "sema/effects/Record.hpp"

namespace Agni
{

struct Program;
struct BodySummaries;
struct BodyCheckContext;

// Nested operations contribute to the outer registry delta. Only the
// outermost eligible scope can record an effect. Replay records none.
class EffectCaptureScope
{
public:
    explicit EffectCaptureScope(const Program& program);
    ~EffectCaptureScope();
    EffectCaptureScope(const EffectCaptureScope&) = delete;
    auto operator=(const EffectCaptureScope&) -> EffectCaptureScope& = delete;
    [[nodiscard]]
    auto Recorder() const -> std::optional<EffectRecorder>;

private:
    const Program& m_Program;
    BodySummaries* m_Summaries = nullptr;
    BodyCheckContext* m_Ctx = nullptr;
    bool m_Entered = false;
};

} // namespace Agni
