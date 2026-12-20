#ifndef AGNI_SRC_DRIVER_REQUEST_SCOPE_H_
#define AGNI_SRC_DRIVER_REQUEST_SCOPE_H_

#include <expected>
#include <filesystem>
#include <iosfwd>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "platform/Environment.hpp"

namespace Agni {

// The canonical key is case-insensitive on Windows. Retain the actual
// spelling so restoration also preserves the original environment block.
using ForwardedEnvironment =
    std::unordered_map<std::string, std::pair<std::string, std::string>>;

// Used only under the daemon request lock. Construct before making any
// process-wide change. Each operation leaves its rollback state in the scope
// even when a later operation throws. Captured buffers must outlive the scope.
class RequestScope {
 public:
  // The server checks this flag under the same lock before admitting
  // another invocation. Failed restoration leaves the worker unusable.
  explicit RequestScope(bool& reusable) : reusable_(reusable) {}
  RequestScope(const RequestScope&) = delete;
  RequestScope& operator=(const RequestScope&) = delete;
  ~RequestScope();

  void Capture(std::ostringstream& output, std::ostringstream& errors);
  std::error_code EnterDirectory(const std::filesystem::path& directory);
  [[nodiscard]] std::expected<void, std::string> ApplyEnvironment(
      const ForwardedEnvironment& baseline,
      const ForwardedEnvironment& request);
  void DiscardOutput();

 private:
  bool& reusable_;
  std::streambuf* saved_output_ = nullptr;
  std::streambuf* saved_errors_ = nullptr;
  std::ostringstream* output_ = nullptr;
  std::ostringstream* errors_ = nullptr;
  std::filesystem::path directory_;
  std::vector<ProcessVariable> restore_;
};

}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_REQUEST_SCOPE_H_
