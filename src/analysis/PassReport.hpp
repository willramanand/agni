#pragma once

#include <cstddef>
#include <string>
#include "base/OriginWork.hpp"
#include "support/StageTimer.hpp"

namespace Agni
{
enum class AnalysisPass
{
    Check,
    Borrow
};

// The coordinator owns stages. Only StartUnit and FinishUnit can run on
// workers. Unit names live in the program until the stage has ended.
struct IPassProgress
{
    virtual ~IPassProgress() = default;
    [[nodiscard]]
    virtual auto Begin(AnalysisPass pass, std::size_t total) const -> bool = 0;
    virtual void End(AnalysisPass pass) const noexcept = 0;
    virtual void Reset(std::size_t total) const noexcept = 0;
    virtual void Phase(const char* staticName) const noexcept = 0;
    virtual void StartUnit(const std::string& name) const noexcept = 0;
    virtual void FinishUnit() const noexcept = 0;
};

// All sinks are borrowed for one synchronous call. Never store them on
// Program, which can outlive a request. The coordinator alone updates
// timings and per-origin totals.
struct PassReport
{
    OriginCounters m_Work{};
    StageMap* m_Stages = nullptr;
    const IPassProgress* m_Progress = nullptr;
};

class PassScope final
{
public:
    PassScope(const IPassProgress* progress, AnalysisPass pass, std::size_t total)
        : m_Progress(progress && progress->Begin(pass, total) ? progress : nullptr), m_Pass(pass)
    {
    }
    PassScope(const PassScope&) = delete;
    auto operator=(const PassScope&) -> PassScope& = delete;
    ~PassScope()
    {
        if (m_Progress)
        {
            m_Progress->End(m_Pass);
        }
    }

private:
    const IPassProgress* m_Progress;
    AnalysisPass m_Pass;
};

class PassStep final
{
public:
    PassStep(const IPassProgress* progress, const std::string& name) noexcept : m_Progress(progress)
    {
        if (m_Progress)
        {
            m_Progress->StartUnit(name);
        }
    }
    PassStep(const PassStep&) = delete;
    auto operator=(const PassStep&) -> PassStep& = delete;
    ~PassStep()
    {
        if (m_Progress)
        {
            m_Progress->FinishUnit();
        }
    }

private:
    const IPassProgress* m_Progress;
};
} // namespace Agni
