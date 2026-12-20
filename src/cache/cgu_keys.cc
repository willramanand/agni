#include "cache/cgu_keys.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/concurrency/worker_pool.h"
#include "base/digest.h"
#include "cache/record_fields.h"
#include "cache/surface_dependencies.h"
#include "codegen/cgu.hpp"
#include "hash.hpp"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/interface.h"
#include "model/module.h"
#include "model/program.h"
#include "model/projection.h"
#include "model/statement_queries.h"
#include "model/surface_hash.h"
#include "model/type.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "partition/cross_unit.h"
#include "work_counts.hpp"

namespace crux {

using cache_internal::HashField;

namespace {
// PF1.a (P-008): the transitive layout of the nominal types `roots` names, as
// the clones of a generic over them see it: per struct / enum (instances
// included, private ones too) its ABI flags, built-in directives, destructor
// presence and every field / payload name and type, then the same for each type
// those fields reach (through references, pointers, optionals, arrays, results
// and type arguments), each type once, in first-reach order. A private struct's
// layout edit leaves its module's source the only changed input, which an
// instance placed in another unit's CGU (drop glue rooted everywhere,
// `linkonce_odr`) never folded.
std::string layout_text(const Program& program,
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
}  // namespace

namespace {
void append_imported_surfaces(Hasher& hasher, const Program& program,
                              size_t index) {
  if (index < program.units.size() && program.units[index] &&
      !program.units[index]->shipped_std &&
      index < program.consumed_surfaces.size() &&
      !program.consumed_surfaces[index].empty()) {
    std::vector<size_t> deps = deep_import_order(program, index);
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
      return std::tie(left.module.name, left.package_id, left.source->path) <
             std::tie(right.module.name, right.package_id, right.source->path);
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
      const Digest dep_digest =
          consumed_surface_digest({}, unit_surface_key(program, import), mask,
                                  unit_has_replace_bit(program, import),
                                  unit_split_surface_hash(program, import));
      HashField(hasher, dep_digest);
    }
    return;
  }
  const auto imports = deep_import_order(program, index);
  HashField(hasher, std::to_string(imports.size()));
  for (auto import : imports) {
    const auto& imported = *program.units[import];
    HashField(hasher, imported.module.name);
    HashField(hasher, imported.package_id);
    HashField(hasher, interface_surface_hash(program, import));
  }
}
}  // namespace

std::string unit_input_digest(const Program& program, size_t index,
                              uint64_t* source_bytes_hashed) {
  const auto& unit = *program.units.at(index);
  const auto& text = unit.source->text;
  if (source_bytes_hashed) {
    *source_bytes_hashed += text.size();
  }
  Hasher hasher;
  hasher.update("crux-cgu-unit-4\n");  // 4: import surfaces (P2 b5), 3: R5.3d
  HashField(hasher, unit.source->path);
  HashField(hasher, unit.package_id);
  HashField(hasher, unit.runtime_path);
  HashField(hasher, unit.module.name);
  HashField(hasher, hash_bytes(text));
  // L4 (D642): each embedded file's path and bytes, so an edit rebuilds the
  // unit. Only units that embed add fields, so every other key stays as before.
  if (!unit.embedded.empty()) {
    HashField(hasher, "embeds=" + std::to_string(unit.embedded.size()));
    for (const auto& file : unit.embedded) {
      if (source_bytes_hashed) {
        *source_bytes_hashed += file.bytes.size();
      }
      HashField(hasher, file.path);
      HashField(hasher, hash_bytes(file.bytes));
    }
  }
  // H5.3a slice 2 (D-H5.8): the build evaluations its selection read, so a
  // profile / feature toggle misses exactly the units whose selection it can
  // change.
  if (!unit.module.condition_inputs.empty()) {
    HashField(hasher, "conditions=" +
                          std::to_string(unit.module.condition_inputs.size()));
    for (const auto& input : unit.module.condition_inputs) {
      HashField(hasher, input);
    }
  }
  // R5.3d: what each symbol import resolves to (a facade rebinding changes it
  // while the importer's text and every imported interface stay the same).
  HashField(hasher, imported_symbol_identities(program, index, false));
  append_imported_surfaces(hasher, program, index);
  const auto digest = hasher.digest();
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

UnitInputs::UnitInputs(const Program& program, uint64_t* source_bytes_hashed,
                       const std::vector<std::string>* precomputed)
    : program(program),
      source_bytes_hashed(source_bytes_hashed),
      precomputed(precomputed),
      inputs(program.units.size()) {}
const std::string& UnitInputs::operator()(size_t unit) {
  auto& slot = inputs.at(unit);
  if (!slot) {
    if (precomputed && unit < precomputed->size()) {
      slot.emplace((*precomputed)[unit]);
    } else {
      slot.emplace(unit_input_digest(program, unit, source_bytes_hashed));
    }
  }
  return *slot;
}

std::vector<std::string> unit_input_digests(const Program& program,
                                            size_t workers,
                                            uint64_t* source_bytes_hashed) {
  const size_t count = program.units.size();
  // Phase 5B: compute per-unit interface_text + fingerprint + prefix hash in
  // parallel, then fold surface hashes in the exact serial post-order before
  // concurrent unit_input_digest reads.
  precompute_interface_surfaces(program, workers);
  std::vector<std::string> digests(count);
  std::vector<uint64_t> bytes(count, 0);
  const auto escaped = RunPool(workers, count, [&](size_t i) {
    digests[i] = unit_input_digest(program, i, &bytes[i]);
    return true;
  });
  for (const auto& error : escaped) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
  if (source_bytes_hashed) {
    for (const auto b : bytes) {
      *source_bytes_hashed += b;
    }
  }
  return digests;
}

namespace {
void collect_body_calls_stmt(const Stmt& st,
                             std::vector<std::string_view>& out);

void collect_body_calls_expr(const Expr& e,
                             std::vector<std::string_view>& out) {
  if (e.kind == Expr::Call && !e.link_name.empty()) {
    out.push_back(e.link_name.str());
  }
  for (const auto& arg : e.args) {
    if (arg) {
      collect_body_calls_expr(*arg, out);
    }
  }
  for (const auto& arm : e.arms) {
    if (!arm) {
      continue;
    }
    if (arm->guard) {
      collect_body_calls_expr(*arm->guard, out);
    }
    if (arm->expr) {
      collect_body_calls_expr(*arm->expr, out);
    }
    if (arm->body) {
      collect_body_calls_stmt(*arm->body, out);
    }
  }
}

void collect_body_calls_stmt(const Stmt& st,
                             std::vector<std::string_view>& out) {
  if (st.init) {
    collect_body_calls_stmt(*st.init, out);
  }
  if (st.condition) {
    collect_body_calls_expr(*st.condition, out);
  }
  if (st.place) {
    collect_body_calls_expr(*st.place, out);
  }
  if (st.expr) {
    collect_body_calls_expr(*st.expr, out);
  }
  if (st.increment) {
    collect_body_calls_stmt(*st.increment, out);
  }
  for (const auto& child : st.statements) {
    if (child) {
      collect_body_calls_stmt(*child, out);
    }
  }
  if (st.body) {
    collect_body_calls_stmt(*st.body, out);
  }
  if (st.otherwise) {
    collect_body_calls_stmt(*st.otherwise, out);
  }
}
}  // namespace

// Phase 3A + Perf Track 4: signature-only unit-level context digest for generic
// instance providers and cross-unit copy keys. Hashes unit metadata, imports'
// interface surfaces, types, constants, `const fn`s, `inline_projection`s, and
// signatures/flags/`replaces_parameters` of public / template-visible functions
// while masking plain & generic bodies and omitting unreferenced private
// non-inline non-generic helper functions (plus closures lexically enclosed
// inside masked plain bodies). Editing or adding private non-inline helpers
// therefore leaves downstream CGU keys unchanged while preserving
// byte-identical codegen.
std::string unit_provider_context_digest(const Program& program, size_t index) {
  const auto& unit = *program.units.at(index);
  const auto& text = unit.source->text;
  Hasher hasher;
  hasher.update("crux-cgu-provider-ctx-2\n");
  HashField(hasher, unit.source->path);
  HashField(hasher, unit.package_id);
  HashField(hasher, unit.runtime_path);
  HashField(hasher, unit.module.name);
  if (!unit.embedded.empty()) {
    HashField(hasher, "embeds=" + std::to_string(unit.embedded.size()));
    for (const auto& file : unit.embedded) {
      HashField(hasher, file.path);
      HashField(hasher, hash_bytes(file.bytes));
    }
  }
  if (!unit.module.condition_inputs.empty()) {
    HashField(hasher, "conditions=" +
                          std::to_string(unit.module.condition_inputs.size()));
    for (const auto& input : unit.module.condition_inputs) {
      HashField(hasher, input);
    }
  }
  HashField(hasher, imported_symbol_identities(program, index, false));
  append_imported_surfaces(hasher, program, index);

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
      if (f.lazy_body.end != 0) {
        all_template_bodies_present = false;
      }
      return;
    }
    std::vector<std::string_view> called;
    collect_body_calls_stmt(*f.body, called);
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
    if (!(f.span.start < f.span.end && f.span.end <= text.size())) {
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
    if (f.lazy_body.end != 0) {
      body = f.lazy_body;
    } else if (f.body) {
      body = f.body->span;
    }
    const bool valid_span = body.start < body.end && body.end <= text.size();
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
    if (s.start >= s.end) {
      return false;
    }
    for (const auto& mp : masked_plain_spans) {
      if (s.start >= mp.start && s.end <= mp.end) {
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
    if (!f.destructor_target.empty() && f.span.start <= text.size()) {
      const auto [ln, col] = unit.source->position(f.span.start);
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
              return a.span.start != b.span.start ? a.span.start < b.span.start
                                                  : a.span.end > b.span.end;
            });
  auto is_ws = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  Hasher masked;
  masked.update("crux-masked-src-2\n");
  size_t pos = 0;
  for (const auto& range : masked_ranges) {
    if (range.span.end <= pos) {
      continue;
    }
    size_t start = range.span.start;
    if (range.omit) {
      while (start > pos && is_ws(text[start - 1])) {
        --start;
      }
    }
    if (start > pos) {
      masked.update(text.data() + pos, start - pos);
    }
    if (!range.omit && range.span.start > pos) {
      masked.update("\x01BODY\x01", 6);
    }
    pos = range.span.end;
  }
  size_t tail_end = text.size();
  while (tail_end > pos && is_ws(text[tail_end - 1])) {
    --tail_end;
  }
  if (pos < tail_end) {
    masked.update(text.data() + pos, tail_end - pos);
  }
  HashField(hasher, masked.digest());
  const auto digest = hasher.digest();
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

namespace {

// Phase 3A: per-function digest of one generic template (`span` + `body` slice
// + exact start line/col so panic/debug locations match clean builds
// byte-for-byte; falls back to full `unit_input` for synthetic/out-of-range
// spans).
std::string generic_template_digest(const Program& program, size_t unit_index,
                                    const Function& tmpl,
                                    UnitInputs& unit_input) {
  const auto& unit = *program.units.at(unit_index);
  const auto& text = unit.source->text;
  const bool has_span =
      tmpl.span.start < tmpl.span.end && tmpl.span.end <= text.size();
  const bool has_body = tmpl.body &&
                        tmpl.body->span.start < tmpl.body->span.end &&
                        tmpl.body->span.end <= text.size();
  Hasher hasher;
  hasher.update("crux-cgu-generic-tmpl-1\n");
  HashField(hasher, tmpl.link_name);
  if (!has_span || !has_body) {
    HashField(hasher, "full-unit");
    HashField(hasher, unit_input(unit_index));
  } else {
    const auto [fn_line, fn_col] = unit.source->position(tmpl.span.start);
    const auto [body_line, body_col] =
        unit.source->position(tmpl.body->span.start);
    HashField(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
    HashField(hasher,
              std::to_string(body_line) + ':' + std::to_string(body_col));
    const size_t slice_start = std::min(tmpl.span.start, tmpl.body->span.start);
    const size_t slice_end = std::max(tmpl.span.end, tmpl.body->span.end);
    HashField(hasher, std::string_view(text.data() + slice_start,
                                       slice_end - slice_start));
    HashField(hasher, tmpl.inline_hint);
    std::string rep;
    rep.reserve(tmpl.replaces_parameters.size());
    for (const bool bit : tmpl.replaces_parameters) {
      rep.push_back(bit ? '1' : '0');
    }
    HashField(hasher, rep);
    for (const auto& tf : tmpl.target_features) {
      HashField(hasher, tf);
    }
  }
  const auto digest = hasher.digest();
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}
}  // namespace

std::vector<Digest> cgu_keys(const Digest& secret, const CguKeyContext& context,
                             const Program& program, const Partition& cgus,
                             UnitInputs& unit_input) {
  Hasher base(secret);
  // 21: G0.3 A3 copy origin class (std / dep / root thresholds; CGUs keyed by
  // their class). 20: G0.3 A3 C5 optional copies under their own `.copy` symbol
  // (fn addresses name the original definition). 19: G0.3 A2 fair cross-unit
  // copy budget (tiny callees exempt, explicit-inline own pool). 18: Phase 7B
  // canonical pure-`shipped_std` `<std-instances>` shards & finer `-O2` user
  // shards. 17: Phase 5A fast_x64 non-LLVM O0 backend isolation
  // (`backend=fast|llvm`). 16: closure ABI/signature folding in layout_text &
  // unit_provider_context_digest. 15: Phase 3A per-function generic provider
  // digests & bounded O2 cross-unit inline fanout. 14: Phase 2 reachability
  // pruning (key reach=1/0, CGU fns list, and statics flag). 13: split
  // Slice<T>/SliceMut<T> (ptr, i64) param ABI with alias/align attributes. 12:
  // R10 CGU bucketing + opt-level CGU strategies (cross_unit_inline keyed
  // explicitly). 11: entry CGU test/bench table & startup hooks (V-003), 10:
  // user annotations (UA.1), 9: owned instances (P2 b7), 8: O2 CGU strategy (P2
  // a3, on top of b5; a4: copies keyed by copy_key), 7: early cutoff (P2 b5),
  // 5: PF1.a layouts.
  base.update("crux-cgu-22\n");
  HashField(base, context.build_id);
  HashField(base, context.llvm_identity);
  HashField(base, context.target_json);
  HashField(base, context.triple);
  HashField(base, context.option.substr(1));
  if (context.option != "-O0") {
    // P2 a3: one whole-program CGU, or unit CGUs importing small callee bodies.
    HashField(base, "cgus=" + context.cgus);
  }
  HashField(base, context.trace_resources ? "trace=1" : "trace=0");
  HashField(base, context.emit_llvm ? "emit_llvm=1" : "emit_llvm=0");
  HashField(base, "debug=" + context.debug);
  HashField(base, context.remap);
  if (!context.sanitize.empty()) {
    HashField(base, "sanitize=" + context.sanitize);
  }
  if (!context.unsafe_checks.empty()) {
    HashField(base, "unsafe-checks=" + context.unsafe_checks);
  }
  if (!context.library.empty()) {
    HashField(base, "library=" + context.library);
  }
  if (!context.lto.empty()) {
    HashField(base, "lto=" + context.lto);
  }
  if (!context.backend.empty()) {
    HashField(base, "backend=" + context.backend);
  }
  // P2 b7 (D-P2.49): a CGU calling owned instances declares them instead of
  // holding copies.
  HashField(base,
            cgus.instances_owned ? "instances=owned" : "instances=copies");
  HashField(base, cgus.cross_unit_inline ? "cross_unit=1" : "cross_unit=0");
  HashField(base, cgus.reachability_pruned ? "reach=1" : "reach=0");
  std::vector<std::optional<std::string>> provider_ctx_memo(
      program.units.size());
  std::unordered_map<const Function*, std::string> generic_tmpl_memo;
  std::unordered_map<std::string, std::pair<Digest, uint64_t>>
      layout_digest_memo;
  auto hash_layout_types = [&](Hasher& hasher,
                               const std::vector<std::string>& types) {
    if (types.empty()) {
      return;
    }
    std::string key;
    for (const auto& t : types) {
      key += std::to_string(t.size());
      key.push_back(':');
      key += t;
    }
    auto it = layout_digest_memo.find(key);
    if (it == layout_digest_memo.end()) {
      const auto layouts = layout_text(program, types);
      it = layout_digest_memo
               .emplace(std::move(key),
                        std::pair{hash_bytes(layouts), layouts.size()})
               .first;
    }
    if (auto* counter = unit_input.bytes_hashed()) {
      *counter += it->second.second;
    }
    HashField(hasher, "layouts");
    HashField(hasher, it->second.first);
  };
  auto cached_generic_template_digest =
      [&](size_t u, const Function& tmpl) -> const std::string& {
    auto it = generic_tmpl_memo.find(&tmpl);
    if (it == generic_tmpl_memo.end()) {
      it = generic_tmpl_memo
               .emplace(&tmpl,
                        generic_template_digest(program, u, tmpl, unit_input))
               .first;
    }
    return it->second;
  };
  auto provider_ctx = [&](size_t u) -> const std::string& {
    auto& slot = provider_ctx_memo.at(u);
    if (!slot) {
      slot.emplace(unit_provider_context_digest(program, u));
    }
    return *slot;
  };
  std::vector<Digest> keys;
  keys.reserve(cgus.cgus.size());
  for (const auto& cgu : cgus.cgus) {
    Hasher hasher = base;
    if (cgu.whole_program) {
      HashField(hasher, "whole_program");
      HashField(hasher, std::to_string(program.order.size()));
      for (auto index : program.order) {
        HashField(hasher, unit_input(index));
      }
      HashField(hasher, cgu.statics ? "statics=1" : "statics=0");
      HashField(hasher, "fns=" + std::to_string(cgu.fns.size()));
      for (const auto& f : cgu.fns) {
        HashField(hasher, f.function->link_name);
      }
    } else {
      auto canonical_unit_less = [&](size_t a, size_t b) {
        const auto& ua = *program.units[a];
        const auto& ub = *program.units[b];
        if (ua.module.name != ub.module.name) {
          return ua.module.name < ub.module.name;
        }
        if (ua.package_id != ub.package_id) {
          return ua.package_id < ub.package_id;
        }
        return ua.source->path < ub.source->path;
      };
      auto canonical_generic_less =
          [&](const std::pair<size_t, const Function*>& a,
              const std::pair<size_t, const Function*>& b) {
            if (a.first != b.first) {
              return canonical_unit_less(a.first, b.first);
            }
            return a.second->link_name < b.second->link_name;
          };
      if (cgu.instances) {
        // Phase 3A / 7B: an instance shard depends on its provider units'
        // declarations / non-plain-body context and the exact generic templates
        // it instantiates, not on unrelated plain function bodies in those
        // provider units. Sort provider contexts and generic templates by
        // canonical
        // `(module.name, package_id, source->path[, link_name])` rather than
        // per-program unit indices so `AGNI_STD_CACHE` keys are 100%
        // independent of import order.
        HashField(hasher,
                  cgu.std_instances ? "std_instance_shard" : "instance_shard");
        if (cgus.cross_unit_inline && !cgu.std_instances &&
            !program.units.empty()) {
          // G0.3 A3: instances may call into any package; which one is the root
          // decides their callees' copy class. A pure-std shard only calls std.
          HashField(hasher, "root=" + program.units[0]->package_id);
        }
        HashField(hasher, "instances=" + std::to_string(cgu.fns.size()));
        for (const auto& f : cgu.fns) {
          HashField(hasher, f.function->link_name);
        }
        std::vector<size_t> ctx_units = cgu.providers;
        ctx_units.push_back(cgu.unit);
        std::sort(ctx_units.begin(), ctx_units.end());
        ctx_units.erase(std::unique(ctx_units.begin(), ctx_units.end()),
                        ctx_units.end());
        std::sort(ctx_units.begin(), ctx_units.end(), canonical_unit_less);
        HashField(hasher, "provider-ctxs=" + std::to_string(ctx_units.size()));
        for (const auto index : ctx_units) {
          HashField(hasher, provider_ctx(index));
        }
        auto tmpls = cgu.generic_providers;
        std::sort(tmpls.begin(), tmpls.end(), canonical_generic_less);
        HashField(hasher, "generic-templates=" + std::to_string(tmpls.size()));
        for (const auto& [u, tmpl] : tmpls) {
          HashField(hasher, cached_generic_template_digest(u, *tmpl));
        }
      } else {
        HashField(hasher, "unit");
        HashField(hasher, unit_input(cgu.unit));
        if (cgus.cross_unit_inline && cgu.unit < cgus.unit_origins.size()) {
          // G0.3 A3: copy thresholds hang on the callee's origin class. A unit
          // calls only its own package and its dependencies, so its own class
          // fixes the class of every callee (a dependency object serves any
          // root but itself).
          static constexpr const char* origins[] = {"origin=std", "origin=dep",
                                                    "origin=root"};
          HashField(hasher,
                    origins[static_cast<size_t>(cgus.unit_origins[cgu.unit])]);
        }
        HashField(hasher, cgu.statics ? "statics=1" : "statics=0");
        HashField(hasher, "fns=" + std::to_string(cgu.fns.size()));
        for (const auto& f : cgu.fns) {
          HashField(hasher, f.function->link_name);
        }
        auto providers = cgu.providers;
        std::sort(providers.begin(), providers.end(), canonical_unit_less);
        HashField(hasher, "providers=" + std::to_string(providers.size()));
        for (const auto index : providers) {
          HashField(hasher, provider_ctx(index));
        }
        auto tmpls = cgu.generic_providers;
        std::sort(tmpls.begin(), tmpls.end(), canonical_generic_less);
        HashField(hasher, "generic-templates=" + std::to_string(tmpls.size()));
        for (const auto& [u, tmpl] : tmpls) {
          HashField(hasher, cached_generic_template_digest(u, *tmpl));
        }
      }
      // PF1.a (P-008): the transitive layout of the instances' type arguments.
      hash_layout_types(hasher, cgu.layout_types);
      if (cgu.entry && !program.units.empty()) {
        if (context.test_build || context.bench_build) {
          const auto& root = *program.units[0];
          HashField(hasher,
                    context.bench_build ? "entry-benches" : "entry-tests");
          for (const auto& unit : program.units) {
            if (unit->shipped_std || unit->package_id != root.package_id) {
              continue;
            }
            for (const auto& f : unit->module.functions) {
              if (context.test_build && f.test) {
                HashField(hasher, "t");
                HashField(hasher, unit->module.name);
                HashField(hasher, f.link_name);
                HashField(hasher, f.test_panics);
                HashField(hasher, f.test_name);
                HashField(hasher, f.test_serial ? "1" : "0");
                for (const auto& tag : f.test_tags) {
                  HashField(hasher, "tag");
                  HashField(hasher, tag);
                }
              } else if ((context.test_build || context.bench_build) &&
                         f.bench) {
                HashField(hasher, "b");
                HashField(hasher, unit->module.name);
                HashField(hasher, f.link_name);
                HashField(hasher, f.test_name);
              }
            }
          }
        } else if (context.library.empty()) {
          const bool posix = program.target &&
                             std::string_view{program.target->os} != "windows";
          bool args = false, ignore_sigpipe = false, main_thread = false,
               executable = false;
          for (const auto& unit : program.units) {
            if (!unit->shipped_std) {
              continue;
            }
            for (const auto& f : unit->module.functions) {
              for (const auto& a : f.annotations) {
                if (a.space != "runtime" || a.name != "hook" || !a.text) {
                  continue;
                }
                if (*a.text == "args") {
                  args = args || posix;
                } else if (*a.text == "ignore_sigpipe") {
                  ignore_sigpipe = ignore_sigpipe || posix;
                } else if (*a.text == "main_thread") {
                  main_thread = true;
                } else if (*a.text == "executable") {
                  executable = true;
                }
              }
            }
          }
          std::string panic_hook;
          bool panic_hook_external = false;
          for (const auto& unit : program.units) {
            for (const auto& f : unit->module.functions) {
              if (f.panic_hook) {
                panic_hook = f.link_name;
                panic_hook_external = std::none_of(
                    cgu.fns.begin(), cgu.fns.end(),
                    [&](const auto& entry) { return entry.function == &f; });
                break;
              }
            }
            if (!panic_hook.empty()) {
              break;
            }
          }
          HashField(hasher, "entry-hooks");
          HashField(hasher, std::string(1, args ? '1' : '0') +
                                (ignore_sigpipe ? '1' : '0') +
                                (main_thread ? '1' : '0') +
                                (executable ? '1' : '0') +
                                (panic_hook_external ? '1' : '0'));
          HashField(hasher, panic_hook);
        }
      }
    }
    HashField(hasher, cgu.entry ? "entry=1" : "entry=0");
    if (cgu.std_instances) {
      // Canonical pure-`shipped_std` shard key is independent of
      // project-specific shard ordinal / total shard count so unrelated
      // projects hit `AGNI_STD_CACHE`.
      HashField(hasher, "std_bucket=canonical");
    } else {
      HashField(hasher,
                std::to_string(cgu.bucket) + '/' + std::to_string(cgu.buckets));
    }
    keys.push_back(hasher.digest());
    if (active_work) {
      // A mixed instance shard belongs to the project, even if its first
      // template happens to be std. A whole-program key belongs to the entry
      // module.
      const bool standard = cgu.instances
                                ? cgu.std_instances
                                : program.units[cgu.unit]->shipped_std;
      ++active_work->for_unit(standard).partition_keys_recomputed;
    }
  }
  return keys;
}

namespace {
// G0.3 A5: per-callee closure digest so editing an unrelated uncopied function
// in the provider unit keeps caller CGUs cached while preserving byte-identical
// codegen and panic/debug lines.
std::string copied_function_digest(
    const Program& program, const Partition& cgus, size_t unit_idx,
    const Function& root, UnitInputs& inputs,
    std::unordered_map<size_t, std::string>& provider_ctx_memo) {
  auto& ctx = provider_ctx_memo[unit_idx];
  if (ctx.empty()) {
    ctx = unit_provider_context_digest(program, unit_idx);
  }
  const auto& unit = *program.units.at(unit_idx);
  const auto& text = unit.source->text;
  Hasher hasher;
  hasher.update("crux-cgu-copied-fn-1\n");
  HashField(hasher, ctx);

  std::vector<const Function*> worklist{&root};
  std::unordered_set<const Function*> visited{&root};
  const size_t buckets =
      unit_idx < cgus.unit_buckets.size() ? cgus.unit_buckets[unit_idx] : 1;
  for (size_t wi = 0; wi < worklist.size(); ++wi) {
    const Function& cur = *worklist[wi];
    HashField(hasher, cur.link_name);
    const bool has_span =
        cur.span.start < cur.span.end && cur.span.end <= text.size();
    const bool has_body = cur.body &&
                          cur.body->span.start < cur.body->span.end &&
                          cur.body->span.end <= text.size();
    if (!has_span || !has_body) {
      HashField(hasher, "full-unit");
      HashField(hasher, inputs(unit_idx));
    } else {
      const auto [fn_line, fn_col] = unit.source->position(cur.span.start);
      const auto [body_line, body_col] =
          unit.source->position(cur.body->span.start);
      HashField(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
      HashField(hasher,
                std::to_string(body_line) + ':' + std::to_string(body_col));
      const size_t slice_start = std::min(cur.span.start, cur.body->span.start);
      const size_t slice_end = std::max(cur.span.end, cur.body->span.end);
      const std::string_view slice(text.data() + slice_start,
                                   slice_end - slice_start);
      if (auto* counter = inputs.bytes_hashed()) {
        *counter += slice.size();
      }
      HashField(hasher, slice);
      HashField(hasher, cur.inline_hint);
      std::string rep;
      rep.reserve(cur.replaces_parameters.size());
      for (const bool bit : cur.replaces_parameters) {
        rep.push_back(bit ? '1' : '0');
      }
      HashField(hasher, rep);
      for (const auto& tf : cur.target_features) {
        HashField(hasher, tf);
      }
    }
    if (cur.body) {
      std::vector<std::string_view> called;
      collect_body_calls_stmt(*cur.body, called);
      for (const auto callee_name : called) {
        const auto it = cgus.functions.find(callee_name);
        if (it == cgus.functions.end() || !it->second) {
          continue;
        }
        const Function* next = it->second;
        const auto nu = cgus.function_units.find(next);
        if (nu != cgus.function_units.end() && nu->second == unit_idx &&
            !CguVisible(cgus, *next, buckets) && visited.insert(next).second) {
          worklist.push_back(next);
        }
      }
    }
    if (cur.default_template) {
      const auto nu = cgus.function_units.find(cur.default_template);
      if (nu != cgus.function_units.end() && nu->second == unit_idx &&
          visited.insert(cur.default_template).second) {
        worklist.push_back(cur.default_template);
      }
    }
  }
  const auto digest = hasher.digest();
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}
}  // namespace

Digest copy_key(const Digest& secret, const Digest& base,
                const Program& program, const Partition& cgus,
                const std::vector<std::string>& callees, UnitInputs& inputs,
                size_t cgu_unit) {
  Hasher hasher(secret);
  hasher.update("crux-cgu-copy-3\n");
  HashField(hasher, base);
  HashField(hasher, std::to_string(callees.size()));
  std::unordered_map<size_t, std::string> provider_ctx_memo;
  for (const auto& entry_name : callees) {
    HashField(hasher, entry_name);
    const auto [name, loop_hot] = DecodeCrossUnitCallee(entry_name);
    const auto found = cgus.functions.find(name);
    const auto unit = found == cgus.functions.end()
                          ? cgus.function_units.end()
                          : cgus.function_units.find(found->second);
    if (unit == cgus.function_units.end()) {
      HashField(
          hasher,
          "unknown");  // the program no longer has it: never a recorded answer
      continue;
    }
    const Function& f = *found->second;
    const auto from = CopiedFrom(cgus, f, loop_hot, 0);
    if (!from) {
      // A call to the external symbol: only its signature (and the callee's
      // flags the call reads) is lowered here, masked by the consumer's split
      // surface facets when known.
      HashField(hasher, "call");
      if (cgu_unit < program.units.size() && program.units[cgu_unit] &&
          !program.units[cgu_unit]->shipped_std &&
          cgu_unit < program.consumed_surfaces.size() &&
          !program.consumed_surfaces[cgu_unit].empty()) {
        const auto mit = program.consumed_surfaces[cgu_unit].find(unit->second);
        const uint8_t mask =
            (mit != program.consumed_surfaces[cgu_unit].end() &&
             valid_surface_mask(mit->second))
                ? mit->second
                : surface_facet_mask(SurfaceFacet::Decl);
        HashField(hasher, consumed_surface_digest(
                              {}, unit_surface_key(program, unit->second), mask,
                              unit_has_replace_bit(program, unit->second),
                              unit_split_surface_hash(program, unit->second)));
      } else {
        HashField(hasher, interface_surface_hash(program, unit->second));
      }
      continue;
    }
    // G0.3 A5: hash the copied callee's per-fn body closure + provider unit
    // context instead of the entire provider unit's source bytes.
    HashField(hasher, "copy");
    HashField(hasher, copied_function_digest(program, cgus, *from, f, inputs,
                                             provider_ctx_memo));
    if (f.instance) {
      // PF1.a: the clone's code depends on its type arguments' layouts.
      const auto index = cgus.instance_indices.find(&f);
      const auto layouts =
          index != cgus.instance_indices.end() &&
                  index->second < cgus.instance_layout_types.size()
              ? layout_text(program, cgus.instance_layout_types[index->second])
              : std::string();
      if (auto* counter = inputs.bytes_hashed()) {
        *counter += layouts.size();
      }
      HashField(hasher, hash_bytes(layouts));
    }
  }
  return hasher.digest();
}

}  // namespace crux
