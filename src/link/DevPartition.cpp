#include "link/DevPartition.hpp"

#include <cstddef>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "link/CoffInspection.hpp"
#include "link/StdBundle.hpp"

namespace Agni {

namespace link_internal {
// MSVC/clang-cl per-binary private COMDATs (immutable string/float/SIMD
// constant pools and inline UCRT/security helper wrappers) are intentionally
// emitted into each PE binary independently and never exported across DLL
// boundaries; they must not trigger Rule 3/4 duplicate-definition kick-outs
// between EXE and DLL candidates.
bool IsMsvcPrivateComdatSymbol(std::string_view name) {
  if (name.starts_with("??_C@") || name.starts_with("__real@") ||
      name.starts_with("__xmm@") || name.starts_with("__ymm@") ||
      name.starts_with("__zmm@")) {
    return true;
  }
  static constexpr std::string_view kPrivateExact[] = {
      "_fltused",
      "__local_stdio_printf_options",
      "__local_stdio_scanf_options",
      "printf",
      "fprintf",
      "sprintf",
      "snprintf",
      "vprintf",
      "vfprintf",
      "vsprintf",
      "vsnprintf",
      "sscanf",
      "vsscanf",
      "_vfprintf_l",
      "_vsnprintf_l",
      "_vsprintf_l",
      "_vsscanf_l",
      "_snprintf_l",
      "_sprintf_l",
      "_vsnprintf",
      "_vsprintf",
  };
  for (const auto sym : kPrivateExact) {
    if (name == sym) {
      return true;
    }
  }
  static constexpr std::string_view kPrivatePrefixes[] = {
      "__security_", "__chkstk",        "_chkstk",   "__C_specific_handler",
      "__GSHandler", "__isa_available", "__vcrt_",   "__acrt_",
      "__scrt_",     "_RTC_",           "__report_",
  };
  for (const auto prefix : kPrivatePrefixes) {
    if (name.starts_with(prefix)) {
      return true;
    }
  }
  return false;
}
}  // namespace link_internal
bool IsExportableDevDepsSymbol(std::string_view name) {
  if (name.empty() || name.size() > 512) {
    return false;
  }
  if (name.front() == '.' || name.front() == '?' || name.front() == '@') {
    return false;
  }
  for (const char c : name) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$';
    if (!ok) {
      return false;
    }
  }
  static constexpr std::string_view kBlockedExact[] = {
      "main",
      "wmain",
      "WinMain",
      "wWinMain",
      "DllMain",
      "_DllMainCRTStartup",
      "mainCRTStartup",
      "wmainCRTStartup",
      "__local_stdio_printf_options",
      "__local_stdio_scanf_options",
      "printf",
      "fprintf",
      "sprintf",
      "snprintf",
      "vprintf",
      "vfprintf",
      "vsprintf",
      "vsnprintf",
      "sscanf",
      "vsscanf",
      "_vfprintf_l",
      "_vsnprintf_l",
      "_vsprintf_l",
      "_vsscanf_l",
      "_snprintf_l",
      "_sprintf_l",
      "_vsnprintf",
      "_vsprintf",
  };
  for (const auto blocked : kBlockedExact) {
    if (name == blocked) {
      return false;
    }
  }
  static constexpr std::string_view kBlockedPrefixes[] = {
      "__security_", "__chkstk",        "_chkstk",   "__C_specific_handler",
      "__GSHandler", "__isa_available", "__vcrt_",   "__acrt_",
      "__scrt_",     "_RTC_",           "__report_",
  };
  for (const auto prefix : kBlockedPrefixes) {
    if (name.starts_with(prefix)) {
      return false;
    }
  }
  return true;
}

