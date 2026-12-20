#pragma once

#include <memory>

namespace Agni
{

struct FunctionContext;

// Keep nested checks off the call stack. Allocate the new state before
// touching the outer function so an allocation failure changes nothing.
class ClosureScope
{
public:
    explicit ClosureScope(FunctionContext& context);
    ClosureScope(const ClosureScope&) = delete;
    auto operator=(const ClosureScope&) -> ClosureScope& = delete;
    ~ClosureScope();

private:
    void Exchange() noexcept;
    FunctionContext& m_Active;
    std::unique_ptr<FunctionContext> m_Saved;
};

} // namespace Agni
