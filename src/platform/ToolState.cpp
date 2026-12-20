#include "platform/ToolState.hpp"

#include <filesystem>
#include <string>
#include <system_error>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep

// SDK declarations require the Windows types from windows.h above.
#include <errhandlingapi.h>
#include <libloaderapi.h>
#else
#include <dlfcn.h>
#endif

namespace Agni
{
auto IsLibraryMapped(const std::filesystem::path& library) -> bool
{
    if (library.empty())
    {
        return false;
    }
#ifdef _WIN32
    HMODULE module = nullptr;
    return ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, library.c_str(), &module) != 0;
#else
    void* handle = ::dlopen(library.c_str(), RTLD_NOLOAD | RTLD_LAZY);
    if (handle)
    {
        ::dlclose(handle);
    }
    return handle != nullptr;
#endif
}

ToolLibrary::ToolLibrary(const std::filesystem::path& library, DialogMode mode, std::string& error)
{
    if (library.empty())
    {
        return;
    }
    if (!library.is_absolute())
    {
        error = "library path is not absolute";
        return;
    }
#ifdef _WIN32
    DWORD previous = 0;
    const bool k_ModeSet = mode == DialogMode::Suppress &&
                           ::SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &previous) != 0;
    HMODULE module =
        ::LoadLibraryExW(library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    const DWORD k_LoadError = ::GetLastError();
    if (k_ModeSet)
    {
        ::SetThreadErrorMode(previous, nullptr);
    }
    ::SetLastError(k_LoadError);
    if (!module)
    {
        error = std::system_category().message(static_cast<int>(::GetLastError()));
    }
    m_Handle = static_cast<void*>(module);
#else
    (void)mode;
    m_Handle = ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!m_Handle)
    {
        const char* const k_Message = ::dlerror();
        error = k_Message ? k_Message : "unknown error";
    }
#endif
}

auto ToolLibrary::Find(const char* name) const -> void*
{
    if (!m_Handle)
    {
        return nullptr;
    }
#ifdef _WIN32
    // GetProcAddress returns FARPROC; ToolLibrary::Find matches dlsym's void* ABI.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(m_Handle), name));
#else
    return ::dlsym(m_Handle, name);
#endif
}

ToolLibrary::~ToolLibrary()
{
    if (!m_Handle)
    {
        return;
    }
#ifdef _WIN32
    ::FreeLibrary(static_cast<HMODULE>(m_Handle));
#else
    ::dlclose(m_Handle);
#endif
}
} // namespace Agni
