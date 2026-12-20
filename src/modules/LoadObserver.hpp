#pragma once

#include <cstddef>
#include <string>

#include "support/StageTimer.hpp"

namespace Agni
{

// Progress belongs to the serial walk. Timing scopes can also open on workers,
// so consult the calling thread's sink every time, never a captured main map.
struct LoadObserver
{
    virtual void Begin(size_t loaded) = 0;
    virtual void Advance(const std::string& path) = 0;
    virtual void End() noexcept = 0;
    [[nodiscard]]
    virtual auto Timings() const noexcept -> StageMap* = 0;

protected:
    ~LoadObserver() = default;
};

class LoadProgress final
{
public:
    LoadProgress(LoadObserver& observer, size_t loaded) : m_Observer(observer)
    {
        m_Observer.Begin(loaded);
    }
    LoadProgress(const LoadProgress&) = delete;
    auto operator=(const LoadProgress&) -> LoadProgress& = delete;
    ~LoadProgress()
    {
        m_Observer.End();
    }

private:
    LoadObserver& m_Observer;
};

} // namespace Agni
