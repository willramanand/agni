#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "base/StringHash.hpp"
#include "borrow/Check.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/PackageSurface.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/Load.hpp"
#include "sema/CheckProgram.hpp"
#include "source/ExportRoute.hpp"
#include "source/SourceFile.hpp"
#include "Stack.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "Target.hpp"
#include "transform/AsyncTransform.hpp"

namespace fs = std::filesystem;
using namespace Agni;

namespace {

void require(bool cond, const std::string& msg) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    std::fflush(stderr);
    std::exit(1);
  }
}

void write_text(const fs::path& p, const std::string& s) {
  fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out.write(s.data(), static_cast<std::streamsize>(s.size()));
  require(bool(out), "failed writing " + p.string());
}

std::string read_bytes(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  require(bool(in), "failed reading " + p.string());
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

std::string trait_bits(const Type& t) {
  if (!t.m_Traits) {
    return "none";
  }
  const auto& x = *t.m_Traits;
  std::string b;
  b += x.m_Copyable ? '1' : '0';
  b += x.m_Cleanup ? '1' : '0';
  b += x.m_Destructor ? '1' : '0';
  b += x.m_Enumeration ? '1' : '0';
  b += x.m_Results ? '1' : '0';
  b += x.m_Parametric ? '1' : '0';
  b += x.m_NeverDrops ? '1' : '0';
  b += x.m_InteriorRoot ? '1' : '0';
  b += x.m_Interior ? '1' : '0';
  b += x.m_Borrows ? '1' : '0';
  b += x.m_MutableBorrows ? '1' : '0';
  b += x.m_LoanDrop ? '1' : '0';
  b += x.m_LinearRoot ? '1' : '0';
  b += x.m_Linear ? '1' : '0';
  b += x.m_ReleasedLinear ? '1' : '0';
  b += x.m_Share ? '1' : '0';
  b += x.m_Transfer ? '1' : '0';
  b += x.m_ReloadSafe ? '1' : '0';
  b += x.m_Plain ? '1' : '0';
  b += x.m_ZeroValid ? '1' : '0';
  b += ':' + std::to_string(static_cast<int>(x.m_Literal));
  return b;
}

struct SnapSummary {
  std::map<std::string, std::pair<uint64_t, uint64_t>> layouts;
  std::map<std::string, size_t> depths;
  std::map<std::string, std::string> struct_traits;
  std::map<std::string, std::string> enum_traits;
  std::map<std::string, std::vector<std::string>> struct_fields;
  std::map<std::string, std::vector<std::string>> enum_variants;
  std::set<std::string> struct_iface_methods;
  std::set<std::string> conformances;
  std::set<std::string> conformance_homes;
  std::map<std::string, std::set<std::string>> conformance_conditions;
  std::map<std::string, std::map<std::string, std::string>> assoc_types;
  std::map<std::string, std::map<std::string, std::string>> assoc_consts;
  std::set<std::string> conformance_methods;
  std::set<std::string> struct_insts;
  std::set<std::string> enum_insts;
  std::set<std::string> tuples;
  std::set<std::string> closures;
  std::set<std::string> results;
  std::set<std::string> const_fns;
  std::map<std::string, std::pair<std::string, std::vector<bool>>> fn_sigs;
  std::set<std::string> async_ops;
  size_t const_for_count = 0;
  size_t generic_edge_count = 0;
  size_t static_assert_count = 0;
  bool has_const_for = false;
};

SnapSummary extract_package_summary(const Program& p, std::string_view pkg_id) {
  SnapSummary s;
  std::unordered_set<std::string> pkg_mods;
  for (const auto& u : p.m_Units) {
    if (!u || u->m_ShippedStd || u->m_PackageId != pkg_id) {
      continue;
    }
    pkg_mods.insert(u->m_Module.m_Name);
    for (const auto& st : u->m_Module.m_Structures) {
      const std::string& nm = st.m_Type.m_Name.Str();
      s.struct_traits[nm] = trait_bits(st.m_Type);
      std::vector<std::string> flds;
      flds.reserve(st.m_Fields.size());
      for (const auto& f : st.m_Fields) {
        flds.push_back(f.m_Name + ":" + f.m_Type.m_Name.Str());
      }
      s.struct_fields[nm] = std::move(flds);
      if (p.m_NominalLayouts && p.m_NominalLayouts->contains(nm)) {
        const auto& lay = p.m_NominalLayouts->at(nm);
        s.layouts[nm] = {lay.m_Size, lay.m_Align};
      }
      if (p.m_NominalDepths && p.m_NominalDepths->contains(nm)) {
        s.depths[nm] = p.m_NominalDepths->at(nm);
      }
      if (st.m_InterfaceMethods) {
        for (const auto& [mname, pair] : *st.m_InterfaceMethods) {
          if (pair.first && pair.second) {
            s.struct_iface_methods.insert(std::string(nm)
                                              .append("|")
                                              .append(mname)
                                              .append("|")
                                              .append(pair.first->m_LinkName)
                                              .append("@")
                                              .append(pair.second->m_Name));
          }
        }
      }
    }
    for (const auto& en : u->m_Module.m_Enumerations) {
      const std::string& nm = en.m_Type.m_Name.Str();
      s.enum_traits[nm] = trait_bits(en.m_Type);
      std::vector<std::string> vs;
      vs.reserve(en.m_Variants.size());
      for (const auto& v : en.m_Variants) {
        vs.push_back(v.m_Name + ":" + std::to_string(v.m_Fields.size()));
      }
      s.enum_variants[nm] = std::move(vs);
      if (p.m_NominalLayouts && p.m_NominalLayouts->contains(nm)) {
        const auto& lay = p.m_NominalLayouts->at(nm);
        s.layouts[nm] = {lay.m_Size, lay.m_Align};
      }
      if (p.m_NominalDepths && p.m_NominalDepths->contains(nm)) {
        s.depths[nm] = p.m_NominalDepths->at(nm);
      }
    }
    for (const auto& fn : u->m_Module.m_Functions) {
      s.fn_sigs[fn.m_LinkName] = {fn.m_Result.m_Name.Str(), fn.m_ReplacesParameters};
      if (fn.m_AsyncFunction) {
        require(fn.m_AsyncOp != nullptr && fn.m_AsyncPoll != nullptr,
                "missing async wiring on " + fn.m_LinkName);
        s.async_ops.insert(fn.m_LinkName + "->" + fn.m_AsyncOp->m_Type.m_Name.Str());
      }
    }
  }

  auto belongs_pkg_mod = [&](const std::string& m) {
    return pkg_mods.contains(m);
  };
  for (const auto& si : p.m_StructureInstances) {
    if (si && si->m_InstanceOf &&
        belongs_pkg_mod(si->m_InstanceOf->m_ModuleName)) {
      const std::string& nm = si->m_Type.m_Name.Str();
      s.struct_insts.insert(nm);
      if (p.m_NominalLayouts && p.m_NominalLayouts->contains(nm)) {
        const auto& lay = p.m_NominalLayouts->at(nm);
        s.layouts[nm] = {lay.m_Size, lay.m_Align};
      }
    }
  }
  for (const auto& ei : p.m_EnumerationInstances) {
    if (ei && ei->m_InstanceOf &&
        belongs_pkg_mod(ei->m_InstanceOf->m_ModuleName)) {
      s.enum_insts.insert(ei->m_Type.m_Name.Str());
    }
  }
  for (const auto& c : p.m_ClosureEnvironments) {
    if (c && belongs_pkg_mod(c->m_ModuleName)) {
      s.closures.insert(c->m_Type.m_Name.Str());
    }
  }
  for (const auto& rs : p.m_ResultShapes) {
    if (rs && belongs_pkg_mod(rs->m_ModuleName)) {
      s.results.insert(rs->m_Name);
    }
  }
  for (const auto& [k, fn] : p.m_ConstFunctions) {
    (void)fn;
    for (const auto& m : pkg_mods) {
      const std::string& normalized = m;
      if (k.find(normalized) != std::string::npos ||
          k.find("types") != std::string::npos) {
        s.const_fns.insert(k);
        break;
      }
    }
  }
  for (const auto& [iface, tgt] : p.m_Conformances) {
    if (iface && belongs_pkg_mod(iface->m_ModuleName)) {
      s.conformances.insert(iface->m_ModuleName + "::" + iface->m_Name + "|" +
                            tgt);
    }
  }
  for (const auto& [key, home] : p.m_ConformanceHomes) {
    const auto& [iface, tgt, args_text] = key;
    if (iface && home && belongs_pkg_mod(home->m_Name)) {
      s.conformance_homes.insert(std::string(iface->m_Name)
                                     .append("|")
                                     .append(tgt)
                                     .append("|")
                                     .append(args_text)
                                     .append("@")
                                     .append(home->m_Name));
    }
  }
  for (const auto& [key, heads] : p.m_ConformanceConditions) {
    if (key.first && belongs_pkg_mod(key.first->m_ModuleName)) {
      std::set<std::string> hs;
      for (const auto& [spec, _] : heads) {
        hs.insert(spec);
      }
      s.conformance_conditions[key.first->m_Name + "|" + key.second] =
          std::move(hs);
    }
  }
  for (const auto& [key, mp] : p.m_AssociatedTypes) {
    if (key.first && belongs_pkg_mod(key.first->m_ModuleName)) {
      auto& dst = s.assoc_types[key.first->m_Name + "|" + key.second];
      for (const auto& [an, t] : mp) {
        dst[an] = t.m_Name.Str();
      }
    }
  }
  for (const auto& [key, mp] : p.m_AssociatedConsts) {
    if (key.first && belongs_pkg_mod(key.first->m_ModuleName)) {
      auto& dst = s.assoc_consts[key.first->m_Name + "|" + key.second];
      for (const auto& [cn, c] : mp) {
        dst[cn] = c ? c->m_Name : "";
      }
    }
  }
  for (const auto& [key, val] : p.m_ConformanceMethods) {
    const auto& [iface, tgt, args, req] = key;
    if (iface && val.first && val.second && belongs_pkg_mod(val.second->m_Name)) {
      s.conformance_methods.insert(std::string(iface->m_Name)
                                       .append("|")
                                       .append(tgt)
                                       .append("|")
                                       .append(args)
                                       .append("|")
                                       .append(req)
                                       .append("->")
                                       .append(val.first->m_LinkName));
    }
  }
  s.has_const_for = p.m_HasConstFor;
  if (p.m_NonRootBodyChecks) {
    for (const auto& r : p.m_NonRootBodyChecks->m_ConstForReqs) {
      if (belongs_pkg_mod(r.m_SiteModule)) {
        ++s.const_for_count;
      }
    }
    for (const auto& e : p.m_NonRootBodyChecks->m_GenericEdges) {
      (void)e;
      ++s.generic_edge_count;
    }
    for (const auto& r : p.m_NonRootBodyChecks->m_StaticAssertReqs) {
      if (belongs_pkg_mod(r.m_SiteModule)) {
        ++s.static_assert_count;
      }
    }
  }
  return s;
}

void assert_summary_eq(const SnapSummary& a, const SnapSummary& b) {
  require(a.layouts == b.layouts, "nominal_layouts mismatch");
  require(a.depths == b.depths, "nominal_depths mismatch");
  require(a.struct_traits == b.struct_traits, "struct_traits mismatch");
  require(a.enum_traits == b.enum_traits, "enum_traits mismatch");
  require(a.struct_fields == b.struct_fields, "struct_fields mismatch");
  require(a.enum_variants == b.enum_variants, "enum_variants mismatch");
  require(a.struct_iface_methods == b.struct_iface_methods,
          "struct_iface_methods mismatch");
  require(a.conformances == b.conformances, "conformances mismatch");
  require(a.conformance_homes == b.conformance_homes,
          "conformance_homes mismatch");
  require(a.conformance_conditions == b.conformance_conditions,
          "conformance_conditions mismatch");
  require(a.assoc_types == b.assoc_types, "assoc_types mismatch");
  require(a.assoc_consts == b.assoc_consts, "assoc_consts mismatch");
  require(a.conformance_methods == b.conformance_methods,
          "conformance_methods mismatch");
  require(a.struct_insts == b.struct_insts, "struct_insts mismatch");
  require(a.enum_insts == b.enum_insts, "enum_insts mismatch");
  require(a.closures == b.closures, "closures mismatch");
  require(a.results == b.results, "result_shapes mismatch");
  require(a.const_fns == b.const_fns, "const_fns mismatch");
  require(a.fn_sigs == b.fn_sigs, "fn_sigs mismatch");
  require(a.async_ops == b.async_ops, "async_ops mismatch");
  require(a.const_for_count == b.const_for_count, "const_for_count mismatch");
  require(a.static_assert_count == b.static_assert_count,
          "static_assert_count mismatch");
}

Program check_pkg(const fs::path& entry_path, const fs::path& root_dir,
                  const std::string& pkg_id, const TargetDescription& target,
                  std::unique_ptr<Source>& entry_storage) {
  const std::string text = read_bytes(entry_path);
  entry_storage = std::make_unique<Source>(
      Source{fs::weakly_canonical(entry_path).string(), text, {}});
  auto fail_parse = [&] {
    if (!entry_storage->m_Diagnostics.empty()) {
      const auto& d = entry_storage->m_Diagnostics[0];
      const auto [ln, col] = entry_storage->Position(d.m_Span.m_Start);
      require(false, "parse diag at " + std::to_string(ln) + ":" +
                         std::to_string(col) + ": " + d.m_Message);
    }
    require(false, "parse failed without diagnostic");
  };
  auto fail_stopped = [&](const Program& p) {
    for (const auto& u : p.m_Units) {
      if (!u->m_Source->m_Diagnostics.empty()) {
        require(false, "stopped diag in " + u->m_Module.m_Name + ": " +
                           u->m_Source->m_Diagnostics[0].m_Message);
      }
    }
    require(false, "check stopped without diagnostic");
  };
  ClearThreadBail();
    std::vector<Token> tokens;
    Module mod;
    if (!TryLex(*entry_storage, tokens) ||
        !TryParse(*entry_storage, tokens, mod)) {
      fail_parse();
    }
    Program p =
        LoadProgram(*entry_storage, std::move(mod), root_dir, nullptr, target);
    if (HasThreadBail()) {
      ClearThreadBail();
      fail_parse();
    }
    for (auto& u : p.m_Units) {
      if (!u->m_ShippedStd) {
        u->m_PackageId = pkg_id;
      }
    }
      Check(p, true);
      if (HasThreadBail()) {
        ClearThreadBail();
        fail_stopped(p);
      }
      uint64_t work = 0;
      if (!TryCheckBorrows(p, work) || HasThreadBail()) {
        ClearThreadBail();
        fail_stopped(p);
      }
      AsyncTransform(p);
      if (HasThreadBail()) {
        ClearThreadBail();
        fail_stopped(p);
      }
    for (const auto& u : p.m_Units) {
      if (!u->m_Source->m_Diagnostics.empty()) {
        require(false, "diag in " + u->m_Module.m_Name + ": " +
                           u->m_Source->m_Diagnostics[0].m_Message);
      }
    }
    return p;
}

int run_suite(const fs::path& work) {
  fs::remove_all(work);
  const fs::path pkg_dir = fs::weakly_canonical(work) / "pkg_alpha";
  const fs::path cache_dir = work / "cache";
  fs::create_directories(pkg_dir);
  fs::create_directories(cache_dir);

  write_text(pkg_dir / "types.agni", R"(module types;
pub struct ErrTag { pub code: i32; }
pub const fn magic_seed(): i32 { return 7; }
pub interface Metric {
    type Output;
    const SCALE: i32;
    fn measure(self: &Self): Self.Output;
}
@layout::align(16)
pub struct Vec2 impl Copy { pub x: i32; pub y: i32; }
pub struct Boxed<T: Copy> impl Copy { pub val: T; }
pub struct Counter impl Metric { pub hits: i32; }
type Counter.Output = i32;
const Counter.SCALE: i32 = 3;
pub fn Counter.measure(self: &Self): Self.Output { return self.hits + 1; }
Boxed<T: Metric> impl Metric;
type Boxed.Output = i32;
const Boxed.SCALE: i32 = 1;
pub fn Boxed.measure(self: &Self): Self.Output { return 1; }
pub struct Holder<T: Metric> impl Metric { pub inner: T; }
type Holder.Output = T.Output;
const Holder.SCALE: i32 = 2;
pub fn Holder.measure(self: &Self): Self.Output { return self.inner.measure(); }
pub enum Choice<T: Copy> impl Copy { Empty, Some { pub val: T }, Pair { pub a: i32, pub b: i32 }, }
)");

  write_text(pkg_dir / "lib.agni", R"(module lib;
import types;
import std::task;

pub fn check_const_for<T: types::Metric>(item: &T): i32 {
    static_assert(types::magic_seed() == 7, "seed check");
    return T.SCALE;
}
pub fn use_result(v: i32): i32 fails types::ErrTag {
    if (v < 0) { return err(types::ErrTag { code: v }); }
    return ok(v + 5);
}
pub fn run_closure(delta: i32): i32 {
    let f = fn(x: i32): i32 => x + delta;
    return f(10);
}
pub async fn step_async(x: i32): i32 {
    return x + types::magic_seed();
}
pub fn main(): i32 {
    let c = types::Counter { hits: 4 };
    let bc = types::Holder<types::Counter> { inner: types::Counter { hits: 5 } };
    let b = types::Boxed<types::Vec2> { val: types::Vec2 { x: 1, y: 2 } };
    let ch = types::Choice<i32>.Some { val: 9 };
    var r: i32 = 0;
    match (use_result(3)) {
        ok(n) => { r = n; }
        err(_) => { r = 0; }
    }
    let t = (b.val.x, 42);
    let m = check_const_for(&c) + bc.measure();
    let a = task::block_on(step_async(2));
    discard ch;
    return r + run_closure(3) + t.0 + m + a;
}
)");

  const fs::path pkg_canon = fs::canonical(pkg_dir);
  const TargetDescription target = host_target();
  const Digest secret = HashBytes("l4-9-pkg-snapshot-test-secret");
  const std::string pkg_id = "pkg_alpha";

  std::unique_ptr<Source> fresh_entry;
  Program fresh =
      check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, fresh_entry);
  const SnapSummary expected = extract_package_summary(fresh, pkg_id);
  require(expected.layouts.contains("types.Vec2") &&
              expected.layouts.at("types.Vec2").second >= 16,
          "expected aligned layout in fresh summary");
  require(!expected.conformances.empty() && !expected.assoc_types.empty() &&
              !expected.assoc_consts.empty() && !expected.closures.empty() &&
              !expected.results.empty() && !expected.async_ops.empty() &&
              !expected.const_fns.empty(),
          "expected rich package tables in fresh check");

  const SplitSurfaceHash up_base = ComputeSplitSurfaceHash(
      "up decl", "up layout", "up borrow", "up inline");
  const Digest up_key = HashBytes("upstream-pkg-key");
  const uint8_t consumed_dl = SurfaceFacetMask(SurfaceFacet::Decl) |
                              SurfaceFacetMask(SurfaceFacet::Layout);
  const std::vector<PackageSnapshotDep> deps{
      {"upstream_dep", up_key, consumed_dl, false, up_base},
  };
  const SplitSurfaceHash pkg_surface = ComputeSplitSurfaceHash(
      "pkg decl", "pkg layout", "pkg borrow", "pkg inline");

  const Digest ctx =
      PackageSnapshotContextDigest("l4-9-ctx-v1", pkg_id, pkg_canon, deps);

  // L4.4 Early Cutoff vs Invalidation on package context_digest:
  {
    const auto unconsumed_edit = ComputeSplitSurfaceHash(
        "up decl", "up layout", "up borrow NEW", "up inline NEW");
    const std::vector<PackageSnapshotDep> deps_unconsumed{
        {"upstream_dep", up_key, consumed_dl, false, unconsumed_edit},
    };
    require(DigestEqual(
                ctx, PackageSnapshotContextDigest("l4-9-ctx-v1", pkg_id,
                                                  pkg_canon, deps_unconsumed)),
            "unconsumed upstream facets must preserve package snapshot "
            "context_digest");

    for (const auto& [label, edited_surf, rep_bit] :
         std::vector<std::tuple<std::string, SplitSurfaceHash, bool>>{
             {"decl",
              ComputeSplitSurfaceHash("up decl V2", "up layout", "up borrow",
                                         "up inline"),
              false},
             {"layout",
              ComputeSplitSurfaceHash("up decl", "up layout V2", "up borrow",
                                         "up inline"),
              false},
             {"replace_bit", up_base, true},
         }) {
      const std::vector<PackageSnapshotDep> deps_bad{
          {"upstream_dep", up_key, consumed_dl, rep_bit, edited_surf},
      };
      require(
          !DigestEqual(ctx, PackageSnapshotContextDigest("l4-9-ctx-v1", pkg_id,
                                                         pkg_canon, deps_bad)),
          "consumed upstream edit must invalidate context_digest: " + label);
    }
  }

  // The fresh graph contains only this package and shipped std. A cache hit
  // must charge the package once, without charging its imported std again.
  const size_t package_positions =
      fresh.m_AliasResultPositions - fresh.m_StdResultPositions;
  require(package_positions != 0 && fresh.m_StdResultPositions != 0,
          "expected nonzero package and std result budgets");
  const auto bytes = SerializePackageSnapshot(secret, ctx, pkg_id, pkg_canon,
                                              pkg_surface, deps, fresh);
  require(bytes.has_value(), "serialize_package_snapshot failed");
  require(WritePackageSnapshot(cache_dir, "pkg_alpha.cxpkgmod", *bytes),
          "write_package_snapshot failed");
  const fs::path snap_path = cache_dir / "pkg_alpha.cxpkgmod";

  // Parse & hydrate into a Program that already holds the live shipped_std
  // units.
  const auto parsed = ReadPackageSnapshot(secret, pkg_id, ctx, snap_path);
  require(parsed.has_value(), "read_package_snapshot failed");
  require(parsed->m_PackageId == pkg_id &&
              parsed->m_PackageSurface == pkg_surface &&
              parsed->m_UpstreamDeps == deps,
          "PackageSnapshot metadata round-trip mismatch");

  for (const auto& index : parsed->m_Bundle.m_Units) {
    for (const auto& unit : fresh.m_Units) {
      if (unit->m_Module.m_Name == index.m_ModuleName) {
        require(index.m_RuntimePath == unit->m_RuntimePath,
                "snapshot lost runtime path");
      }
    }
  }
  {
    Program graph;
    graph.m_Units.push_back(std::make_unique<Unit>());
    graph.m_Units.push_back(std::make_unique<Unit>());
    graph.m_Units[0]->m_PackageId = pkg_id;
    graph.m_Units[1]->m_PackageId = "upstream_dep";
    graph.m_Units[0]->m_Imports["dep"] = 1;
    require(!ComputePackageSnapshotDeps(graph, pkg_id, {}, {}),
            "an untracked import must prevent snapshot publication");
    const auto edges = ComputePackageSnapshotDeps(
        graph, pkg_id, {{"upstream_dep", {up_base, false}}},
        {{"upstream_dep", up_key}});
    require(edges && edges->size() == 1 &&
                edges->front().m_PackageId == "upstream_dep",
            "expected the tracked upstream surface");
  }

  // A package can retain generic identities containing byte offsets in std.
  // Exercise a source-only edit in a private mirror, including a same-size
  // edit and a second package still expecting the old version of this file.
  require(!parsed->m_StdInputs.empty(),
          "missing std dependencies of package snapshot");
  {
    const fs::path mirror = work / "std-mirror";
    PackageSnapshot original;
    for (const auto& unit : fresh.m_Units) {
      if (!unit->m_ShippedStd || !unit->m_Source || unit->m_Source->m_Text.empty()) {
        continue;
      }
      const auto path = fs::path(unit->m_Source->m_Path).generic_string();
      const auto found = std::find_if(
          parsed->m_StdInputs.begin(), parsed->m_StdInputs.end(),
          [&](const auto& f) { return path.ends_with("/" + f.m_RelPath); });
      require(found != parsed->m_StdInputs.end(),
              "std input not recorded: " + path);
      if (!original.m_StdInputs.empty()) {
        continue;
      }
      original.m_StdInputs.push_back(*found);
      const fs::path input = mirror / found->m_RelPath;
      fs::create_directories(input.parent_path());
      write_text(input, unit->m_Source->m_Text);
      const auto now = StdSnapshotNowNs();
      std::unordered_map<std::string, Digest> checked;
      require(PackageInputsFresh(original, mirror, pkg_canon, now, checked),
              "identical mirrored std source rejected");
      require(checked.size() == 1, "std input verification not memoized");
      PackageSnapshot other;
      other.m_StdInputs = original.m_StdInputs;
      other.m_StdInputs.front().m_SourceBlake3[0] ^= 1;
      require(!PackageInputsFresh(other, mirror, pkg_canon, now, checked),
              "conflicting recorded digest accepted on a shared std input");
      auto changed = std::string(unit->m_Source->m_Text);
      changed.front() = changed.front() == ' ' ? '/' : ' ';
      write_text(input, changed);
      checked.clear();
      require(!PackageInputsFresh(original, mirror, pkg_canon, now, checked),
              "package accepted after same-length std edit");
      write_text(input, "// shifted type identity\n" + changed);
      require(!PackageInputsFresh(original, mirror, pkg_canon, now, checked),
              "package accepted after std source offsets changed");
    }
    require(!original.m_StdInputs.empty(), "expected a nonempty std source");
  }

  auto make_base_std_prog = [&]() {
    Program p;
    for (const auto& u : fresh.m_Units) {
      if (!u->m_ShippedStd) {
        continue;
      }
      auto copy = std::make_unique<Unit>();
      copy->m_Storage = std::make_unique<Source>(*u->m_Source);
      copy->m_Source = copy->m_Storage.get();
      copy->m_PackageId = u->m_PackageId;
      copy->m_RuntimePath = u->m_RuntimePath;
      copy->m_ShippedStd = true;
      // Re-lex/parse not needed for metadata-only unit entries that `fresh` has
      // checked; share read-only module names/structures for live external refs
      // in Program.
      auto arena = EnsureArena(copy->m_Module);
      (void)arena;
      p.m_Units.push_back(std::move(copy));
    }
    return p;
  };
  (void)make_base_std_prog;

  // Standalone hydrate with live std units cloned via empty+std load:
  {
    auto std_only_src = std::make_unique<Source>(Source{
        (work / "stub.agni").string(),
        "module stub;\nimport std::task;\nfn main(): i32 { return 0; }\n",
        {}});
    write_text(work / "stub.agni", std_only_src->m_Text);
    std::vector<Token> toks;
    Module m;
    require(TryLex(*std_only_src, toks) && TryParse(*std_only_src, toks, m),
            "stub parse failed");
    ClearThreadBail();
    Program base =
        LoadProgram(*std_only_src, std::move(m), work, nullptr, target);
    require(!HasThreadBail(), "stub load bailed");
    Check(base, true);
    require(!HasThreadBail(), "stub check bailed");
    uint64_t bw = 0;
    require(TryCheckBorrows(base, bw) && !HasThreadBail(),
            "stub borrow check failed");
    AsyncTransform(base);
    require(!HasThreadBail(), "stub async_transform bailed");

    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>
        live_up_ok{
            {"upstream_dep",
             {ComputeSplitSurfaceHash("up decl", "up layout", "up borrow V9",
                                         "up inline V9"),
              false}},
    };
    const int64_t future_ns =
        StdSnapshotNowNs() + 10LL * 1000LL * 1000LL * 1000LL;
    const size_t prior_positions = base.m_AliasResultPositions;
    const size_t prior_std = base.m_StdResultPositions;
    require(HydratePackageSnapshotUnits(*parsed, pkg_canon, base, live_up_ok,
                                        true, future_ns),
            "hydrate_package_snapshot_units failed on valid unconsumed "
            "upstream change");

    require(base.m_StdResultPositions == prior_std,
            "hydrating a package charged its results to the std snapshot");
    require(base.m_AliasResultPositions == prior_positions + package_positions,
            "hydrating a package changed the total result budget");
    const SnapSummary actual = extract_package_summary(base, pkg_id);
    assert_summary_eq(expected, actual);

    // Consumed upstream facet or replace_bit change -> surface_deps reject
    // cleanly!
    for (const auto& [label, bad_surf, bad_rep] :
         std::vector<std::tuple<std::string, SplitSurfaceHash, bool>>{
             {"decl",
              ComputeSplitSurfaceHash("up decl V2", "up layout", "up borrow",
                                         "up inline"),
              false},
             {"layout",
              ComputeSplitSurfaceHash("up decl", "up layout V2", "up borrow",
                                         "up inline"),
              false},
             {"replace_bit", up_base, true},
         }) {
      Program bad_p;
      const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>
          live_bad{
              {"upstream_dep", {bad_surf, bad_rep}},
      };
      require(!HydratePackageSnapshotUnits(*parsed, pkg_canon, bad_p, live_bad,
                                           true, future_ns),
              "consumed upstream edit must reject hydration: " + label);
      require(bad_p.m_Units.empty() && !bad_p.m_HasSnapshotHydrated,
              "rejected hydration must leave Program clean: " + label);
    }
  }

  // Security & binary corruption checks on ParsePackageSnapshot /
  // ReadPackageSnapshot:
  require(!ParsePackageSnapshot(HashBytes("wrong-secret"), pkg_id, ctx, *bytes)
               .has_value(),
          "wrong secret accepted");
  require(!ParsePackageSnapshot(secret, "pkg_beta", ctx, *bytes).has_value(),
          "wrong package_id accepted");
  require(!ParsePackageSnapshot(secret, pkg_id, HashBytes("wrong-ctx"), *bytes)
               .has_value(),
          "wrong context accepted");
  require(!ParsePackageSnapshot(secret, pkg_id, ctx, *bytes + "X").has_value(),
          "trailing byte accepted");
  require(!ParsePackageSnapshot(secret, pkg_id, ctx, *bytes, bytes->size() - 1)
               .has_value(),
          "oversize max_bytes accepted");
  {
    auto bad_magic = *bytes;
    std::memcpy(bad_magic.data(), k_StdSnapshotMagic, sizeof(k_StdSnapshotMagic));
    require(!ParsePackageSnapshot(secret, pkg_id, ctx, bad_magic).has_value(),
            "std_snapshot magic accepted as package snapshot");
  }
  for (size_t i = 0; i < bytes->size();
       i += std::max<size_t>(1, bytes->size() / 64)) {
    auto flipped = *bytes;
    flipped[i] ^= 0x01;
    require(!ParsePackageSnapshot(secret, pkg_id, ctx, flipped).has_value(),
            "bit flip accepted at offset " + std::to_string(i));
  }
  for (size_t cut = 0; cut < bytes->size();
       cut += std::max<size_t>(1, bytes->size() / 32)) {
    require(!ParsePackageSnapshot(secret, pkg_id, ctx, bytes->substr(0, cut))
                 .has_value(),
            "truncated snapshot accepted at " + std::to_string(cut));
  }

  // Freshness check: editing a source file on disk inside package_root must
  // reject cleanly.
  {
    const std::string orig_types = read_bytes(pkg_canon / "types.agni");
    write_text(pkg_canon / "types.agni", orig_types + "\n// modified\n");
    Program stale_p;
    require(!HydratePackageSnapshotUnits(*parsed, pkg_canon, stale_p, {}, false,
                                         StdSnapshotNowNs()),
            "on-disk edit must reject stale package snapshot");
    require(stale_p.m_Units.empty() && !stale_p.m_HasSnapshotHydrated,
            "stale rejection must roll back cleanly");
    write_text(pkg_canon / "types.agni", orig_types);
  }

  // Strict completeness checks: corrupting/removing ANY hydrated field rejects
  // atomically!
  auto build_hydrated_candidate = [&](Program& p, const PackageSnapshot& snap) {
    auto stub_src = std::make_unique<Source>(Source{
        (work / "stub2.agni").string(),
        "module stub2;\nimport std::task;\nfn main(): i32 { return 0; }\n",
        {}});
    write_text(work / "stub2.agni", stub_src->m_Text);
    std::vector<Token> toks;
    Module m;
    require(TryLex(*stub_src, toks) && TryParse(*stub_src, toks, m),
            "stub2 parse failed");
    ClearThreadBail();
    p = LoadProgram(*stub_src, std::move(m), work, nullptr, target);
    require(!HasThreadBail(), "stub2 load bailed");
    Check(p, true);
    require(!HasThreadBail(), "stub2 check bailed");
    uint64_t bw = 0;
    require(TryCheckBorrows(p, bw) && !HasThreadBail(),
            "stub2 borrow check failed");
    AsyncTransform(p);
    require(!HasThreadBail(), "stub2 async_transform bailed");

    auto hydration = std::make_shared<StdSnapshotHydration>();
    const size_t base = p.m_Units.size();
    hydration->m_UnitFixups.resize(base + snap.m_Bundle.m_Units.size());
    StringUnorderedMap<size_t> by_mod;
    for (size_t si = 0; si < snap.m_Bundle.m_Units.size(); ++si) {
      auto unit = std::make_unique<Unit>();
      unit->m_Storage = std::make_unique<Source>();
      unit->m_Source = unit->m_Storage.get();
      unit->m_PackageId = pkg_id;
      unit->m_ShippedStd = false;
      unit->m_SnapshotHydrated = true;
      StdSnapshotUnitFixups fx;
      require(snap.m_Bundle.DecodeUnit(
                  si, pkg_canon / snap.m_Bundle.m_Units[si].m_RelPath, *unit->m_Source,
                  unit->m_Module, unit->m_InactiveSpans, fx),
              "decode_unit failed in completeness test");
      const size_t idx = p.m_Units.size();
      by_mod[unit->m_Module.m_Name] = idx;
      hydration->m_UnitFixups[idx] = std::move(fx);
      p.m_Units.push_back(std::move(unit));
    }
    for (size_t si = 0; si < snap.m_Bundle.m_Units.size(); ++si) {
      const size_t idx = base + si;
      for (const auto& d : snap.m_Bundle.m_Units[si].m_DepModules) {
        p.m_Units[idx]->m_Imports[d] = by_mod.at(d);
      }
      p.m_Order.push_back(idx);
    }
    // Topological order: types before lib
    if (by_mod.contains("types") && by_mod.contains("lib")) {
      p.m_Order[p.m_Order.size() - 2] = by_mod.at("types");
      p.m_Order[p.m_Order.size() - 1] = by_mod.at("lib");
    }
    p.m_SnapshotHydration = std::move(hydration);
  };

  // Case A: Missing unit_fixups -> atomic rollback
  {
    Program p;
    build_hydrated_candidate(p, *parsed);
    p.m_SnapshotHydration->m_UnitFixups.back().reset();
    require(HydratePackageSnapshotProgram(p, *parsed) == 0,
            "missing fixups must reject hydration");
    for (const auto& u : p.m_Units) {
      if (!u->m_ShippedStd && u->m_PackageId == pkg_id) {
        require(!u->m_SnapshotHydrated,
                "atomic rollback failed on missing fixup");
      }
    }
  }

  // Case B: Unhydrated intra-package dependency -> atomic rollback
  {
    Program p;
    build_hydrated_candidate(p, *parsed);
    for (auto& u : p.m_Units) {
      if (u->m_Module.m_Name == "types") {
        u->m_SnapshotHydrated = false;
      }
    }
    require(HydratePackageSnapshotProgram(p, *parsed) == 0,
            "unhydrated dep must reject hydration");
    for (const auto& u : p.m_Units) {
      if (!u->m_ShippedStd && u->m_PackageId == pkg_id) {
        require(!u->m_SnapshotHydrated,
                "atomic rollback failed on unhydrated dep");
      }
    }
  }

  // Case C: Missing async_fn op fixup -> atomic rollback
  {
    Program p;
    build_hydrated_candidate(p, *parsed);
    bool cleared = false;
    for (auto& fx : p.m_SnapshotHydration->m_UnitFixups) {
      if (fx && !fx->m_AsyncFns.empty()) {
        fx->m_AsyncFns[0].m_Op.m_EnvName = "nonexistent$op";
        cleared = true;
      }
    }
    require(cleared, "expected async_fn fixup in test pkg");
    require(HydratePackageSnapshotProgram(p, *parsed) == 0,
            "corrupted async op must reject hydration");
  }

  // Case D: Corrupted/truncated ProgramTablesBlob (re-MAC'd in-memory) ->
  // rejects missing nominal_layouts, align=0, nominal_depths, orphaned
  // associated_types without conformance.
  {
    PackageSnapshot empty_tables = *parsed;
    const std::string& raw = empty_tables.m_Bundle.m_RawBytes;
    const size_t cut = empty_tables.m_Bundle.m_ProgOffset;
    // Truncate program tables blob in raw_bytes
    empty_tables.m_Bundle.m_ProgSize = 4;
    Program p;
    build_hydrated_candidate(p, empty_tables);
    require(HydratePackageSnapshotProgram(p, empty_tables) == 0,
            "truncated prog_tables must reject hydration");
    (void)raw;
    (void)cut;
  }

  // Case E: Missing nominal_layouts / nominal_depths / conformance backing
  // associated_types when pre-forged cleanly (serialize stripped fresh program
  // missing those Program tables):
  {
    std::unique_ptr<Source> e2;
    Program stripped =
        check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, e2);
    // Strip Vec2 layout and re-serialize:
    stripped.m_NominalLayouts->erase("types.Vec2");
    const auto bytes_no_lay = SerializePackageSnapshot(
        secret, ctx, pkg_id, pkg_canon, pkg_surface, deps, stripped);
    require(bytes_no_lay.has_value(), "stripped ser failed");
    const auto snap_no_lay =
        ParsePackageSnapshot(secret, pkg_id, ctx, *bytes_no_lay);
    require(snap_no_lay.has_value(), "stripped parse failed");
    Program p_no_lay;
    require(
        !HydratePackageSnapshotUnits(*snap_no_lay, pkg_canon, p_no_lay, {},
                                     false, StdSnapshotNowNs() + 10000000000LL),
        "snapshot missing nominal_layout MUST fail completeness check");

    std::unique_ptr<Source> e3;
    Program stripped_depth =
        check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, e3);
    stripped_depth.m_NominalDepths->erase("types.Vec2");
    const auto bytes_no_dep = SerializePackageSnapshot(
        secret, ctx, pkg_id, pkg_canon, pkg_surface, deps, stripped_depth);
    const auto snap_no_dep =
        ParsePackageSnapshot(secret, pkg_id, ctx, *bytes_no_dep);
    Program p_no_dep;
    require(
        !HydratePackageSnapshotUnits(*snap_no_dep, pkg_canon, p_no_dep, {},
                                     false, StdSnapshotNowNs() + 10000000000LL),
        "snapshot missing nominal_depth MUST fail completeness check");

    std::unique_ptr<Source> e4;
    Program stripped_conf =
        check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, e4);
    stripped_conf.m_Conformances.clear();
    const auto bytes_no_conf = SerializePackageSnapshot(
        secret, ctx, pkg_id, pkg_canon, pkg_surface, deps, stripped_conf);
    const auto snap_no_conf =
        ParsePackageSnapshot(secret, pkg_id, ctx, *bytes_no_conf);
    Program p_no_conf;
    require(
        !HydratePackageSnapshotUnits(*snap_no_conf, pkg_canon, p_no_conf, {},
                                     false, StdSnapshotNowNs() + 10000000000LL),
        "snapshot missing conformance backing associated_types/homes MUST "
        "fail completeness");

    std::unique_ptr<Source> e5;
    Program zero_align =
        check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, e5);
    (*zero_align.m_NominalLayouts)["types.Vec2"] = StorageLayout{8, 0};
    const auto bytes_zero_align = SerializePackageSnapshot(
        secret, ctx, pkg_id, pkg_canon, pkg_surface, deps, zero_align);
    const auto snap_zero_align =
        ParsePackageSnapshot(secret, pkg_id, ctx, *bytes_zero_align);
    Program p_zero_align;
    require(!HydratePackageSnapshotUnits(*snap_zero_align, pkg_canon,
                                         p_zero_align, {}, false,
                                         StdSnapshotNowNs() + 10000000000LL),
            "snapshot with align=0 nominal_layout MUST fail completeness");

    // Regression #1: Multi-package hydration preserves and merges prior
    // snapshot_hydration->export_routes.
    auto make_checked_stub = [&]() {
      auto stub_src = std::make_unique<Source>(Source{
          (work / "stub2.agni").string(),
          "module stub2;\nimport std::task;\nfn main(): i32 { return 0; }\n",
          {}});
      write_text(work / "stub2.agni", stub_src->m_Text);
      std::vector<Token> toks;
      Module m;
      require(TryLex(*stub_src, toks) && TryParse(*stub_src, toks, m),
              "stub2 parse failed");
      ClearThreadBail();
      Program p = LoadProgram(*stub_src, std::move(m), work, nullptr, target);
      require(!HasThreadBail(), "stub2 load bailed");
      Check(p, true);
      require(!HasThreadBail(), "stub2 check bailed");
      uint64_t bw = 0;
      require(TryCheckBorrows(p, bw) && !HasThreadBail(),
              "stub2 borrow check failed");
      AsyncTransform(p);
      require(!HasThreadBail(), "stub2 async_transform bailed");
      return p;
    };

    const ModuleExportRoute prior_route{"prior.pkg",
                                        "PriorSym",
                                        "prior.target",
                                        "PriorTargetSym",
                                        {{"prior.hop", "HopSym"}}};
    {
      Program multi_p = make_checked_stub();
      multi_p.m_SnapshotHydration = std::make_shared<StdSnapshotHydration>();
      multi_p.m_SnapshotHydration->m_ExportRoutes.push_back(prior_route);

      PackageSnapshot pkg_with_route = *parsed;
      pkg_with_route.m_Bundle.m_ExportRoutes.push_back(ModuleExportRoute{
          "types", "PkgExport", "types", "Vec2", {{"types", "Alias"}}});
      require(HydratePackageSnapshotUnits(pkg_with_route, pkg_canon, multi_p,
                                          {}, false,
                                          StdSnapshotNowNs() + 10000000000LL),
              "multi-package hydration must succeed with pre-existing "
              "snapshot_hydration");
      require(multi_p.m_SnapshotHydration != nullptr,
              "snapshot_hydration missing after hydrate");
      bool saw_prior = false;
      bool saw_pkg = false;
      for (const auto& r : multi_p.m_SnapshotHydration->m_ExportRoutes) {
        if (r.m_FromModule == "prior.pkg" && r.m_SymbolName == "PriorSym") {
          saw_prior = true;
        }
        if (r.m_FromModule == "types" && r.m_SymbolName == "PkgExport") {
          saw_pkg = true;
        }
      }
      require(saw_prior && saw_pkg,
              "multi-package hydration must preserve prior export_routes and "
              "merge new routes");
    }

    // Regression #2: Failed hydration rolls back ALL mutated Program tables and
    // prior export_routes without leaving dangling pointers in any Program
    // map/set.
    {
      Program rb_p = make_checked_stub();
      rb_p.m_SnapshotHydration = std::make_shared<StdSnapshotHydration>();
      rb_p.m_SnapshotHydration->m_ExportRoutes.push_back(prior_route);

      const size_t orig_units = rb_p.m_Units.size();
      const auto orig_order = rb_p.m_Order;
      const size_t orig_structures =
          rb_p.m_Structures ? rb_p.m_Structures->size() : 0;
      const size_t orig_enums =
          rb_p.m_Enumerations ? rb_p.m_Enumerations->size() : 0;
      const size_t orig_layouts =
          rb_p.m_NominalLayouts ? rb_p.m_NominalLayouts->size() : 0;
      const size_t orig_depths =
          rb_p.m_NominalDepths ? rb_p.m_NominalDepths->size() : 0;
      const size_t orig_confs = rb_p.m_Conformances.size();
      const size_t orig_assoc_types = rb_p.m_AssociatedTypes.size();
      const size_t orig_assoc_consts = rb_p.m_AssociatedConsts.size();
      const size_t orig_conf_homes = rb_p.m_ConformanceHomes.size();
      const size_t orig_conf_methods = rb_p.m_ConformanceMethods.size();
      const size_t orig_closures = rb_p.m_ClosureEnvironments.size();
      const size_t orig_s_insts = rb_p.m_StructureInstances.size();
      const size_t orig_e_insts = rb_p.m_EnumerationInstances.size();
      const size_t orig_tuples = rb_p.m_TupleStructures.size();
      const size_t orig_results = rb_p.m_ResultShapes.size();
      const size_t orig_polls = rb_p.m_AsyncPolls.size();
      const size_t orig_const_fns = rb_p.m_ConstFunctions.size();

      // Completeness check fails inside HydratePackageSnapshotProgram AFTER
      // mutating Program tables.
      require(!HydratePackageSnapshotUnits(*snap_no_conf, pkg_canon, rb_p, {},
                                           false,
                                           StdSnapshotNowNs() + 10000000000LL),
              "snap_no_conf must fail hydration against populated Program");

      require(rb_p.m_Units.size() == orig_units, "rollback left stale units");
      require(rb_p.m_Order == orig_order, "rollback left stale order");
      require(
          (rb_p.m_Structures ? rb_p.m_Structures->size() : 0) == orig_structures,
          "rollback leaked structures");
      require((rb_p.m_Enumerations ? rb_p.m_Enumerations->size() : 0) == orig_enums,
              "rollback leaked enumerations");
      require((rb_p.m_NominalLayouts ? rb_p.m_NominalLayouts->size() : 0) ==
                  orig_layouts,
              "rollback leaked nominal_layouts");
      require((rb_p.m_NominalDepths ? rb_p.m_NominalDepths->size() : 0) ==
                  orig_depths,
              "rollback leaked nominal_depths");
      require(rb_p.m_Conformances.size() == orig_confs,
              "rollback leaked conformances");
      require(rb_p.m_AssociatedTypes.size() == orig_assoc_types,
              "rollback leaked associated_types");
      require(rb_p.m_AssociatedConsts.size() == orig_assoc_consts,
              "rollback leaked associated_consts");
      require(rb_p.m_ConformanceHomes.size() == orig_conf_homes,
              "rollback leaked conformance_homes");
      require(rb_p.m_ConformanceMethods.size() == orig_conf_methods,
              "rollback leaked conformance_methods");
      require(rb_p.m_ClosureEnvironments.size() == orig_closures,
              "rollback leaked closure_environments");
      require(rb_p.m_StructureInstances.size() == orig_s_insts,
              "rollback leaked structure_instances");
      require(rb_p.m_EnumerationInstances.size() == orig_e_insts,
              "rollback leaked enumeration_instances");
      require(rb_p.m_TupleStructures.size() == orig_tuples,
              "rollback leaked tuple_structures");
      require(rb_p.m_ResultShapes.size() == orig_results,
              "rollback leaked result_shapes");
      require(rb_p.m_AsyncPolls.size() == orig_polls,
              "rollback leaked async_polls");
      require(rb_p.m_ConstFunctions.size() == orig_const_fns,
              "rollback leaked const_functions");
      require(rb_p.m_SnapshotHydration != nullptr &&
                  rb_p.m_SnapshotHydration->m_ExportRoutes.size() == 1 &&
                  rb_p.m_SnapshotHydration->m_ExportRoutes[0].m_SymbolName ==
                      "PriorSym",
              "rollback clobbered prior export_routes");

      // Collect all live pointers owned by surviving units/instances and verify
      // no table points outside.
      std::unordered_set<const void*> live_ptrs;
      for (const auto& u : rb_p.m_Units) {
        if (!u) {
          continue;
        }
        for (const auto& st : u->m_Module.m_Structures) {
          live_ptrs.insert(&st);
        }
        for (const auto& en : u->m_Module.m_Enumerations) {
          live_ptrs.insert(&en);
        }
        for (const auto& fn : u->m_Module.m_Functions) {
          live_ptrs.insert(&fn);
        }
        for (const auto& sm : u->m_Module.m_SynthesizedMethods) {
          if (sm) {
            live_ptrs.insert(sm.get());
          }
        }
        for (const auto& iface : u->m_Module.m_Interfaces) {
          live_ptrs.insert(&iface);
        }
      }
      for (const auto& c : rb_p.m_ClosureEnvironments) {
        if (c) {
          live_ptrs.insert(c.get());
        }
      }
      for (const auto& si : rb_p.m_StructureInstances) {
        if (si) {
          live_ptrs.insert(si.get());
        }
      }
      for (const auto& ei : rb_p.m_EnumerationInstances) {
        if (ei) {
          live_ptrs.insert(ei.get());
        }
      }
      for (const auto& ts : rb_p.m_TupleStructures) {
        if (ts) {
          live_ptrs.insert(ts.get());
        }
      }
      for (const auto& rs : rb_p.m_ResultShapes) {
        if (rs) {
          live_ptrs.insert(rs.get());
        }
      }
      for (const auto& ap : rb_p.m_AsyncPolls) {
        if (ap) {
          live_ptrs.insert(ap.get());
        }
      }
      if (rb_p.m_Structures) {
        for (const auto& [k, st] : *rb_p.m_Structures) {
          (void)k;
          require(live_ptrs.contains(st),
                  "dangling Struct* in Program::structures after rollback");
        }
      }
      if (rb_p.m_Enumerations) {
        for (const auto& [k, en] : *rb_p.m_Enumerations) {
          (void)k;
          require(live_ptrs.contains(en),
                  "dangling Enum* in Program::enumerations after rollback");
        }
      }
      for (const auto& [k, fn] : rb_p.m_ConstFunctions) {
        (void)k;
        require(
            live_ptrs.contains(fn),
            "dangling Function* in Program::const_functions after rollback");
      }
      for (const auto& [iface, tgt] : rb_p.m_Conformances) {
        (void)tgt;
        require(live_ptrs.contains(iface),
                "dangling Interface* in Program::conformances after rollback");
      }
      for (const auto& [key, val] : rb_p.m_ConformanceMethods) {
        const auto& [iface, tgt, args_s, req] = key;
        (void)tgt;
        (void)args_s;
        (void)req;
        require(
            live_ptrs.contains(iface) &&
                (!val.first || live_ptrs.contains(val.first)),
            "dangling pointer in Program::conformance_methods after rollback");
      }

      // Confirm rolled-back Program still hydrates cleanly with a valid package
      // snapshot.
      require(HydratePackageSnapshotUnits(*parsed, pkg_canon, rb_p, {}, false,
                                          StdSnapshotNowNs() + 10000000000LL),
              "valid package hydration after prior rollback must succeed");
    }

    // Regression #3: Reject .. / absolute / backslash / empty-segment rel_path
    // before joining package_root.
    write_text(work / "escape.agni", "module escape;\n");
    for (const std::string& bad_rel :
         {"../escape.agni", "/abs/types.agni", "C:/abs/types.agni",
          "sub\\types.agni", "a//types.agni", "./types.agni"}) {
      PackageSnapshot bad_rel_snap = *parsed;
      require(!bad_rel_snap.m_Bundle.m_Units.empty(),
              "expected units in parsed snapshot");
      bad_rel_snap.m_Bundle.m_Units[0].m_RelPath = bad_rel;
      Program p_bad_rel;
      require(!HydratePackageSnapshotUnits(bad_rel_snap, pkg_canon, p_bad_rel,
                                           {}, false,
                                           StdSnapshotNowNs() + 10000000000LL),
              "unsafe rel_path must reject hydration: " + bad_rel);
      require(p_bad_rel.m_Units.empty() && !p_bad_rel.m_HasSnapshotHydrated,
              "unsafe rel_path rejection must leave Program clean: " + bad_rel);
    }
  }

  // Junction/symlink test target path written for caller-side link check.
  write_text(cache_dir / "link_meta.txt", ToHex(ctx) + "\n");

  std::printf(
      "ok l4_9_pkg_snapshot (parity=full, strict_completeness=pass, "
      "split_cutoff=pass)\n");
  return 0;
}

