#pragma once

namespace Agni::Lowering
{

// Workers in one emission batch read the same setting. The caller keeps
// this scope active until the batch has joined.
auto ErrorTracesEnabled() -> bool;

class ErrorTraceScope
{
public:
    explicit ErrorTraceScope(bool enabled);
    ~ErrorTraceScope();
    ErrorTraceScope(const ErrorTraceScope&) = delete;
    auto operator=(const ErrorTraceScope&) -> ErrorTraceScope& = delete;

private:
    bool m_Previous;
};

} // namespace Agni::Lowering
