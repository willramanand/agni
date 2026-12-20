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
auto Failures() noexcept -> FailureMark&
{
    thread_local FailureMark failures;
    return failures;
}
auto ThreadBail() noexcept -> ThreadBailKind&
{
    thread_local ThreadBailKind threadBail = ThreadBailKind::None;
    return threadBail;
}
} // namespace
void RecordFailure(Source& source, Diagnostic&& diagnostic)
{
    auto& failures = Failures();
    diagnostic.m_Sequence = ++failures.m_Count;
    failures.m_Source = &source;
    source.m_Diagnostics.push_back(std::move(diagnostic));
}
auto LastFailure() -> FailureMark
{
    return Failures();
}
auto CurrentThreadBail() noexcept -> ThreadBailKind
{
    return ThreadBail();
}
auto HasThreadBail() noexcept -> bool
{
    return ThreadBail() != ThreadBailKind::None;
}
void SetThreadBail(ThreadBailKind kind) noexcept
{
    ThreadBail() = kind;
}
void ClearThreadBail() noexcept
{
    ThreadBail() = ThreadBailKind::None;
}
void RecordThreadStop(Source& source, Diagnostic&& diagnostic)
{
    RecordFailure(source, std::move(diagnostic));
    ThreadBail() = ThreadBailKind::Stop;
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
    ThreadBail() = ThreadBailKind::Poisoned;
}
void RecordThreadDeferred() noexcept
{
    ThreadBail() = ThreadBailKind::Deferred;
}
void RecordThreadCancelled() noexcept
{
    ThreadBail() = ThreadBailKind::Cancelled;
}
auto ThreadScopesBound() -> bool
{
    return CancellationBound() || PackageSpellingsBound();
}
void AdoptFailures(Source& source, size_t first)
{
    auto& failures = Failures();
    for (size_t i = first; i < source.m_Diagnostics.size(); ++i)
    {
        if (source.m_Diagnostics[i].m_Sequence != 0)
        {
            source.m_Diagnostics[i].m_Sequence = ++failures.m_Count;
            failures.m_Source = &source;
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
