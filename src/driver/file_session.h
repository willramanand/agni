#ifndef AGNI_SRC_DRIVER_FILE_SESSION_H_
#define AGNI_SRC_DRIVER_FILE_SESSION_H_

#include <map>
#include <memory>
#include <string>

#include "driver/file_export.h"
#include "driver/file_request.h"
#include "noop.hpp"
#include "source/source_file.h"

namespace crux {
enum class FileAttempt;

// One attempt owns both the parsed arguments and the state needed to report
// a partially completed check. A summary retry starts a fresh session.
struct FileSession {
  FileSession(int argc, char** argv, const FileExporter& exporter);

  bool Prepare(int argc, char** argv);
  int Execute(FileAttempt attempt);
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

}  // namespace crux
#endif  // AGNI_SRC_DRIVER_FILE_SESSION_H_
