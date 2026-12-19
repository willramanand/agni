#include "source/source_limits.h"

#include <algorithm>
#include <atomic>
#include <string>

#include "platform/environment.h"

namespace crux {

size_t internal_lowered_limit(const char* name, size_t ceiling) {
  const auto raw = EnvironmentValue(name);
  if (!raw || raw->empty()) {
    return ceiling;
  }
  size_t value = 0;
  for (char c : *raw) {
    if (c < '0' || c > '9' || value > ceiling / 10) {
      return ceiling;
    }
    value = value * 10 + static_cast<size_t>(c - '0');
  }
  return std::min(value, ceiling);
}
namespace {
std::atomic<size_t> configured_error_limit{default_error_limit};
std::atomic<size_t> configured_borrow_work_scale{default_borrow_work_scale};
}  // namespace
void set_borrow_work_scale(size_t scale) {
  configured_borrow_work_scale.store(scale, std::memory_order_relaxed);
}
size_t borrow_work_scale() {
  return configured_borrow_work_scale.load(std::memory_order_relaxed);
}
void set_error_limit(size_t limit) {
  configured_error_limit.store(limit, std::memory_order_relaxed);
}
size_t error_limit() {
  return configured_error_limit.load(std::memory_order_relaxed);
}
std::string error_limit_note(size_t limit) {
  return "stopped after " + std::to_string(limit) +
         " errors in this file; raise or disable the cutoff with --error-limit "
         "N "
         "(0 = unlimited)";
}

size_t source_size_limit() {
  static const size_t limit = internal_lowered_limit(
      "AGNI_INTERNAL_SOURCE_LIMIT", source_size_representation_limit);
  return limit;
}
size_t embed_size_limit() {
  static const size_t limit = internal_lowered_limit(
      "AGNI_INTERNAL_EMBED_LIMIT", embed_size_representation_limit);
  return limit;
}
size_t embed_dir_size_limit() {
  static const size_t limit = internal_lowered_limit(
      "AGNI_INTERNAL_EMBED_DIR_LIMIT", embed_dir_size_ceiling);
  return limit;
}
size_t embed_dir_file_limit() {
  static const size_t limit = internal_lowered_limit(
      "AGNI_INTERNAL_EMBED_DIR_MAX_FILES", embed_dir_file_ceiling);
  return limit;
}
size_t metadata_size_limit() {
  static const size_t limit = internal_lowered_limit(
      "AGNI_INTERNAL_METADATA_LIMIT", metadata_size_ceiling);
  return limit;
}
std::string metadata_size_limit_text() {
  return "the " + std::to_string(metadata_size_limit()) +
         "-byte metadata limit";
}
std::string source_size_limit_text() {
  return "the per-file source limit of " + std::to_string(source_size_limit()) +
         " bytes (line and column are 32-bit)";
}

}  // namespace crux