int run_refuse_link(const fs::path& linked_dir, const fs::path& real_snap_path,
                    const fs::path& pkg_canon) {
  const Digest secret = HashBytes("l4-9-pkg-snapshot-test-secret");
  const std::string pkg_id = "pkg_alpha";
  const SplitSurfaceHash up_base = ComputeSplitSurfaceHash(
      "up decl", "up layout", "up borrow", "up inline");
  const Digest up_key = HashBytes("upstream-pkg-key");
  const uint8_t consumed_dl = SurfaceFacetMask(SurfaceFacet::Decl) |
                              SurfaceFacetMask(SurfaceFacet::Layout);
  const std::vector<PackageSnapshotDep> deps{
      {"upstream_dep", up_key, consumed_dl, false, up_base},
  };
  const Digest ctx =
      PackageSnapshotContextDigest("l4-9-ctx-v1", pkg_id, pkg_canon, deps);
  const auto valid = ReadPackageSnapshot(secret, pkg_id, ctx, real_snap_path);
  require(valid.has_value(),
          "real pkg snapshot should read before symlink check");
  require(!ReadPackageSnapshot(secret, pkg_id, ctx,
                               linked_dir / real_snap_path.filename())
               .has_value(),
          "read_package_snapshot MUST refuse junction/symlink path");
  bool write_ok = WritePackageSnapshot(linked_dir, "victim.cxpkgmod", "bad");
  require(!write_ok,
          "write_package_snapshot MUST refuse junction/symlink directory");
  std::printf("ok l4_9_symlink_refusal\n");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::string_view(argv[1]) == "--refuse-link") {
      return run_refuse_link(
          fs::path(argv[2]), fs::path(argv[3]),
          fs::path(argv[3]).parent_path().parent_path() / "pkg_alpha");
    }
    require(argc == 2, "usage: pkg_snapshot_probe <work_dir>");
    return Agni::run_on_frontend_stack(
        [&] { return run_suite(fs::path(argv[1])); });
}
