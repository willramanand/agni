#pragma once

#include <expected>
#include <map>
#include <memory>
#include <string>

#include "driver/FileExport.hpp"
#include "driver/FileRequest.hpp"
#include "model/SummaryStale.hpp"
#include "Noop.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
enum class FileAttempt;

// One attempt owns both the parsed arguments and the state needed to report
// a partially completed check. A summary retry starts a fresh session.
struct FileSession
{
    FileSession(int argc, char** argv, const FileExporter& exporter);

    auto Prepare(int argc, char** argv) -> bool;
    [[nodiscard]]
    auto Execute(FileAttempt attempt) -> std::expected<int, SummaryStale>;
    void RecordFailure();
    [[nodiscard]]
    auto ReportFailure() const -> int;

    FileRequest m_FileRequest;
    std::unique_ptr<ModelSelection> m_Models;
    Source m_Source{"<command>", "", {}};
    std::map<std::string, std::string> m_Checks = {
        {"syntax", "not_run"}, {"types", "not_run"}, {"ownership", "not_run"}};
    Timings m_Timings;
    std::string m_Active;
};

} // namespace Agni
