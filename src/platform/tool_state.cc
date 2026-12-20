#include "platform/tool_state.h"

#include <filesystem>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep

#include <libloaderapi.h>
#else
#include <dlfcn.h>
#endif

namespace crux {
bool IsLibraryMapped(const std::filesystem::path& library) {
  if (library.empty()) {
    return false;
  }
#ifdef _WIN32
  HMODULE module = nullptr;
  return ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              library.c_str(), &module) != 0;
#else
  void* handle = ::dlopen(library.c_str(), RTLD_NOLOAD | RTLD_LAZY);
  if (handle) {
    ::dlclose(handle);
  }
  return handle != nullptr;
#endif
}

}  // namespace crux
