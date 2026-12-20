#include "diagnostics/Recovery.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "base/Cancellation.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
thread_local FailureMark g_Failures;
thread_local ThreadBailKind g_ThreadBail = ThreadBailKind::None;
} // namespace
void RecordFailure(Source& source, Diagnostic&& diagnostic)
{
    diagnostic.m_Sequence = ++g_Failures.m_Count;
    g_Failures.m_Source = &source;
    source.m_Diagnostics.push_back(std::move(diagnostic));
}
auto LastFailure() -> FailureMark
{
    return g_Failures;
}
auto CurrentThreadBail() noexcept -> ThreadBailKind
{
    return g_ThreadBail;
}
auto HasThreadBail() noexcept -> bool
{
    return g_ThreadBail != ThreadBailKind::None;
}
void SetThreadBail(ThreadBailKind kind) noexcept
{
    g_ThreadBail = kind;
}
void ClearThreadBail() noexcept
{
    g_ThreadBail = ThreadBailKind::None;
}
void RecordThreadStop(Source& source, Diagnostic&& diagnostic)
{
    RecordFailure(source, std::move(diagnostic));
    g_ThreadBail = ThreadBailKind::Stop;
}
void RecordThreadStop(Source& source, std::string code, std::string message, Span span)
{
    RecordThreadStop(source, Diagnostic{std::move(code), std::move(message), span, source.Locate(span)});
}
void Source::RecordError(std::string code, std::string message, Span span)
{
    RecordThreadStop(*this, std::move(code), std::move(message), span);
}
void RecordThreadPoisoned() noexcept
{
    g_ThreadBail = ThreadBailKind::Poisoned;
}
void RecordThreadDeferred() noexcept
{
    g_ThreadBail = ThreadBailKind::Deferred;
}
void RecordThreadCancelled() noexcept
{
    g_ThreadBail = ThreadBailKind::Cancelled;
}
auto ThreadScopesBound() -> bool
{
    return CancellationBound() || PackageSpellingsBound();
}
void AdoptFailures(Source& source, size_t first)
{
    for (size_t i = first; i < source.m_Diagnostics.size(); ++i)
    {
        if (source.m_Diagnostics[i].m_Sequence != 0)
        {
            source.m_Diagnostics[i].m_Sequence = ++g_Failures.m_Count;
            g_Failures.m_Source = &source;
        }
    }
}
void MergeDiagnostics(Source& root, size_t rootStart, const std::vector<std::pair<const Source*, size_t>>& others)
{
    for (const auto& [k_Source, k_Start] : others)
    {
        if (k_Source != &root && k_Start < k_Source->m_Diagnostics.size())
        {
            root.m_Diagnostics.insert(root.m_Diagnostics.end(),
                                      k_Source->m_Diagnostics.begin() + static_cast<ptrdiff_t>(k_Start),
                                      k_Source->m_Diagnostics.end());
        }
    }
    std::stable_sort(root.m_Diagnostics.begin() + static_cast<ptrdiff_t>(rootStart), root.m_Diagnostics.end(),
                     [](const Diagnostic& a, const Diagnostic& b)
                     {
                         return a.m_Sequence < b.m_Sequence;
                     });
}

} // namespace Agni
