#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>

#include "analysis/ModuleAdmission.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Unit.hpp"
#include "modules/InputLog.hpp"
#include "modules/Loader.hpp"
#include "modules/PathScope.hpp"
#include "source/BodySkips.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceOrigin.hpp"
#include "source/Span.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"

namespace Agni::modules_internal {

std::string ModuleLoader::ImportSpelling(const std::string& path) {
  std::string result;
  for (char c : path) {
    if (c == '.') {
      result += "::";
    } else {
      result += c;
    }
  }
  return result;
}

bool ModuleLoader::ResolveRequest(Unit& unit, const Import& import,
                                  const std::string& name, Request& result) {
  result = Request{};
  result.package_id = unit.package_id;
  result.logical_name = name;
  result.module_root = root_;
  if (source_plan_) {
    const auto& owner = source_plan_->m_Packages.at(unit.package_id);
    result.module_root = owner.m_SourceRoot;
    const auto dot = name.find('.');
    const auto alias = name.substr(0, dot);
    auto local = name;
    std::replace(local.begin(), local.end(), '.', '/');
    // The LSP workspace entry (partial load) imports every local module by its
    // logical name: a local module spelled like a dependency alias is that
    // local module, not the dependency, or it would never be indexed.
    auto found = owner.m_Dependencies.find(alias);
    // One probe of the local path per import: a second one would log a
    // duplicate inputs_log entry that every reuse check (analysis_session.cpp)
    // answers again.
    std::optional<bool> local_exists;
    const auto local_probe = [&](bool& exists) {
      if (!local_exists) {
        bool probed = false;
        if (!Probe(unit, import, result.module_root / (local + ".agni"),
                   probed)) {
          return false;
        }
        local_exists = probed;
      }
      exists = *local_exists;
      return true;
    };
    if (found != owner.m_Dependencies.end() && partial_ &&
        unit.source == &entry_) {
      bool exists = false;
      if (!local_probe(exists)) {
        return false;
      }
      if (exists) {
        found = owner.m_Dependencies.end();
      }
    }
    if (found != owner.m_Dependencies.end()) {
      bool exists = false;
      if (!local_probe(exists)) {
        return false;
      }
      if (exists || names_.contains(unit.package_id + '.' + name)) {
        FailAndStop(
            *unit.source, "E0113",
            "dependency alias conflicts with a local module: '" + alias + "'",
            import.span);
        return false;
      }
      result.package_id = found->second;
      const auto& target = source_plan_->m_Packages.at(result.package_id);
      result.module_root = target.m_SourceRoot;
      result.package_entry = dot == std::string::npos;
      if (result.package_entry) {
        result.path = target.m_Entry;
        result.allowed_root = target.m_Root;
      } else {
        result.logical_name = name.substr(dot + 1);
      }
    }
  }
  result.key =
      source_plan_
          ? result.package_id +
                (result.package_entry ? "#entry" : "." + result.logical_name)
          : name;
  if (!result.package_entry) {
    auto relative = result.logical_name;
    std::replace(relative.begin(), relative.end(), '.', '/');
    result.path = result.module_root / (relative + ".agni");
    result.allowed_root = result.module_root;
  }
  // D549 (lead override) + D554: `std` is a reserved root. A `std.*` module
  // always comes from the shipped stdlib/; a local file at that path would
  // shadow it (supply-chain confusion), so it is E0116 instead of a silent
  // override. Inside stdlib/ the two paths coincide.
  if (!result.package_entry && (name == "std" || name.starts_with("std."))) {
    const bool inside_std =
        !StdRoot().empty() && WithinRoot(result.path, StdRoot());
    if (!inside_std) {
      bool shadows_std = false;
      if (!Probe(unit, import, result.path, shadows_std)) {
        return false;
      }
      if (shadows_std) {
        FailAndStop(
            *unit.source, "E0116",
            "local module '" + ImportSpelling(import.path) +
                "' is under the reserved root 'std'; the shipped std cannot "
                "be shadowed - rename the local module",
            import.span);
        return false;
      }
    }
  }
  if (!result.package_entry && (name == "std" || name.starts_with("std.")) &&
      !StdRoot().empty()) {
    auto relative = name;
    std::replace(relative.begin(), relative.end(), '.', '/');
    result.module_root = result.allowed_root = StdRoot();
    result.path = result.module_root / (relative + ".agni");
    result.logical_name = name;
    result.key = "std#" + name;
    result.shipped_std = true;
  }
  return true;
}

bool ModuleLoader::ShippedStdEntry(const std::string& name) {
  if (StdRoot().empty() || (name != "std" && !name.starts_with("std."))) {
    return false;
  }
  std::error_code error;
  const auto path = WeaklyCanonicalPath(fs::path(entry_.m_Path), error);
  return !error && WithinRoot(path, StdRoot());
}

bool ModuleLoader::EntryFile(const fs::path& path) {
  bool result = Overlay(path) != nullptr;
  if (!result) {
    // P2 b3: one answer per package entry (asked once per load), not one per
    // call.
    if (const auto found = regular_memo_.find(path);
        found != regular_memo_.end()) {
      result = found->second.value;
    } else {
      std::error_code error;
      result = fs::is_regular_file(path, error) && !error;
      regular_memo_.emplace(path, Answer<bool>{result, error});
    }
  }
  RecordProbe(program_.inputs_log, InputProbe::Kind::Regular, path, result);
  return result;
}

bool ModuleLoader::EquivalentFiles(const fs::path& a, const fs::path& b) {
  // Unsaved documents have no file identity: compare their resolved paths
  // instead.
  bool both_exist = false;
  if (sources_) {
    std::error_code ec_a, ec_b;
    both_exist = fs::exists(a, ec_a) && !ec_a && fs::exists(b, ec_b) && !ec_b;
  }
  bool result = false;
  if (sources_ && !both_exist) {
    std::error_code ec_a, ec_b;
    const auto wa = fs::weakly_canonical(a, ec_a);
    const auto wb = fs::weakly_canonical(b, ec_b);
    result = !ec_a && !ec_b && wa == wb;
  } else {
    result = EquivalentOf(a, b);
  }
  RecordProbe(program_.inputs_log, InputProbe::Kind::Equivalent, a, result, b);
  return result;
}

void ModuleLoader::RecordUnusable(Unit& unit, const Import& import,
                                  const std::error_code& error) {
  if (error == std::errc::filename_too_long) {
    FailAndStop(*unit.source, "E0002",
                "module import '" + ImportSpelling(import.path) +
                    "' names a path longer than the host allows",
                import.span);
    return;
  }
  FailAndStop(*unit.source, "E0110",
              "cannot resolve module import '" + ImportSpelling(import.path) +
                  "': " + error.message(),
              import.span);
}

std::optional<SourceOrigin::DiskStamp> ModuleLoader::DiskStamp(
    const fs::path& path) {
  std::error_code error;
  SourceOrigin::DiskStamp stamp;
  stamp.m_Size = fs::file_size(path, error);
  if (!error) {
    stamp.m_Time = fs::last_write_time(path, error);
  }
  return error ? std::nullopt : std::optional{stamp};
}

bool ModuleLoader::ExactCase(const fs::path& path) {
  auto [found, fresh] = listings_.try_emplace(path.parent_path());
  Listing& listing = found->second;
  if (fresh) {
    std::error_code error;
    fs::directory_iterator it(path.parent_path(), error);
    for (const fs::directory_iterator end; !error && it != end;
         it.increment(error)) {
      listing.names.insert(it->path().filename());
    }
    listing.failed = static_cast<bool>(error);
  }
  return listing.failed || listing.names.contains(path.filename());
}

bool ModuleLoader::ProbePath(const fs::path& path, std::error_code& error) {
  bool found = Overlay(path) || ExistsOf(path, error);
  if (error) {
    return false;
  }
  if (found && !Overlay(path)) {
    found = ExactCase(path);
  }
  RecordProbe(program_.inputs_log, InputProbe::Kind::Exists, path, found);
  return found;
}

bool ModuleLoader::Probe(Unit& unit, const Import& import,
                         const fs::path& path, bool& found) {
  std::error_code error;
  found = ProbePath(path, error);
  if (error) {
    RecordUnusable(unit, import, error);
    return false;
  }
  return true;
}

bool ModuleLoader::Available(Unit& unit, const Import& import,
                             const Request& requested, bool& available) {
  if (names_.contains(requested.key)) {
    available = true;
    return true;
  }
  if (requested.path.empty()) {
    available = false;
    return true;
  }
  return Probe(unit, import, requested.path, available);
}

bool ModuleLoader::BuildRequestIfValid(const std::string& pkg_id,
                                       const std::string& name,
                                       Request& result) {
  result = Request{};
  result.package_id = pkg_id;
  result.logical_name = name;
  result.module_root = root_;
  if (source_plan_) {
    const auto& owner = source_plan_->m_Packages.at(pkg_id);
    result.module_root = owner.m_SourceRoot;
    const auto dot = name.find('.');
    const auto alias = name.substr(0, dot);
    auto local = name;
    std::replace(local.begin(), local.end(), '.', '/');
    if (auto found = owner.m_Dependencies.find(alias);
        found != owner.m_Dependencies.end()) {
      std::error_code ec;
      if (ProbePath(result.module_root / (local + ".agni"), ec) || ec ||
          names_.contains(pkg_id + '.' + name)) {
        return false;
      }
      result.package_id = found->second;
      const auto& target = source_plan_->m_Packages.at(result.package_id);
      result.module_root = target.m_SourceRoot;
      result.package_entry = dot == std::string::npos;
      if (result.package_entry) {
        result.path = target.m_Entry;
        result.allowed_root = target.m_Root;
      } else {
        result.logical_name = name.substr(dot + 1);
      }
    }
  }
  result.key =
      source_plan_
          ? result.package_id +
                (result.package_entry ? "#entry" : "." + result.logical_name)
          : name;
  if (!result.package_entry) {
    auto relative = result.logical_name;
    std::replace(relative.begin(), relative.end(), '.', '/');
    result.path = result.module_root / (relative + ".agni");
    result.allowed_root = result.module_root;
  }
  if (!result.package_entry && (name == "std" || name.starts_with("std."))) {
    const bool inside_std =
        !StdRoot().empty() && WithinRoot(result.path, StdRoot());
    std::error_code ec;
    if (!inside_std && (ProbePath(result.path, ec) || ec)) {
      return false;
    }
    if (!StdRoot().empty()) {
      auto relative = name;
      std::replace(relative.begin(), relative.end(), '.', '/');
      result.module_root = result.allowed_root = StdRoot();
      result.path = result.module_root / (relative + ".agni");
      result.logical_name = name;
      result.key = "std#" + name;
      result.shipped_std = true;
    }
  }
  return true;
}

fs::path ModuleLoader::WeaklyCanonicalPath(const fs::path& path,
                                           std::error_code& error) {
  fs::path result;
  if (const auto found = weak_memo_.find(path); found != weak_memo_.end()) {
    result = found->second.value;
    error = found->second.error;
  } else {
    result = fs::weakly_canonical(path, error);
    weak_memo_.emplace(
        path, Answer<fs::path>{result, error});  // package roots repeat
  }
  RecordProbe(program_.inputs_log, InputProbe::Kind::WeaklyCanonical, path,
              error ? std::string("!") : ProbePathBytes(result));
  return result;
}

}  // namespace Agni::modules_internal
