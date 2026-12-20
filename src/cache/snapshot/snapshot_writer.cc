#include "cache/snapshot/snapshot_writer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "build_cache.hpp"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/manifest.h"
#include "cache/snapshot/model_writer.h"
#include "cache/snapshot/pointer_lookup.h"
#include "cache/snapshot/program_tables.h"
#include "cache/snapshot/snapshot_store.h"
#include "cache/snapshot/source_stamp.h"
#include "hash.hpp"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "platform/environment.h"
#include "platform/file_stat.h"
#include "sema/substitution.h"

namespace crux {

namespace fs = std::filesystem;

namespace snapshot_internal {

namespace {

bool is_builtin_nominal(std::string_view name) {
  if (name == "void" || name == "bool" || name == "char" || name == "never") {
    return true;
  }
  if (Type{std::string(name)}.bits() != 0) {
    return true;
  }
  if (name.starts_with("Simd<")) {
    return true;
  }
  return false;
}

// Extracts every `shipped_std` module referenced by `type` (returns false if it
// references any non-std nominal or interface type!).
bool collect_type_std_modules(
    const Type& t, const Program& program, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods) {
  if (t.form == Type::Parameter) {
    // A checked parameter may have come from a non-root user module. Its scope
    // is persisted both on the leaf and in instance names, so only ship std
    // binders.
    if (!t.parameter_scope.empty()) {
      const auto& scope = t.parameter_scope.str();
      const auto split = scope.rfind(':');
      if (split == std::string::npos) {
        return false;
      }
      auto origin = scope.substr(0, split);
      if (!ptrs.knows_module(origin)) {
        return false;
      }
      out_mods.insert(std::move(origin));
    }
    return true;
  }
  if (t.form == Type::Named) {
    const std::string& n = t.name.str();
    // A checked const generic argument (e.g. the 8 in SmallList<T, 8>) is
    // encoded as a named type but contributes no module dependency.
    if (const_argument(t) || is_builtin_nominal(n)) {
      if (t.element &&
          !collect_type_std_modules(*t.element, program, ptrs, pure_nominals,
                                    instance_deps, out_mods)) {
        return false;
      }
      return true;
    }
    if (const auto it = ptrs.nominal_to_mod.find(n);
        it != ptrs.nominal_to_mod.end()) {
      out_mods.insert(it->second);
      return true;
    }
    if (pure_nominals.contains(n)) {
      if (const auto dit = instance_deps.find(n); dit != instance_deps.end()) {
        out_mods.insert(dit->second.begin(), dit->second.end());
      }
      return true;
    }
    return false;
  }
  if (t.form == Type::Interface) {
    if (t.params) {
      for (const auto& p : *t.params) {
        if (!collect_type_std_modules(p, program, ptrs, pure_nominals,
                                      instance_deps, out_mods)) {
          return false;
        }
      }
      if (t.element &&
          !collect_type_std_modules(*t.element, program, ptrs, pure_nominals,
                                    instance_deps, out_mods)) {
        return false;
      }
      return true;
    }
    const std::string& n = t.name.str();
    const auto dot = n.rfind('.');
    if (dot != std::string::npos) {
      const std::string mod = n.substr(0, dot);
      if (ptrs.knows_module(mod)) {
        out_mods.insert(mod);
        return true;
      }
    }
    return false;
  }
  if (t.element &&
      !collect_type_std_modules(*t.element, program, ptrs, pure_nominals,
                                instance_deps, out_mods)) {
    return false;
  }
  if (t.error &&
      !collect_type_std_modules(*t.error, program, ptrs, pure_nominals,
                                instance_deps, out_mods)) {
    return false;
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      if (!collect_type_std_modules(p, program, ptrs, pure_nominals,
                                    instance_deps, out_mods)) {
        return false;
      }
    }
  }
  return true;
}

std::string_view trim_ascii_ws(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' ||
                        s.front() == '\n' || s.front() == '\r')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' ||
                        s.back() == '\n' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return s;
}

std::vector<std::string_view> split_top_level_args(std::string_view s) {
  std::vector<std::string_view> parts;
  size_t depth = 0;
  size_t start = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c == '<' || c == '(' || c == '[') {
      ++depth;
    } else if ((c == '>' || c == ')' || c == ']') && depth > 0) {
      --depth;
    } else if (c == ',' && depth == 0) {
      parts.push_back(trim_ascii_ws(s.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= s.size()) {
    const auto tail = trim_ascii_ws(s.substr(start));
    if (!tail.empty()) {
      parts.push_back(tail);
    }
  }
  return parts;
}

bool is_const_literal_arg(std::string_view s) {
  if (s.empty()) {
    return false;
  }
  if (s == "true" || s == "false") {
    return true;
  }
  size_t i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
  if (i >= s.size()) {
    return false;
  }
  for (; i < s.size(); ++i) {
    if (s[i] < '0' || s[i] > '9') {
      return false;
    }
  }
  return true;
}

bool is_simple_ident(std::string_view s) {
  if (s.empty()) {
    return false;
  }
  const unsigned char c0 = static_cast<unsigned char>(s[0]);
  if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) {
    return false;
  }
  for (size_t i = 1; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
          (c >= '0' && c <= '9') || c == '_')) {
      return false;
    }
  }
  return true;
}

bool collect_target_key_std_modules(
    const std::string& raw_target, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods, size_t depth = 0,
    bool allow_type_param = false) {
  if (depth > 64) {
    return false;
  }
  const std::string_view tv = trim_ascii_ws(raw_target);
  if (tv.empty()) {
    return false;
  }
  const std::string target = normalize_display_dots(tv);
  if (const auto it = ptrs.nominal_to_mod.find(target);
      it != ptrs.nominal_to_mod.end()) {
    out_mods.insert(it->second);
    return true;
  }
  if (pure_nominals.contains(target)) {
    if (const auto dit = instance_deps.find(target);
        dit != instance_deps.end()) {
      out_mods.insert(dit->second.begin(), dit->second.end());
    }
    return true;
  }
  if (is_builtin_nominal(target) || target == "Slice" || target == "SliceMut" ||
      target == "Option" || target == "Result" || target == "void" ||
      target == "never" || target == "Self" || is_const_literal_arg(tv)) {
    return true;
  }
  // Strip reference / ownership / pointer / const prefixes recursively.
  for (const std::string_view prefix :
       {"&mut ", "&", "own ", "const ", "*mut ", "*const ", "*"}) {
    if (tv.starts_with(prefix)) {
      return collect_target_key_std_modules(
          std::string(tv.substr(prefix.size())), ptrs, pure_nominals,
          instance_deps, out_mods, depth + 1, allow_type_param);
    }
  }
  // Optional suffix `T?`
  if (tv.size() > 1 && tv.back() == '?') {
    return collect_target_key_std_modules(
        std::string(tv.substr(0, tv.size() - 1)), ptrs, pure_nominals,
        instance_deps, out_mods, depth + 1, allow_type_param);
  }
  // Array suffix `T[N]`
  if (tv.size() > 2 && tv.back() == ']') {
    size_t d = 0;
    for (size_t i = tv.size(); i-- > 0;) {
      if (tv[i] == ']') {
        ++d;
      } else if (tv[i] == '[') {
        --d;
        if (d == 0) {
          return collect_target_key_std_modules(
              std::string(tv.substr(0, i)), ptrs, pure_nominals, instance_deps,
              out_mods, depth + 1, allow_type_param);
        }
      }
    }
  }
  // Tuple `(A, B, ...)`
  if (tv.size() >= 2 && tv.front() == '(' && tv.back() == ')') {
    const auto elems = split_top_level_args(tv.substr(1, tv.size() - 2));
    for (const auto e : elems) {
      if (!collect_target_key_std_modules(std::string(e), ptrs, pure_nominals,
                                          instance_deps, out_mods, depth + 1,
                                          allow_type_param)) {
        return false;
      }
    }
    return true;
  }
  // Composite generic / wrapper `Base<Arg1, Arg2, ...>` (e.g. `Slice<T>`,
  // `SliceMut<T>`, `Option<T>`, `Result<T, E>`, `std.collection.ArrayList<T>`)
  if (tv.back() == '>') {
    size_t d = 0;
    size_t lt = std::string_view::npos;
    for (size_t i = tv.size(); i-- > 0;) {
      if (tv[i] == '>') {
        ++d;
      } else if (tv[i] == '<') {
        --d;
        if (d == 0) {
          lt = i;
          break;
        }
      }
    }
    if (lt != std::string_view::npos && lt > 0) {
      const std::string base(trim_ascii_ws(tv.substr(0, lt)));
      if (!collect_target_key_std_modules(base, ptrs, pure_nominals,
                                          instance_deps, out_mods, depth + 1,
                                          allow_type_param)) {
        return false;
      }
      const auto args =
          split_top_level_args(tv.substr(lt + 1, tv.size() - lt - 2));
      for (const auto a : args) {
        if (!collect_target_key_std_modules(std::string(a), ptrs, pure_nominals,
                                            instance_deps, out_mods, depth + 1,
                                            allow_type_param)) {
          return false;
        }
      }
      return true;
    }
  }
  if (allow_type_param && is_simple_ident(tv)) {
    return true;
  }
  return false;
}

