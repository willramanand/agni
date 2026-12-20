#include "cache/cgu_keys.h"
#include "cache/CguKeysInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/record_fields.h"
#include "cache/surface_dependencies.h"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Projection.hpp"
#include "model/StatementQueries.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"

namespace Agni::cache_internal {

// PF1.a (P-008): the transitive layout of the nominal types `roots` names, as
// the clones of a generic over them see it: per struct / enum (instances
// included, private ones too) its ABI flags, built-in directives, destructor
// presence and every field / payload name and type, then the same for each type
// those fields reach (through references, pointers, optionals, arrays, results
// and type arguments), each type once, in first-reach order. A private struct's
// layout edit leaves its module's source the only changed input, which an
// instance placed in another unit's CGU (drop glue rooted everywhere,
// `linkonce_odr`) never folded.
std::string LayoutText(const Program& program,
                       const std::vector<std::string>& roots) {
  std::string out;
  std::set<std::string_view> seen;
  std::vector<std::string_view> work(roots.rbegin(), roots.rend());
  const auto directives = [&](const std::vector<BuiltinAnnotation>& list) {
    for (const auto& a : list) {
      out += " @" + a.space + "::" + a.name;
      if (a.number) {
        out += '(' + std::to_string(*a.number) + ')';
      } else if (a.text) {
        out += "(\"" + std::to_string(a.text->size()) + ':' + *a.text + '"';
        for (const auto& more : a.more_texts) {
          out += ",\"" + std::to_string(more.size()) + ':' + more + '"';
        }
        out += ')';
      }
    }
  };
  const auto user_annotations = [&](const std::vector<UserAnnotation>& list) {
    for (const auto& ua : list) {
      if (!ua.resolved_struct.empty()) {
        out += " @@" + ua.resolved_struct + '=' + ua.canonical_value;
      }
    }
  };
  // H5.4b gates: the written predicate tree (the resolved state is the
  // variant's `inactive`).
  const auto conditions =
      [&](const auto& self, const std::vector<TargetPredicate>& list) -> void {
    for (const auto& p : list) {
      out += " ?" + std::to_string(static_cast<int>(p.kind)) + '(' +
             std::to_string(p.predicate.size()) + ':' + p.predicate + '=' +
             std::to_string(p.value.size()) + ':' + p.value;
      self(self, p.children);
      out += ')';
    }
  };
  const auto reach = [&](const auto& self, const Type& t) -> void {
    if (t.form == Type::Named) {
      work.emplace_back(t.name.str());
    }
    if (t.element) {
      self(self, *t.element);
    }
    if (t.error) {
      self(self, *t.error);
    }
    if (t.params) {
      for (const auto& p : *t.params) {
        self(self, p);
      }
    }
  };
  auto wide_str = [](Wide v) {
    if (v == 0) {
      return std::string("0");
    }
    const bool neg = v < 0;
    std::string digits;
    for (; v != 0; v /= 10) {
      auto d = static_cast<int>(v % 10);
      digits.push_back(static_cast<char>('0' + (d < 0 ? -d : d)));
    }
    if (neg) {
      digits.push_back('-');
    }
    return std::string(digits.rbegin(), digits.rend());
  };
  const auto append_const_expr = [&](auto& self, const Expr& e) -> void {
    out += '(' + std::to_string(static_cast<int>(e.kind)) + ':' +
           std::to_string(static_cast<int>(e.literal)) + ':' +
           e.type.name.str() + ':' + std::to_string(e.text.size()) + ':' +
           e.text;
    if (e.constant) {
      out += ':' + wide_str(*e.constant);
    }
    if (e.floating_constant) {
      out += ':' + floating_bits(*e.floating_constant);
    }
    for (const auto& a : e.args) {
      if (a) {
        self(self, *a);
      }
    }
    if (e.count) {
      self(self, *e.count);
    }
    out += ')';
  };
  while (!work.empty()) {
    const std::string_view name = work.back();
    work.pop_back();
    if (!seen.insert(name).second) {
      continue;
    }
    const std::string key(name);
    if (const auto s = program.structures->find(key);
        s != program.structures->end()) {
      const auto& structure = *s->second;
      out += "struct " + key + " c=" + std::to_string(structure.c_layout) +
             " u=" + std::to_string(structure.c_union) +
             " linear=" + std::to_string(structure.linear) +
             " distinct=" + std::to_string(structure.distinct) +
             " drop=" + std::to_string(structure.has_destructor());
      if (structure.closure != nullptr) {
        out += " closure=" + structure.closure->link_name +
               " once=" + std::to_string(structure.closure_once) +
               " mut=" + std::to_string(structure.closure_mutable);
      }
      directives(structure.annotations);
      user_annotations(structure.user_annotations);
      out += " {";
      const size_t mark = work.size();
      // Include field defaults (`has_default` + resolved default constant)
      // because `meta::Field.has_default()` / `meta::Field.default()` inspect
      // them across units.
      for (const auto& field : structure.fields) {
        out += field.name + ':' + field.type.name.str();
        if (field.has_default) {
          out += "=default";
          const Structure* own =
              structure.instance_of ? structure.instance_of : &structure;
          const std::string cname =
              default_constant_name(own->name, field.name);
          for (const auto& u : program.units) {
            if (u->module.name != own->module_name) {
              continue;
            }
            for (const auto& c : u->module.constants) {
              if (c.name == cname && c.expr) {
                append_const_expr(append_const_expr, *c.expr);
                break;
              }
            }
          }
        }
        directives(field.annotations);
        user_annotations(field.user_annotations);
        out += ';';
        reach(reach, field.type);
      }
      for (const auto& argument : structure.instance_args) {
        reach(reach, argument);
      }
      std::reverse(work.begin() + static_cast<std::ptrdiff_t>(mark),
                   work.end());
      out += "}\n";
    } else if (const auto e = program.enumerations->find(key);
               e != program.enumerations->end()) {
      const auto& enumeration = *e->second;
      out += "enum " + key + " linear=" + std::to_string(enumeration.linear) +
             " ref=" + std::to_string(enumeration.ref_enum) +
             " drop=" + std::to_string(enumeration.has_destructor());
      if (enumeration.repr_type) {
        out += " repr=" + enumeration.repr_type->name.str();
      }
      conditions(conditions, enumeration.target_conditions);
      directives(enumeration.annotations);
      user_annotations(enumeration.user_annotations);
      out += " {";
      const size_t mark = work.size();
      for (const auto& variant : enumeration.variants) {
        out += variant.name + (variant.wraps ? " wraps" : "");
        if (variant.has_discriminant) {
          out += '=' + wide_str(variant.discriminant_value);
        }
        if (variant.inactive) {
          out += " off";
        }
        conditions(conditions, variant.target_conditions);
        user_annotations(variant.user_annotations);
        out += '{';
        for (const auto& field : variant.fields) {
          out += field.name + ':' + field.type.name.str();
          user_annotations(field.user_annotations);
          out += ';';
          reach(reach, field.type);
        }
        out += '}';
      }
      for (const auto& argument : enumeration.instance_args) {
        reach(reach, argument);
      }
      std::reverse(work.begin() + static_cast<std::ptrdiff_t>(mark),
                   work.end());
      out += "}\n";
    }
  }
  return out;
}

void AppendImportedSurfaces(Hasher& hasher, const Program& program,
                            size_t index) {
  if (index < program.units.size() && program.units[index] &&
      !program.units[index]->shipped_std &&
      index < program.consumed_surfaces.size() &&
      !program.consumed_surfaces[index].empty()) {
    auto deps_res = deep_import_order(program, index);
    if (!deps_res) {
      std::fprintf(stderr, "internal error: %s\n", deps_res.error().c_str());
      std::fflush(stderr);
      std::abort();
    }
    std::vector<size_t> deps = std::move(*deps_res);
    for (const auto& [dep_idx, mask] : program.consumed_surfaces[index]) {
      (void)mask;
      if (dep_idx != index && dep_idx < program.units.size()) {
        deps.push_back(dep_idx);
      }
    }
    std::sort(deps.begin(), deps.end());
    deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    std::sort(deps.begin(), deps.end(), [&](size_t a, size_t b) {
      const auto& left = *program.units[a];
      const auto& right = *program.units[b];
      return std::tie(left.module.name, left.package_id, left.source->m_Path) <
             std::tie(right.module.name, right.package_id, right.source->m_Path);
    });
    HashField(hasher, std::to_string(deps.size()));
    const auto& masks = program.consumed_surfaces[index];
    for (const size_t import : deps) {
      const auto& imported = *program.units[import];
      HashField(hasher, imported.module.name);
      HashField(hasher, imported.package_id);
      const auto mit = masks.find(import);
      const uint8_t mask =
          (mit != masks.end() && valid_surface_mask(mit->second))
              ? mit->second
              : surface_facet_mask(SurfaceFacet::Decl);
      const auto split_res = unit_split_surface_hash(program, import);
      if (!split_res) {
        std::fprintf(stderr, "internal error: %s\n", split_res.error().c_str());
        std::fflush(stderr);
        std::abort();
      }
      const Digest dep_digest =
          ConsumedSurfaceDigest({}, unit_surface_key(program, import), mask,
                                unit_has_replace_bit(program, import),
                                *split_res);
      HashField(hasher, dep_digest);
    }
    return;
  }
  const auto imports_res = deep_import_order(program, index);
  if (!imports_res) {
    std::fprintf(stderr, "internal error: %s\n", imports_res.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  const auto& imports = *imports_res;
  HashField(hasher, std::to_string(imports.size()));
  for (auto import : imports) {
    const auto& imported = *program.units[import];
    HashField(hasher, imported.module.name);
    HashField(hasher, imported.package_id);
    const auto hash_res = interface_surface_hash(program, import);
    if (!hash_res) {
      std::fprintf(stderr, "internal error: %s\n", hash_res.error().c_str());
      std::fflush(stderr);
      std::abort();
    }
    HashField(hasher, hash_res->get());
  }
}

namespace {
void CollectBodyCallsExpr(const Expr& e, std::vector<std::string_view>& out) {
  if (e.kind == Expr::Call && !e.link_name.Empty()) {
    out.push_back(e.link_name.Str());
  }
  for (const auto& arg : e.args) {
    if (arg) {
      CollectBodyCallsExpr(*arg, out);
    }
  }
  for (const auto& arm : e.arms) {
    if (!arm) {
      continue;
    }
    if (arm->guard) {
      CollectBodyCallsExpr(*arm->guard, out);
    }
    if (arm->expr) {
      CollectBodyCallsExpr(*arm->expr, out);
    }
    if (arm->body) {
      CollectBodyCallsStmt(*arm->body, out);
    }
  }
}
}  // namespace

void CollectBodyCallsStmt(const Stmt& st, std::vector<std::string_view>& out) {
  if (st.init) {
    CollectBodyCallsStmt(*st.init, out);
  }
  if (st.condition) {
    CollectBodyCallsExpr(*st.condition, out);
  }
  if (st.place) {
    CollectBodyCallsExpr(*st.place, out);
  }
  if (st.expr) {
    CollectBodyCallsExpr(*st.expr, out);
  }
  if (st.increment) {
    CollectBodyCallsStmt(*st.increment, out);
  }
  for (const auto& child : st.statements) {
    if (child) {
      CollectBodyCallsStmt(*child, out);
    }
  }
  if (st.body) {
    CollectBodyCallsStmt(*st.body, out);
  }
  if (st.otherwise) {
    CollectBodyCallsStmt(*st.otherwise, out);
  }
}

}  // namespace Agni::cache_internal

namespace Agni {

using cache_internal::AppendImportedSurfaces;
using cache_internal::CollectBodyCallsStmt;
using cache_internal::HashField;

// Phase 3A + Perf Track 4: signature-only unit-level context digest for generic
// instance providers and cross-unit copy keys. Hashes unit metadata, imports'
// interface surfaces, types, constants, `const fn`s, `inline_projection`s, and
// signatures/flags/`replaces_parameters` of public / template-visible functions
// while masking plain & generic bodies and omitting unreferenced private
// non-inline non-generic helper functions (plus closures lexically enclosed
// inside masked plain bodies). Editing or adding private non-inline helpers
// therefore leaves downstream CGU keys unchanged while preserving
// byte-identical codegen.
std::string UnitProviderContextDigest(const Program& program, size_t index) {
  const auto& unit = *program.units.at(index);
  const auto& text = unit.source->m_Text;
  Hasher hasher;
  hasher.Update("crux-cgu-provider-ctx-2\n");
  HashField(hasher, unit.source->m_Path);
  HashField(hasher, unit.package_id);
  HashField(hasher, unit.runtime_path);
  HashField(hasher, unit.module.name);
  if (!unit.embedded.empty()) {
    HashField(hasher, "embeds=" + std::to_string(unit.embedded.size()));
    for (const auto& file : unit.embedded) {
      HashField(hasher, file.path);
      HashField(hasher, HashBytes(file.bytes));
    }
  }
  if (!unit.module.condition_inputs.empty()) {
    HashField(hasher, "conditions=" +
                          std::to_string(unit.module.condition_inputs.size()));
    for (const auto& input : unit.module.condition_inputs) {
      HashField(hasher, input);
    }
  }
  const auto identities_res = imported_symbol_identities(program, index, false);
  if (!identities_res) {
    std::fprintf(stderr, "internal error: %s\n",
                 identities_res.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  HashField(hasher, *identities_res);
  AppendImportedSurfaces(hasher, program, index);

  // Collect private callees directly referenced by generic templates or `const
  // fn`s in this unit: those private functions' signatures/flags must remain
  // part of the provider context. Restrict to generic templates and `const fn`s
  // because their bodies are never lazy-skipped by module summaries, ensuring
  // identical provider digests across full and summary-skipped runs.
  std::unordered_set<std::string_view> template_referenced;
  bool all_template_bodies_present = true;
  auto scan_template_refs = [&](const Function& f) {
    const bool template_or_const =
        !f.generics.empty() || f.owner_generics != 0 || f.const_fn;
    if (!template_or_const) {
      return;
    }
    if (!f.body) {
      if (f.lazy_body.m_End != 0) {
        all_template_bodies_present = false;
      }
      return;
    }
    std::vector<std::string_view> called;
    CollectBodyCallsStmt(*f.body, called);
    for (const auto name : called) {
      template_referenced.insert(name);
    }
  };
  for (const auto& f : unit.module.functions) {
    scan_template_refs(f);
  }
  for (const auto& fp : unit.module.synthesized_methods) {
    if (fp) {
      scan_template_refs(*fp);
    }
  }

  auto is_private_plain_omittable = [&](const Function& f) {
    if (!all_template_bodies_present) {
      return false;
    }
    if (f.public_symbol || f.closure || !f.generics.empty() ||
        f.owner_generics != 0 || f.const_fn || f.async_function || f.instance ||
        inline_projection(f) != nullptr || f.inline_hint == "inline" ||
        f.inline_hint == "always" || !f.destructor_target.empty() ||
        f.conformance_statement.has_value() || !f.also_implements.empty() ||
        f.conformance_qualifier.has_value() || f.panic_hook || f.test ||
        f.bench || f.c_abi != Function::CAbi::None || !f.annotations.empty() ||
        (f.body && ContainsConstFor(*f.body))) {
      return false;
    }
    if (!(f.span.m_Start < f.span.m_End && f.span.m_End <= text.size())) {
      return false;
    }
    return !template_referenced.contains(f.link_name);
  };

  struct MaskedRange {
    Span span{};
    bool omit = false;  // true = omit entire unreferenced private helper; false
                        // = \x01BODY\x01
  };
  std::vector<MaskedRange> masked_ranges;
  masked_ranges.reserve(unit.module.functions.size());
  std::vector<Span> masked_plain_spans;
  masked_plain_spans.reserve(unit.module.functions.size());
  std::vector<bool> skip_fn_meta(unit.module.functions.size(), false);

  for (size_t fi = 0; fi < unit.module.functions.size(); ++fi) {
    const auto& f = unit.module.functions[fi];
    if (is_private_plain_omittable(f)) {
      skip_fn_meta[fi] = true;
      masked_ranges.push_back({f.span, true});
      masked_plain_spans.push_back(f.span);
      continue;
    }
    Span body{};
    if (f.lazy_body.m_End != 0) {
      body = f.lazy_body;
    } else if (f.body) {
      body = f.body->span;
    }
    const bool valid_span = body.m_Start < body.m_End && body.m_End <= text.size();
    const bool maskable_plain =
        !f.closure && f.generics.empty() && f.owner_generics == 0 &&
        !f.const_fn && !f.async_function && !f.instance &&
        !inline_projection(f) && f.inline_hint != "inline" &&
        f.inline_hint != "always" && !(f.body && ContainsConstFor(*f.body));
    const bool maskable_generic =
        !f.closure && !f.const_fn && !f.instance &&
        (!f.generics.empty() || f.owner_generics != 0);
    if (valid_span && maskable_plain) {
      masked_ranges.push_back({body, false});
      masked_plain_spans.push_back(body);
    } else if (valid_span && maskable_generic) {
      masked_ranges.push_back({body, false});
    }
  }
  auto inside_masked_plain = [&](Span s) {
    if (s.m_Start >= s.m_End) {
      return false;
    }
    for (const auto& mp : masked_plain_spans) {
      if (s.m_Start >= mp.m_Start && s.m_End <= mp.m_End) {
        return true;
      }
    }
    return false;
  };
  for (size_t fi = 0; fi < unit.module.functions.size(); ++fi) {
    const auto& f = unit.module.functions[fi];
    if (f.closure && inside_masked_plain(f.span)) {
      skip_fn_meta[fi] = true;
    }
  }

  auto hash_fn_meta = [&](const Function& f) {
    HashField(hasher, f.link_name);
    std::string flags;
    flags += f.public_symbol ? '1' : '0';
    flags += f.closure ? '1' : '0';
    flags += f.never_result ? '1' : '0';
    flags += f.unsafe_function ? '1' : '0';
    flags += f.fresh_loan ? '1' : '0';
    flags += f.carried_view ? '1' : '0';
    flags += f.linear_consumer ? '1' : '0';
    flags += f.scope_body ? '1' : '0';
    flags += static_cast<char>('0' + static_cast<int>(f.c_abi));
    HashField(hasher, flags);
    HashField(hasher, f.result.name.str());
    HashField(hasher, "params=" + std::to_string(f.parameters.size()));
    for (const auto& p : f.parameters) {
      HashField(hasher, p.type.name.str());
      std::string pflags;
      pflags += p.params ? '1' : '0';
      pflags += p.raw_address ? '1' : '0';
      pflags += p.pinning ? '1' : '0';
      HashField(hasher, pflags);
    }
    HashField(hasher, f.inline_hint);
    HashField(hasher, std::to_string(static_cast<int>(f.abi)));
    HashField(hasher, f.destructor_target);
    if (!f.destructor_target.empty() && f.span.m_Start <= text.size()) {
      const auto [ln, col] = unit.source->Position(f.span.m_Start);
      HashField(hasher, std::to_string(ln) + ':' + std::to_string(col));
    }
    std::string rep;
    rep.reserve(f.replaces_parameters.size());
    for (const bool bit : f.replaces_parameters) {
      rep.push_back(bit ? '1' : '0');
    }
    HashField(hasher, rep);
    HashField(hasher, std::to_string(f.target_features.size()));
    for (const auto& tf : f.target_features) {
      HashField(hasher, tf);
    }
    if (const auto* proj = inline_projection(f)) {
      HashField(hasher, "proj");
      HashField(hasher, projection_text(f, *proj));
    }
  };
  size_t kept_fn_count = 0;
  for (const bool skip : skip_fn_meta) {
    if (!skip) {
      ++kept_fn_count;
    }
  }
  HashField(hasher, "fnmeta=" + std::to_string(kept_fn_count));
  for (size_t fi = 0; fi < unit.module.functions.size(); ++fi) {
    if (!skip_fn_meta[fi]) {
      hash_fn_meta(unit.module.functions[fi]);
    }
  }
  HashField(hasher, "synthmeta=" +
                        std::to_string(unit.module.synthesized_methods.size()));
  for (const auto& fp : unit.module.synthesized_methods) {
    hash_fn_meta(*fp);
  }
  std::sort(masked_ranges.begin(), masked_ranges.end(),
            [](const MaskedRange& a, const MaskedRange& b) {
              return a.span.m_Start != b.span.m_Start ? a.span.m_Start < b.span.m_Start
                                                  : a.span.m_End > b.span.m_End;
            });
  auto is_ws = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  Hasher masked;
  masked.Update("crux-masked-src-2\n");
  size_t pos = 0;
  for (const auto& range : masked_ranges) {
    if (range.span.m_End <= pos) {
      continue;
    }
    size_t start = range.span.m_Start;
    if (range.omit) {
      while (start > pos && is_ws(text[start - 1])) {
        --start;
      }
    }
    if (start > pos) {
      masked.Update(text.data() + pos, start - pos);
    }
    if (!range.omit && range.span.m_Start > pos) {
      masked.Update("\x01BODY\x01", 6);
    }
    pos = range.span.m_End;
  }
  size_t tail_end = text.size();
  while (tail_end > pos && is_ws(text[tail_end - 1])) {
    --tail_end;
  }
  if (pos < tail_end) {
    masked.Update(text.data() + pos, tail_end - pos);
  }
  HashField(hasher, masked.GetDigest());
  const auto digest = hasher.GetDigest();
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

}  // namespace Agni
