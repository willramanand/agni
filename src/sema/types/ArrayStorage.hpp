#pragma once

#include <utility>

#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Source;
struct Type;

// Uninit<T[N]> provides storage without constructing or dropping a linear
// element. Nested resolution inherits the outer permission.
class UninitLinearArrayScope
{
public:
    explicit UninitLinearArrayScope(bool enable) : m_Saved(std::exchange(s_Enabled, s_Enabled || enable))
    {
    }
    UninitLinearArrayScope(const UninitLinearArrayScope&) = delete;
    auto operator=(const UninitLinearArrayScope&) -> UninitLinearArrayScope& = delete;
    ~UninitLinearArrayScope()
    {
        s_Enabled = m_Saved;
    }
    static auto Enabled() -> bool
    {
        return s_Enabled;
    }

private:
    inline static thread_local bool s_Enabled = false;
    bool m_Saved;
};

auto HoldsLinearParameter(const Program& program, const Type& type) -> bool;
void RejectLinearArrays(const Program& program, Source& source, const Type& type, Span span);
void CheckFieldArrays(const Program& program, Source& source, const Type& type, Span span);
void ValidateArrayStorage(const Program& program, Source& source, const Type& type, Span span);

} // namespace Agni
