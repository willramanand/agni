#ifndef AGNI_SRC_DRIVER_NATIVE_COMMAND_H_
#define AGNI_SRC_DRIVER_NATIVE_COMMAND_H_
#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace crux {
struct CHeader;
struct FilePlan;
struct FileRequest;
struct LinkRuntime;
struct Program;
struct RemoveOnExit;
struct ScratchDirectory;
struct SharedDependencies;
struct Source;
struct Timings;

// Keep command preparation outside the measured subprocess interval.
// The link progress scope belongs to the driver through publication.
struct NativeCommand {
  std::vector<std::string> arguments;
  size_t cpu_budget;
  bool Execute(Source& source, Timings& timings) const;
};

// Borrows the staged output names for response files and debug paths.
struct NativeCommandPlan {
  const FileRequest& file_request;
  const FilePlan& file_plan;
  const Program& program;
  const CHeader& library_header;
  const LinkRuntime& runtime;
  const ScratchDirectory& staging;
  const RemoveOnExit& staged_output;
  const RemoveOnExit& staged_implib;
  const RemoveOnExit& staged_pdb;
  const std::filesystem::path& cache;
  const std::string& reload_nonce;
  bool windows_os;
  bool is_reloadable;
  [[nodiscard]] std::expected<NativeCommand, std::string> Prepare(
      Source& source, const SharedDependencies& shared,
      const std::vector<std::string>& link_inputs, size_t link_threads) const;

 private:
  [[nodiscard]] std::expected<void, std::string> AddCommonOptions(
      std::vector<std::string>& link_extra) const;
  void AddSharedDependencies(const SharedDependencies& shared,
                             std::vector<std::string>& link_extra) const;
  bool AddExports(Source& source, std::vector<std::string>& link_extra) const;
  [[nodiscard]] std::expected<size_t, std::string> AddTuning(
      size_t link_threads, std::vector<std::string>& link_extra) const;
};
}  // namespace crux
#endif  // AGNI_SRC_DRIVER_NATIVE_COMMAND_H_
