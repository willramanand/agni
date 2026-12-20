#include "driver/request_scope.h"

#include <filesystem>
#include <ios>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <system_error>

#include "platform/environment.h"

namespace crux {
namespace {
void RestoreStream(std::ostream& stream, std::streambuf* original) noexcept {
  try {
    stream.flush();
  } catch (...) {
    // A failed write must not prevent replacing a soon-to-expire buffer.
  }
  try {
    stream.rdbuf(original);
  } catch (const std::ios_base::failure&) {
    // rdbuf installs the buffer before clear() signals badbit when restoring
    // a disconnected stream with exceptions enabled.
  }
}
}  // namespace

void RequestScope::Capture(std::ostringstream& output,
                           std::ostringstream& errors) {
  output_ = &output;
  errors_ = &errors;
  saved_output_ = std::cout.rdbuf(output.rdbuf());
  saved_errors_ = std::cerr.rdbuf(errors.rdbuf());
}

std::error_code RequestScope::EnterDirectory(
    const std::filesystem::path& directory) {
  std::error_code error;
  if (directory.empty()) {
    return error;
  }
  directory_ = std::filesystem::current_path(error);
  if (!error) {
    std::filesystem::current_path(directory, error);
  }
  return error;
}

void RequestScope::ApplyEnvironment(const ForwardedEnvironment& baseline,
                                    const ForwardedEnvironment& request) {
  // Complete every allocation for the undo log before mutating the process.
  // Windows conversion is done here too, never during stack unwinding.
  restore_.reserve(baseline.size() + request.size());
  for (const auto& [key, variable] : baseline) {
    restore_.emplace_back(variable.first, variable.second);
  }
  for (const auto& [key, variable] : request) {
    if (!baseline.contains(key)) {
      restore_.emplace_back(variable.first);
    }
  }
  for (const auto& [key, variable] : baseline) {
    if (!request.contains(key) && !ProcessVariable(variable.first).Apply()) {
      throw std::runtime_error("cannot clear forwarded process variable");
    }
  }
  for (const auto& [key, variable] : request) {
    if (!ProcessVariable(variable.first, variable.second).Apply()) {
      throw std::runtime_error("cannot set forwarded process variable");
    }
  }
}

void RequestScope::DiscardOutput() {
  std::cout.clear();
  std::cerr.clear();
  std::cout.flush();
  std::cerr.flush();
  output_->str("");
  output_->clear();
  errors_->str("");
  errors_->clear();
}

RequestScope::~RequestScope() {
  if (errors_) {
    RestoreStream(std::cerr, saved_errors_);
  }
  if (output_) {
    RestoreStream(std::cout, saved_output_);
  }
  for (const auto& variable : restore_) {
    if (!variable.Apply()) {
      reusable_ = false;
    }
  }
  if (!directory_.empty()) {
    std::error_code error;
    try {
      std::filesystem::current_path(directory_, error);
      if (error) {
        reusable_ = false;
      }
    } catch (...) {
      reusable_ = false;
    }
  }
}

}  // namespace crux
