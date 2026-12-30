#include "source/SourceFile.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"

static_assert(std::is_aggregate_v<Agni::Source>);

auto CheckDiagnosticRecords() -> bool;

namespace
{

using Position = std::pair<std::size_t, std::size_t>;

auto CheckLocations() -> bool
{
    // Three scalars in seven bytes, then CRLF and a final newline.
    Agni::Source source{"unit.agni", "a\xc3\xa9\xf0\x9f\xa7\xad\r\nx\n", {}};
    const auto k_Correct = [&]
    {
        const auto k_At = source.Locate({3, 7});
        return k_At.m_File == source.m_Path && k_At.m_Bytes.m_Start == 3 && k_At.m_Bytes.m_End == 7 &&
               k_At.m_Start == Position{1, 3} && k_At.m_End == Position{1, 4} && source.Position(9) == Position{2, 1} &&
               source.Position(11) == Position{3, 1} && source.Position(99) == Position{3, 1};
    };
    if (!k_Correct())
    {
        return false;
    }
    if (!source.TryValidate())
    {
        return false;
    }
    if (!k_Correct() || source.m_LineStarts != std::vector<std::uint32_t>{0, 9, 11})
    {
        return false;
    }

    // A size change invalidates the index before the next validation.
    source.m_Text = "\nxy";
    if (source.Position(2) != Position{2, 2})
    {
        return false;
    }
    if (!source.TryValidate())
    {
        return false;
    }
    return source.Position(2) == Position{2, 2} && source.m_LineStarts == std::vector<std::uint32_t>{0, 1};
}

auto CheckInvalidUtf8() -> bool
{
    Agni::Source source{"bad.agni", "x\n\xff", {}};
    if (source.TryValidate() || source.m_Diagnostics.size() != 1)
    {
        return false;
    }
    const auto& error = source.m_Diagnostics.front();
    return error.m_Code == "E0001" && error.m_Span.m_Start == 2 && error.m_Span.m_End == 3 && error.m_Sequence != 0 &&
           error.m_Location && error.m_Location->m_Start == Position{2, 1};
}

void RecordFailure(Agni::Source& source, const char* code, const char* message)
{
    source.RecordError(code, message, {0, 1});
    Agni::ClearThreadBail();
}

auto CheckReporting() -> bool
{
    Agni::Source root{"entry.agni", "x\n", {}};
    Agni::Source unit{"unit.agni", "y\n", {}};
    const auto k_FirstSequence = Agni::LastFailure().m_Count;
    RecordFailure(unit, "E0001", "first");
    RecordFailure(root, "E0002", "second");
    if (Agni::LastFailure().m_Source != &root || Agni::LastFailure().m_Count != k_FirstSequence + 2)
    {
        return false;
    }
    Agni::MergeDiagnostics(root, 0, {{&unit, 0}});
    root.m_Warnings.push_back({"W0001", "third", {0, 1}, root.Locate({0, 1})});

    std::ostringstream out;
    std::ostringstream err;
    root.Report(false, {}, "check", "target", out, err);
    if (!out.str().empty() || err.str() != "unit.agni:1:1: error E0001: first\n"
                                           "entry.agni:1:1: error E0002: second\n"
                                           "entry.agni:1:1: warning W0001: third\n")
    {
        return false;
    }
    for (const auto k_Version : {Agni::DiagnosticVersion::V11, Agni::DiagnosticVersion::V12})
    {
        std::ostringstream json;
        std::ostringstream errors;
        root.Report(true, {{"types", "failed"}}, "check", "target", json, errors, false, k_Version);
        const auto k_Text = json.str();
        const auto k_Schema =
            k_Version == Agni::DiagnosticVersion::V11 ? R"({"schema_version":"1.1",)" : R"({"schema_version":"1.2",)";
        const auto k_First = k_Text.find(R"("code":"E0001","severity":"error","message":"first")");
        const auto k_Second = k_Text.find(R"("code":"E0002","severity":"error","message":"second")");
        const auto k_Third = k_Text.find(R"("code":"W0001","severity":"warning","message":"third")");
        if (!errors.str().empty() || !k_Text.starts_with(k_Schema) || !k_Text.ends_with("]}\n") ||
            !(k_First < k_Second && k_Second < k_Third && k_Third != std::string::npos))
        {
            return false;
        }
    }
    return true;
}

} // namespace

auto main() -> int
{
    if (!CheckLocations())
    {
        std::fputs("Source byte and line positions changed\n", stderr);
        return 1;
    }
    if (!CheckInvalidUtf8())
    {
        std::fputs("Invalid UTF-8 diagnostic changed\n", stderr);
        return 1;
    }
    if (!CheckReporting())
    {
        std::fputs("Diagnostic sequencing or output stream changed\n", stderr);
        return 1;
    }
    if (!CheckDiagnosticRecords())
    {
        std::fputs("Diagnostic edit or related records changed\n", stderr);
        return 1;
    }
    return 0;
}
