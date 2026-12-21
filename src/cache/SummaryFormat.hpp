#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "model/BodySummary.hpp"
#include "model/SummaryStale.hpp"

namespace Agni
{

// "agni-summary-5\n" (when any unit records `sdep`) or "agni-summary-4\n" (when
// none do), then "mac <hex64>\n" (and reads legacy
// "agni-summary-3\n"/"agni-summary-4\n") then per unit "unit <predict hex64>
// <input hex64> <source hex64> <count>\n", `count` lines "fn <index> <bits|->
// <start>:<end>|- <name bytes>:<name>\n" (bits = one 0/1 per parameter; start <
// end <= summary_offset_limit), then a4b's "dep <hex64>\n" lines (strictly
// ascending, at most summary_unit_limit), then L4.2's "fx <kind>
// <plen>:<primary> <mlen>:<member> <arg_count>
// [<alen>:<arg>...]\n" lines (bounded by summary_effect_* limits), then L4.4's
// "sdep <unit hex64> <mask 1..15> <replace 0|1> <decl hex64> <layout hex64>
// <borrow hex64> <inline hex64>\n" lines. MAC = keyed BLAKE3 of
// "agni-summary-mac-5\n" / "agni-summary-mac-4\n" + body after mac line.
auto FormatSummaries(const Digest& secret, const SummaryFile& file) -> std::string;
// Nothing unless `bytes` is exactly a summary file MAC'd under `secret` (size
// <= max_bytes, MAC checked in constant time before parsing, strict grammar,
// bounds above, distinct predictions, distinct source keys, increasing function
// indices, bounded effects). Never throws on content.
auto ParseSummaries(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<SummaryFile>;
// Strict checked parse variant returning `SummaryStale` on any tampered,
// malformed, oversized, truncated, or unsupported summary input.
[[nodiscard]]
auto ParseSummariesChecked(const Digest& secret, std::string_view bytes, size_t maxBytes)
    -> std::expected<SummaryFile, SummaryStale>;
// Slice 2: the summary file is read before the sources load (its spans steer
// the lexer), so its read bound comes from a MAC'd size sidecar
// ("agni-summary-size-1 <bytes> <mac hex64>\n", MAC = keyed BLAKE3 of
// "agni-summary-size-mac-1\n<bytes>"), and the file must be exactly that size.
auto FormatSummarySize(const Digest& secret, uint64_t size) -> std::string;
auto ParseSummarySize(const Digest& secret, std::string_view bytes) -> std::optional<uint64_t>;

} // namespace Agni
