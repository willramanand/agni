#ifndef AGNI_SRC_DRIVER_FILE_SESSION_H_
#define AGNI_SRC_DRIVER_FILE_SESSION_H_

#include <expected>
#include <map>
#include <memory>
#include <string>

#include "driver/file_export.h"
#include "driver/file_request.h"
#include "model/SummaryStale.hpp"
#include "noop.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
enum class FileAttempt;

// One attempt owns both the parsed arguments and the state needed to report
// a partially completed check. A summary retry starts a fresh session.
struct FileSession {
  FileSession(int argc, char** argv, const FileExporter& exporter);

  bool Prepare(int argc, char** argv);
  [[nodiscard]] std::expected<int, SummaryStale> Execute(FileAttempt attempt);
  void RecordFailure();
  int ReportFailure() const;

  FileRequest file_request;
  std::unique_ptr<ModelSelection> models;
  Source source{"<command>", "", {}};
  std::map<std::string, std::string> checks = {
      {"syntax", "not_run"}, {"types", "not_run"}, {"ownership", "not_run"}};
  Timings timings;
  std::string active;
};

}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_FILE_SESSION_H_
