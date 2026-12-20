#pragma once

#include <filesystem>
#include <string>

namespace Agni
{
// Query the process without loading the requested library.
auto IsLibraryMapped(const std::filesystem::path& library) -> bool;

// Loads an absolute toolchain path and releases the reference on failure.
// Successful bindings remain valid for the lifetime of the process.
class ToolLibrary
{
public:
    // libclang probes suppress Bad Image dialogs on Windows. LLVM uses the
    // caller's existing thread mode.
    enum class DialogMode
    {
        Inherit,
        Suppress
    };
    ToolLibrary(const std::filesystem::path& library, DialogMode mode, std::string& error);
    ToolLibrary(const ToolLibrary&) = delete;
    auto operator=(const ToolLibrary&) -> ToolLibrary& = delete;
    ~ToolLibrary();

    explicit operator bool() const
    {
        return m_Handle != nullptr;
    }
    auto Find(const char* name) const -> void*;
    void KeepLoaded()
    {
        m_Handle = nullptr;
    }

private:
    void* m_Handle = nullptr;
};
} // namespace Agni
