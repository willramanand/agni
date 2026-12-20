#pragma once

#include <chrono>
#include <map>
#include <string>
#include <utility>

namespace Agni
{

using StageMap = std::map<std::string, double>;

// Adds the time from construction to Stop() (or destruction) to `name` in the
// supplied map. Repeated scopes of one name sum (one per loaded module, say).
class StageTimer
{
public:
    StageTimer(StageMap* stages, std::string name) : m_Stages(stages), m_Name(std::move(name))
    {
        if (m_Stages)
        {
            m_Start = std::chrono::steady_clock::now();
        }
    }
    StageTimer(const StageTimer&) = delete;
    auto operator=(const StageTimer&) -> StageTimer& = delete;
    ~StageTimer()
    {
        Stop();
    }
    void Stop()
    {
        if (m_Stages)
        {
            (*m_Stages)[m_Name] +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_Start).count();
            m_Stages = nullptr;
        }
    }

private:
    StageMap* m_Stages;
    std::string m_Name;
    std::chrono::steady_clock::time_point m_Start;
};

} // namespace Agni
