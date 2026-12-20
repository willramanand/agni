#ifndef AGNI_SRC_PLATFORM_TOOL_STATE_H_
#define AGNI_SRC_PLATFORM_TOOL_STATE_H_

#include <filesystem>
#include <string>

namespace crux {
// Query the process without loading the requested library.
bool IsLibraryMapped(const std::filesystem::path& library);

// Loads an absolute toolchain path and releases the reference on failure.
// Successful bindings remain valid for the lifetime of the process.
class ToolLibrary {
 public:
  // libclang probes suppress Bad Image dialogs on Windows. LLVM uses the
  // caller's existing thread mode.
  enum class DialogMode { kInherit, kSuppress };
  ToolLibrary(const std::filesystem::path& library, DialogMode mode,
              std::string& error);
  ToolLibrary(const ToolLibrary&) = delete;
  ToolLibrary& operator=(const ToolLibrary&) = delete;
  ~ToolLibrary();

  explicit operator bool() const { return handle_ != nullptr; }
  void* Find(const char* name) const;
  void KeepLoaded() { handle_ = nullptr; }

 private:
  void* handle_ = nullptr;
};
}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_TOOL_STATE_H_
