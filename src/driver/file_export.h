#ifndef AGNI_SRC_DRIVER_FILE_EXPORT_H_
#define AGNI_SRC_DRIVER_FILE_EXPORT_H_

#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace Agni {
struct Source;
struct BuildConfig;
struct Module;
struct Program;

// One validated selection per compiler attempt. The driver owns publication,
// dependency tracking and protection of inputs and other requested outputs.
// Load and Render are non-throwing: on failure they record a diagnostic on the
// entry Source and return a partial Program or empty map.
struct ModelSelection {
  virtual ~ModelSelection() = default;
  virtual Program Load(Source& entry, Module module,
                       const std::filesystem::path& root,
                       const BuildConfig& build) const = 0;
  virtual std::map<std::string, std::string> Render(
      const Program& program) const = 0;
};

// Bound once by the executable. Strings have static storage. Opening a
// selection runs only for explicit export requests after reading the entry.
// `open` is non-throwing: on failure it records a diagnostic on Source and
// returns nullptr.
struct FileExporter {
  // Slash-delimited relative tree, including the trailing slash.
  std::string_view generated_tree;
  std::string_view selector_flag;
  std::string_view output_flag;
  const char* usage;
  const char* conflict;
  std::unique_ptr<ModelSelection> (*open)(Source&,
                                          const std::filesystem::path&);
};

struct FileExport {
  const FileExporter& exporter;
  std::filesystem::path selector, output;
  std::filesystem::path* Destination(std::string_view option) {
    if (option == exporter.selector_flag) {
      return &selector;
    }
    if (option == exporter.output_flag) {
      return &output;
    }
    return nullptr;
  }
  std::expected<bool, const char*> Validate(bool standalone_check) const;
};
}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_FILE_EXPORT_H_