std::vector<bool> PartitionDevDepsWindows(
    const std::vector<CoffSymbolSummary>& exe_objects,
    const std::vector<DevDepsCandidate>& candidates) {
  const std::size_t n = candidates.size();
  std::vector<bool> in_dll(n, false);
  std::unordered_set<std::string_view> exe_undefs;
  std::unordered_set<std::string_view> exe_defs;

  auto add_to_exe = [&](const CoffSymbolSummary& s) {
    for (const auto& sym : s.undefined) {
      exe_undefs.insert(sym);
    }
    for (const auto& sym : s.defined_code) {
      if (!link_internal::IsMsvcPrivateComdatSymbol(sym)) {
        exe_defs.insert(sym);
      }
    }
    for (const auto& sym : s.defined_data) {
      if (!link_internal::IsMsvcPrivateComdatSymbol(sym)) {
        exe_defs.insert(sym);
      }
    }
  };
  for (const auto& obj : exe_objects) {
    add_to_exe(obj);
  }
  for (std::size_t i = 0; i < n; ++i) {
    const auto& c = candidates[i];
    bool ok = c.eligible && !c.symbols.has_weak_external;
    if (ok && c.kind == DevDepsCandidate::Kind::kStdCgu) {
      if (c.symbols.has_crt_section || c.symbols.has_drectve) {
        ok = false;
      }
    }
    if (ok) {
      in_dll[i] = true;
    } else {
      add_to_exe(c.symbols);
    }
  }

  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t i = 0; i < n; ++i) {
      if (!in_dll[i]) {
        continue;
      }
      const auto& s = candidates[i].symbols;
      bool kick = false;
      // Rule 1: never put a candidate in the DLL if EXE references any of its
      // DATA symbols.
      for (const auto& sym : s.defined_data) {
        if (exe_undefs.contains(sym)) {
          kick = true;
          break;
        }
      }
      // Rule 2: never put a candidate in the DLL if EXE references a
      // non-exportable code sym.
      if (!kick) {
        for (const auto& sym : s.defined_code) {
          if (exe_undefs.contains(sym) && !IsExportableDevDepsSymbol(sym)) {
            kick = true;
            break;
          }
        }
      }
      // Rule 3: DLL must be self-contained (never reference a symbol defined in
      // EXE).
      if (!kick) {
        for (const auto& sym : s.undefined) {
          if (exe_defs.contains(sym)) {
            kick = true;
            break;
          }
        }
      }
      // Rule 4: never define the same symbol in BOTH the EXE and the DLL
      // (prevents duplicate definitions, COMDAT/linkonce_odr identity splits,
      // dyn/vtable splits, or user overrides).
      if (!kick) {
        for (const auto& sym : s.defined_code) {
          if (exe_defs.contains(sym)) {
            kick = true;
            break;
          }
        }
      }
      if (!kick) {
        for (const auto& sym : s.defined_data) {
          if (exe_defs.contains(sym)) {
            kick = true;
            break;
          }
        }
      }
      if (kick) {
        in_dll[i] = false;
        add_to_exe(s);
        changed = true;
      }
    }
  }

  std::size_t dll_std = 0;
  std::size_t dll_vendor = 0;
  bool has_runtime_candidate = false;
  bool runtime_in_dll = false;
  std::unordered_set<std::string_view> exports;
  for (std::size_t i = 0; i < n; ++i) {
    const auto& c = candidates[i];
    if (c.kind == DevDepsCandidate::Kind::kRuntime) {
      has_runtime_candidate = true;
      runtime_in_dll = in_dll[i];
    }
    if (!in_dll[i]) {
      continue;
    }
    if (c.kind == DevDepsCandidate::Kind::kStdCgu) {
      ++dll_std;
    } else if (c.kind == DevDepsCandidate::Kind::kVendorArchive) {
      ++dll_vendor;
    }
    for (const auto& sym : c.symbols.defined_code) {
      if (IsExportableDevDepsSymbol(sym)) {
        exports.insert(sym);
      }
    }
  }
  if ((has_runtime_candidate && !runtime_in_dll) ||
      (dll_vendor == 0 && dll_std < kStdBundleMinObjects) || exports.empty() ||
      exports.size() > kDevDepsMaxExports) {
    return {};
  }
  return in_dll;
}

}  // namespace Agni
