#include "cache/snapshot/SnapshotWriterInternal.hpp"

#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cache/snapshot/pointer_lookup.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni::snapshot_internal {

namespace {

bool IsBuiltinNominal(std::string_view name) {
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

std::string_view TrimAsciiWs(std::string_view s) {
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

std::vector<std::string_view> SplitTopLevelArgs(std::string_view s) {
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
      parts.push_back(TrimAsciiWs(s.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= s.size()) {
    const auto tail = TrimAsciiWs(s.substr(start));
    if (!tail.empty()) {
      parts.push_back(tail);
    }
  }
  return parts;
}

bool IsConstLiteralArg(std::string_view s) {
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

bool IsSimpleIdent(std::string_view s) {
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

}  // namespace

// Extracts every `shipped_std` module referenced by `type` (returns false if it
// references any non-std nominal or interface type!).
bool CollectTypeStdModules(
    const Type& t, const Program& program, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods) {
  if (t.form == Type::Parameter) {
    // A checked parameter may have come from a non-root user module. Its scope
    // is persisted both on the leaf and in instance names, so only ship std
    // binders.
    if (!t.parameter_scope.Empty()) {
      const auto& scope = t.parameter_scope.Str();
      const auto split = scope.rfind(':');
      if (split == std::string::npos) {
        return false;
      }
      auto origin = scope.substr(0, split);
      if (!ptrs.KnowsModule(origin)) {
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
    if (IsConstArgument(t) || IsBuiltinNominal(n)) {
      if (t.element &&
          !CollectTypeStdModules(*t.element, program, ptrs, pure_nominals,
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
        if (!CollectTypeStdModules(p, program, ptrs, pure_nominals,
                                   instance_deps, out_mods)) {
          return false;
        }
      }
      if (t.element &&
          !CollectTypeStdModules(*t.element, program, ptrs, pure_nominals,
                                 instance_deps, out_mods)) {
        return false;
      }
      return true;
    }
    const std::string& n = t.name.str();
    const auto dot = n.rfind('.');
    if (dot != std::string::npos) {
      const std::string mod = n.substr(0, dot);
      if (ptrs.KnowsModule(mod)) {
        out_mods.insert(mod);
        return true;
      }
    }
    return false;
  }
  if (t.element &&
      !CollectTypeStdModules(*t.element, program, ptrs, pure_nominals,
                             instance_deps, out_mods)) {
    return false;
  }
  if (t.error && !CollectTypeStdModules(*t.error, program, ptrs, pure_nominals,
                                        instance_deps, out_mods)) {
    return false;
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      if (!CollectTypeStdModules(p, program, ptrs, pure_nominals, instance_deps,
                                 out_mods)) {
        return false;
      }
    }
  }
  return true;
}

bool CollectTargetKeyStdModules(
    const std::string& raw_target, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods, size_t depth, bool allow_type_param) {
  if (depth > 64) {
    return false;
  }
  const std::string_view tv = TrimAsciiWs(raw_target);
  if (tv.empty()) {
    return false;
  }
  const std::string target = NormalizeDisplayDots(tv);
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
  if (IsBuiltinNominal(target) || target == "Slice" || target == "SliceMut" ||
      target == "Option" || target == "Result" || target == "void" ||
      target == "never" || target == "Self" || IsConstLiteralArg(tv)) {
    return true;
  }
  // Strip reference / ownership / pointer / const prefixes recursively.
  for (const std::string_view prefix :
       {"&mut ", "&", "own ", "const ", "*mut ", "*const ", "*"}) {
    if (tv.starts_with(prefix)) {
      return CollectTargetKeyStdModules(std::string(tv.substr(prefix.size())),
                                        ptrs, pure_nominals, instance_deps,
                                        out_mods, depth + 1, allow_type_param);
    }
  }
  // Optional suffix `T?`
  if (tv.size() > 1 && tv.back() == '?') {
    return CollectTargetKeyStdModules(std::string(tv.substr(0, tv.size() - 1)),
                                      ptrs, pure_nominals, instance_deps,
                                      out_mods, depth + 1, allow_type_param);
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
          return CollectTargetKeyStdModules(
              std::string(tv.substr(0, i)), ptrs, pure_nominals, instance_deps,
              out_mods, depth + 1, allow_type_param);
        }
      }
    }
  }
  // Tuple `(A, B, ...)`
  if (tv.size() >= 2 && tv.front() == '(' && tv.back() == ')') {
    const auto elems = SplitTopLevelArgs(tv.substr(1, tv.size() - 2));
    for (const auto e : elems) {
      if (!CollectTargetKeyStdModules(std::string(e), ptrs, pure_nominals,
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
      const std::string base(TrimAsciiWs(tv.substr(0, lt)));
      if (!CollectTargetKeyStdModules(base, ptrs, pure_nominals, instance_deps,
                                      out_mods, depth + 1, allow_type_param)) {
        return false;
      }
      const auto args =
          SplitTopLevelArgs(tv.substr(lt + 1, tv.size() - lt - 2));
      for (const auto a : args) {
        if (!CollectTargetKeyStdModules(std::string(a), ptrs, pure_nominals,
                                        instance_deps, out_mods, depth + 1,
                                        allow_type_param)) {
          return false;
        }
      }
      return true;
    }
  }
  if (allow_type_param && IsSimpleIdent(tv)) {
    return true;
  }
  return false;
}

bool CollectArgsTextStdModules(
    std::string_view args_text, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods) {
  const auto trimmed = TrimAsciiWs(args_text);
  if (trimmed.empty()) {
    return true;
  }
  for (const auto arg : SplitTopLevelArgs(trimmed)) {
    if (!CollectTargetKeyStdModules(std::string(arg), ptrs, pure_nominals,
                                    instance_deps, out_mods, 0, true)) {
      return false;
    }
  }
  return true;
}

std::vector<std::string> ToSortedVec(const std::set<std::string>& s) {
  return {s.begin(), s.end()};
}

PureStdSelection ClassifyPureStdInstances(const Program& program,
                                          const PtrLookup& ptrs,
                                          bool is_pkg_mode) {
  PureStdSelection out;
  for (const auto& [n, m] : ptrs.nominal_to_mod) {
    out.pure_nominals.insert(n);
    out.instance_deps[n].insert(m);
  }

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
        deps = out.instance_deps[s->instance_of->type.name.str()];
        deps.insert(env->second);
      } else {
        deps.insert(ptrs.struct_to_ref.at(s->instance_of).module_name);
      }
      bool ok = true;
      for (const auto& a : s->instance_args) {
        if (!CollectTypeStdModules(a, program, ptrs, out.pure_nominals,
                                   out.instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(s.get());
        out.pure_nominals.insert(s->type.name.str());
        out.instance_deps[s->type.name.str()] = std::move(deps);
        out.keep_struct_insts.push_back(s.get());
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
        if (!CollectTypeStdModules(a, program, ptrs, out.pure_nominals,
                                   out.instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(e.get());
        out.pure_nominals.insert(e->type.name.str());
        out.instance_deps[e->type.name.str()] = std::move(deps);
        out.keep_enum_insts.push_back(e.get());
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
        if (!CollectTypeStdModules(fld.type, program, ptrs, out.pure_nominals,
                                   out.instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(t.get());
        out.pure_nominals.insert(t->type.name.str());
        out.instance_deps[t->type.name.str()] = std::move(deps);
        out.keep_tuples.push_back(t.get());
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
        if (!CollectTypeStdModules(fld.type, program, ptrs, out.pure_nominals,
                                   out.instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(c.get());
        out.pure_nominals.insert(c->type.name.str());
        out.instance_deps[c->type.name.str()] = std::move(deps);
        out.keep_closures.push_back(c.get());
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
      if (!CollectTypeStdModules(rs->type, program, ptrs, out.pure_nominals,
                                 out.instance_deps, deps)) {
        continue;
      }
      added.insert(rs.get());
      out.pure_nominals.insert(rs->name);
      out.instance_deps[rs->name] = std::move(deps);
      out.keep_results.push_back(rs.get());
      grew = true;
    }
  }

  // Std-pure instances (std template, std-only args) left out only because
  // their template has no snapshot ref: a warm build would miss them (the
  // `$closure0$env<R, F>` E0102 class).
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
          if (!CollectTypeStdModules(a, program, ptrs, out.pure_nominals,
                                     out.instance_deps, deps)) {
            return;
          }
        }
        out.unwritable.push_back(name);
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
  return out;
}

}  // namespace Agni::snapshot_internal
