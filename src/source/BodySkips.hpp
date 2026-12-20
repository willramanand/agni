#pragma once

#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Source;
// P2 b4 slice 2: the `{..}` fn bodies of an imported file the loader may leave
// unlexed (sorted, disjoint byte spans; empty = lex the whole file).
// src/model/body_summaries.h BodySummaries answers from the module summaries.
struct BodySkips
{
    BodySkips() = default;
    BodySkips(const BodySkips&) = delete;
    auto operator=(const BodySkips&) -> BodySkips& = delete;
    BodySkips(BodySkips&&) = delete;
    auto operator=(BodySkips&&) -> BodySkips& = delete;
    virtual ~BodySkips() = default;

    // Thread-safe: the loader's prefetch (P2 b3) asks from several worker threads
    // at once.
    [[nodiscard]]
    virtual auto SkippedBodies(const Source& source) const -> std::vector<Span> = 0;
    // source is about to be destroyed (a prefetched file the import walk never
    // took).
    virtual void ForgetSource(const Source& source) const = 0;
};

} // namespace Agni
