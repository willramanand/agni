#include "base/Hash.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "sema/surface/Describe.hpp"
#include "source/SourceFile.hpp"
#include "support/Fingerprint.hpp"

namespace Agni {

namespace {
Digest HashSurfaceFacet(std::string_view domain, std::string_view text) {
  Hasher hasher;
  hasher.Update(domain).Update(text);
  return hasher.GetDigest();
}

std::expected<SplitSurfaceHash, std::string> ComputeUnitSplitSurfaceHash(
    const Program& program, size_t unit) {
  const auto parts = DescribeInterface(program, unit);
  if (!parts) {
    return std::unexpected(parts.error());
  }
  return ComputeSplitSurfaceHash(parts->decl, parts->layout,
                                    parts->borrow_export, parts->inline_body);
}

bool ComputeModuleReplaceBit(const Module& module) {
  for (const auto& f : module.m_Functions) {
    if ((f.m_PublicSymbol || f.m_ConformanceStatement.has_value() ||
         !f.m_AlsoImplements.empty() || f.m_ConformanceQualifier.HasValue()) &&
        std::ranges::any_of(f.m_ReplacesParameters, [](bool b) { return b; })) {
      return true;
    }
  }
  for (const auto& fp : module.m_SynthesizedMethods) {
    if (fp && std::ranges::any_of(fp->m_ReplacesParameters,
                                  [](bool b) { return b; })) {
      return true;
    }
  }
  return false;
}

}  // namespace

SplitSurfaceHash ComputeSplitSurfaceHash(std::string_view decl_text,
                                            std::string_view layout_text,
                                            std::string_view borrow_text,
                                            std::string_view inline_text) {
  SplitSurfaceHash out;
  out.m_Decl = HashSurfaceFacet("crux-surface-decl-1\n", decl_text);
  out.m_Layout = HashSurfaceFacet("crux-surface-layout-1\n", layout_text);
  out.m_BorrowExport = HashSurfaceFacet("crux-surface-borrow-1\n", borrow_text);
  out.m_InlineBody = HashSurfaceFacet("crux-surface-inline-1\n", inline_text);
  return out;
}

std::expected<std::reference_wrapper<const std::string>, std::string>
DeepInterfaceHash(const Program& program, size_t unit) {
  if (unit >= program.m_Units.size()) {
    return std::unexpected("deep_interface_hash: unit index out of range");
  }
  if (!program.m_DeepInterfaceHashes) {
    program.m_DeepInterfaceHashes =
        std::make_unique<std::vector<std::string>>(program.m_Units.size());
  }
  auto& memo = *program.m_DeepInterfaceHashes;
  memo.resize(program.m_Units.size());
  // Iterative post-order walk: import chains may be arbitrarily deep (no
  // recursion limit). A unit is `open` from its first visit until hashed:
  // meeting an open unit again before it is hashed means a cycle (load_program
  // rejects them; the check keeps the walk finite anyway).
  std::vector<bool> open(program.m_Units.size(), false);
  std::vector<std::pair<size_t, bool>> pending{{unit, false}};
  while (!pending.empty()) {
    const auto [at, imports_done] = pending.back();
    pending.pop_back();
    if (!memo[at].empty()) {
      continue;
    }
    const auto imports_res = DeepImportOrder(program, at);
    if (!imports_res) {
      return std::unexpected(imports_res.error());
    }
    const auto& imports = *imports_res;
    if (!imports_done) {
      if (open[at]) {
        return std::unexpected("deep_interface_hash: import cycle");
      }
      open[at] = true;
      pending.emplace_back(at, true);
      for (auto import : imports) {
        if (memo[import].empty()) {
          if (open[import]) {
            return std::unexpected("deep_interface_hash: import cycle");
          }
          pending.emplace_back(import, false);
        }
      }
      continue;
    }
    // R5.3d: what each `pub import` resolves to is part of the facade's
    // interface, so a rebinding edit rekeys importers that name the item by
    // qualification.
    const auto reexports_res = ImportedSymbolIdentities(program, at, true);
    if (!reexports_res) {
      return std::unexpected(reexports_res.error());
    }
    const auto text =
        InterfaceText(program.m_Units[at]->m_Module) + "reexports\n" +
        *reexports_res;
    Hasher hasher;
    hasher.Update("crux-deep-16\n")
        .Update(std::to_string(text.size()) + '\n')
        .Update(text);
    for (auto import : imports) {
      if (memo[import].empty()) {
        // Unreachable: every import was pushed above this unit, so it is hashed
        // first.
        return std::unexpected("deep_interface_hash: import cycle");
      }
      hasher.Update(memo[import]);
    }
    memo[at] = hasher.GetHexDigest();
  }
  return std::cref(memo[unit]);
}

std::expected<SplitSurfaceHash, std::string> UnitSplitSurfaceHash(
    const Program& program, size_t unit) {
  if (unit >= program.m_Units.size() || !program.m_Units[unit]) {
    return std::unexpected(
        "unit_split_surface_hash: unit index out of range");
  }
  return ComputeUnitSplitSurfaceHash(program, unit);
}

bool UnitHasReplaceBit(const Program& program, size_t unit) {
  if (unit >= program.m_Units.size()) {
    return false;
  }
  return ComputeModuleReplaceBit(program.m_Units[unit]->m_Module);
}

Digest UnitSurfaceKey(const Program& program, size_t unit) {
  if (unit >= program.m_Units.size() || !program.m_Units[unit]) {
    return Digest{};
  }
  const auto& here = *program.m_Units[unit];
  Hasher hasher;
  hasher.Update("crux-unit-skey-1\n");
  const auto put = [&](std::string_view sv) {
    hasher.Update(std::to_string(sv.size()) + '\n').Update(sv);
  };
  put(here.m_Module.m_Name);
  put(here.m_PackageId);
  put(here.m_Source ? here.m_Source->m_Path : std::string_view{});
  return hasher.GetDigest();
}

namespace {
// interface_surface_hash: the units a `[A-Za-z0-9_.]` run of interface text
// names (a superset: a false match only folds one more surface). Canonical type
// names spell their module, so every module whose name is a dot prefix of a run
// counts; `::` reads as `.` (display_type spells `a::b::C` for module a.b's C
// in constant text). Source spellings (interface requirements, bounds) may go
// through `unit`'s own bindings instead, so a run's first segment is also
// looked up structurally: a module alias names its unit, a symbol alias its
// defining unit.
void NamedUnits(const Program::InterfaceSurfaces& surfaces, const Unit& unit,
                std::string_view spelled, std::vector<size_t>& out) {
  std::string text_buf;
  std::string_view view = spelled;
  if (spelled.find("::") != std::string_view::npos) {
    text_buf.reserve(spelled.size());
    for (size_t i = 0; i < spelled.size(); ++i) {
      if (spelled[i] == ':' && i + 1 < spelled.size() &&
          spelled[i + 1] == ':') {
        text_buf.push_back('.');
        ++i;
      } else {
        text_buf.push_back(spelled[i]);
      }
    }
    view = text_buf;
  }
  const auto word = [](char c) {
    const auto u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
           (u >= '0' && u <= '9') || c == '_' || c == '.';
  };
  const bool has_imports = !unit.m_Imports.empty();
  const bool has_sym_imports = !unit.m_ImportedSymbols.empty();
  std::string prefix;
  for (size_t i = 0; i < view.size();) {
    if (!word(view[i])) {
      ++i;
      continue;
    }
    size_t end = i;
    while (end < view.size() && word(view[end])) {
      ++end;
    }
    const auto run = view.substr(i, end - i);
    const size_t first_dot = run.find('.');
    if (has_imports || has_sym_imports) {
      prefix.assign(run.substr(0, first_dot));
      if (has_imports) {
        if (const auto it = unit.m_Imports.find(prefix);
            it != unit.m_Imports.end()) {
          out.push_back(it->second);
        }
      }
      if (has_sym_imports) {
        if (const auto it = unit.m_ImportedSymbols.find(prefix);
            it != unit.m_ImportedSymbols.end()) {
          out.push_back(it->second.m_Unit);
        }
      }
    }
    // Each dot prefix, then the whole run (transparent string_view lookup: zero
    // alloc).
    for (size_t dot = first_dot;; dot = run.find('.', dot + 1)) {
      const std::string_view seg = run.substr(0, dot);
      if (const auto it = surfaces.m_UnitsByModule.find(seg);
          it != surfaces.m_UnitsByModule.end()) {
        out.insert(out.end(), it->second.begin(), it->second.end());
      }
      if (dot == std::string_view::npos) {
        break;
      }
    }
    i = end;
  }
}
void EnsureInterfaceSurfaces(const Program& program) {
  if (!program.m_InterfaceSurfaces ||
      program.m_InterfaceSurfaces->m_Hashes.size() != program.m_Units.size()) {
    auto surfaces = std::make_unique<Program::InterfaceSurfaces>();
    surfaces->m_Hashes.resize(program.m_Units.size());
    surfaces->m_SplitHashes.resize(program.m_Units.size());
    surfaces->m_ReplaceBits.resize(program.m_Units.size(), 0);
    surfaces->m_InterfaceFingerprints.resize(program.m_Units.size());
    surfaces->m_UnitsByModule.reserve(program.m_Units.size());
    for (size_t i = 0; i < program.m_Units.size(); ++i) {
      surfaces->m_UnitsByModule[program.m_Units[i]->m_Module.m_Name].push_back(i);
    }
    program.m_InterfaceSurfaces = std::move(surfaces);
  }
}
struct PrecomputedSurface {
  bool ready = false;
  Hasher hasher;
  SplitSurfaceHash split{};
  bool replace_bit = false;
  std::pair<std::string, size_t> fp;
  std::vector<size_t> named;
  std::string error;
};
std::expected<void, std::string> PrepareUnitSurface(
    const Program& program, const Program::InterfaceSurfaces& surfaces,
    size_t at, const std::vector<size_t>& imports, PrecomputedSurface& out) {
  const auto& here = *program.m_Units[at];
  const auto& module = here.m_Module;
  const std::string surface = InterfaceText(module);
  const auto split_res = ComputeUnitSplitSurfaceHash(program, at);
  if (!split_res) {
    out.error = split_res.error();
    return std::unexpected(out.error);
  }
  out.split = *split_res;
  out.replace_bit = ComputeModuleReplaceBit(module);
  out.fp = {Fingerprint(surface), surface.size()};
  const auto reexports_res = ImportedSymbolIdentities(program, at, true);
  if (!reexports_res) {
    out.error = reexports_res.error();
    return std::unexpected(out.error);
  }
  const std::string& reexports = *reexports_res;
  const size_t total_len =
      surface.size() + 10 + reexports.size();  // "reexports\n" = 10
  char len_buf[32];
  const auto [len_end, ec] =
      std::to_chars(len_buf, len_buf + sizeof(len_buf) - 1, total_len);
  size_t len_chars =
      ec == std::errc{} ? static_cast<size_t>(len_end - len_buf) : 0;
  len_buf[len_chars++] = '\n';
  out.hasher = Hasher{};
  out.hasher.Update("crux-iface-5\n")
      .Update(len_buf, len_chars)
      .Update(surface)
      .Update("reexports\n")
      .Update(reexports);
  out.named.clear();
  NamedUnits(surfaces, here, surface, out.named);
  for (const auto& binding : here.m_ImportedSymbols) {
    if (binding.second.m_Reexported) {
      out.named.push_back(binding.second.m_Unit);
    }
  }
  if (std::ranges::any_of(module.m_Functions,
                          [](const Function& f) { return f.m_ConstFn; })) {
    out.named.insert(out.named.end(), imports.begin(), imports.end());
  }
  out.ready = true;
  return {};
}
}  // namespace
std::expected<void, std::string> PrecomputeInterfaceSurfaces(
    const Program& program, size_t workers) {
  const size_t count = program.m_Units.size();
  if (count == 0) {
    return {};
  }
  EnsureInterfaceSurfaces(program);
  auto& surfaces = *program.m_InterfaceSurfaces;
  auto& memo = surfaces.m_Hashes;
  std::vector<uint8_t> needed(count, 0);
  std::vector<size_t> to_compute;
  to_compute.reserve(count);
  std::vector<std::vector<size_t>> unit_imports(count);
  for (size_t i = 0; i < count; ++i) {
    auto order_res = DeepImportOrder(program, i);
    if (!order_res) {
      return std::unexpected(order_res.error());
    }
    unit_imports[i] = std::move(*order_res);
    for (const size_t imp : unit_imports[i]) {
      if (memo[imp].empty() && !needed[imp]) {
        needed[imp] = 1;
        to_compute.push_back(imp);
      }
    }
  }
  if (to_compute.empty()) {
    return {};
  }
  if (workers <= 1 || to_compute.size() < 4) {
    for (size_t i = 0; i < count; ++i) {
      for (const size_t imp : unit_imports[i]) {
        if (const auto hashed = InterfaceSurfaceHash(program, imp); !hashed) {
          return std::unexpected(hashed.error());
        }
      }
    }
    return {};
  }
  std::vector<PrecomputedSurface> pre(count);
  (void)RunPool(
      std::min(workers, to_compute.size()), to_compute.size(), [&](size_t idx) {
        const size_t at = to_compute[idx];
        return PrepareUnitSurface(program, surfaces, at, unit_imports[at],
                                  pre[at])
            .has_value();
      });
  for (size_t i = 0; i < to_compute.size(); ++i) {
    const size_t at = to_compute[i];
    if (!pre[at].error.empty()) {
      return std::unexpected(pre[at].error);
    }
  }
  // Fold in the exact same serial post-order as `for (i) for (imp :
  // deep_import_order(i))`.
  std::vector<uint8_t> open(count, 0);
  std::vector<std::pair<size_t, bool>> pending;
  std::vector<std::string_view> folded;
  for (size_t i = 0; i < count; ++i) {
    for (const size_t root : unit_imports[i]) {
      if (!memo[root].empty()) {
        continue;
      }
      open.assign(count, 0);
      pending.clear();
      pending.emplace_back(root, false);
      while (!pending.empty()) {
        const auto [at, imports_done] = pending.back();
        pending.pop_back();
        if (!memo[at].empty()) {
          continue;
        }
        const auto& imports = unit_imports[at];
        if (!imports_done) {
          if (open[at]) {
            return std::unexpected("interface_surface_hash: import cycle");
          }
          open[at] = 1;
          pending.emplace_back(at, true);
          for (const auto imp : imports) {
            if (memo[imp].empty()) {
              if (open[imp]) {
                return std::unexpected("interface_surface_hash: import cycle");
              }
              pending.emplace_back(imp, false);
            }
          }
          continue;
        }
        if (!pre[at].ready) {
          if (const auto prep = PrepareUnitSurface(
                  program, surfaces, at, unit_imports[at], pre[at]);
              !prep) {
            return std::unexpected(prep.error());
          }
        }
        surfaces.m_InterfaceFingerprints[at] = std::move(pre[at].fp);
        surfaces.m_SplitHashes[at] = pre[at].split;
        surfaces.m_ReplaceBits[at] = pre[at].replace_bit ? 1 : 0;
        folded.clear();
        for (const auto index : pre[at].named) {
          if (index != at && !memo[index].empty()) {
            folded.emplace_back(memo[index]);
          }
        }
        std::ranges::sort(folded);
        folded.erase(std::unique(folded.begin(), folded.end()), folded.end());
        for (const auto digest : folded) {
          pre[at].hasher.Update(digest);
        }
        memo[at] = pre[at].hasher.GetHexDigest();
      }
    }
  }
  return {};
}
std::expected<std::reference_wrapper<const std::string>, std::string>
InterfaceSurfaceHash(const Program& program, size_t unit) {
  if (unit >= program.m_Units.size()) {
    return std::unexpected("interface_surface_hash: unit index out of range");
  }
  EnsureInterfaceSurfaces(program);
  auto& surfaces = *program.m_InterfaceSurfaces;
  auto& memo = surfaces.m_Hashes;
  if (!memo[unit].empty()) {
    return std::cref(memo[unit]);
  }
  // The deep hash's iterative post-order walk over deep_import_order (no
  // recursion limit).
  std::vector<uint8_t> open(program.m_Units.size(), 0);
  std::vector<std::pair<size_t, bool>> pending{{unit, false}};
  std::vector<size_t> named;
  std::vector<std::string_view> folded;
  while (!pending.empty()) {
    const auto [at, imports_done] = pending.back();
    pending.pop_back();
    if (!memo[at].empty()) {
      continue;
    }
    const auto imports_res = DeepImportOrder(program, at);
    if (!imports_res) {
      return std::unexpected(imports_res.error());
    }
    const auto& imports = *imports_res;
    if (!imports_done) {
      if (open[at]) {
        return std::unexpected("interface_surface_hash: import cycle");
      }
      open[at] = 1;
      pending.emplace_back(at, true);
      for (auto import : imports) {
        if (memo[import].empty()) {
          if (open[import]) {
            return std::unexpected("interface_surface_hash: import cycle");
          }
          pending.emplace_back(import, false);
        }
      }
      continue;
    }
    const auto& here = *program.m_Units[at];
    const auto& module = here.m_Module;
    const auto surface = InterfaceText(module);
    surfaces.m_InterfaceFingerprints[at] = {Fingerprint(surface),
                                           surface.size()};
    const auto split_res = ComputeUnitSplitSurfaceHash(program, at);
    if (!split_res) {
      return std::unexpected(split_res.error());
    }
    surfaces.m_SplitHashes[at] = *split_res;
    surfaces.m_ReplaceBits[at] = ComputeModuleReplaceBit(module) ? 1 : 0;
    const auto reexports_res = ImportedSymbolIdentities(program, at, true);
    if (!reexports_res) {
      return std::unexpected(reexports_res.error());
    }
    const auto& reexports = *reexports_res;
    named.clear();
    NamedUnits(surfaces, here, surface, named);
    // A `pub import` names its defining unit by index, not by spelling: the
    // identity line spells `alias=kind:package:module:name`, and with an empty
    // package id (loose build)
    // `::module` read as a `.` run hid the module from the textual match.
    for (const auto& binding : here.m_ImportedSymbols) {
      if (binding.second.m_Reexported) {
        named.push_back(binding.second.m_Unit);
      }
    }
    if (std::ranges::any_of(module.m_Functions,
                            [](const Function& f) { return f.m_ConstFn; })) {
      named.insert(named.end(), imports.begin(), imports.end());
    }
    folded.clear();
    for (auto index : named) {
      if (index != at && !memo[index].empty()) {
        folded.emplace_back(memo[index]);
      }
    }
    // Sorted digests, not unit order: independent of unit indices and of how a
    // unit is named.
    std::ranges::sort(folded);
    folded.erase(std::unique(folded.begin(), folded.end()), folded.end());
    const size_t total_len = surface.size() + 10 + reexports.size();
    char len_buf[32];
    const auto [len_end, ec] =
        std::to_chars(len_buf, len_buf + sizeof(len_buf) - 1, total_len);
    size_t len_chars =
        ec == std::errc{} ? static_cast<size_t>(len_end - len_buf) : 0;
    len_buf[len_chars++] = '\n';
    Hasher hasher;
    hasher.Update("crux-iface-5\n")
        .Update(len_buf, len_chars)
        .Update(surface)
        .Update("reexports\n")
        .Update(reexports);
    for (const auto digest : folded) {
      hasher.Update(digest);
    }
    memo[at] = hasher.GetHexDigest();
  }
  return std::cref(memo[unit]);
}

}  // namespace Agni