bool collect_args_text_std_modules(
    std::string_view args_text, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods) {
  const auto trimmed = trim_ascii_ws(args_text);
  if (trimmed.empty()) {
    return true;
  }
  for (const auto arg : split_top_level_args(trimmed)) {
    if (!collect_target_key_std_modules(std::string(arg), ptrs, pure_nominals,
                                        instance_deps, out_mods, 0, true)) {
      return false;
    }
  }
  return true;
}
std::vector<std::string> to_sorted_vec(const std::set<std::string>& s) {
  return {s.begin(), s.end()};
}

}  // namespace

std::optional<std::string> serialize_snapshot_impl(
    const Digest& secret, const Digest& context_digest, const Program& program,
    const fs::path& root_dir, const PtrLookup& ptrs,
    const std::vector<size_t>& owned_unit_indices,
    const StdSnapshot* existing_to_merge, bool is_pkg_mode) {
  const bool trace_pkg =
      is_pkg_mode && EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
                         std::optional<std::string>("1");
  auto fail_snap = [&](const char* why) -> std::optional<std::string> {
    if (trace_pkg) {
      std::fprintf(stderr, "[pkg-snap] fail_snap: %s\n", why);
    }
    return std::nullopt;
  };
  if (ptrs.std_modules.empty() || owned_unit_indices.empty() ||
      owned_unit_indices.size() > std_snapshot_max_units) {
    return fail_snap("empty_or_too_many_units");
  }

  const bool strict_std_audit =
      !is_pkg_mode && EnvironmentValue("AGNI_INTERNAL_STD_SNAPSHOT_STRICT") ==
                          std::optional<std::string>("1");

  // Refuse if any owned unit had diagnostics, warnings, summary-skipped bodies
  // or embeds â€” a snapshot must be 100% clean, complete, and self-contained.
  std::vector<size_t> valid_unit_indices;
  valid_unit_indices.reserve(owned_unit_indices.size());
  for (const size_t i : owned_unit_indices) {
    const auto& u = *program.units[i];
    if (!u.source || !u.source->diagnostics.empty() ||
        !u.source->warnings.empty() || (!is_pkg_mode && !u.embedded.empty()) ||
        !u.module.embeds.empty() || !u.module.condition_blocks.empty()) {
      return fail_snap("unit_not_clean_or_embeds");
    }
    const auto refuse_async = [&](const Function& f, const char* why) {
      if (strict_std_audit) {
        std::fprintf(stderr, "internal: std.cxmod refuses %s: %s `%s`\n",
                     u.module.name.c_str(), why, f.name.c_str());
        std::fflush(stderr);
        std::_Exit(70);
      }
      return std::nullopt;
    };
    for (const auto& f : u.module.functions) {
      if (f.summary_skipped || f.lazy_body.end != 0) {
        return fail_snap("lazy_or_skipped_fn");
      }
      if (f.async_body || (f.async_function != (f.async_op && f.async_poll))) {
        return refuse_async(f, "async fn with incomplete wiring");
      }
    }
    for (const auto& fp : u.module.synthesized_methods) {
      if (fp && (fp->summary_skipped || fp->lazy_body.end != 0)) {
        return fail_snap("lazy_synth");
      }
      if (fp && fp->async_function) {
        return refuse_async(*fp, "synthesized async method");
      }
    }
    valid_unit_indices.push_back(i);
  }

  auto touches_owned = [&](const std::set<std::string>& deps) -> bool {
    if (!is_pkg_mode) {
      return true;
    }
    for (const auto& d : deps) {
      if (ptrs.std_modules.contains(d)) {
        return true;
      }
    }
    return false;
  };

  // 1. Serialize each fresh owned unit into a self-contained blob.
  struct UnitRecord {
    StdSnapshotUnitIndex index;
    std::string source_bytes;
    std::string blob_bytes;
  };
  std::map<std::string, UnitRecord> merged_units;
  const int64_t now_ns = std_snapshot_now_ns();

  for (const size_t idx : valid_unit_indices) {
    const auto& u = *program.units[idx];
    std::error_code ec;
    const fs::path rel = fs::path(u.source->path).lexically_relative(root_dir);
    if (rel.empty() || *rel.begin() == "..") {
      return fail_snap("bad_rel_path");
    }
    FileStatMeta st{};
    if (u.read_stat) {
      st = *u.read_stat;
    } else if (auto q = query_file_stat(fs::path(u.source->path))) {
      st = *q;
    } else {
      return fail_snap("no_stat");
    }
    if (st.size != u.source->text.size()) {
      return fail_snap("stat_size_mismatch");
    }

    BinWriter bw;
    AstWriter aw{bw, ptrs, true};
    aw.write_unit_blob(u, is_pkg_mode);
    if (!aw.ok || bw.failed) {
      if (EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
          std::optional<std::string>("1")) {
        std::fprintf(stderr, "[pkg-snap] drop unit blob: %s\n",
                     u.module.name.c_str());
      }
      return std::nullopt;
    }

    UnitRecord rec;
    rec.index.module_name = u.module.name;
    rec.index.rel_path = rel.generic_string();
    rec.index.runtime_path = u.runtime_path;
    Hasher sh;
    sh.update(u.source->text);
    rec.index.source_blake3 = sh.digest();
    rec.index.stat = st;
    rec.index.stored_at_ns = now_ns;
    std::set<std::string> deps;
    for (const auto& [_, dep_idx] : u.imports) {
      if (dep_idx < program.units.size() &&
          ptrs.std_modules.contains(program.units[dep_idx]->module.name)) {
        deps.insert(program.units[dep_idx]->module.name);
      }
    }
    for (const auto& [_, sym] : u.imported_symbols) {
      if (sym.unit < program.units.size() &&
          ptrs.std_modules.contains(program.units[sym.unit]->module.name)) {
        deps.insert(program.units[sym.unit]->module.name);
      }
    }
    rec.index.dep_modules = to_sorted_vec(deps);
    rec.source_bytes = u.source->text;
    rec.blob_bytes = bw.finish_with_strings();
    merged_units.emplace(rec.index.module_name, std::move(rec));
  }

  // 2. Classify pure-`shipped_std` instances / tuples / closure envs / result
  // shapes (fixpoint).
  std::unordered_set<std::string> pure_nominals;
  std::unordered_map<std::string, std::set<std::string>> instance_deps;
  for (const auto& [n, m] : ptrs.nominal_to_mod) {
    pure_nominals.insert(n);
    instance_deps[n].insert(m);
  }

  std::vector<const Structure*> keep_struct_insts;
  std::vector<const Enumeration*> keep_enum_insts;
  std::vector<const Structure*> keep_tuples;
  std::vector<const Structure*> keep_closures;
  std::vector<const Enumeration*> keep_results;

  std::unordered_set<const void*> added;
  bool grew = true;
  while (grew) {
    grew = false;
    for (const auto& s : program.structure_instances) {
      if (!s || added.contains(s.get()) || s->poisoned) {
        continue;
      }
      if (!s->instance_of) {
        continue;
      }
      // A generic closure's env instance (`$closure0$env<R, F>`) needs its env
      // template kept first (its `instance_of` is written by name, resolved
      // after env decode).
      const auto env = ptrs.closure_env_to_mod.find(s->instance_of);
      const bool of_env = env != ptrs.closure_env_to_mod.end();
      if (of_env ? !added.contains(s->instance_of)
                 : !ptrs.struct_to_ref.contains(s->instance_of)) {
        continue;
      }
      const bool parametric = s->type.traits && s->type.traits->parametric;
      // In package mode `units[0]` is the package's entry module, not an
      // ephemeral root.
      if (!is_pkg_mode && parametric && s->root_made && !s->non_root_used) {
        continue;
      }
      std::set<std::string> deps;
      if (of_env) {
        deps = instance_deps[s->instance_of->type.name.str()];
        deps.insert(env->second);
      } else {
        deps.insert(ptrs.struct_to_ref.at(s->instance_of).module_name);
      }
      bool ok = true;
      for (const auto& a : s->instance_args) {
        if (!collect_type_std_modules(a, program, ptrs, pure_nominals,
                                      instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(s.get());
        pure_nominals.insert(s->type.name.str());
        instance_deps[s->type.name.str()] = std::move(deps);
        keep_struct_insts.push_back(s.get());
        grew = true;
      }
    }
    for (const auto& e : program.enumeration_instances) {
      if (!e || added.contains(e.get()) || e->poisoned) {
        continue;
      }
      if (!e->instance_of || !ptrs.enum_to_ref.contains(e->instance_of)) {
        continue;
      }
      const bool parametric = e->type.traits && e->type.traits->parametric;
      if (!is_pkg_mode && parametric && e->root_made && !e->non_root_used) {
        continue;
      }
      std::set<std::string> deps;
      deps.insert(ptrs.enum_to_ref.at(e->instance_of).module_name);
      bool ok = true;
      for (const auto& a : e->instance_args) {
        if (!collect_type_std_modules(a, program, ptrs, pure_nominals,
                                      instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(e.get());
        pure_nominals.insert(e->type.name.str());
        instance_deps[e->type.name.str()] = std::move(deps);
        keep_enum_insts.push_back(e.get());
        grew = true;
      }
    }
    for (const auto& t : program.tuple_structures) {
      if (!t || added.contains(t.get()) || t->poisoned) {
        continue;
      }
      const bool parametric = t->type.traits && t->type.traits->parametric;
      if (!is_pkg_mode && parametric && t->root_made && !t->non_root_used) {
        continue;
      }
      std::set<std::string> deps;
      bool ok = true;
      for (const auto& fld : t->fields) {
        if (!collect_type_std_modules(fld.type, program, ptrs, pure_nominals,
                                      instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(t.get());
        pure_nominals.insert(t->type.name.str());
        instance_deps[t->type.name.str()] = std::move(deps);
        keep_tuples.push_back(t.get());
        grew = true;
      }
    }
    for (const auto& c : program.closure_environments) {
      if (!c || added.contains(c.get()) || c->poisoned) {
        continue;
      }
      // A closure's env or, G5.0, an async fn's operation type.
      const Function* owner = c->closure ? c->closure : c->async_fn;
      if (!owner || !ptrs.fn_to_ref.contains(owner)) {
        continue;
      }
      std::set<std::string> deps;
      deps.insert(ptrs.fn_to_ref.at(owner).module_name);
      bool ok = true;
      for (const auto& fld : c->fields) {
        if (!collect_type_std_modules(fld.type, program, ptrs, pure_nominals,
                                      instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(c.get());
        pure_nominals.insert(c->type.name.str());
        instance_deps[c->type.name.str()] = std::move(deps);
        keep_closures.push_back(c.get());
        grew = true;
      }
    }
    for (const auto& rs : program.result_shapes) {
      if (!rs || added.contains(rs.get()) || rs->poisoned ||
          rs->post_check_only) {
        continue;
      }
      if (!ptrs.std_modules.contains(rs->module_name) &&
          rs->import_phase == Program::phase_never) {
        continue;
      }
      std::set<std::string> deps;
      if (!collect_type_std_modules(rs->type, program, ptrs, pure_nominals,
                                    instance_deps, deps)) {
        continue;
      }
      added.insert(rs.get());
      pure_nominals.insert(rs->name);
      instance_deps[rs->name] = std::move(deps);
      keep_results.push_back(rs.get());
      grew = true;
    }
  }

  // Std-pure instances (std template, std-only args) left out only because
  // their template has no snapshot ref: a warm build would miss them (the
  // `$closure0$env<R, F>` E0102 class).
  std::vector<std::string> unwritable;
  const auto audit_instance =
      [&](const void* inst, const std::string& name,
          const std::string& template_module, bool parametric, bool root_made,
          bool non_root_used, const std::vector<Type>& args) {
        if (added.contains(inst) ||
            (!is_pkg_mode && parametric && root_made && !non_root_used) ||
            !ptrs.std_modules.contains(template_module)) {
          return;
        }
        std::set<std::string> deps;
        for (const auto& a : args) {
          if (!collect_type_std_modules(a, program, ptrs, pure_nominals,
                                        instance_deps, deps)) {
            return;
          }
        }
        unwritable.push_back(name);
      };
  for (const auto& s : program.structure_instances) {
    if (s && !s->poisoned && s->instance_of) {
      audit_instance(s.get(), s->type.name.str(), s->instance_of->module_name,
                     s->type.traits && s->type.traits->parametric, s->root_made,
                     s->non_root_used, s->instance_args);
    }
  }
  for (const auto& e : program.enumeration_instances) {
    if (e && !e->poisoned && e->instance_of) {
      audit_instance(e.get(), e->type.name.str(), e->instance_of->module_name,
                     e->type.traits && e->type.traits->parametric, e->root_made,
                     e->non_root_used, e->instance_args);
    }
  }

  // 3. Serialize Program-level tables into `ProgramTablesBlob`.
  ProgramTablesBlob pt;
  pt.has_const_for = program.has_const_for;
  // Persist strictly `shipped_std` budget spend so union-merged snapshots never
  // accumulate user/root `alias_result_positions` or `type_name_bytes_spent`
  // across projects.
  pt.alias_result_positions = is_pkg_mode ? 0 : program.std_result_positions;
  uint64_t std_type_name_bytes = 0;
  std::unordered_set<std::string> owned_nominals;
  for (const size_t idx : valid_unit_indices) {
    const auto& u = *program.units[idx];
    if (is_pkg_mode) {
      if (u.package_result_positions > SIZE_MAX - pt.alias_result_positions) {
        return fail_snap("result_budget_overflow");
      }
      pt.alias_result_positions += u.package_result_positions;
    }
    for (const auto& st : u.module.structures) {
      std_type_name_bytes += st.type.name.str().size();
      owned_nominals.insert(st.type.name.str());
    }
    for (const auto& en : u.module.enumerations) {
      std_type_name_bytes += en.type.name.str().size();
      owned_nominals.insert(en.type.name.str());
    }
  }
  for (const Structure* s : keep_struct_insts) {
    std_type_name_bytes += s->type.name.str().size();
  }
  for (const Enumeration* e : keep_enum_insts) {
    std_type_name_bytes += e->type.name.str().size();
  }
  for (const Structure* s : keep_tuples) {
    std_type_name_bytes += s->type.name.str().size();
  }
  for (const Structure* s : keep_closures) {
    std_type_name_bytes += s->type.name.str().size();
  }
  for (const Enumeration* rs : keep_results) {
    std_type_name_bytes += rs->name.size();
  }
  pt.type_name_bytes_spent = std_type_name_bytes;

  // Closure envs before struct instances: an env instance whose template entry
  // was not written is dropped (its by-name ref would fail every hydrate ->
  // abort_all).
  std::unordered_set<const Structure*> written_envs;
  for (const Structure* s : keep_closures) {
    std::set<std::string> deps = instance_deps[s->type.name.str()];
    if (!touches_owned(deps)) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.write_structure(*s, true);
    if (!aw.ok || bw.failed) {
      continue;
    }
    written_envs.insert(s);
    owned_nominals.insert(s->type.name.str());
    pt.closure_environments.push_back(
        {s->type.name.str(), to_sorted_vec(deps), bw.finish_with_strings()});
  }
  // G5.0: a std async fn's unit blob names its operation type by name; without
  // that entry every hydrate of the unit aborts (a permanent warm miss). Refuse
  // to publish instead; under the STRICT audit fail loudly with the dropped
  // operation types.
  std::unordered_set<std::string> std_async_ops;
  // `<op>|<Iface>` / `<op>|<Iface>.<Assoc>` written below, for the STRICT audit
  // (review S2).
  std::unordered_set<std::string> op_tables_written;
  // keep_closures (a vector) drives the walk, not the pointer-keyed
  // written_envs: iteration order never depends on allocation addresses.
  for (const Structure* s : keep_closures) {
    if (s->async_fn && written_envs.contains(s)) {
      std_async_ops.insert(s->type.name.str());
    }
  }
  {
    std::vector<std::string> dropped_ops;
    // (Synthesized methods are never async: the unit refusal above rejects one
    // that is.)
    for (const size_t idx : valid_unit_indices) {
      for (const auto& f : program.units[idx]->module.functions) {
        if (f.async_function && !written_envs.contains(f.async_op)) {
          dropped_ops.push_back(f.async_op->type.name.str());
        }
      }
    }
    if (!dropped_ops.empty()) {
      if (strict_std_audit) {
        std::string names;
        for (const auto& n : dropped_ops) {
          names += (names.empty() ? "" : ", ") + n;
        }
        std::fprintf(stderr,
                     "internal: std.cxmod drops %zu std async operation "
                     "type(s) it cannot "
                     "write: %s\n",
                     dropped_ops.size(), names.c_str());
        std::fflush(stderr);
        std::_Exit(70);
      }
      return std::nullopt;
    }
  }
  // A package may have reused a concrete instance from a warm std or upstream
  // snapshot. The consuming build can start with a cold or narrower snapshot.
  // Keep the same concrete instances as a fresh check so reachability sees
  // their destructors. The loader coalesces by name after upstream hydration.
  // Parametric instances still belong to the modules defining their parameters.
  for (const Structure* s : keep_struct_insts) {
    if (ptrs.closure_env_to_mod.contains(s->instance_of) &&
        !written_envs.contains(s->instance_of)) {
      unwritable.push_back(s->type.name.str());
      continue;
    }
    std::set<std::string> deps = instance_deps[s->type.name.str()];
    const bool parametric = s->type.traits && s->type.traits->parametric;
    if (is_pkg_mode && parametric &&
        (s->snapshot_hydrated || !touches_owned(deps))) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.write_structure(*s, true);
    if (!aw.ok || bw.failed) {
      unwritable.push_back(s->type.name.str());
      continue;
    }
    owned_nominals.insert(s->type.name.str());
    pt.struct_instances.push_back(
        {s->type.name.str(), to_sorted_vec(deps), bw.finish_with_strings()});
  }
  for (const Enumeration* e : keep_enum_insts) {
    std::set<std::string> deps = instance_deps[e->type.name.str()];
    const bool parametric = e->type.traits && e->type.traits->parametric;
    if (is_pkg_mode && parametric &&
        (e->snapshot_hydrated || !touches_owned(deps))) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.write_enumeration(*e, true);
    if (!aw.ok || bw.failed) {
      unwritable.push_back(e->type.name.str());
      continue;
    }
    owned_nominals.insert(e->type.name.str());
    pt.enum_instances.push_back(
        {e->type.name.str(), to_sorted_vec(deps), bw.finish_with_strings()});
  }
  for (const Structure* s : keep_tuples) {
    std::set<std::string> deps = instance_deps[s->type.name.str()];
    // A reused tuple's fallback unit can be std even if the tuple occurs in
    // this package's API. Fresh tuples retain their real creator below:
    // pulling in tuples from a fresh std check would preempt its trait pass.
    const bool parametric = s->type.traits && s->type.traits->parametric;
    bool pkg_keep_tuple = (s->snapshot_hydrated && !parametric) ||
                          touches_owned(deps) || deps.empty();
    if (!pkg_keep_tuple && s->generic_unit) {
      if (const auto uit = ptrs.unit_to_mod.find(s->generic_unit);
          uit != ptrs.unit_to_mod.end()) {
        pkg_keep_tuple = ptrs.std_modules.contains(uit->second);
      }
    }
    if (is_pkg_mode &&
        (!pkg_keep_tuple || (s->snapshot_hydrated && parametric))) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.write_structure(*s, true);
    if (!aw.ok || bw.failed) {
      continue;
    }
    owned_nominals.insert(s->type.name.str());
    pt.tuple_structures.push_back(
        {s->type.name.str(), to_sorted_vec(deps), bw.finish_with_strings()});
  }
  // Debug assert (lanes / tests): a std-pure instance the snapshot cannot carry
  // is a warm-build miss waiting to happen; fail loudly instead of publishing
  // without it.
  if (!unwritable.empty() && strict_std_audit) {
    std::string names;
    for (const auto& n : unwritable) {
      names += (names.empty() ? "" : ", ") + n;
    }
    std::fprintf(
        stderr,
        "internal: std.cxmod drops %zu std instance(s) it cannot write: %s\n",
        unwritable.size(), names.c_str());
    std::fflush(stderr);
    std::_Exit(70);
  }
  for (const Enumeration* rs : keep_results) {
    std::set<std::string> deps = instance_deps[rs->name];
    const bool parametric = rs->type.traits && rs->type.traits->parametric;
    if (is_pkg_mode && parametric &&
        (rs->snapshot_hydrated || !touches_owned(deps))) {
      continue;
    }
    const std::string norm_mod =
        ptrs.std_modules.contains(rs->module_name)
            ? rs->module_name
            : (deps.empty() ? (is_pkg_mode ? *ptrs.std_modules.begin()
                                           : std::string("std"))
                            : *deps.begin());
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.write_enumeration(*rs, true, &norm_mod);
    if (!aw.ok || bw.failed) {
      continue;
    }
    owned_nominals.insert(rs->name);
    pt.result_shapes.push_back(
        {rs->name, to_sorted_vec(deps), bw.finish_with_strings()});
  }

  if (program.nominal_layouts) {
    for (const auto& [k, lay] : *program.nominal_layouts) {
      if (is_pkg_mode ? owned_nominals.contains(k)
                      : pure_nominals.contains(k)) {
        pt.nominal_layouts.emplace(k, lay);
      }
    }
  }
  if (program.nominal_depths) {
    for (const auto& [k, d] : *program.nominal_depths) {
      if (is_pkg_mode ? owned_nominals.contains(k)
                      : pure_nominals.contains(k)) {
        pt.nominal_depths.emplace(k, d);
      }
    }
  }

  // Track which (iface, target[, args_text]) conformances are owned by
  // `shipped_std` via `conformance_homes`, mapping to their defining home
  // module(s) so cross-module stdlib conformances NEVER leak when their home
  // module is not imported!
  std::map<std::tuple<const Interface*, std::string, std::string>, std::string>
      std_homes_exact;
  std::map<std::pair<const Interface*, std::string>, std::set<std::string>>
      std_homes_pair;
  for (const auto& [key, home] : program.conformance_homes) {
    const auto& [iface, target, args_text] = key;
    const auto iit = ptrs.iface_to_ref.find(iface);
    const auto mit = ptrs.mod_to_name.find(home);
    if (iit == ptrs.iface_to_ref.end() || mit == ptrs.mod_to_name.end()) {
      continue;
    }
    std::set<std::string> deps{iit->second.module_name, mit->second};
    if (!collect_target_key_std_modules(target, ptrs, pure_nominals,
                                        instance_deps, deps) ||
        !collect_args_text_std_modules(args_text, ptrs, pure_nominals,
                                       instance_deps, deps)) {
      continue;
    }
    std_homes_exact.emplace(std::tuple{iface, target, args_text}, mit->second);
    std_homes_pair[{iface, target}].insert(mit->second);
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.write_iface_ref(iface);
    bw.str(target);
    bw.str(args_text);
    aw.write_mod_ref(home);
    if (!aw.ok || bw.failed) {
      continue;
    }
    if (touches_owned(deps)) {
      std::string k = iit->second.module_name;
      k.push_back('#');
      k += std::to_string(iit->second.iface_idx);
      k.push_back('|');
      k += target;
      k.push_back('|');
      k += args_text;
      pt.conformance_homes.push_back(
          {std::move(k), to_sorted_vec(deps), bw.finish_with_strings()});
    }
  }

  auto split_target_args = [](const std::string& full_target,
                              std::string& base_target,
                              std::string& args_text) -> bool {
    if (const auto pipe = full_target.find('|'); pipe != std::string::npos) {
      base_target = full_target.substr(0, pipe);
      args_text = full_target.substr(pipe + 1);
      return true;
    }
    base_target = full_target;
    args_text.clear();
    return false;
  };
  auto lookup_conformance_homes =
      [&](const Interface* iface, const std::string& base_target,
          const std::string& args_text, bool has_args,
          bool allow_direct_nominal) -> std::vector<std::string> {
    std::vector<std::string> homes;
    if (has_args) {
      if (const auto it = std_homes_exact.find({iface, base_target, args_text});
          it != std_homes_exact.end()) {
        homes.push_back(it->second);
        return homes;
      }
    }
    if (const auto pit = std_homes_pair.find({iface, base_target});
        pit != std_homes_pair.end() && !pit->second.empty()) {
      homes.assign(pit->second.begin(), pit->second.end());
      return homes;
    }
    if (allow_direct_nominal && (ptrs.nominal_to_mod.contains(base_target) ||
                                 pure_nominals.contains(base_target))) {
      homes.emplace_back();  // empty = owned directly by the nominal's own
                             // module
    }
    return homes;
  };

  for (const auto& [iface, target] : program.conformances) {
    const auto iit = ptrs.iface_to_ref.find(iface);
    if (iit == ptrs.iface_to_ref.end()) {
      continue;
    }
    std::string base_target, args_text;
    const bool has_args = split_target_args(target, base_target, args_text);
    const auto homes =
        lookup_conformance_homes(iface, base_target, args_text, has_args, true);
    if (homes.empty()) {
      continue;
    }
    std::set<std::string> base_deps{iit->second.module_name};
    if (!collect_target_key_std_modules(base_target, ptrs, pure_nominals,
                                        instance_deps, base_deps) ||
        !collect_args_text_std_modules(args_text, ptrs, pure_nominals,
                                       instance_deps, base_deps)) {
      continue;
    }
    for (const auto& home_mod : homes) {
      std::set<std::string> deps = base_deps;
      if (!home_mod.empty()) {
        deps.insert(home_mod);
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.write_iface_ref(iface);
      bw.str(target);
      // Keep a conformance and its head in one entry. A partial hydration
      // must never restore a conditional implementation without its bounds.
      const auto heads = program.conformance_conditions.find({iface, target});
      std::vector<const Program::ConformanceHeads::value_type*> local_heads;
      if (heads != program.conformance_conditions.end()) {
        for (const auto& head : heads->second) {
          const auto owner = std_homes_exact.find({iface, target, head.first});
          if (owner == std_homes_exact.end()) {
            // Coherence permits a user module to add a specialization
            // for its own operand even when target and interface ship.
            const auto registered =
                program.conformance_homes.find({iface, target, head.first});
            if (registered != program.conformance_homes.end() &&
                std::ranges::any_of(program.units, [&](const auto& unit) {
                  return !ptrs.std_modules.contains(unit->module.name) &&
                         &unit->module == registered->second;
                })) {
              continue;
            }
            if (EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
                std::optional<std::string>("1")) {
              std::fprintf(stderr,
                           "[pkg-snap] drop conf head missing owner: %s|%s\n",
                           target.c_str(), head.first.c_str());
            }
            return std::nullopt;
          }
          if (owner->second == home_mod) {
            local_heads.push_back(&head);
          }
        }
        if (home_mod.empty() && local_heads.empty()) {
          // A direct nominal fallback must not invent an unconditional
          // implementation when the only head belongs to the user.
          continue;
        }
      }
      bw.varu(local_heads.size());
      for (const auto* head : local_heads) {
        bw.str(head->first);
        bw.varu(head->second.size());
        for (const auto& bounds : head->second) {
          bw.varu(bounds.size());
          for (const auto& [bound, arguments] : bounds) {
            aw.write_iface_ref(bound);
            bw.varu(arguments.size());
            for (const auto& argument : arguments) {
              if (!collect_type_std_modules(argument, program, ptrs,
                                            pure_nominals, instance_deps,
                                            deps)) {
                if (EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
                    std::optional<std::string>("1")) {
                  std::fprintf(stderr, "[pkg-snap] drop conf arg collect: %s\n",
                               target.c_str());
                }
                return std::nullopt;
              }
              aw.write_type(argument);
            }
          }
        }
      }
      if (!aw.ok || bw.failed) {
        if (EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
            std::optional<std::string>("1")) {
          std::fprintf(stderr, "[pkg-snap] drop conf aw: %s\n", target.c_str());
        }
        return std::nullopt;
      }
      std::string k = iit->second.module_name + "#" +
                      std::to_string(iit->second.iface_idx) + "|" + target;
      if (!home_mod.empty()) {
        k += "|@" + home_mod;
      }
      if (touches_owned(deps)) {
        pt.conformances.push_back(
            {k, to_sorted_vec(deps), bw.finish_with_strings()});
      }
      if (!has_args && std_async_ops.contains(base_target)) {
        op_tables_written.insert(base_target + "|" + iface->name);
      }
    }
  }

  for (const auto& [key, mp] : program.associated_types) {
    const auto& [iface, target] = key;
    const auto iit = ptrs.iface_to_ref.find(iface);
    if (iit == ptrs.iface_to_ref.end()) {
      continue;
    }
    std::string base_target, args_text;
    const bool has_args = split_target_args(target, base_target, args_text);
    auto homes = lookup_conformance_homes(iface, base_target, args_text,
                                          has_args, false);
    if (homes.empty() && !has_args && std_async_ops.contains(base_target)) {
      // G5.0: an async fn's operation type gets its `Operation.Output` /
      // `Iterator.Item` from the checker (no conformance statement, so no
      // home): owned by the op itself.
      homes.emplace_back();
    }
    if (homes.empty()) {
      continue;
    }
    std::set<std::string> base_deps{iit->second.module_name};
    if (!collect_target_key_std_modules(base_target, ptrs, pure_nominals,
                                        instance_deps, base_deps) ||
        !collect_args_text_std_modules(args_text, ptrs, pure_nominals,
                                       instance_deps, base_deps) ||
        !touches_owned(base_deps)) {
      continue;
    }
    bool ok = true;
    for (const auto& [_, t] : mp) {
      if (!collect_type_std_modules(t, program, ptrs, pure_nominals,
                                    instance_deps, base_deps)) {
        ok = false;
        break;
      }
    }
    if (!ok) {
      continue;
    }
    for (const auto& home_mod : homes) {
      std::set<std::string> deps = base_deps;
      if (!home_mod.empty()) {
        deps.insert(home_mod);
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.write_iface_ref(iface);
      bw.str(target);
      bw.varu(mp.size());
      for (const auto& [aname, t] : mp) {
        bw.str(aname);
        aw.write_type(t);
      }
      if (!aw.ok || bw.failed) {
        continue;
      }
      std::string k = iit->second.module_name + "#" +
                      std::to_string(iit->second.iface_idx) + "|" + target;
      if (!home_mod.empty()) {
        k += "|@" + home_mod;
      }
      pt.associated_types.push_back(
          {k, to_sorted_vec(deps), bw.finish_with_strings()});
      if (!has_args && std_async_ops.contains(base_target)) {
        for (const auto& [aname, _] : mp) {
          std::string table_key = base_target;
          table_key += '|';
          table_key += iface->name;
          table_key += '.';
          table_key += aname;
          op_tables_written.insert(std::move(table_key));
        }
      }
    }
  }
  // G5.0 review S2: a std operation type without its conformance or associated
  // type is a warm-build type error waiting to happen; the STRICT audit names
  // every gap.
  if (strict_std_audit) {
    std::vector<std::string> gaps;
    for (const Structure* s : keep_closures) {
      if (!s->async_fn || !written_envs.contains(s)) {
        continue;
      }
      const std::string name = s->type.name.str();
      const std::string conformance_key = name + "|Operation";
      const std::string assoc_key = conformance_key + ".Output";
      if (!op_tables_written.contains(conformance_key)) {
        gaps.push_back(name + " (conformance Operation)");
      }
      if (!op_tables_written.contains(assoc_key)) {
        gaps.push_back(name + " (associated type Operation.Output)");
      }
    }
    if (!gaps.empty()) {
      std::sort(gaps.begin(), gaps.end());
      std::string names;
      for (const auto& n : gaps) {
        names += (names.empty() ? "" : ", ") + n;
      }
      std::fprintf(stderr,
                   "internal: std.cxmod drops %zu std async operation table "
                   "entr(ies): %s\n",
                   gaps.size(), names.c_str());
      std::fflush(stderr);
      std::_Exit(70);
    }
  }

  for (const auto& [key, mp] : program.associated_consts) {
    const auto& [iface, target] = key;
    const auto iit = ptrs.iface_to_ref.find(iface);
    if (iit == ptrs.iface_to_ref.end()) {
      continue;
    }
    std::string base_target, args_text;
    const bool has_args = split_target_args(target, base_target, args_text);
    const auto homes = lookup_conformance_homes(iface, base_target, args_text,
                                                has_args, false);
    if (homes.empty()) {
      continue;
    }
    std::set<std::string> base_deps{iit->second.module_name};
    if (!collect_target_key_std_modules(base_target, ptrs, pure_nominals,
                                        instance_deps, base_deps) ||
        !collect_args_text_std_modules(args_text, ptrs, pure_nominals,
                                       instance_deps, base_deps) ||
        !touches_owned(base_deps)) {
      continue;
    }
    bool ok = true;
    for (const auto& [_, c] : mp) {
      const auto cit = ptrs.const_to_ref.find(c);
      if (cit == ptrs.const_to_ref.end()) {
        ok = false;
        break;
      }
      base_deps.insert(cit->second.module_name);
    }
    if (!ok) {
      continue;
    }
    for (const auto& home_mod : homes) {
      std::set<std::string> deps = base_deps;
      if (!home_mod.empty()) {
        deps.insert(home_mod);
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.write_iface_ref(iface);
      bw.str(target);
      bw.varu(mp.size());
      for (const auto& [cname, c] : mp) {
        bw.str(cname);
        aw.write_const_ref(c);
      }
      if (!aw.ok || bw.failed) {
        continue;
      }
      std::string k = iit->second.module_name + "#" +
                      std::to_string(iit->second.iface_idx) + "|" + target;
      if (!home_mod.empty()) {
        k += "|@" + home_mod;
      }
      pt.associated_consts.push_back(
          {k, to_sorted_vec(deps), bw.finish_with_strings()});
    }
  }

  for (const auto& [key, val] : program.conformance_methods) {
    const auto& [iface, target, args_text, req] = key;
    const auto& [fn, home] = val;
    const auto iit = ptrs.iface_to_ref.find(iface);
    const auto fit = ptrs.fn_to_ref.find(fn);
    const auto mit = ptrs.mod_to_name.find(home);
    if (iit == ptrs.iface_to_ref.end() || fit == ptrs.fn_to_ref.end() ||
        mit == ptrs.mod_to_name.end()) {
      continue;
    }
    std::set<std::string> deps{iit->second.module_name, fit->second.module_name,
                               mit->second};
    if (!collect_target_key_std_modules(target, ptrs, pure_nominals,
                                        instance_deps, deps) ||
        !collect_args_text_std_modules(args_text, ptrs, pure_nominals,
                                       instance_deps, deps) ||
        !touches_owned(deps)) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.write_iface_ref(iface);
    bw.str(target);
    bw.str(args_text);
    bw.str(req);
    aw.write_fn_ref(fn);
    aw.write_mod_ref(home);
    if (!aw.ok || bw.failed) {
      continue;
    }
    std::string k = iit->second.module_name;
    k.push_back('#');
    k += std::to_string(iit->second.iface_idx);
    k.push_back('|');
    k += target;
    k.push_back('|');
    k += args_text;
    k.push_back('|');
    k += req;
    pt.conformance_methods.push_back(
        {std::move(k), to_sorted_vec(deps), bw.finish_with_strings()});
  }

  // Union-merged `Structure::interface_methods` for all module-owned stdlib
  // structures and pure-stdlib instantiated structures/tuples/closures.
  auto emit_struct_iface_methods =
      [&](const Structure& st, const std::set<std::string>& struct_deps) {
        if (!st.interface_methods || st.type.name.empty()) {
          return;
        }
        const std::string struct_name = st.type.name.str();
        for (const auto& [mname, pair] : *st.interface_methods) {
          const auto fit = pair.first ? ptrs.fn_to_ref.find(pair.first)
                                      : ptrs.fn_to_ref.end();
          const auto mit = pair.second ? ptrs.mod_to_name.find(pair.second)
                                       : ptrs.mod_to_name.end();
          if (fit == ptrs.fn_to_ref.end() || mit == ptrs.mod_to_name.end()) {
            continue;
          }
          std::set<std::string> deps = struct_deps;
          deps.insert(fit->second.module_name);
          deps.insert(mit->second);
          BinWriter bw;
          AstWriter aw{bw, ptrs, true, &deps};
          bw.str(struct_name);
          bw.str(mname);
          aw.write_fn_ref(pair.first);
          aw.write_mod_ref(pair.second);
          if (!aw.ok || bw.failed) {
            continue;
          }
          std::string k = struct_name;
          k.push_back('|');
          k += mname;
          k.push_back('|');
          k += mit->second;
          pt.struct_interface_methods.push_back(
              {std::move(k), to_sorted_vec(deps), bw.finish_with_strings()});
        }
      };
  for (const size_t idx : valid_unit_indices) {
    const auto& u = *program.units[idx];
    const std::set<std::string> u_deps{u.module.name};
    for (const auto& st : u.module.structures) {
      emit_struct_iface_methods(st, u_deps);
    }
  }
  for (const Structure* s : keep_struct_insts) {
    const auto& deps = instance_deps[s->type.name.str()];
    if (!is_pkg_mode ||
        (owned_nominals.contains(s->type.name.str()) && touches_owned(deps))) {
      emit_struct_iface_methods(*s, deps);
    }
  }
  for (const Structure* s : keep_tuples) {
    const auto& deps = instance_deps[s->type.name.str()];
    if (!is_pkg_mode ||
        (owned_nominals.contains(s->type.name.str()) && touches_owned(deps))) {
      emit_struct_iface_methods(*s, deps);
    }
  }
  for (const Structure* s : keep_closures) {
    const auto& deps = instance_deps[s->type.name.str()];
    if (!is_pkg_mode ||
        (owned_nominals.contains(s->type.name.str()) && touches_owned(deps))) {
      emit_struct_iface_methods(*s, deps);
    }
  }

  if (program.non_root_body_checks) {
    const auto& checks = *program.non_root_body_checks;
    for (size_t idx = 0; idx < checks.const_for_reqs.size(); ++idx) {
      const auto& req = checks.const_for_reqs[idx];
      const auto fit = ptrs.fn_to_ref.find(req.fn);
      if (fit == ptrs.fn_to_ref.end() ||
          !ptrs.std_modules.contains(req.site_module)) {
        continue;
      }
      std::set<std::string> deps{fit->second.module_name, req.site_module};
      if (!collect_type_std_modules(req.target, program, ptrs, pure_nominals,
                                    instance_deps, deps)) {
        continue;
      }
      for (const auto& [_, bi] : req.bound.interfaces) {
        if (const auto bit = ptrs.iface_to_ref.find(bi);
            bit != ptrs.iface_to_ref.end()) {
          deps.insert(bit->second.module_name);
        }
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.write_fn_ref(req.fn);
      aw.write_type(req.target);
      aw.write_generic_param(req.bound);
      bw.span(req.loop_span);
      bw.str(req.site_module);
      bw.b(req.is_enum);
      if (!aw.ok || bw.failed) {
        continue;
      }
      const std::string k =
          fit->second.module_name + ":" + std::to_string(fit->second.kind) +
          ":" + std::to_string(fit->second.fn_idx) + ":" +
          std::to_string(req.loop_span.start) + ":" + req.bound.name;
      pt.const_for_reqs.push_back(
          {k, to_sorted_vec(deps), bw.finish_with_strings()});
    }
    for (size_t idx = 0; idx < checks.generic_edges.size(); ++idx) {
      const auto& edge = checks.generic_edges[idx];
      const auto caller_it = ptrs.fn_to_ref.find(edge.caller);
      const auto callee_it = ptrs.fn_to_ref.find(edge.callee);
      if (caller_it == ptrs.fn_to_ref.end() ||
          callee_it == ptrs.fn_to_ref.end()) {
        continue;
      }
      std::set<std::string> deps{caller_it->second.module_name,
                                 callee_it->second.module_name};
      bool ok = touches_owned(deps);
      for (const auto& a : edge.args) {
        if (!collect_type_std_modules(a, program, ptrs, pure_nominals,
                                      instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (!ok) {
        continue;
      }
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.write_fn_ref(edge.caller);
      aw.write_fn_ref(edge.callee);
      bw.varu(edge.args.size());
      for (const auto& a : edge.args) {
        aw.write_type(a);
      }
      if (!aw.ok || bw.failed) {
        continue;
      }
      const std::string payload = bw.finish_with_strings();
      Hasher kh;
      kh.update(payload);
      const std::string k = caller_it->second.module_name + ":" +
                            std::to_string(caller_it->second.kind) + ":" +
                            std::to_string(caller_it->second.fn_idx) + "->" +
                            callee_it->second.module_name + ":" +
                            std::to_string(callee_it->second.kind) + ":" +
                            std::to_string(callee_it->second.fn_idx) + ":" +
                            kh.hex_digest();
      pt.generic_edges.push_back({k, to_sorted_vec(deps), payload});
    }
    for (size_t idx = 0; idx < checks.static_assert_reqs.size(); ++idx) {
      const auto& req = checks.static_assert_reqs[idx];
      const auto fit = ptrs.fn_to_ref.find(req.fn);
      if (fit == ptrs.fn_to_ref.end() || !req.condition ||
          !ptrs.std_modules.contains(req.site_module)) {
        continue;
      }
      std::set<std::string> deps{fit->second.module_name, req.site_module};
      BinWriter bw;
      AstWriter aw{bw, ptrs, true, &deps};
      aw.write_fn_ref(req.fn);
      aw.write_opt_expr(req.condition);
      bw.str(req.message);
      bw.str(req.site_module);
      if (!aw.ok || bw.failed) {
        continue;
      }
      const std::string k =
          fit->second.module_name + ":" + std::to_string(fit->second.kind) +
          ":" + std::to_string(fit->second.fn_idx) + ":" +
          std::to_string(req.condition->span.start) + ":" + req.message;
      pt.static_assert_reqs.push_back(
          {k, to_sorted_vec(deps), bw.finish_with_strings()});
    }
  }

  // 4. Optional union-merge of untouched valid units & Program tables from
  // `existing_to_merge`.
  if (existing_to_merge &&
      digest_equal(existing_to_merge->context_digest, context_digest)) {
    for (const auto& eu : existing_to_merge->units) {
      if (merged_units.contains(eu.module_name)) {
        continue;
      }
      if (merged_units.size() >= std_snapshot_max_units) {
        break;
      }
      FileStatMeta dummy{};
      const fs::path full = root_dir / fs::path(eu.rel_path);
      if (!verify_std_snapshot_unit_fresh(eu, full, now_ns, dummy)) {
        continue;
      }
      const std::string_view existing_raw = existing_to_merge->raw_view();
      if (static_cast<size_t>(eu.source_offset) + eu.source_size >
              existing_raw.size() ||
          static_cast<size_t>(eu.blob_offset) + eu.blob_size >
              existing_raw.size()) {
        continue;
      }
      UnitRecord rec;
      rec.index = eu;
      rec.source_bytes.assign(existing_raw.data() + eu.source_offset,
                              eu.source_size);
      rec.blob_bytes.assign(existing_raw.data() + eu.blob_offset, eu.blob_size);
      merged_units.emplace(eu.module_name, std::move(rec));
    }

    // Keep only existing-only units whose transitive `dep_modules` are all in
    // `merged_units`.
    bool pruned = true;
    while (pruned) {
      pruned = false;
      for (auto it = merged_units.begin(); it != merged_units.end();) {
        bool deps_ok = true;
        for (const auto& d : it->second.index.dep_modules) {
          if (!merged_units.contains(d)) {
            deps_ok = false;
            break;
          }
        }
        if (!deps_ok) {
          it = merged_units.erase(it);
          pruned = true;
        } else {
          ++it;
        }
      }
    }

    const std::string_view existing_raw = existing_to_merge->raw_view();
    if (static_cast<size_t>(existing_to_merge->prog_offset) +
            existing_to_merge->prog_size <=
        existing_raw.size()) {
      ProgramTablesBlob ept_storage;
      const ProgramTablesBlob* ept_ptr = nullptr;
      if (existing_to_merge->raw_bytes.empty() &&
          existing_to_merge->decoded_prog_tables) {
        ept_ptr = static_cast<const ProgramTablesBlob*>(
            existing_to_merge->decoded_prog_tables.get());
      } else {
        const std::string_view ebytes(
            existing_raw.data() + existing_to_merge->prog_offset,
            existing_to_merge->prog_size);
        if (decode_program_tables(ebytes, ept_storage)) {
          ept_ptr = &ept_storage;
        }
      }
      if (ept_ptr) {
        const ProgramTablesBlob& ept = *ept_ptr;
        std::unordered_set<std::string> valid_mods;
        valid_mods.reserve(merged_units.size());
        for (const auto& [m, _] : merged_units) {
          valid_mods.insert(m);
        }
        pt.has_const_for = pt.has_const_for || ept.has_const_for;
        pt.alias_result_positions =
            std::max(pt.alias_result_positions, ept.alias_result_positions);
        pt.type_name_bytes_spent =
            std::max(pt.type_name_bytes_spent, ept.type_name_bytes_spent);
        merge_raw_entries(pt.struct_instances, ept.struct_instances,
                          valid_mods);
        merge_raw_entries(pt.enum_instances, ept.enum_instances, valid_mods);
        merge_raw_entries(pt.tuple_structures, ept.tuple_structures,
                          valid_mods);
        merge_raw_entries(pt.closure_environments, ept.closure_environments,
                          valid_mods);
        merge_raw_entries(pt.result_shapes, ept.result_shapes, valid_mods);
        for (const auto& [k, lay] : ept.nominal_layouts) {
          pt.nominal_layouts.try_emplace(k, lay);
        }
        for (const auto& [k, d] : ept.nominal_depths) {
          pt.nominal_depths.try_emplace(k, d);
        }
        merge_raw_entries(pt.conformances, ept.conformances, valid_mods);
        merge_raw_entries(pt.associated_types, ept.associated_types,
                          valid_mods);
        merge_raw_entries(pt.associated_consts, ept.associated_consts,
                          valid_mods);
        merge_raw_entries(pt.conformance_methods, ept.conformance_methods,
                          valid_mods);
        merge_raw_entries(pt.conformance_homes, ept.conformance_homes,
                          valid_mods);
        merge_raw_entries(pt.struct_interface_methods,
                          ept.struct_interface_methods, valid_mods);
        merge_raw_entries(pt.const_for_reqs, ept.const_for_reqs, valid_mods);
        merge_raw_entries(pt.generic_edges, ept.generic_edges, valid_mods);
        merge_raw_entries(pt.static_assert_reqs, ept.static_assert_reqs,
                          valid_mods);
      }
    }
  }

  // 5. Assemble final binary file:
  //    [48B header (magic + version + flags + MAC)]
  //    [context_digest (32B) + manifest_digest (32B) + prog_offset (4B) +
  //    prog_size (4B)] [unit_index_table] [program_tables_blob] [unit
  //    source_bytes & blob_bytes ...]
  const std::string prog_blob = encode_program_tables(pt);
  std::vector<UnitRecord*> ordered;
  ordered.reserve(merged_units.size());
  std::vector<StdSnapshotUnitIndex> manifest_units;
  manifest_units.reserve(merged_units.size());
  for (auto& [_, rec] : merged_units) {
    ordered.push_back(&rec);
    manifest_units.push_back(rec.index);
  }
  std::map<std::pair<std::string, std::string>, StdSnapshotExportRoute>
      merged_routes;
  if (program.snapshot_hydration) {
    for (const auto& route : program.snapshot_hydration->export_routes) {
      if (merged_units.contains(route.target_module) && !route.hops.empty() &&
          route.hops.size() <= std_snapshot_max_export_hops) {
        merged_routes.insert_or_assign({route.from_module, route.symbol_name},
                                       route);
      }
    }
  }
  if (existing_to_merge) {
    for (const auto& route : existing_to_merge->export_routes) {
      if (merged_units.contains(route.target_module) && !route.hops.empty() &&
          route.hops.size() <= std_snapshot_max_export_hops) {
        merged_routes.try_emplace({route.from_module, route.symbol_name},
                                  route);
      }
    }
  }
  std::vector<StdSnapshotExportRoute> ordered_routes;
  ordered_routes.reserve(
      std::min(merged_routes.size(), std_snapshot_max_export_routes));
  for (auto& [_, route] : merged_routes) {
    if (ordered_routes.size() >= std_snapshot_max_export_routes) {
      break;
    }
    ordered_routes.push_back(std::move(route));
  }

  const Digest manifest_digest =
      compute_manifest_digest(manifest_units, ordered_routes);

  // Compute exact index table size first using fixed-width u32 offsets so
  // offsets are known!
  auto build_index_body =
      [&](uint32_t prog_off,
          const std::vector<std::pair<uint32_t, uint32_t>>& src_offs,
          const std::vector<std::pair<uint32_t, uint32_t>>& blob_offs) {
        BinWriter w;
        w.bytes(context_digest.data(), hash_size);
        w.bytes(manifest_digest.data(), hash_size);
        w.u32(prog_off);
        w.u32(static_cast<uint32_t>(prog_blob.size()));
        w.varu(ordered.size());
        for (size_t i = 0; i < ordered.size(); ++i) {
          const auto& idx = ordered[i]->index;
          w.raw_str(idx.module_name);
          write_source_stamp(w, idx);
          w.varu(idx.dep_modules.size());
          for (const auto& d : idx.dep_modules) {
            w.raw_str(d);
          }
          w.u32(src_offs[i].first);
          w.u32(src_offs[i].second);
          w.u32(blob_offs[i].first);
          w.u32(blob_offs[i].second);
        }
        w.varu(ordered_routes.size());
        for (const auto& route : ordered_routes) {
          w.raw_str(route.from_module);
          w.raw_str(route.symbol_name);
          w.raw_str(route.target_module);
          w.raw_str(route.target_symbol);
          w.varu(route.hops.size());
          for (const auto& hop : route.hops) {
            w.raw_str(hop.module_name);
            write_source_stamp(w, hop);
            w.u32(hop.source_size);
          }
        }
        return std::move(w.buf);
      };

  std::vector<std::pair<uint32_t, uint32_t>> src_offs(ordered.size(), {0, 0});
  std::vector<std::pair<uint32_t, uint32_t>> blob_offs(ordered.size(), {0, 0});
  const std::string dry_index = build_index_body(0, src_offs, blob_offs);

  uint64_t cursor = std_snapshot_header_bytes + dry_index.size();
  if (cursor + prog_blob.size() > std_snapshot_max_bytes) {
    return fail_snap("prog_blob_too_big");
  }
  const auto prog_off = static_cast<uint32_t>(cursor);
  cursor += prog_blob.size();
  for (size_t i = 0; i < ordered.size(); ++i) {
    const auto ssz = ordered[i]->source_bytes.size();
    const auto bsz = ordered[i]->blob_bytes.size();
    if (cursor + ssz + bsz > std_snapshot_max_bytes) {
      return fail_snap("unit_blob_too_big");
    }
    src_offs[i] = {static_cast<uint32_t>(cursor), static_cast<uint32_t>(ssz)};
    cursor += ssz;
    blob_offs[i] = {static_cast<uint32_t>(cursor), static_cast<uint32_t>(bsz)};
    cursor += bsz;
  }
  const std::string final_index =
      build_index_body(prog_off, src_offs, blob_offs);
  if (final_index.size() != dry_index.size()) {
    return fail_snap("index_size_drift");
  }

  std::string out;
  out.reserve(static_cast<size_t>(cursor));
  out.append(std_snapshot_magic, sizeof(std_snapshot_magic));
  append_u32_le(out, std_snapshot_version);
  append_u32_le(out, 0u);
  out.append(hash_size, '\0');  // MAC placeholder at bytes 16..47
  out.append(final_index);
  out.append(prog_blob);
  for (const auto* rec : ordered) {
    out.append(rec->source_bytes);
    out.append(rec->blob_bytes);
  }
  if (out.size() > std_snapshot_max_bytes) {
    return std::nullopt;
  }

  const Digest mac = compute_snapshot_mac(
      secret, std::string_view(out.data(), 16),
      std::string_view(out.data() + std_snapshot_header_bytes,
                       out.size() - std_snapshot_header_bytes));
  std::memcpy(out.data() + 16, mac.data(), hash_size);
  return out;
}

}  // namespace snapshot_internal

using snapshot_internal::PtrLookup;
using snapshot_internal::serialize_snapshot_impl;

std::optional<std::string> serialize_std_snapshot(
    const Digest& secret, const Digest& context_digest, const Program& program,
    const fs::path& std_root, const StdSnapshot* existing_to_merge) {
  if (!program.phases_complete || !program.borrows_checked ||
      program.units.empty() || program.units[0]->shipped_std ||
      std_root.empty()) {
    return std::nullopt;
  }
  const PtrLookup ptrs = PtrLookup::build(program);
  std::vector<size_t> std_unit_indices;
  for (size_t i = 1; i < program.units.size(); ++i) {
    if (program.units[i]->shipped_std) {
      std_unit_indices.push_back(i);
    }
  }
  return serialize_snapshot_impl(secret, context_digest, program, std_root,
                                 ptrs, std_unit_indices, existing_to_merge,
                                 false);
}

}  // namespace crux
