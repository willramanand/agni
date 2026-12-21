#include "cache/snapshot/SnapshotWriterInternal.hpp"

#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cache/snapshot/PointerLookup.hpp"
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
  if (Type{std::string(name)}.Bits() != 0) {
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
  if (t.m_Form == Type::Form::Parameter) {
    // A checked parameter may have come from a non-root user module. Its scope
    // is persisted both on the leaf and in instance names, so only ship std
    // binders.
    if (!t.m_ParameterScope.Empty()) {
      const auto& scope = t.m_ParameterScope.Str();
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
  if (t.m_Form == Type::Form::Named) {
    const std::string& n = t.m_Name.Str();
    // A checked const generic argument (e.g. the 8 in SmallList<T, 8>) is
    // encoded as a named type but contributes no module dependency.
    if (IsConstArgument(t) || IsBuiltinNominal(n)) {
      if (t.m_Element &&
          !CollectTypeStdModules(*t.m_Element, program, ptrs, pure_nominals,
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
  if (t.m_Form == Type::Form::Interface) {
    if (t.m_Params) {
      for (const auto& p : *t.m_Params) {
        if (!CollectTypeStdModules(p, program, ptrs, pure_nominals,
                                   instance_deps, out_mods)) {
          return false;
        }
      }
      if (t.m_Element &&
          !CollectTypeStdModules(*t.m_Element, program, ptrs, pure_nominals,
                                 instance_deps, out_mods)) {
        return false;
      }
      return true;
    }
    const std::string& n = t.m_Name.Str();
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
  if (t.m_Element &&
      !CollectTypeStdModules(*t.m_Element, program, ptrs, pure_nominals,
                             instance_deps, out_mods)) {
    return false;
  }
  if (t.m_Error && !CollectTypeStdModules(*t.m_Error, program, ptrs, pure_nominals,
                                        instance_deps, out_mods)) {
    return false;
  }
  if (t.m_Params) {
    for (const auto& p : *t.m_Params) {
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
    for (const auto& s : program.m_StructureInstances) {
      if (!s || added.contains(s.get()) || s->m_Poisoned) {
        continue;
      }
      if (!s->m_InstanceOf) {
        continue;
      }
      // A generic closure's env instance (`$closure0$env<R, F>`) needs its env
      // template kept first (its `instance_of` is written by name, resolved
      // after env decode).
      const auto env = ptrs.closure_env_to_mod.find(s->m_InstanceOf);
      const bool of_env = env != ptrs.closure_env_to_mod.end();
      if (of_env ? !added.contains(s->m_InstanceOf)
                 : !ptrs.struct_to_ref.contains(s->m_InstanceOf)) {
        continue;
      }
      const bool parametric = s->m_Type.m_Traits && s->m_Type.m_Traits->m_Parametric;
      // In package mode `units[0]` is the package's entry module, not an
      // ephemeral root.
      if (!is_pkg_mode && parametric && s->m_RootMade && !s->m_NonRootUsed) {
        continue;
      }
      std::set<std::string> deps;
      if (of_env) {
        deps = out.instance_deps[s->m_InstanceOf->m_Type.m_Name.Str()];
        deps.insert(env->second);
      } else {
        deps.insert(ptrs.struct_to_ref.at(s->m_InstanceOf).module_name);
      }
      bool ok = true;
      for (const auto& a : s->m_InstanceArgs) {
        if (!CollectTypeStdModules(a, program, ptrs, out.pure_nominals,
                                   out.instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(s.get());
        out.pure_nominals.insert(s->m_Type.m_Name.Str());
        out.instance_deps[s->m_Type.m_Name.Str()] = std::move(deps);
        out.keep_struct_insts.push_back(s.get());
        grew = true;
      }
    }
    for (const auto& e : program.m_EnumerationInstances) {
      if (!e || added.contains(e.get()) || e->m_Poisoned) {
        continue;
      }
      if (!e->m_InstanceOf || !ptrs.enum_to_ref.contains(e->m_InstanceOf)) {
        continue;
      }
      const bool parametric = e->m_Type.m_Traits && e->m_Type.m_Traits->m_Parametric;
      if (!is_pkg_mode && parametric && e->m_RootMade && !e->m_NonRootUsed) {
        continue;
      }
      std::set<std::string> deps;
      deps.insert(ptrs.enum_to_ref.at(e->m_InstanceOf).module_name);
      bool ok = true;
      for (const auto& a : e->m_InstanceArgs) {
        if (!CollectTypeStdModules(a, program, ptrs, out.pure_nominals,
                                   out.instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(e.get());
        out.pure_nominals.insert(e->m_Type.m_Name.Str());
        out.instance_deps[e->m_Type.m_Name.Str()] = std::move(deps);
        out.keep_enum_insts.push_back(e.get());
        grew = true;
      }
    }
    for (const auto& t : program.m_TupleStructures) {
      if (!t || added.contains(t.get()) || t->m_Poisoned) {
        continue;
      }
      const bool parametric = t->m_Type.m_Traits && t->m_Type.m_Traits->m_Parametric;
      if (!is_pkg_mode && parametric && t->m_RootMade && !t->m_NonRootUsed) {
        continue;
      }
      std::set<std::string> deps;
      bool ok = true;
      for (const auto& fld : t->m_Fields) {
        if (!CollectTypeStdModules(fld.m_Type, program, ptrs, out.pure_nominals,
                                   out.instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(t.get());
        out.pure_nominals.insert(t->m_Type.m_Name.Str());
        out.instance_deps[t->m_Type.m_Name.Str()] = std::move(deps);
        out.keep_tuples.push_back(t.get());
        grew = true;
      }
    }
    for (const auto& c : program.m_ClosureEnvironments) {
      if (!c || added.contains(c.get()) || c->m_Poisoned) {
        continue;
      }
      // A closure's env or, G5.0, an async fn's operation type.
      const Function* owner = c->m_Closure ? c->m_Closure : c->m_AsyncFn;
      if (!owner || !ptrs.fn_to_ref.contains(owner)) {
        continue;
      }
      std::set<std::string> deps;
      deps.insert(ptrs.fn_to_ref.at(owner).module_name);
      bool ok = true;
      for (const auto& fld : c->m_Fields) {
        if (!CollectTypeStdModules(fld.m_Type, program, ptrs, out.pure_nominals,
                                   out.instance_deps, deps)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        added.insert(c.get());
        out.pure_nominals.insert(c->m_Type.m_Name.Str());
        out.instance_deps[c->m_Type.m_Name.Str()] = std::move(deps);
        out.keep_closures.push_back(c.get());
        grew = true;
      }
    }
    for (const auto& rs : program.m_ResultShapes) {
      if (!rs || added.contains(rs.get()) || rs->m_Poisoned ||
          rs->m_PostCheckOnly) {
        continue;
      }
      if (!ptrs.std_modules.contains(rs->m_ModuleName) &&
          rs->m_ImportPhase == Program::k_PhaseNever) {
        continue;
      }
      std::set<std::string> deps;
      if (!CollectTypeStdModules(rs->m_Type, program, ptrs, out.pure_nominals,
                                 out.instance_deps, deps)) {
        continue;
      }
      added.insert(rs.get());
      out.pure_nominals.insert(rs->m_Name);
      out.instance_deps[rs->m_Name] = std::move(deps);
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
  for (const auto& s : program.m_StructureInstances) {
    if (s && !s->m_Poisoned && s->m_InstanceOf) {
      audit_instance(s.get(), s->m_Type.m_Name.Str(), s->m_InstanceOf->m_ModuleName,
                     s->m_Type.m_Traits && s->m_Type.m_Traits->m_Parametric, s->m_RootMade,
                     s->m_NonRootUsed, s->m_InstanceArgs);
    }
  }
  for (const auto& e : program.m_EnumerationInstances) {
    if (e && !e->m_Poisoned && e->m_InstanceOf) {
      audit_instance(e.get(), e->m_Type.m_Name.Str(), e->m_InstanceOf->m_ModuleName,
                     e->m_Type.m_Traits && e->m_Type.m_Traits->m_Parametric, e->m_RootMade,
                     e->m_NonRootUsed, e->m_InstanceArgs);
    }
  }
  return out;
}

}  // namespace Agni::snapshot_internal
