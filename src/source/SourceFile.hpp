#pragma once

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Source
{
    std::string m_Path, m_Text;
    std::vector<Diagnostic> m_Diagnostics;
    void RecordError(std::string code, std::string message, Span span);
    [[nodiscard]]
    auto Position(std::size_t byte) const -> std::pair<std::size_t, std::size_t>;
    [[nodiscard]]
    auto Locate(Span span) const -> Location;
    [[nodiscard]]
    auto TryValidate() -> bool;
    // JSON goes to `out`, human diagnostics to `err` (the driver preformats crash
    // reports, D24).
    void Report(bool json, const std::map<std::string, std::string>& checks, const std::string& command,
                const std::string& target, std::ostream& out = std::cout, std::ostream& err = std::cerr,
                bool denyWarnings = false, enum DiagnosticVersion version = DiagnosticVersion::V11) const;
    // Line-start index for position(), built eagerly by try_validate() /
    // validate() (text is final from then on; re-validate after replacing it),
    // so position() is a const read, safe to share across threads, costing
    // O(log lines + column). Offsets fit u32: try_validate() bounds text to
    // source_size_limit() first. Without an index (unvalidated source, or a
    // text-size change), position() scans from the file start - diagnostics only,
    // never on a hot path.
    std::vector<std::uint32_t> m_LineStarts = {};
    std::size_t m_IndexedSize = 0;
    void IndexLines();
    // Warnings (`W` codes, e.g. `agni check --doc-check`): reported after the
    // errors with severity "warning"; they never change the status or exit code.
    std::vector<Diagnostic> m_Warnings = {};
};

} // namespace Agni
