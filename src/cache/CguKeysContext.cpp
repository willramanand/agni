#include "cache/CguKeys.hpp"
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
#include "cache/RecordFields.hpp"
#include "cache/SurfaceDependencies.hpp"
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
      out += " @" + a.m_Space + "::" + a.m_Name;
      if (a.m_Number) {
        out += '(' + std::to_string(*a.m_Number) + ')';
      } else if (a.m_Text) {
        out += "(\"" + std::to_string(a.m_Text->size()) + ':' + *a.m_Text + '"';
        for (const auto& more : a.m_MoreTexts) {
          out += ",\"" + std::to_string(more.size()) + ':' + more + '"';
        }
        out += ')';
      }
    }
  };
  const auto user_annotations = [&](const std::vector<UserAnnotation>& list) {
    for (const auto& ua : list) {
      if (!ua.m_ResolvedStruct.empty()) {
        out += " @@" + ua.m_ResolvedStruct + '=' + ua.m_CanonicalValue;
      }
    }
  };
  // H5.4b gates: the written predicate tree (the resolved state is the
  // variant's `inactive`).
  const auto conditions =
      [&](const auto& self, const std::vector<TargetPredicate>& list) -> void {
    for (const auto& p : list) {
      out += " ?" + std::to_string(static_cast<int>(p.m_Kind)) + '(' +
             std::to_string(p.m_Predicate.size()) + ':' + p.m_Predicate + '=' +
             std::to_string(p.m_Value.size()) + ':' + p.m_Value;
      self(self, p.m_Children);
      out += ')';
    }
  };
  const auto reach = [&](const auto& self, const Type& t) -> void {
    if (t.m_Form == Type::Form::Named) {
      work.emplace_back(t.m_Name.Str());
    }
    if (t.m_Element) {
      self(self, *t.m_Element);
    }
    if (t.m_Error) {
      self(self, *t.m_Error);
    }
    if (t.m_Params) {
      for (const auto& p : *t.m_Params) {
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
    out += '(' + std::to_string(static_cast<int>(e.m_Kind)) + ':' +
           std::to_string(static_cast<int>(e.m_Literal)) + ':' +
           e.m_Type.m_Name.Str() + ':' + std::to_string(e.m_Text.size()) + ':' +
           e.m_Text;
    if (e.m_Constant) {
      out += ':' + wide_str(*e.m_Constant);
    }
    if (e.m_FloatingConstant) {
      out += ':' + FloatingBits(*e.m_FloatingConstant);
    }
    for (const auto& a : e.m_Args) {
      if (a) {
        self(self, *a);
      }
    }
    if (e.m_Count) {
      self(self, *e.m_Count);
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
    if (const auto s = program.m_Structures->find(key);
        s != program.m_Structures->end()) {
      const auto& structure = *s->second;
      out += "struct " + key + " c=" + std::to_string(structure.m_CLayout) +
             " u=" + std::to_string(structure.m_CUnion) +
             " linear=" + std::to_string(structure.m_Linear) +
             " distinct=" + std::to_string(structure.m_Distinct) +
             " drop=" + std::to_string(structure.HasDestructor());
      if (structure.m_Closure != nullptr) {
        out += " closure=" + structure.m_Closure->m_LinkName +
               " once=" + std::to_string(structure.m_ClosureOnce) +
               " mut=" + std::to_string(structure.m_ClosureMutable);
      }
      directives(structure.m_Annotations);
      user_annotations(structure.m_UserAnnotations);
      out += " {";
      const size_t mark = work.size();
      // Include field defaults (`has_default` + resolved default constant)
      // because `meta::Field.has_default()` / `meta::Field.default()` inspect
      // them across units.
      for (const auto& field : structure.m_Fields) {
        out += field.m_Name + ':' + field.m_Type.m_Name.Str();
        if (field.m_HasDefault) {
          out += "=default";
          const Structure* own =
              structure.m_InstanceOf ? structure.m_InstanceOf : &structure;
          const std::string cname =
              DefaultConstantName(own->m_Name, field.m_Name);
          for (const auto& u : program.m_Units) {
            if (u->m_Module.m_Name != own->m_ModuleName) {
              continue;
            }
            for (const auto& c : u->m_Module.m_Constants) {
              if (c.m_Name == cname && c.m_Expr) {
                append_const_expr(append_const_expr, *c.m_Expr);
                break;
              }
            }
          }
        }
        directives(field.m_Annotations);
        user_annotations(field.m_UserAnnotations);
        out += ';';
        reach(reach, field.m_Type);
      }
      for (const auto& argument : structure.m_InstanceArgs) {
        reach(reach, argument);
      }
      std::reverse(work.begin() + static_cast<std::ptrdiff_t>(mark),
                   work.end());
      out += "}\n";
    } else if (const auto e = program.m_Enumerations->find(key);
               e != program.m_Enumerations->end()) {
      const auto& enumeration = *e->second;
      out += "enum " + key + " linear=" + std::to_string(enumeration.m_Linear) +
             " ref=" + std::to_string(enumeration.m_RefEnum) +
             " drop=" + std::to_string(enumeration.HasDestructor());
      if (enumeration.m_ReprType) {
        out += " repr=" + enumeration.m_ReprType->m_Name.Str();
      }
      conditions(conditions, enumeration.m_TargetConditions);
      directives(enumeration.m_Annotations);
      user_annotations(enumeration.m_UserAnnotations);
      out += " {";
      const size_t mark = work.size();
      for (const auto& variant : enumeration.m_Variants) {
        out += variant.m_Name + (variant.m_Wraps ? " wraps" : "");
        if (variant.m_HasDiscriminant) {
          out += '=' + wide_str(variant.m_DiscriminantValue);
        }
        if (variant.m_Inactive) {
          out += " off";
        }
        conditions(conditions, variant.m_TargetConditions);
        user_annotations(variant.m_UserAnnotations);
        out += '{';
        for (const auto& field : variant.m_Fields) {
          out += field.m_Name + ':' + field.m_Type.m_Name.Str();
          user_annotations(field.m_UserAnnotations);
          out += ';';
          reach(reach, field.m_Type);
        }
        out += '}';
      }
      for (const auto& argument : enumeration.m_InstanceArgs) {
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
  if (index < program.m_Units.size() && program.m_Units[index] &&
      !program.m_Units[index]->m_ShippedStd &&
      index < program.m_ConsumedSurfaces.size() &&
      !program.m_ConsumedSurfaces[index].empty()) {
    auto deps_res = DeepImportOrder(program, index);
    if (!deps_res) {
      std::fprintf(stderr, "internal error: %s\n", deps_res.error().c_str());
      std::fflush(stderr);
      std::abort();
    }
    std::vector<size_t> deps = std::move(*deps_res);
    for (const auto& [dep_idx, mask] : program.m_ConsumedSurfaces[index]) {
      (void)mask;
      if (dep_idx != index && dep_idx < program.m_Units.size()) {
        deps.push_back(dep_idx);
      }
    }
    std::sort(deps.begin(), deps.end());
    deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    std::sort(deps.begin(), deps.end(), [&](size_t a, size_t b) {
      const auto& left = *program.m_Units[a];
      const auto& right = *program.m_Units[b];
      return std::tie(left.m_Module.m_Name, left.m_PackageId, left.m_Source->m_Path) <
             std::tie(right.m_Module.m_Name, right.m_PackageId, right.m_Source->m_Path);
    });
    HashField(hasher, std::to_string(deps.size()));
    const auto& masks = program.m_ConsumedSurfaces[index];
    for (const size_t import : deps) {
      const auto& imported = *program.m_Units[import];
      HashField(hasher, imported.m_Module.m_Name);
      HashField(hasher, imported.m_PackageId);
      const auto mit = masks.find(import);
      const uint8_t mask =
          (mit != masks.end() && ValidSurfaceMask(mit->second))
              ? mit->second
              : SurfaceFacetMask(SurfaceFacet::Decl);
      const auto split_res = UnitSplitSurfaceHash(program, import);
      if (!split_res) {
        std::fprintf(stderr, "internal error: %s\n", split_res.error().c_str());
        std::fflush(stderr);
        std::abort();
      }
      const Digest dep_digest =
          ConsumedSurfaceDigest({}, UnitSurfaceKey(program, import), mask,
                                UnitHasReplaceBit(program, import),
                                *split_res);
      HashField(hasher, dep_digest);
    }
    return;
  }
  const auto imports_res = DeepImportOrder(program, index);
  if (!imports_res) {
    std::fprintf(stderr, "internal error: %s\n", imports_res.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  const auto& imports = *imports_res;
  HashField(hasher, std::to_string(imports.size()));
  for (auto import : imports) {
    const auto& imported = *program.m_Units[import];
    HashField(hasher, imported.m_Module.m_Name);
    HashField(hasher, imported.m_PackageId);
    const auto hash_res = InterfaceSurfaceHash(program, import);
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
  if (e.m_Kind == Expr::Kind::Call && !e.m_LinkName.Empty()) {
    out.push_back(e.m_LinkName.Str());
  }
  for (const auto& arg : e.m_Args) {
    if (arg) {
      CollectBodyCallsExpr(*arg, out);
    }
  }
  for (const auto& arm : e.m_Arms) {
    if (!arm) {
      continue;
    }
    if (arm->m_Guard) {
      CollectBodyCallsExpr(*arm->m_Guard, out);
    }
    if (arm->m_Expr) {
      CollectBodyCallsExpr(*arm->m_Expr, out);
    }
    if (arm->m_Body) {
      CollectBodyCallsStmt(*arm->m_Body, out);
    }
  }
}
}  // namespace

void CollectBodyCallsStmt(const Stmt& st, std::vector<std::string_view>& out) {
  if (st.m_Init) {
    CollectBodyCallsStmt(*st.m_Init, out);
  }
  if (st.m_Condition) {
    CollectBodyCallsExpr(*st.m_Condition, out);
  }
  if (st.m_Place) {
    CollectBodyCallsExpr(*st.m_Place, out);
  }
  if (st.m_Expr) {
    CollectBodyCallsExpr(*st.m_Expr, out);
  }
  if (st.m_Increment) {
    CollectBodyCallsStmt(*st.m_Increment, out);
  }
  for (const auto& child : st.m_Statements) {
    if (child) {
      CollectBodyCallsStmt(*child, out);
    }
  }
  if (st.m_Body) {
    CollectBodyCallsStmt(*st.m_Body, out);
  }
  if (st.m_Otherwise) {
    CollectBodyCallsStmt(*st.m_Otherwise, out);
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
  const auto& unit = *program.m_Units.at(index);
  const auto& text = unit.m_Source->m_Text;
  Hasher hasher;
  hasher.Update("crux-cgu-provider-ctx-2\n");
  HashField(hasher, unit.m_Source->m_Path);
  HashField(hasher, unit.m_PackageId);
  HashField(hasher, unit.m_RuntimePath);
  HashField(hasher, unit.m_Module.m_Name);
  if (!unit.m_Embedded.empty()) {
    HashField(hasher, "embeds=" + std::to_string(unit.m_Embedded.size()));
    for (const auto& file : unit.m_Embedded) {
      HashField(hasher, file.m_Path);
      HashField(hasher, HashBytes(file.m_Bytes));
    }
  }
  if (!unit.m_Module.m_ConditionInputs.empty()) {
    HashField(hasher, "conditions=" +
                          std::to_string(unit.m_Module.m_ConditionInputs.size()));
    for (const auto& input : unit.m_Module.m_ConditionInputs) {
      HashField(hasher, input);
    }
  }
  const auto identities_res = ImportedSymbolIdentities(program, index, false);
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
        !f.m_Generics.empty() || f.m_OwnerGenerics != 0 || f.m_ConstFn;
    if (!template_or_const) {
      return;
    }
    if (!f.m_Body) {
      if (f.m_LazyBody.m_End != 0) {
        all_template_bodies_present = false;
      }
      return;
    }
    std::vector<std::string_view> called;
    CollectBodyCallsStmt(*f.m_Body, called);
    for (const auto name : called) {
      template_referenced.insert(name);
    }
  };
  for (const auto& f : unit.m_Module.m_Functions) {
    scan_template_refs(f);
  }
  for (const auto& fp : unit.m_Module.m_SynthesizedMethods) {
    if (fp) {
      scan_template_refs(*fp);
    }
  }

  auto is_private_plain_omittable = [&](const Function& f) {
    if (!all_template_bodies_present) {
      return false;
    }
    if (f.m_PublicSymbol || f.m_Closure || !f.m_Generics.empty() ||
        f.m_OwnerGenerics != 0 || f.m_ConstFn || f.m_AsyncFunction || f.m_Instance ||
        InlineProjection(f) != nullptr || f.m_InlineHint == "inline" ||
        f.m_InlineHint == "always" || !f.m_DestructorTarget.empty() ||
        f.m_ConformanceStatement.has_value() || !f.m_AlsoImplements.empty() ||
        f.m_ConformanceQualifier.HasValue() || f.m_PanicHook || f.m_Test ||
        f.m_Bench || f.m_CAbi != Function::CAbi::None || !f.m_Annotations.empty() ||
        (f.m_Body && ContainsConstFor(*f.m_Body))) {
      return false;
    }
    if (!(f.m_Span.m_Start < f.m_Span.m_End && f.m_Span.m_End <= text.size())) {
      return false;
    }
    return !template_referenced.contains(f.m_LinkName);
  };

  struct MaskedRange {
    Span span{};
    bool omit = false;  // true = omit entire unreferenced private helper; false
                        // = \x01BODY\x01
  };
  std::vector<MaskedRange> masked_ranges;
  masked_ranges.reserve(unit.m_Module.m_Functions.size());
  std::vector<Span> masked_plain_spans;
  masked_plain_spans.reserve(unit.m_Module.m_Functions.size());
  std::vector<bool> skip_fn_meta(unit.m_Module.m_Functions.size(), false);

  for (size_t fi = 0; fi < unit.m_Module.m_Functions.size(); ++fi) {
    const auto& f = unit.m_Module.m_Functions[fi];
    if (is_private_plain_omittable(f)) {
      skip_fn_meta[fi] = true;
      masked_ranges.push_back({f.m_Span, true});
      masked_plain_spans.push_back(f.m_Span);
      continue;
    }
    Span body{};
    if (f.m_LazyBody.m_End != 0) {
      body = f.m_LazyBody;
    } else if (f.m_Body) {
      body = f.m_Body->m_Span;
    }
    const bool valid_span = body.m_Start < body.m_End && body.m_End <= text.size();
    const bool maskable_plain =
        !f.m_Closure && f.m_Generics.empty() && f.m_OwnerGenerics == 0 &&
        !f.m_ConstFn && !f.m_AsyncFunction && !f.m_Instance &&
        !InlineProjection(f) && f.m_InlineHint != "inline" &&
        f.m_InlineHint != "always" && !(f.m_Body && ContainsConstFor(*f.m_Body));
    const bool maskable_generic =
        !f.m_Closure && !f.m_ConstFn && !f.m_Instance &&
        (!f.m_Generics.empty() || f.m_OwnerGenerics != 0);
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
  for (size_t fi = 0; fi < unit.m_Module.m_Functions.size(); ++fi) {
    const auto& f = unit.m_Module.m_Functions[fi];
    if (f.m_Closure && inside_masked_plain(f.m_Span)) {
      skip_fn_meta[fi] = true;
    }
  }

  auto hash_fn_meta = [&](const Function& f) {
    HashField(hasher, f.m_LinkName);
    std::string flags;
    flags += f.m_PublicSymbol ? '1' : '0';
    flags += f.m_Closure ? '1' : '0';
    flags += f.m_NeverResult ? '1' : '0';
    flags += f.m_UnsafeFunction ? '1' : '0';
    flags += f.m_FreshLoan ? '1' : '0';
    flags += f.m_CarriedView ? '1' : '0';
    flags += f.m_LinearConsumer ? '1' : '0';
    flags += f.m_ScopeBody ? '1' : '0';
    flags += static_cast<char>('0' + static_cast<int>(f.m_CAbi));
    HashField(hasher, flags);
    HashField(hasher, f.m_Result.m_Name.Str());
    HashField(hasher, "params=" + std::to_string(f.m_Parameters.size()));
    for (const auto& p : f.m_Parameters) {
      HashField(hasher, p.m_Type.m_Name.Str());
      std::string pflags;
      pflags += p.m_Params ? '1' : '0';
      pflags += p.m_RawAddress ? '1' : '0';
      pflags += p.m_Pinning ? '1' : '0';
      HashField(hasher, pflags);
    }
    HashField(hasher, f.m_InlineHint);
    HashField(hasher, std::to_string(static_cast<int>(f.m_Abi)));
    HashField(hasher, f.m_DestructorTarget);
    if (!f.m_DestructorTarget.empty() && f.m_Span.m_Start <= text.size()) {
      const auto [ln, col] = unit.m_Source->Position(f.m_Span.m_Start);
      HashField(hasher, std::to_string(ln) + ':' + std::to_string(col));
    }
    std::string rep;
    rep.reserve(f.m_ReplacesParameters.size());
    for (const bool bit : f.m_ReplacesParameters) {
      rep.push_back(bit ? '1' : '0');
    }
    HashField(hasher, rep);
    HashField(hasher, std::to_string(f.m_TargetFeatures.size()));
    for (const auto& tf : f.m_TargetFeatures) {
      HashField(hasher, tf);
    }
    if (const auto* proj = InlineProjection(f)) {
      HashField(hasher, "proj");
      HashField(hasher, ProjectionText(f, *proj));
    }
  };
  size_t kept_fn_count = 0;
  for (const bool skip : skip_fn_meta) {
    if (!skip) {
      ++kept_fn_count;
    }
  }
  HashField(hasher, "fnmeta=" + std::to_string(kept_fn_count));
  for (size_t fi = 0; fi < unit.m_Module.m_Functions.size(); ++fi) {
    if (!skip_fn_meta[fi]) {
      hash_fn_meta(unit.m_Module.m_Functions[fi]);
    }
  }
  HashField(hasher, "synthmeta=" +
                        std::to_string(unit.m_Module.m_SynthesizedMethods.size()));
  for (const auto& fp : unit.m_Module.m_SynthesizedMethods) {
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
