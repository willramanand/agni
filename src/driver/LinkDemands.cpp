#include "driver/LinkDemands.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni {
namespace fs = std::filesystem;
namespace {
void CollectAnnotationLibraryNames(const BuiltinAnnotation& a,
                                   std::vector<std::string_view>& out) {
  if (a.m_Text) {
    out.push_back(*a.m_Text);
  }
  for (const auto& extra : a.m_MoreTexts) {
    out.push_back(extra);
  }
}

void AppendUnique(std::vector<std::string>& out, std::string_view value) {
  if (std::find(out.begin(), out.end(), value) == out.end()) {
    out.emplace_back(value);
  }
}

void AppendFixtureVendorLinks(std::string_view fixture, std::string_view module,
                              std::vector<std::string>& libs) {
  std::string_view rest = fixture;
  while (!rest.empty()) {
    const auto end = rest.find(';');
    const auto entry = rest.substr(0, end);
    rest = end == std::string_view::npos ? std::string_view{}
                                         : rest.substr(end + 1);
    const auto equals = entry.find('=');
    if (equals == std::string_view::npos || entry.substr(0, equals) != module) {
      continue;
    }
    auto names = entry.substr(equals + 1);
    while (!names.empty()) {
      const auto comma = names.find(',');
      if (const auto name = names.substr(0, comma); !name.empty()) {
        AppendUnique(libs, name);
      }
      names = comma == std::string_view::npos ? std::string_view{}
                                              : names.substr(comma + 1);
    }
  }
}
}  // namespace

bool ValidDeclaredLinkLibrary(std::string_view name) {
  if (name.empty() || name.size() > max_link_library_name ||
      name.front() == '-' || name.front() == '.' || name.back() == '.' ||
      name.find("..") != std::string_view::npos) {
    return false;
  }
  for (const char c : name) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool ValidateDeclaredLinkLibraries(const Program& program) {
  Source* root_source =
      program.m_Units.empty() ? nullptr : program.m_Units[0]->m_Source;
  auto fail_at = [&](const Unit& unit, std::string message, Span span) -> bool {
    RecordFailure(*unit.m_Source, Diagnostic{"E0801", std::move(message), span,
                                           unit.m_Source->Locate(span)});
    if (root_source && unit.m_Source != root_source &&
        !unit.m_Source->m_Diagnostics.empty()) {
      root_source->m_Diagnostics.push_back(unit.m_Source->m_Diagnostics.back());
    }
    return false;
  };
  std::set<std::string, std::less<>> program_libs;
  std::vector<std::string_view> names;
  auto check_annotations =
      [&](const Unit& unit, const std::vector<BuiltinAnnotation>& anns,
          bool allow_extern,
          std::set<std::string, std::less<>>& mod_libs) -> bool {
        std::optional<Span> vendor_span;
        bool has_library = false;
        for (const auto& a : anns) {
          if (a.m_Space == "link" && a.m_Name == "vendor") {
            if (!allow_extern) {
              return fail_at(
                  unit,
                  "'@link::vendor' attaches only to an 'extern' function "
                  "or 'extern' "
                  "variable",
                  a.m_Span);
            }
            vendor_span = a.m_Span;
            continue;
          }
          if (a.m_Space != "link" || a.m_Name != "library") {
            continue;
          }
          has_library = true;
          if (!allow_extern) {
            return fail_at(
                unit,
                "'@link::library' attaches only to an 'extern' function or "
                "'extern' variable",
                a.m_Span);
          }
          names.clear();
          CollectAnnotationLibraryNames(a, names);
          if (names.size() > max_link_libraries) {
            return fail_at(unit,
                           "'@link::library' lists more than " +
                               std::to_string(max_link_libraries) +
                               " libraries",
                           a.m_Span);
          }
          for (const auto name : names) {
            if (!ValidDeclaredLinkLibrary(name)) {
              return fail_at(
                  unit,
                  "invalid library name '" + std::string(name) +
                      "' in '@link::library': use 1.." +
                      std::to_string(max_link_library_name) +
                      " ASCII alphanumeric, '_', '-', or '.' characters "
                      "(no leading '-' "
                      "or '.', no trailing '.', no '..')",
                  a.m_Span);
            }
            mod_libs.emplace(name);
            if (mod_libs.size() > max_link_libraries) {
              return fail_at(unit,
                             "module exceeds maximum of " +
                                 std::to_string(max_link_libraries) +
                                 " distinct '@link::library' libraries",
                             a.m_Span);
            }
            program_libs.emplace(name);
            if (program_libs.size() > max_link_libraries) {
              return fail_at(unit,
                             "program exceeds maximum of " +
                                 std::to_string(max_link_libraries) +
                                 " distinct '@link::library' libraries",
                             a.m_Span);
            }
          }
        }
        if (vendor_span && !has_library) {
          return fail_at(
              unit,
              "'@link::vendor' requires '@link::library(...)' on the same "
              "declaration",
              *vendor_span);
        }
        return true;
      };
  for (const auto& unit : program.m_Units) {
    std::set<std::string, std::less<>> mod_libs;
    for (const auto& f : unit->m_Module.m_Functions) {
      if (!check_annotations(*unit, f.m_Annotations,
                             f.m_CAbi == Function::CAbi::Extern && !f.m_Builtin,
                             mod_libs)) {
        return false;
      }
    }
    for (const auto& g : unit->m_Module.m_Globals) {
      if (!check_annotations(*unit, g.m_Annotations, g.m_CExtern, mod_libs)) {
        return false;
      }
    }
  }
  return true;
}

namespace {
std::expected<ProgramLinkDemands, std::string> CollectProgramLinkDemandsImpl(
    const Program& program, const Partition& cgus,
    std::expected<fs::path, std::string> (*resolve_vendor_root)(),
    fs::path (*resolve_vendor_root_legacy)()) {
  ProgramLinkDemands out;
  std::optional<fs::path> resolved_vendor_dir;
  std::optional<std::string> vendor_error;
  auto vendor_dir = [&]() -> const fs::path* {
    if (!resolved_vendor_dir && !vendor_error) {
      if (resolve_vendor_root) {
        auto resolved = resolve_vendor_root();
        if (!resolved) {
          vendor_error = std::move(resolved.error());
          return nullptr;
        }
        resolved_vendor_dir = std::move(*resolved);
      } else if (resolve_vendor_root_legacy) {
        resolved_vendor_dir = resolve_vendor_root_legacy();
      } else {
        resolved_vendor_dir.emplace();
      }
    }
    return vendor_error ? nullptr : &*resolved_vendor_dir;
  };
  auto record_from_annotations =
      [&](size_t unit_idx, const std::vector<BuiltinAnnotation>& anns) {
        if (unit_idx >= program.m_Units.size()) {
          return;
        }
        bool marked_vendor = false;
        for (const auto& a : anns) {
          if (a.m_Space == "link" && a.m_Name == "vendor") {
            marked_vendor = true;
            break;
          }
        }
        std::vector<std::string_view> names;
        for (const auto& a : anns) {
          if (a.m_Space != "link" || a.m_Name != "library") {
            continue;
          }
          names.clear();
          CollectAnnotationLibraryNames(a, names);
          for (const auto name : names) {
            if (!ValidDeclaredLinkLibrary(name)) {
              continue;
            }
            bool is_vendor = marked_vendor;
            if (!is_vendor) {
              std::error_code ec;
              const auto* vdir = vendor_dir();
              if (!vdir) {
                return;
              }
              is_vendor = !vdir->empty() &&
                          fs::is_regular_file(*vdir / name / "DEPS", ec);
            }
            if (is_vendor) {
              AppendUnique(out.vendor_needed, name);
            } else {
              AppendUnique(out.system_links, name);
            }
          }
        }
      };
  for (const auto& [unit_idx, fn] : cgus.m_ReachedExternFunctions) {
    if (fn) {
      record_from_annotations(unit_idx, fn->m_Annotations);
      if (vendor_error) {
        return std::unexpected(std::move(*vendor_error));
      }
    }
  }
  for (const auto& [unit_idx, gl] : cgus.m_ReachedExternGlobals) {
    if (gl) {
      record_from_annotations(unit_idx, gl->m_Annotations);
      if (vendor_error) {
        return std::unexpected(std::move(*vendor_error));
      }
    }
  }
  if (const auto fixture_env = TryEnvironmentValue("AGNI_INTERNAL_VENDOR_LINKS");
      fixture_env && *fixture_env && !(*fixture_env)->empty()) {
    for (const auto& unit : program.m_Units) {
      AppendFixtureVendorLinks(**fixture_env, unit->m_Module.m_Name,
                               out.vendor_needed);
    }
  }
  return out;
}
}  // namespace

std::expected<ProgramLinkDemands, std::string> TryCollectProgramLinkDemands(
    const Program& program, const Partition& cgus,
    std::expected<fs::path, std::string> (*resolve_vendor_root)()) {
  return CollectProgramLinkDemandsImpl(program, cgus, resolve_vendor_root,
                                       nullptr);
}

ProgramLinkDemands CollectProgramLinkDemands(
    const Program& program, const Partition& cgus,
    fs::path (*resolve_vendor_root)()) {
  auto result = CollectProgramLinkDemandsImpl(program, cgus, nullptr,
                                              resolve_vendor_root);
  return result ? std::move(*result) : ProgramLinkDemands{};
}

std::vector<std::string_view> VendorArchiveSystemLinks(
    std::string_view vendor_lib, std::string_view os) {
  if (vendor_lib == "aws-lc") {
    if (os == "windows") {
      return {"advapi32"};
    }
    if (os == "linux") {
      return {"pthread"};
    }
  } else if (vendor_lib == "argon2" || vendor_lib == "sqlite") {
    if (os == "linux") {
      return {"pthread"};
    }
  } else if (vendor_lib == "ngtcp2") {
    if (os == "windows") {
      return {"ws2_32"};
    }
  }
  return {};
}
}  // namespace Agni
