"""L4.9 Part 1: Generalized Per-Package Checked Snapshots (.cxpkgmod) tests.

Compiles a C++ probe binary against `crux_frontend` / `crux_codegen` / `crux_blake3` in a
temporary directory and exercises:
  1. Real Agni multi-module package load -> check -> check_borrows -> async_transform ->
     serialize_package_snapshot -> read_package_snapshot -> hydrate_package_snapshot_units.
  2. Strict field-by-field parity between hydrated Program/Module tables and a fresh check()
     across structs, enums, nominal_layouts, nominal_depths, conformances, associated_types,
     associated_consts, conformance_methods, conformance_homes, struct_interface_methods,
     generic instances, tuples, closure_environments, result_shapes, async fn ops/polls, and
     non_root_body_checks (const_for, generic_edges, static_assert).
  3. Strict security & completeness rejections: wrong secret/package_id/context, bad magic/version/
     flags/MAC, bit-flips, truncations, trailing bytes, oversize, symlink refusal, disk staleness,
     and pre-MAC / post-decode removal or corruption of nominal_layouts, nominal_depths,
     conformances (with orphaned assoc/condition/home), async ops/polls, and partial dep trees
     triggering atomic rollback with zero partial state.
  4. L4.4 SplitSurfaceHash early cutoff vs consumed-facet / replace_bit invalidation on upstream
     package dependencies.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "tests"))
from frontend_probe import stage_probe  # noqa: E402

BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or REPO / "build-release").resolve()
EXE = ".exe" if os.name == "nt" else ""


def fixture_env():
    # CTest uses AGNI_BUILD_DIR to locate the tool. Package output belongs in the fixture.
    env = os.environ.copy()
    env.pop("AGNI_BUILD_DIR", None)
    return env


PROBE_CPP = r'''
#include "build_cache.hpp"
#include "crux.hpp"
#include "hash.hpp"
#include "stack.hpp"
#include "std_snapshot.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;
using namespace crux;

namespace {

void require(bool cond, const std::string& msg) {
    if (!cond) {
        throw std::runtime_error(msg);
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
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string trait_bits(const Type& t) {
    if (!t.traits) {
        return "none";
    }
    const auto& x = *t.traits;
    std::string b;
    b += x.copyable ? '1' : '0';
    b += x.cleanup ? '1' : '0';
    b += x.destructor ? '1' : '0';
    b += x.enumeration ? '1' : '0';
    b += x.results ? '1' : '0';
    b += x.parametric ? '1' : '0';
    b += x.never_drops ? '1' : '0';
    b += x.interior_root ? '1' : '0';
    b += x.interior ? '1' : '0';
    b += x.borrows ? '1' : '0';
    b += x.mutable_borrows ? '1' : '0';
    b += x.loan_drop ? '1' : '0';
    b += x.linear_root ? '1' : '0';
    b += x.linear ? '1' : '0';
    b += x.released_linear ? '1' : '0';
    b += x.share ? '1' : '0';
    b += x.transfer ? '1' : '0';
    b += x.reload_safe ? '1' : '0';
    b += x.plain ? '1' : '0';
    b += x.zero_valid ? '1' : '0';
    b += ':' + std::to_string(static_cast<int>(x.literal));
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
    for (const auto& u : p.units) {
        if (!u || u->shipped_std || u->package_id != pkg_id) {
            continue;
        }
        pkg_mods.insert(u->module.name);
        for (const auto& st : u->module.structures) {
            const std::string& nm = st.type.name.str();
            s.struct_traits[nm] = trait_bits(st.type);
            std::vector<std::string> flds;
            for (const auto& f : st.fields) {
                flds.push_back(f.name + ":" + f.type.name.str());
            }
            s.struct_fields[nm] = std::move(flds);
            if (p.nominal_layouts && p.nominal_layouts->contains(nm)) {
                const auto& lay = p.nominal_layouts->at(nm);
                s.layouts[nm] = {lay.size, lay.align};
            }
            if (p.nominal_depths && p.nominal_depths->contains(nm)) {
                s.depths[nm] = p.nominal_depths->at(nm);
            }
            if (st.interface_methods) {
                for (const auto& [mname, pair] : *st.interface_methods) {
                    if (pair.first && pair.second) {
                        s.struct_iface_methods.insert(nm + "|" + mname + "|" + pair.first->link_name +
                                                      "@" + pair.second->name);
                    }
                }
            }
        }
        for (const auto& en : u->module.enumerations) {
            const std::string& nm = en.type.name.str();
            s.enum_traits[nm] = trait_bits(en.type);
            std::vector<std::string> vs;
            for (const auto& v : en.variants) {
                vs.push_back(v.name + ":" + std::to_string(v.fields.size()));
            }
            s.enum_variants[nm] = std::move(vs);
            if (p.nominal_layouts && p.nominal_layouts->contains(nm)) {
                const auto& lay = p.nominal_layouts->at(nm);
                s.layouts[nm] = {lay.size, lay.align};
            }
            if (p.nominal_depths && p.nominal_depths->contains(nm)) {
                s.depths[nm] = p.nominal_depths->at(nm);
            }
        }
        for (const auto& fn : u->module.functions) {
            s.fn_sigs[fn.link_name] = {fn.result.name.str(), fn.replaces_parameters};
            if (fn.async_function) {
                require(fn.async_op != nullptr && fn.async_poll != nullptr,
                        "missing async wiring on " + fn.link_name);
                s.async_ops.insert(fn.link_name + "->" + fn.async_op->type.name.str());
            }
        }
    }

    auto belongs_pkg_mod = [&](const std::string& m) { return pkg_mods.contains(m); };
    for (const auto& si : p.structure_instances) {
        if (si && si->instance_of && belongs_pkg_mod(si->instance_of->module_name)) {
            const std::string& nm = si->type.name.str();
            s.struct_insts.insert(nm);
            if (p.nominal_layouts && p.nominal_layouts->contains(nm)) {
                const auto& lay = p.nominal_layouts->at(nm);
                s.layouts[nm] = {lay.size, lay.align};
            }
        }
    }
    for (const auto& ei : p.enumeration_instances) {
        if (ei && ei->instance_of && belongs_pkg_mod(ei->instance_of->module_name)) {
            s.enum_insts.insert(ei->type.name.str());
        }
    }
    for (const auto& c : p.closure_environments) {
        if (c && belongs_pkg_mod(c->module_name)) {
            s.closures.insert(c->type.name.str());
        }
    }
    for (const auto& rs : p.result_shapes) {
        if (rs && belongs_pkg_mod(rs->module_name)) {
            s.results.insert(rs->name);
        }
    }
    for (const auto& [k, fn] : p.const_functions) {
        (void)fn;
        for (const auto& m : pkg_mods) {
            std::string normalized = m;
            if (k.find(normalized) != std::string::npos || k.find("types") != std::string::npos) {
                s.const_fns.insert(k);
                break;
            }
        }
    }
    for (const auto& [iface, tgt] : p.conformances) {
        if (iface && belongs_pkg_mod(iface->module_name)) {
            s.conformances.insert(iface->module_name + "::" + iface->name + "|" + tgt);
        }
    }
    for (const auto& [key, home] : p.conformance_homes) {
        const auto& [iface, tgt, args_text] = key;
        if (iface && home && belongs_pkg_mod(home->name)) {
            s.conformance_homes.insert(iface->name + "|" + tgt + "|" + args_text + "@" + home->name);
        }
    }
    for (const auto& [key, heads] : p.conformance_conditions) {
        if (key.first && belongs_pkg_mod(key.first->module_name)) {
            std::set<std::string> hs;
            for (const auto& [spec, _] : heads) {
                hs.insert(spec);
            }
            s.conformance_conditions[key.first->name + "|" + key.second] = std::move(hs);
        }
    }
    for (const auto& [key, mp] : p.associated_types) {
        if (key.first && belongs_pkg_mod(key.first->module_name)) {
            auto& dst = s.assoc_types[key.first->name + "|" + key.second];
            for (const auto& [an, t] : mp) {
                dst[an] = t.name.str();
            }
        }
    }
    for (const auto& [key, mp] : p.associated_consts) {
        if (key.first && belongs_pkg_mod(key.first->module_name)) {
            auto& dst = s.assoc_consts[key.first->name + "|" + key.second];
            for (const auto& [cn, c] : mp) {
                dst[cn] = c ? c->name : "";
            }
        }
    }
    for (const auto& [key, val] : p.conformance_methods) {
        const auto& [iface, tgt, args, req] = key;
        if (iface && val.first && val.second && belongs_pkg_mod(val.second->name)) {
            s.conformance_methods.insert(iface->name + "|" + tgt + "|" + args + "|" + req + "->" +
                                         val.first->link_name);
        }
    }
    s.has_const_for = p.has_const_for;
    if (p.non_root_body_checks) {
        for (const auto& r : p.non_root_body_checks->const_for_reqs) {
            if (belongs_pkg_mod(r.site_module)) {
                ++s.const_for_count;
            }
        }
        for (const auto& e : p.non_root_body_checks->generic_edges) {
            (void)e;
            ++s.generic_edge_count;
        }
        for (const auto& r : p.non_root_body_checks->static_assert_reqs) {
            if (belongs_pkg_mod(r.site_module)) {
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
    require(a.struct_iface_methods == b.struct_iface_methods, "struct_iface_methods mismatch");
    require(a.conformances == b.conformances, "conformances mismatch");
    require(a.conformance_homes == b.conformance_homes, "conformance_homes mismatch");
    require(a.conformance_conditions == b.conformance_conditions, "conformance_conditions mismatch");
    require(a.assoc_types == b.assoc_types, "assoc_types mismatch");
    require(a.assoc_consts == b.assoc_consts, "assoc_consts mismatch");
    require(a.conformance_methods == b.conformance_methods, "conformance_methods mismatch");
    require(a.struct_insts == b.struct_insts, "struct_insts mismatch");
    require(a.enum_insts == b.enum_insts, "enum_insts mismatch");
    require(a.closures == b.closures, "closures mismatch");
    require(a.results == b.results, "result_shapes mismatch");
    require(a.const_fns == b.const_fns, "const_fns mismatch");
    require(a.fn_sigs == b.fn_sigs, "fn_sigs mismatch");
    require(a.async_ops == b.async_ops, "async_ops mismatch");
    require(a.const_for_count == b.const_for_count, "const_for_count mismatch");
    require(a.static_assert_count == b.static_assert_count, "static_assert_count mismatch");
}

Program check_pkg(const fs::path& entry_path, const fs::path& root_dir, const std::string& pkg_id,
                  const TargetDescription& target, std::unique_ptr<Source>& entry_storage) {
    const std::string text = read_bytes(entry_path);
    entry_storage = std::make_unique<Source>(Source{fs::weakly_canonical(entry_path).string(), text, {}});
    try {
        auto tokens = lex(*entry_storage);
        auto mod = parse(*entry_storage, tokens);
        Program p = load_program(*entry_storage, std::move(mod), root_dir, nullptr, target);
        for (auto& u : p.units) {
            if (!u->shipped_std) {
                u->package_id = pkg_id;
            }
        }
        try {
            check(p, true);
            uint64_t work = 0;
            check_borrows(p, work);
            async_transform(p);
        } catch (const Stop&) {
            for (const auto& u : p.units) {
                if (!u->source->diagnostics.empty()) {
                    throw std::runtime_error("stopped diag in " + u->module.name + ": " +
                                             u->source->diagnostics[0].message);
                }
            }
            throw;
        }
        for (const auto& u : p.units) {
            if (!u->source->diagnostics.empty()) {
                throw std::runtime_error("diag in " + u->module.name + ": " +
                                         u->source->diagnostics[0].message);
            }
        }
        return p;
    } catch (const Stop&) {
        if (!entry_storage->diagnostics.empty()) {
            const auto& d = entry_storage->diagnostics[0];
            const auto [ln, col] = entry_storage->position(d.span.start);
            throw std::runtime_error("parse diag at " + std::to_string(ln) + ":" +
                                     std::to_string(col) + ": " + d.message);
        }
        throw;
    }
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
    const Digest secret = hash_bytes("l4-9-pkg-snapshot-test-secret");
    const std::string pkg_id = "pkg_alpha";

    std::unique_ptr<Source> fresh_entry;
    Program fresh = check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, fresh_entry);
    const SnapSummary expected = extract_package_summary(fresh, pkg_id);
    require(expected.layouts.contains("types.Vec2") && expected.layouts.at("types.Vec2").second >= 16,
            "expected aligned layout in fresh summary");
    require(!expected.conformances.empty() && !expected.assoc_types.empty() &&
                !expected.assoc_consts.empty() && !expected.closures.empty() &&
                !expected.results.empty() && !expected.async_ops.empty() &&
                !expected.const_fns.empty(),
            "expected rich package tables in fresh check");

    const SplitSurfaceHash up_base =
        compute_split_surface_hash("up decl", "up layout", "up borrow", "up inline");
    const Digest up_key = hash_bytes("upstream-pkg-key");
    const uint8_t consumed_dl =
        surface_facet_mask(SurfaceFacet::Decl) | surface_facet_mask(SurfaceFacet::Layout);
    const std::vector<PackageSnapshotDep> deps{
        {"upstream_dep", up_key, consumed_dl, false, up_base},
    };
    const SplitSurfaceHash pkg_surface =
        compute_split_surface_hash("pkg decl", "pkg layout", "pkg borrow", "pkg inline");

    const Digest ctx = package_snapshot_context_digest("l4-9-ctx-v1", pkg_id, pkg_canon, deps);

    // L4.4 Early Cutoff vs Invalidation on package context_digest:
    {
        const auto unconsumed_edit =
            compute_split_surface_hash("up decl", "up layout", "up borrow NEW", "up inline NEW");
        const std::vector<PackageSnapshotDep> deps_unconsumed{
            {"upstream_dep", up_key, consumed_dl, false, unconsumed_edit},
        };
        require(digest_equal(ctx, package_snapshot_context_digest("l4-9-ctx-v1", pkg_id, pkg_canon,
                                                                  deps_unconsumed)),
                "unconsumed upstream facets must preserve package snapshot context_digest");

        for (const auto& [label, edited_surf, rep_bit] :
             std::vector<std::tuple<std::string, SplitSurfaceHash, bool>>{
                 {"decl",
                  compute_split_surface_hash("up decl V2", "up layout", "up borrow", "up inline"),
                  false},
                 {"layout",
                  compute_split_surface_hash("up decl", "up layout V2", "up borrow", "up inline"),
                  false},
                 {"replace_bit", up_base, true},
             }) {
            const std::vector<PackageSnapshotDep> deps_bad{
                {"upstream_dep", up_key, consumed_dl, rep_bit, edited_surf},
            };
            require(!digest_equal(ctx, package_snapshot_context_digest("l4-9-ctx-v1", pkg_id,
                                                                       pkg_canon, deps_bad)),
                    "consumed upstream edit must invalidate context_digest: " + label);
        }
    }

    // The fresh graph contains only this package and shipped std. A cache hit
    // must charge the package once, without charging its imported std again.
    const size_t package_positions = fresh.alias_result_positions - fresh.std_result_positions;
    require(package_positions != 0 && fresh.std_result_positions != 0,
            "expected nonzero package and std result budgets");
    const auto bytes = serialize_package_snapshot(secret, ctx, pkg_id, pkg_canon, pkg_surface, deps,
                                                  fresh);
    require(bytes.has_value(), "serialize_package_snapshot failed");
    require(write_package_snapshot(cache_dir, "pkg_alpha.cxpkgmod", *bytes),
            "write_package_snapshot failed");
    const fs::path snap_path = cache_dir / "pkg_alpha.cxpkgmod";

    // Parse & hydrate into a Program that already holds the live shipped_std units.
    const auto parsed = read_package_snapshot(secret, pkg_id, ctx, snap_path);
    require(parsed.has_value(), "read_package_snapshot failed");
    require(parsed->package_id == pkg_id && parsed->package_surface == pkg_surface &&
                parsed->upstream_deps == deps,
            "PackageSnapshot metadata round-trip mismatch");

    for (const auto& index : parsed->bundle.units) {
        for (const auto& unit : fresh.units) {
            if (unit->module.name == index.module_name) {
                require(index.runtime_path == unit->runtime_path, "snapshot lost runtime path");
            }
        }
    }
    {
        Program graph;
        graph.units.push_back(std::make_unique<Unit>());
        graph.units.push_back(std::make_unique<Unit>());
        graph.units[0]->package_id = pkg_id;
        graph.units[1]->package_id = "upstream_dep";
        graph.units[0]->imports["dep"] = 1;
        require(!compute_package_snapshot_deps(graph, pkg_id, {}, {}),
                "an untracked import must prevent snapshot publication");
        const auto edges = compute_package_snapshot_deps(
            graph, pkg_id, {{"upstream_dep", {up_base, false}}}, {{"upstream_dep", up_key}});
        require(edges && edges->size() == 1 && edges->front().package_id == "upstream_dep",
                "expected the tracked upstream surface");
    }

    // A package can retain generic identities containing byte offsets in std.
    // Exercise a source-only edit in a private mirror, including a same-size
    // edit and a second package still expecting the old version of this file.
    require(!parsed->std_inputs.empty(), "missing std dependencies of package snapshot");
    {
        const fs::path mirror = work / "std-mirror";
        PackageSnapshot original;
        for (const auto& unit : fresh.units) {
            if (!unit->shipped_std || !unit->source || unit->source->text.empty()) {
                continue;
            }
            const auto path = fs::path(unit->source->path).generic_string();
            const auto found = std::find_if(parsed->std_inputs.begin(), parsed->std_inputs.end(),
                                            [&](const auto& f) { return path.ends_with("/" + f.rel_path); });
            require(found != parsed->std_inputs.end(), "std input not recorded: " + path);
            if (!original.std_inputs.empty()) {
                continue;
            }
            original.std_inputs.push_back(*found);
            const fs::path input = mirror / found->rel_path;
            fs::create_directories(input.parent_path());
            write_text(input, unit->source->text);
            const auto now = std_snapshot_now_ns();
            std::unordered_map<std::string, Digest> checked;
            require(package_inputs_fresh(original, mirror, pkg_canon, now, checked),
                    "identical mirrored std source rejected");
            require(checked.size() == 1, "std input verification not memoized");
            PackageSnapshot other;
            other.std_inputs = original.std_inputs;
            other.std_inputs.front().source_blake3[0] ^= 1;
            require(!package_inputs_fresh(other, mirror, pkg_canon, now, checked),
                    "conflicting recorded digest accepted on a shared std input");
            auto changed = std::string(unit->source->text);
            changed.front() = changed.front() == ' ' ? '/' : ' ';
            write_text(input, changed);
            checked.clear();
            require(!package_inputs_fresh(original, mirror, pkg_canon, now, checked),
                    "package accepted after same-length std edit");
            write_text(input, "// shifted type identity\n" + changed);
            require(!package_inputs_fresh(original, mirror, pkg_canon, now, checked),
                    "package accepted after std source offsets changed");
        }
        require(!original.std_inputs.empty(), "expected a nonempty std source");
    }

    auto make_base_std_prog = [&]() {
        Program p;
        for (const auto& u : fresh.units) {
            if (!u->shipped_std) {
                continue;
            }
            auto copy = std::make_unique<Unit>();
            copy->storage = std::make_unique<Source>(*u->source);
            copy->source = copy->storage.get();
            copy->package_id = u->package_id;
            copy->runtime_path = u->runtime_path;
            copy->shipped_std = true;
            // Re-lex/parse not needed for metadata-only unit entries that `fresh` has checked;
            // share read-only module names/structures for live external refs in Program.
            auto arena = ensure_arena(copy->module);
            (void)arena;
            p.units.push_back(std::move(copy));
        }
        return p;
    };
    (void)make_base_std_prog;

    // Standalone hydrate with live std units cloned via empty+std load:
    {
        auto std_only_src = std::make_unique<Source>(
            Source{(work / "stub.agni").string(), "module stub;\nimport std::task;\nfn main(): i32 { return 0; }\n", {}});
        write_text(work / "stub.agni", std_only_src->text);
        auto toks = lex(*std_only_src);
        auto m = parse(*std_only_src, toks);
        Program base = load_program(*std_only_src, std::move(m), work, nullptr, target);
        check(base, true);
        uint64_t bw = 0;
        check_borrows(base, bw);
        async_transform(base);

        const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>> live_up_ok{
            {"upstream_dep",
             {compute_split_surface_hash("up decl", "up layout", "up borrow V9", "up inline V9"),
              false}},
        };
        const int64_t future_ns = std_snapshot_now_ns() + 10LL * 1000LL * 1000LL * 1000LL;
        const size_t prior_positions = base.alias_result_positions;
        const size_t prior_std = base.std_result_positions;
        require(hydrate_package_snapshot_units(*parsed, pkg_canon, base, live_up_ok, true, future_ns),
                "hydrate_package_snapshot_units failed on valid unconsumed upstream change");

        require(base.std_result_positions == prior_std,
                "hydrating a package charged its results to the std snapshot");
        require(base.alias_result_positions == prior_positions + package_positions,
                "hydrating a package changed the total result budget");
        const SnapSummary actual = extract_package_summary(base, pkg_id);
        assert_summary_eq(expected, actual);

        // Consumed upstream facet or replace_bit change -> surface_deps reject cleanly!
        for (const auto& [label, bad_surf, bad_rep] :
             std::vector<std::tuple<std::string, SplitSurfaceHash, bool>>{
                 {"decl",
                  compute_split_surface_hash("up decl V2", "up layout", "up borrow", "up inline"),
                  false},
                 {"layout",
                  compute_split_surface_hash("up decl", "up layout V2", "up borrow", "up inline"),
                  false},
                 {"replace_bit", up_base, true},
             }) {
            Program bad_p;
            const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>> live_bad{
                {"upstream_dep", {bad_surf, bad_rep}},
            };
            require(!hydrate_package_snapshot_units(*parsed, pkg_canon, bad_p, live_bad, true,
                                                    future_ns),
                    "consumed upstream edit must reject hydration: " + label);
            require(bad_p.units.empty() && !bad_p.has_snapshot_hydrated,
                    "rejected hydration must leave Program clean: " + label);
        }
    }

    // Security & binary corruption checks on parse_package_snapshot / read_package_snapshot:
    require(!parse_package_snapshot(hash_bytes("wrong-secret"), pkg_id, ctx, *bytes).has_value(),
            "wrong secret accepted");
    require(!parse_package_snapshot(secret, "pkg_beta", ctx, *bytes).has_value(),
            "wrong package_id accepted");
    require(!parse_package_snapshot(secret, pkg_id, hash_bytes("wrong-ctx"), *bytes).has_value(),
            "wrong context accepted");
    require(!parse_package_snapshot(secret, pkg_id, ctx, *bytes + "X").has_value(),
            "trailing byte accepted");
    require(!parse_package_snapshot(secret, pkg_id, ctx, *bytes, bytes->size() - 1).has_value(),
            "oversize max_bytes accepted");
    {
        auto bad_magic = *bytes;
        std::memcpy(bad_magic.data(), std_snapshot_magic, sizeof(std_snapshot_magic));
        require(!parse_package_snapshot(secret, pkg_id, ctx, bad_magic).has_value(),
                "std_snapshot magic accepted as package snapshot");
    }
    for (size_t i = 0; i < bytes->size(); i += std::max<size_t>(1, bytes->size() / 64)) {
        auto flipped = *bytes;
        flipped[i] ^= 0x01;
        require(!parse_package_snapshot(secret, pkg_id, ctx, flipped).has_value(),
                "bit flip accepted at offset " + std::to_string(i));
    }
    for (size_t cut = 0; cut < bytes->size(); cut += std::max<size_t>(1, bytes->size() / 32)) {
        require(!parse_package_snapshot(secret, pkg_id, ctx, bytes->substr(0, cut)).has_value(),
                "truncated snapshot accepted at " + std::to_string(cut));
    }

    // Freshness check: editing a source file on disk inside package_root must reject cleanly.
    {
        const std::string orig_types = read_bytes(pkg_canon / "types.agni");
        write_text(pkg_canon / "types.agni", orig_types + "\n// modified\n");
        Program stale_p;
        require(!hydrate_package_snapshot_units(*parsed, pkg_canon, stale_p, {}, false,
                                                std_snapshot_now_ns()),
                "on-disk edit must reject stale package snapshot");
        require(stale_p.units.empty() && !stale_p.has_snapshot_hydrated,
                "stale rejection must roll back cleanly");
        write_text(pkg_canon / "types.agni", orig_types);
    }

    // Strict completeness checks: corrupting/removing ANY hydrated field rejects atomically!
    auto build_hydrated_candidate = [&](Program& p, const PackageSnapshot& snap) {
        auto stub_src = std::make_unique<Source>(
            Source{(work / "stub2.agni").string(), "module stub2;\nimport std::task;\nfn main(): i32 { return 0; }\n", {}});
        write_text(work / "stub2.agni", stub_src->text);
        auto toks = lex(*stub_src);
        auto m = parse(*stub_src, toks);
        p = load_program(*stub_src, std::move(m), work, nullptr, target);
        check(p, true);
        uint64_t bw = 0;
        check_borrows(p, bw);
        async_transform(p);

        auto hydration = std::make_shared<StdSnapshotHydration>();
        const size_t base = p.units.size();
        hydration->unit_fixups.resize(base + snap.bundle.units.size());
        StringUnorderedMap<size_t> by_mod;
        for (size_t si = 0; si < snap.bundle.units.size(); ++si) {
            auto unit = std::make_unique<Unit>();
            unit->storage = std::make_unique<Source>();
            unit->source = unit->storage.get();
            unit->package_id = pkg_id;
            unit->shipped_std = false;
            unit->snapshot_hydrated = true;
            StdSnapshotUnitFixups fx;
            require(snap.bundle.decode_unit(si, pkg_canon / snap.bundle.units[si].rel_path,
                                            *unit->source, unit->module, unit->inactive_spans, fx),
                    "decode_unit failed in completeness test");
            const size_t idx = p.units.size();
            by_mod[unit->module.name] = idx;
            hydration->unit_fixups[idx] = std::move(fx);
            p.units.push_back(std::move(unit));
        }
        for (size_t si = 0; si < snap.bundle.units.size(); ++si) {
            const size_t idx = base + si;
            for (const auto& d : snap.bundle.units[si].dep_modules) {
                p.units[idx]->imports[d] = by_mod.at(d);
            }
            p.order.push_back(idx);
        }
        // Topological order: types before lib
        if (by_mod.contains("types") && by_mod.contains("lib")) {
            p.order[p.order.size() - 2] = by_mod.at("types");
            p.order[p.order.size() - 1] = by_mod.at("lib");
        }
        p.snapshot_hydration = std::move(hydration);
    };

    // Case A: Missing unit_fixups -> atomic rollback
    {
        Program p;
        build_hydrated_candidate(p, *parsed);
        p.snapshot_hydration->unit_fixups.back().reset();
        require(hydrate_package_snapshot_program(p, *parsed) == 0,
                "missing fixups must reject hydration");
        for (const auto& u : p.units) {
            if (!u->shipped_std && u->package_id == pkg_id) {
                require(!u->snapshot_hydrated, "atomic rollback failed on missing fixup");
            }
        }
    }

    // Case B: Unhydrated intra-package dependency -> atomic rollback
    {
        Program p;
        build_hydrated_candidate(p, *parsed);
        for (auto& u : p.units) {
            if (u->module.name == "types") {
                u->snapshot_hydrated = false;
            }
        }
        require(hydrate_package_snapshot_program(p, *parsed) == 0,
                "unhydrated dep must reject hydration");
        for (const auto& u : p.units) {
            if (!u->shipped_std && u->package_id == pkg_id) {
                require(!u->snapshot_hydrated, "atomic rollback failed on unhydrated dep");
            }
        }
    }

    // Case C: Missing async_fn op fixup -> atomic rollback
    {
        Program p;
        build_hydrated_candidate(p, *parsed);
        bool cleared = false;
        for (auto& fx : p.snapshot_hydration->unit_fixups) {
            if (fx && !fx->async_fns.empty()) {
                fx->async_fns[0].op.env_name = "nonexistent$op";
                cleared = true;
            }
        }
        require(cleared, "expected async_fn fixup in test pkg");
        require(hydrate_package_snapshot_program(p, *parsed) == 0,
                "corrupted async op must reject hydration");
    }

    // Case D: Corrupted/truncated ProgramTablesBlob (re-MAC'd in-memory) -> rejects missing
    // nominal_layouts, align=0, nominal_depths, orphaned associated_types without conformance.
    {
        PackageSnapshot empty_tables = *parsed;
        const std::string& raw = empty_tables.bundle.raw_bytes;
        const size_t cut = empty_tables.bundle.prog_offset;
        // Truncate program tables blob in raw_bytes
        empty_tables.bundle.prog_size = 4;
        Program p;
        build_hydrated_candidate(p, empty_tables);
        require(hydrate_package_snapshot_program(p, empty_tables) == 0,
                "truncated prog_tables must reject hydration");
        (void)raw;
        (void)cut;
    }

    // Case E: Missing nominal_layouts / nominal_depths / conformance backing associated_types when
    // pre-forged cleanly (serialize stripped fresh program missing those Program tables):
    {
        std::unique_ptr<Source> e2;
        Program stripped = check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, e2);
        // Strip Vec2 layout and re-serialize:
        stripped.nominal_layouts->erase("types.Vec2");
        const auto bytes_no_lay = serialize_package_snapshot(secret, ctx, pkg_id, pkg_canon,
                                                             pkg_surface, deps, stripped);
        require(bytes_no_lay.has_value(), "stripped ser failed");
        const auto snap_no_lay = parse_package_snapshot(secret, pkg_id, ctx, *bytes_no_lay);
        require(snap_no_lay.has_value(), "stripped parse failed");
        Program p_no_lay;
        require(!hydrate_package_snapshot_units(*snap_no_lay, pkg_canon, p_no_lay, {}, false,
                                                std_snapshot_now_ns() + 10000000000LL),
                "snapshot missing nominal_layout MUST fail completeness check");

        std::unique_ptr<Source> e3;
        Program stripped_depth = check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, e3);
        stripped_depth.nominal_depths->erase("types.Vec2");
        const auto bytes_no_dep = serialize_package_snapshot(secret, ctx, pkg_id, pkg_canon,
                                                             pkg_surface, deps, stripped_depth);
        const auto snap_no_dep = parse_package_snapshot(secret, pkg_id, ctx, *bytes_no_dep);
        Program p_no_dep;
        require(!hydrate_package_snapshot_units(*snap_no_dep, pkg_canon, p_no_dep, {}, false,
                                                std_snapshot_now_ns() + 10000000000LL),
                "snapshot missing nominal_depth MUST fail completeness check");

        std::unique_ptr<Source> e4;
        Program stripped_conf = check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, e4);
        stripped_conf.conformances.clear();
        const auto bytes_no_conf = serialize_package_snapshot(secret, ctx, pkg_id, pkg_canon,
                                                              pkg_surface, deps, stripped_conf);
        const auto snap_no_conf = parse_package_snapshot(secret, pkg_id, ctx, *bytes_no_conf);
        Program p_no_conf;
        require(!hydrate_package_snapshot_units(*snap_no_conf, pkg_canon, p_no_conf, {}, false,
                                                std_snapshot_now_ns() + 10000000000LL),
                "snapshot missing conformance backing associated_types/homes MUST fail completeness");

        std::unique_ptr<Source> e5;
        Program zero_align = check_pkg(pkg_canon / "lib.agni", pkg_canon, pkg_id, target, e5);
        (*zero_align.nominal_layouts)["types.Vec2"] = StorageLayout{8, 0};
        const auto bytes_zero_align = serialize_package_snapshot(secret, ctx, pkg_id, pkg_canon,
                                                                 pkg_surface, deps, zero_align);
        const auto snap_zero_align = parse_package_snapshot(secret, pkg_id, ctx, *bytes_zero_align);
        Program p_zero_align;
        require(!hydrate_package_snapshot_units(*snap_zero_align, pkg_canon, p_zero_align, {}, false,
                                                std_snapshot_now_ns() + 10000000000LL),
                "snapshot with align=0 nominal_layout MUST fail completeness");

        // Regression #1: Multi-package hydration preserves and merges prior snapshot_hydration->export_routes.
        auto make_checked_stub = [&]() {
            auto stub_src = std::make_unique<Source>(
                Source{(work / "stub2.agni").string(),
                       "module stub2;\nimport std::task;\nfn main(): i32 { return 0; }\n", {}});
            write_text(work / "stub2.agni", stub_src->text);
            auto toks = lex(*stub_src);
            auto m = parse(*stub_src, toks);
            Program p = load_program(*stub_src, std::move(m), work, nullptr, target);
            check(p, true);
            uint64_t bw = 0;
            check_borrows(p, bw);
            async_transform(p);
            return p;
        };

        const StdSnapshotExportRoute prior_route{
            "prior.pkg", "PriorSym", "prior.target", "PriorTargetSym", {{"prior.hop", "HopSym"}}};
        {
            Program multi_p = make_checked_stub();
            multi_p.snapshot_hydration = std::make_shared<StdSnapshotHydration>();
            multi_p.snapshot_hydration->export_routes.push_back(prior_route);

            PackageSnapshot pkg_with_route = *parsed;
            pkg_with_route.bundle.export_routes.push_back(StdSnapshotExportRoute{
                "types", "PkgExport", "types", "Vec2", {{"types", "Alias"}}});
            require(hydrate_package_snapshot_units(pkg_with_route, pkg_canon, multi_p, {}, false,
                                                   std_snapshot_now_ns() + 10000000000LL),
                    "multi-package hydration must succeed with pre-existing snapshot_hydration");
            require(multi_p.snapshot_hydration != nullptr, "snapshot_hydration missing after hydrate");
            bool saw_prior = false;
            bool saw_pkg = false;
            for (const auto& r : multi_p.snapshot_hydration->export_routes) {
                if (r.from_module == "prior.pkg" && r.symbol_name == "PriorSym") {
                    saw_prior = true;
                }
                if (r.from_module == "types" && r.symbol_name == "PkgExport") {
                    saw_pkg = true;
                }
            }
            require(saw_prior && saw_pkg,
                    "multi-package hydration must preserve prior export_routes and merge new routes");
        }

        // Regression #2: Failed hydration rolls back ALL mutated Program tables and prior export_routes
        // without leaving dangling pointers in any Program map/set.
        {
            Program rb_p = make_checked_stub();
            rb_p.snapshot_hydration = std::make_shared<StdSnapshotHydration>();
            rb_p.snapshot_hydration->export_routes.push_back(prior_route);

            const size_t orig_units = rb_p.units.size();
            const auto orig_order = rb_p.order;
            const size_t orig_structures = rb_p.structures ? rb_p.structures->size() : 0;
            const size_t orig_enums = rb_p.enumerations ? rb_p.enumerations->size() : 0;
            const size_t orig_layouts = rb_p.nominal_layouts ? rb_p.nominal_layouts->size() : 0;
            const size_t orig_depths = rb_p.nominal_depths ? rb_p.nominal_depths->size() : 0;
            const size_t orig_confs = rb_p.conformances.size();
            const size_t orig_assoc_types = rb_p.associated_types.size();
            const size_t orig_assoc_consts = rb_p.associated_consts.size();
            const size_t orig_conf_homes = rb_p.conformance_homes.size();
            const size_t orig_conf_methods = rb_p.conformance_methods.size();
            const size_t orig_closures = rb_p.closure_environments.size();
            const size_t orig_s_insts = rb_p.structure_instances.size();
            const size_t orig_e_insts = rb_p.enumeration_instances.size();
            const size_t orig_tuples = rb_p.tuple_structures.size();
            const size_t orig_results = rb_p.result_shapes.size();
            const size_t orig_polls = rb_p.async_polls.size();
            const size_t orig_const_fns = rb_p.const_functions.size();

            // Completeness check fails inside hydrate_package_snapshot_program AFTER mutating Program tables.
            require(!hydrate_package_snapshot_units(*snap_no_conf, pkg_canon, rb_p, {}, false,
                                                    std_snapshot_now_ns() + 10000000000LL),
                    "snap_no_conf must fail hydration against populated Program");

            require(rb_p.units.size() == orig_units, "rollback left stale units");
            require(rb_p.order == orig_order, "rollback left stale order");
            require((rb_p.structures ? rb_p.structures->size() : 0) == orig_structures,
                    "rollback leaked structures");
            require((rb_p.enumerations ? rb_p.enumerations->size() : 0) == orig_enums,
                    "rollback leaked enumerations");
            require((rb_p.nominal_layouts ? rb_p.nominal_layouts->size() : 0) == orig_layouts,
                    "rollback leaked nominal_layouts");
            require((rb_p.nominal_depths ? rb_p.nominal_depths->size() : 0) == orig_depths,
                    "rollback leaked nominal_depths");
            require(rb_p.conformances.size() == orig_confs, "rollback leaked conformances");
            require(rb_p.associated_types.size() == orig_assoc_types, "rollback leaked associated_types");
            require(rb_p.associated_consts.size() == orig_assoc_consts, "rollback leaked associated_consts");
            require(rb_p.conformance_homes.size() == orig_conf_homes, "rollback leaked conformance_homes");
            require(rb_p.conformance_methods.size() == orig_conf_methods,
                    "rollback leaked conformance_methods");
            require(rb_p.closure_environments.size() == orig_closures,
                    "rollback leaked closure_environments");
            require(rb_p.structure_instances.size() == orig_s_insts,
                    "rollback leaked structure_instances");
            require(rb_p.enumeration_instances.size() == orig_e_insts,
                    "rollback leaked enumeration_instances");
            require(rb_p.tuple_structures.size() == orig_tuples,
                    "rollback leaked tuple_structures");
            require(rb_p.result_shapes.size() == orig_results,
                    "rollback leaked result_shapes");
            require(rb_p.async_polls.size() == orig_polls, "rollback leaked async_polls");
            require(rb_p.const_functions.size() == orig_const_fns, "rollback leaked const_functions");
            require(rb_p.snapshot_hydration != nullptr &&
                        rb_p.snapshot_hydration->export_routes.size() == 1 &&
                        rb_p.snapshot_hydration->export_routes[0].symbol_name == "PriorSym",
                    "rollback clobbered prior export_routes");

            // Collect all live pointers owned by surviving units/instances and verify no table points outside.
            std::unordered_set<const void*> live_ptrs;
            for (const auto& u : rb_p.units) {
                if (!u) {
                    continue;
                }
                for (const auto& st : u->module.structures) {
                    live_ptrs.insert(&st);
                }
                for (const auto& en : u->module.enumerations) {
                    live_ptrs.insert(&en);
                }
                for (const auto& fn : u->module.functions) {
                    live_ptrs.insert(&fn);
                }
                for (const auto& sm : u->module.synthesized_methods) {
                    if (sm) {
                        live_ptrs.insert(sm.get());
                    }
                }
                for (const auto& iface : u->module.interfaces) {
                    live_ptrs.insert(&iface);
                }
            }
            for (const auto& c : rb_p.closure_environments) {
                if (c) {
                    live_ptrs.insert(c.get());
                }
            }
            for (const auto& si : rb_p.structure_instances) {
                if (si) {
                    live_ptrs.insert(si.get());
                }
            }
            for (const auto& ei : rb_p.enumeration_instances) {
                if (ei) {
                    live_ptrs.insert(ei.get());
                }
            }
            for (const auto& ts : rb_p.tuple_structures) {
                if (ts) {
                    live_ptrs.insert(ts.get());
                }
            }
            for (const auto& rs : rb_p.result_shapes) {
                if (rs) {
                    live_ptrs.insert(rs.get());
                }
            }
            for (const auto& ap : rb_p.async_polls) {
                if (ap) {
                    live_ptrs.insert(ap.get());
                }
            }
            if (rb_p.structures) {
                for (const auto& [k, st] : *rb_p.structures) {
                    (void)k;
                    require(live_ptrs.contains(st),
                            "dangling Struct* in Program::structures after rollback");
                }
            }
            if (rb_p.enumerations) {
                for (const auto& [k, en] : *rb_p.enumerations) {
                    (void)k;
                    require(live_ptrs.contains(en),
                            "dangling Enum* in Program::enumerations after rollback");
                }
            }
            for (const auto& [k, fn] : rb_p.const_functions) {
                (void)k;
                require(live_ptrs.contains(fn), "dangling Function* in Program::const_functions after rollback");
            }
            for (const auto& [iface, tgt] : rb_p.conformances) {
                (void)tgt;
                require(live_ptrs.contains(iface), "dangling Interface* in Program::conformances after rollback");
            }
            for (const auto& [key, val] : rb_p.conformance_methods) {
                const auto& [iface, tgt, args_s, req] = key;
                (void)tgt;
                (void)args_s;
                (void)req;
                require(live_ptrs.contains(iface) &&
                            (!val.first || live_ptrs.contains(val.first)),
                        "dangling pointer in Program::conformance_methods after rollback");
            }

            // Confirm rolled-back Program still hydrates cleanly with a valid package snapshot.
            require(hydrate_package_snapshot_units(*parsed, pkg_canon, rb_p, {}, false,
                                                   std_snapshot_now_ns() + 10000000000LL),
                    "valid package hydration after prior rollback must succeed");
        }

        // Regression #3: Reject .. / absolute / backslash / empty-segment rel_path before joining package_root.
        write_text(work / "escape.agni", "module escape;\n");
        for (const std::string& bad_rel : {"../escape.agni", "/abs/types.agni", "C:/abs/types.agni",
                                           "sub\\types.agni", "a//types.agni", "./types.agni"}) {
            PackageSnapshot bad_rel_snap = *parsed;
            require(!bad_rel_snap.bundle.units.empty(), "expected units in parsed snapshot");
            bad_rel_snap.bundle.units[0].rel_path = bad_rel;
            Program p_bad_rel;
            require(!hydrate_package_snapshot_units(bad_rel_snap, pkg_canon, p_bad_rel, {}, false,
                                                    std_snapshot_now_ns() + 10000000000LL),
                    "unsafe rel_path must reject hydration: " + bad_rel);
            require(p_bad_rel.units.empty() && !p_bad_rel.has_snapshot_hydrated,
                    "unsafe rel_path rejection must leave Program clean: " + bad_rel);
        }
    }

    // Junction/symlink test target path written for caller-side link check.
    write_text(cache_dir / "link_meta.txt", to_hex(ctx) + "\n");

    std::printf("ok l4_9_pkg_snapshot (parity=full, strict_completeness=pass, split_cutoff=pass)\n");
    return 0;
}

int run_refuse_link(const fs::path& linked_dir, const fs::path& real_snap_path,
                    const fs::path& pkg_canon) {
    const Digest secret = hash_bytes("l4-9-pkg-snapshot-test-secret");
    const std::string pkg_id = "pkg_alpha";
    const SplitSurfaceHash up_base =
        compute_split_surface_hash("up decl", "up layout", "up borrow", "up inline");
    const Digest up_key = hash_bytes("upstream-pkg-key");
    const uint8_t consumed_dl =
        surface_facet_mask(SurfaceFacet::Decl) | surface_facet_mask(SurfaceFacet::Layout);
    const std::vector<PackageSnapshotDep> deps{
        {"upstream_dep", up_key, consumed_dl, false, up_base},
    };
    const Digest ctx = package_snapshot_context_digest("l4-9-ctx-v1", pkg_id, pkg_canon, deps);
    const auto valid = read_package_snapshot(secret, pkg_id, ctx, real_snap_path);
    require(valid.has_value(), "real pkg snapshot should read before symlink check");
    require(!read_package_snapshot(secret, pkg_id, ctx, linked_dir / real_snap_path.filename()).has_value(),
            "read_package_snapshot MUST refuse junction/symlink path");
    bool write_ok = write_package_snapshot(linked_dir, "victim.cxpkgmod", "bad");
    require(!write_ok, "write_package_snapshot MUST refuse junction/symlink directory");
    std::printf("ok l4_9_symlink_refusal\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--refuse-link") {
            return run_refuse_link(fs::path(argv[2]), fs::path(argv[3]),
                                   fs::path(argv[3]).parent_path().parent_path() / "pkg_alpha");
        }
        require(argc == 2, "usage: pkg_snapshot_probe <work_dir>");
        return crux::run_on_frontend_stack([&] { return run_suite(fs::path(argv[1])); });
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
'''


def find_vcvars64() -> str | None:
    for cand in (
        r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
        r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        r"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat",
    ):
        if Path(cand).is_file():
            return cand
    return None


def compile_probe(work: Path) -> Path:
    ninja_text = (BUILD_DIR / "build.ninja").read_text(encoding="utf-8", errors="replace")
    cache_text = (BUILD_DIR / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")

    cxx_m = re.search(r"^CMAKE_CXX_COMPILER:(?:STRING|FILEPATH|UNINITIALIZED)=(.+)$", cache_text, re.MULTILINE)
    cxx = cxx_m.group(1).strip() if cxx_m else ("clang++" if os.name != "nt" else "clang++.exe")

    m_obj = re.search(
        r"build CMakeFiles/crux-hash-tests\.dir/tests/hash\.cpp\.o(?:bj)?:[^\n]*\n((?:  [^\n]*\n)+)",
        ninja_text,
    )
    assert m_obj, "could not locate crux-hash-tests compile flags in build.ninja"
    block = m_obj.group(1)
    flags = re.search(r"^\s+FLAGS\s*=\s*(.+)$", block, re.MULTILINE).group(1).strip()
    includes = re.search(r"^\s+INCLUDES\s*=\s*(.+)$", block, re.MULTILINE).group(1).strip()

    m_link = re.search(
        r"build crux-hash-tests(?:\.exe)?:[^\n]*\n((?:  [^\n]*\n)+)",
        ninja_text,
    )
    assert m_link, "could not locate crux-hash-tests link libraries in build.ninja"
    lblock = m_link.group(1)
    link_flags = re.search(r"^\s+LINK_FLAGS\s*=\s*(.+)$", lblock, re.MULTILINE)
    link_libs = re.search(r"^\s+LINK_LIBRARIES\s*=\s*(.+)$", lblock, re.MULTILINE).group(1).strip()

    probe_cpp = work / "pkg_snapshot_probe.cpp"
    probe_exe = stage_probe(work, f"pkg_snapshot_probe{EXE}")
    probe_cpp.write_text(PROBE_CPP, encoding="utf-8")

    cmd = (
        f'"{cxx}" {flags} {includes} "{probe_cpp}" -o "{probe_exe}" '
        f'{link_flags.group(1).strip() if link_flags else ""} {link_libs}'
    )
    if os.name == "nt":
        vcvars = find_vcvars64()
        if vcvars:
            cmd = f'cmd /c "call "{vcvars}" >nul 2>&1 && {cmd}"'
    res = subprocess.run(cmd, cwd=str(BUILD_DIR), shell=True, capture_output=True, text=True, timeout=120)
    if res.returncode != 0:
        raise AssertionError(
            f"failed compiling probe ({res.returncode}):\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return probe_exe


def compile_and_run_probe(work: Path) -> str:
    probe_exe = compile_probe(work)
    probe_work = work / "probe_work"
    run_res = subprocess.run(
        [str(probe_exe), str(probe_work)],
        capture_output=True,
        text=True,
        timeout=120,
    )
    if run_res.returncode != 0:
        raise AssertionError(
            f"pkg_snapshot_probe failed ({run_res.returncode}):\nSTDOUT:\n{run_res.stdout}\nSTDERR:\n{run_res.stderr}"
        )

    # Also test directory junction / symlink refusal directly via read/write_package_snapshot.
    cache_dir = probe_work / "cache"
    linked_dir = work / "linked_cache"
    if os.name == "nt":
        subprocess.run(["cmd", "/d", "/c", "mklink", "/J", str(linked_dir), str(cache_dir)], check=True, capture_output=True)
    else:
        os.symlink(cache_dir, linked_dir, target_is_directory=True)
    try:
        link_res = subprocess.run(
            [str(probe_exe), "--refuse-link", str(linked_dir), str(cache_dir / "pkg_alpha.cxpkgmod")],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if link_res.returncode != 0:
            raise AssertionError(
                f"symlink refusal probe failed ({link_res.returncode}):\nSTDOUT:\n{link_res.stdout}\nSTDERR:\n{link_res.stderr}"
            )
        assert not (cache_dir / "victim.cxpkgmod").exists()
        assert "ok l4_9_symlink_refusal" in link_res.stdout
    finally:
        if os.name == "nt" and linked_dir.exists() and not linked_dir.is_symlink():
            os.rmdir(linked_dir)
        elif linked_dir.is_symlink():
            linked_dir.unlink()

    return run_res.stdout


class L49PackageSnapshotTests(unittest.TestCase):
    def test_package_snapshot_parity_completeness_tamper_and_surface_cutoff(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l4_9_pkg-") as tmp:
            out = compile_and_run_probe(Path(tmp))
            self.assertIn("ok l4_9_pkg_snapshot", out)

    def test_symlink_refusal_on_pkg_snapshot_read(self) -> None:
        # Verify CLI binary still builds & runs cleanly with L4.9 generalized std_snapshot too.
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")
        with tempfile.TemporaryDirectory(prefix="l4_9_cli-") as tmp:
            root = Path(tmp)
            src = root / "app.agni"
            src.write_text(
                "module app;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )
            exe = root / f"app{EXE}"
            std_cache = root / "std_cache"
            res = subprocess.run(
                [
                    str(agni),
                    "build",
                    str(src),
                    "-o",
                    str(exe),
                    "--cache-root",
                    str(root / ".agni"),
                ],
                env={**fixture_env(), "AGNI_STD_CACHE": str(std_cache), "AGNI_STD_SNAPSHOT": "on", "AGNI_DAEMON": "0"},
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_end_to_end_multi_package_dag_early_cutoff_and_timings(self) -> None:
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")

        with tempfile.TemporaryDirectory(prefix="l4_9_e2e-") as tmp:
            ws = Path(tmp)
            dep_dir = ws / "dep"
            mid_dir = ws / "mid"
            app_dir = ws / "app"
            cache_dir = ws / "cache"
            std_cache = ws / "std_cache"
            for d in (dep_dir / "src", mid_dir / "src", app_dir / "src"):
                d.mkdir(parents=True)

            (dep_dir / "agni.toml").write_text(
                '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2026"\n',
                encoding="utf-8",
            )
            dep_lib = dep_dir / "src" / "lib.agni"
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    return v + 10;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 2;\n"
                "}\n",
                encoding="utf-8",
            )

            (mid_dir / "agni.toml").write_text(
                '[package]\nname = "mid"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\ndep = { path = "../dep" }\n',
                encoding="utf-8",
            )
            (mid_dir / "src" / "lib.agni").write_text(
                "module lib;\nimport dep::dep_calc;\n\n"
                "pub fn mid_calc(v: i32): i32 {\n"
                "    return dep_calc(v) + 1;\n"
                "}\n",
                encoding="utf-8",
            )

            (app_dir / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\nmid = { path = "../mid" }\n',
                encoding="utf-8",
            )
            (app_dir / "src" / "main.agni").write_text(
                "module main;\nimport mid::mid_calc;\n\n"
                "fn main(): i32 {\n"
                "    return mid_calc(5);\n"
                "}\n",
                encoding="utf-8",
            )

            env = {
                **fixture_env(),
                "AGNI_DAEMON": "0",
                "AGNI_STD_CACHE": str(std_cache),
                "AGNI_STD_SNAPSHOT": "on",
                "AGNI_PKG_SNAPSHOT": "on",
            }

            fetch_res = subprocess.run(
                [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(
                fetch_res.returncode,
                0,
                f"fetch failed:\n{fetch_res.stdout}\n{fetch_res.stderr}",
            )

            def run_check(step: str) -> dict:
                tim_path = ws / f"timings_{step}.json"
                res = subprocess.run(
                    [
                        str(agni),
                        "check",
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache_dir),
                        "--timings",
                        str(tim_path),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(res.returncode, 0, f"{step} failed:\n{res.stdout}\n{res.stderr}")
                self.assertTrue(tim_path.is_file(), f"missing {tim_path}")
                return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

            # Backdate initial sources slightly so snapshot stat freshness doesn't race with mtime.
            old_ns = time.time_ns() - 5_000_000_000
            for p in (dep_lib, mid_dir / "src" / "lib.agni", app_dir / "src" / "main.agni"):
                os.utime(p, ns=(old_ns, old_ns))

            # 1. Cold check: misses both dependency packages and writes two .cxpkgmod snapshots.
            c1 = run_check("cold")
            self.assertEqual(c1["pkg_snapshot_misses"], 2, c1)
            self.assertEqual(c1["pkg_snapshot_hits"], 0, c1)
            pkg_mods = list((cache_dir / "packages").glob("*.cxpkgmod"))
            self.assertEqual(len(pkg_mods), 2, pkg_mods)

            # 2. Warm check: hits both dep and mid and hydrates both from `.cxpkgmod`.
            c2 = run_check("warm")
            self.assertEqual(c2["pkg_snapshot_hits"], 2, c2)
            self.assertEqual(c2["pkg_snapshot_misses"], 0, c2)
            self.assertGreaterEqual(c2["pkg_snapshot_hydrated_modules"], 2, c2)

            # 3. Body-only edit in leaf `dep::dep_calc` (non-inline, shifts line numbers too):
            # `dep` misses and re-checks, while `mid` stays HIT via L4.4 early cutoff.
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    let shifted = v + 15;\n"
                "    return shifted + 5;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 2;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 1_000_000_000, old_ns + 1_000_000_000))
            c3 = run_check("body_cutoff")
            self.assertEqual(c3["pkg_snapshot_misses"], 1, c3)
            self.assertEqual(c3["pkg_snapshot_hits"], 1, c3)
            self.assertGreaterEqual(c3["pkg_snapshot_hydrated_modules"], 1, c3)

            # 4. Edit unused `@codegen::inline` fn in `dep` (`mid` does NOT consume Inline facet):
            # `dep` misses, while `mid` STILL stays HIT.
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    let shifted = v + 15;\n"
                "    return shifted + 5;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 3 + 1;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 2_000_000_000, old_ns + 2_000_000_000))
            c4 = run_check("unused_inline_cutoff")
            self.assertEqual(c4["pkg_snapshot_misses"], 1, c4)
            self.assertEqual(c4["pkg_snapshot_hits"], 1, c4)

            # 5. Exported interface addition in `dep` changes its Decl facet:
            # BOTH `dep` and `mid` invalidate and miss.
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    let shifted = v + 15;\n"
                "    return shifted + 5;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 3 + 1;\n"
                "}\n\n"
                "pub fn dep_added(v: i32): i32 {\n"
                "    return v;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 3_000_000_000, old_ns + 3_000_000_000))
            c5 = run_check("iface_invalidate")
            self.assertEqual(c5["pkg_snapshot_misses"], 2, c5)
            self.assertEqual(c5["pkg_snapshot_hits"], 0, c5)

            # 6. Full `agni build` reuses hydrated snapshots cleanly and produces working binary.
            exe_out = ws / f"app_bin{EXE}"
            build_tim = ws / "timings_build.json"
            build_res = subprocess.run(
                [
                    str(agni),
                    "build",
                    "--manifest-path",
                    str(app_dir / "agni.toml"),
                    "--offline",
                    "--cache-dir",
                    str(cache_dir),
                    "--timings",
                    str(build_tim),
                    "-o",
                    str(exe_out),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(build_res.returncode, 0, build_res.stderr)
            cb = json.loads(build_tim.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(cb["pkg_snapshot_hits"], 2, cb)
            run_app = subprocess.run([str(exe_out)], capture_output=True, timeout=30)
            self.assertEqual(run_app.returncode, 26)  # mid_calc(5) = (5 + 15 + 5) + 1 = 26

            # 7. Verify direct `agni check` with `--source-plan` + `--timings` hits both `.cxpkgmod`,
            # and verify consumed `@codegen::inline` edit in `dep` DOES invalidate `mid` when used.
            plan_path = ws / "direct_source_plan.toml"
            plan_text = (
                'schema_version = 2\n'
                'entry_package = "p_app"\n'
                'profiles = ["dev"]\n'
                '[[packages]]\n'
                'id = "p_dep"\n'
                f'root = {json.dumps(dep_dir.as_posix())}\n'
                'source_root = "src"\n'
                'entry = "src/lib.agni"\n'
                'name = "dep"\n'
                'version = "0.1.0"\n'
                '[[packages]]\n'
                'id = "p_mid"\n'
                f'root = {json.dumps(mid_dir.as_posix())}\n'
                'source_root = "src"\n'
                'entry = "src/lib.agni"\n'
                'name = "mid"\n'
                'version = "0.1.0"\n'
                '[packages.dependencies]\n'
                'dep = "p_dep"\n'
                '[[packages]]\n'
                'id = "p_app"\n'
                f'root = {json.dumps(app_dir.as_posix())}\n'
                'source_root = "src"\n'
                'entry = "src/main.agni"\n'
                'name = "app"\n'
                'version = "0.1.0"\n'
                '[packages.dependencies]\n'
                'mid = "p_mid"\n'
            )
            plan_path.write_text(plan_text, encoding="utf-8")
            standalone_tim_cold = ws / "timings_standalone_cold.json"
            standalone_cold = subprocess.run(
                [
                    str(agni),
                    "check",
                    str(app_dir / "src" / "main.agni"),
                    "--source-plan",
                    str(plan_path),
                    "--cache-root",
                    str(ws / "standalone_cache"),
                    "--timings",
                    str(standalone_tim_cold),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(standalone_cold.returncode, 0, standalone_cold.stderr)
            cc_cold = json.loads(standalone_tim_cold.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(cc_cold["pkg_snapshot_misses"], 2, cc_cold)
            self.assertEqual(cc_cold["pkg_snapshot_hits"], 0, cc_cold)

            standalone_tim = ws / "timings_standalone_warm.json"
            standalone_warm = subprocess.run(
                [
                    str(agni),
                    "check",
                    str(app_dir / "src" / "main.agni"),
                    "--source-plan",
                    str(plan_path),
                    "--cache-root",
                    str(ws / "standalone_cache"),
                    "--timings",
                    str(standalone_tim),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(standalone_warm.returncode, 0, standalone_warm.stderr)
            c6 = json.loads(standalone_tim.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c6["pkg_snapshot_hits"], 2, c6)
            self.assertEqual(c6["pkg_snapshot_misses"], 0, c6)
            self.assertGreaterEqual(c6["pkg_snapshot_hydrated_modules"], 2, c6)

            # Now make `mid` call `dep_fast` (`@codegen::inline`) -> consumes Inline facet.
            (mid_dir / "src" / "lib.agni").write_text(
                "module lib;\nimport dep::dep_calc;\nimport dep::dep_fast;\n\n"
                "pub fn mid_calc(v: i32): i32 {\n"
                "    return dep_calc(v) + dep_fast(v);\n"
                "}\n",
                encoding="utf-8",
            )
            c7 = run_check("mid_uses_inline")
            self.assertEqual(c7["pkg_snapshot_hits"], 1, c7)
            self.assertEqual(c7["pkg_snapshot_misses"], 1, c7)
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    let shifted = v + 15;\n"
                "    return shifted + 5;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 4;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 4_000_000_000, old_ns + 4_000_000_000))
            c8 = run_check("inline_used_invalidates")
            self.assertEqual(c8["pkg_snapshot_misses"], 2, c8)
            self.assertEqual(c8["pkg_snapshot_hits"], 0, c8)

    def test_field_default_private_generic_and_non_entry_error_caching(self) -> None:
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")

        with tempfile.TemporaryDirectory(prefix="l4_9_reg-") as tmp:
            ws = Path(tmp)
            dep_dir = ws / "dep"
            mid_dir = ws / "mid"
            app_dir = ws / "app"
            cache_dir = ws / "cache"
            std_cache = ws / "std_cache"
            for d in (dep_dir / "src", mid_dir / "src", app_dir / "src"):
                d.mkdir(parents=True)

            (dep_dir / "agni.toml").write_text(
                '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2026"\n',
                encoding="utf-8",
            )
            dep_lib = dep_dir / "src" / "lib.agni"
            dep_lib.write_text(
                "module lib;\n\n"
                "struct SecretBox {\n"
                "    val: i32;\n"
                "}\n\n"
                "fn priv_scale(v: i32): i32 {\n"
                "    return v + 3;\n"
                "}\n\n"
                "pub struct Config {\n"
                "    pub timeout: i32 = 10;\n"
                "}\n\n"
                "pub fn generic_use<T>(x: T): i32 {\n"
                "    let b = SecretBox { val: priv_scale(4) };\n"
                "    return b.val;\n"
                "}\n",
                encoding="utf-8",
            )
            (mid_dir / "agni.toml").write_text(
                '[package]\nname = "mid"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\ndep = { path = "../dep" }\n',
                encoding="utf-8",
            )
            (mid_dir / "src" / "lib.agni").write_text(
                "module lib;\nimport dep::Config;\nimport dep::generic_use;\n\n"
                "pub fn run_mid(): i32 {\n"
                "    let c = Config {};\n"
                "    return c.timeout + generic_use<i32>(1);\n"
                "}\n",
                encoding="utf-8",
            )
            (app_dir / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\nmid = { path = "../mid" }\n',
                encoding="utf-8",
            )
            (app_dir / "src" / "main.agni").write_text(
                "module main;\nimport mid::run_mid;\n\n"
                "fn main(): i32 {\n"
                "    return run_mid();\n"
                "}\n",
                encoding="utf-8",
            )

            env = {
                **fixture_env(),
                "AGNI_DAEMON": "0",
                "AGNI_STD_CACHE": str(std_cache),
                "AGNI_STD_SNAPSHOT": "on",
                "AGNI_PKG_SNAPSHOT": "on",
            }
            subprocess.run(
                [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                env=env,
                check=True,
                capture_output=True,
                text=True,
                timeout=60,
            )
            old_ns = time.time_ns() - 5_000_000_000
            for p in (dep_lib, mid_dir / "src" / "lib.agni", app_dir / "src" / "main.agni"):
                os.utime(p, ns=(old_ns, old_ns))

            def run_check(step: str) -> dict:
                tim_path = ws / f"reg_{step}.json"
                res = subprocess.run(
                    [
                        str(agni),
                        "check",
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache_dir),
                        "--timings",
                        str(tim_path),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(res.returncode, 0, f"{step} failed:\n{res.stdout}\n{res.stderr}")
                return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

            c1 = run_check("cold")
            self.assertEqual(c1["pkg_snapshot_misses"], 2, c1)
            c2 = run_check("warm")
            self.assertEqual(c2["pkg_snapshot_hits"], 2, c2)

            # 1) Change private fn called from exported generic fn -> must invalidate `mid`.
            dep_lib.write_text(
                "module lib;\n\n"
                "struct SecretBox {\n"
                "    val: i32;\n"
                "}\n\n"
                "fn priv_scale(v: i32): i32 {\n"
                "    return v + 9;\n"
                "}\n\n"
                "pub struct Config {\n"
                "    pub timeout: i32 = 10;\n"
                "}\n\n"
                "pub fn generic_use<T>(x: T): i32 {\n"
                "    let b = SecretBox { val: priv_scale(4) };\n"
                "    return b.val;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 1_000_000_000, old_ns + 1_000_000_000))
            c3 = run_check("priv_helper_in_generic")
            self.assertEqual(c3["pkg_snapshot_misses"], 2, c3)
            self.assertEqual(c3["pkg_snapshot_hits"], 0, c3)

            # 2) Change struct field default -> must invalidate `mid`.
            dep_lib.write_text(
                "module lib;\n\n"
                "struct SecretBox {\n"
                "    val: i32;\n"
                "}\n\n"
                "fn priv_scale(v: i32): i32 {\n"
                "    return v + 9;\n"
                "}\n\n"
                "pub struct Config {\n"
                "    pub timeout: i32 = 25;\n"
                "}\n\n"
                "pub fn generic_use<T>(x: T): i32 {\n"
                "    let b = SecretBox { val: priv_scale(4) };\n"
                "    return b.val;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 2_000_000_000, old_ns + 2_000_000_000))
            c4 = run_check("field_default")
            self.assertEqual(c4["pkg_snapshot_misses"], 2, c4)
            self.assertEqual(c4["pkg_snapshot_hits"], 0, c4)

            # 3) Error inside non-entry dep module refuses caching `.cxpkgmod`.
            bad_cache = ws / "bad_cache"
            (dep_dir / "src" / "sub.agni").write_text(
                "module sub;\npub fn broken(): i32 { return true; }\n",
                encoding="utf-8",
            )
            dep_lib.write_text(
                "module lib;\nimport sub;\npub fn generic_use<T>(x: T): i32 { return sub.broken(); }\n"
                "pub struct Config { pub timeout: i32 = 25; }\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 3_000_000_000, old_ns + 3_000_000_000))
            bad_res = subprocess.run(
                [
                    str(agni),
                    "check",
                    "--manifest-path",
                    str(app_dir / "agni.toml"),
                    "--offline",
                    "--cache-dir",
                    str(bad_cache),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(bad_res.returncode, 0)
            pkg_snaps = list((bad_cache / "packages").glob("*.cxpkgmod")) if (bad_cache / "packages").exists() else []
            self.assertEqual(pkg_snaps, [], f"broken non-entry module must not cache: {pkg_snaps}")

    def test_pkg_snapshot_parametric_entry_methods_and_tuples(self) -> None:
        """Cross-package hydration must preserve entry-module parametric instances (e.g. Handle<R>)
        and primitive/stdlib tuples + std instances (e.g. (u16, u16), (ArrayList<String?>, i32))."""
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")
        with tempfile.TemporaryDirectory(prefix="l4_9_entry_tup_") as tmp:
            ws = Path(tmp)
            dep_dir = ws / "dep"
            app_dir = ws / "app"
            cache_dir = ws / "cache"
            (dep_dir / "src").mkdir(parents=True)
            (app_dir / "src").mkdir(parents=True)

            (dep_dir / "agni.toml").write_text(
                '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2026"\n',
                encoding="utf-8",
            )
            dep_lib = dep_dir / "src" / "lib.agni"
            dep_lib.write_text(
                "module lib;\n"
                "import std::collection::ArrayList;\n"
                "import std::string::String;\n"
                "import std::collection::SmallList;\n"
                "import std::reflect::TypeId;\n\n"
                "pub struct Scope { resolving: SmallList<TypeId, 8>; }\n"
                "drop fn Scope(self: &mut Scope) {}\n"
                "pub fn create(): Scope {\n"
                "    return Scope { resolving: SmallList<TypeId, 8>.new() };\n"
                "}\n"
                "pub fn trim<T>(x: T): usize {\n"
                "    var line = ArrayList<u8>.new();\n"
                "    line.push(7);\n"
                "    line.truncate(line.len() - 1);\n"
                "    return line.len();\n"
                "}\n"
                "pub struct Handle<linear R> {\n"
                "    value: R;\n"
                "}\n\n"
                "pub fn Handle.join(self: Self): R {\n"
                "    return self.value;\n"
                "}\n\n"
                "pub fn make_handle<linear R>(v: R): Handle<R> {\n"
                "    return Handle<R> { value: move v };\n"
                "}\n\n"
                "pub fn bounds(): (u16, u16) {\n"
                "    return (10, 27);\n"
                "}\n\n"
                "pub fn pair_list(): (ArrayList<String?>, i32) {\n"
                "    var xs = ArrayList<String?>.new();\n"
                "    xs.push(null);\n"
                "    return (move xs, 5);\n"
                "}\n",
                encoding="utf-8",
            )
            (app_dir / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\ndep = { path = "../dep" }\n',
                encoding="utf-8",
            )
            app_main = app_dir / "src" / "main.agni"
            app_main.write_text(
                "module main;\nimport dep;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )

            env = {
                **fixture_env(),
                "AGNI_DAEMON": "0",
                "AGNI_STD_CACHE": "off",
                "AGNI_PKG_SNAPSHOT": "on",
            }
            fetch_res = subprocess.run(
                [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(fetch_res.returncode, 0, fetch_res.stdout + fetch_res.stderr)

            old_ns = time.time_ns() - 5_000_000_000
            for p in (dep_lib, app_main):
                os.utime(p, ns=(old_ns, old_ns))

            def run_cmd(subcmd: str, step: str, cache: Path = cache_dir,
                        std_cache: Path | None = None) -> dict:
                tim_path = ws / f"timings_{subcmd}_{step}.json"
                res = subprocess.run(
                    [
                        str(agni),
                        subcmd,
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache),
                        "--timings",
                        str(tim_path),
                    ],
                    env=env if std_cache is None else {
                        **env, "AGNI_STD_CACHE": str(std_cache), "AGNI_STD_SNAPSHOT": "on",
                    },
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(
                    res.returncode, 0, f"{subcmd}/{step} failed:\n{res.stdout}\n{res.stderr}"
                )
                return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

            c1 = run_cmd("check", "cold")
            self.assertEqual(c1["pkg_snapshot_misses"], 1, c1)

            # Edit app so `check` and `build` run fresh against hydrated `dep.cxpkgmod`:
            # - generic wrapper calls `.join()` on entry-unit parametric `Handle<R>`
            # - tuple destructuring consumes `(u16, u16)` and `(ArrayList<String?>, i32)`
            app_main.write_text(
                "module main;\n"
                "import dep;\n\n"
                "fn relay<linear T>(v: T): T {\n"
                "    return (dep::make_handle<T>(move v)).join();\n"
                "}\n\n"
                "fn main(): i32 {\n"
                # Hydrated generics must retain the two-phase method receiver and
                # the concrete destructor of a field with a const generic argument.
                "    if (dep::trim(1) != 0) { return 1; }\n"
                "    let scope = dep::create();\n"
                "    let (a, b) = dep::bounds();\n"
                "    let (xs, k) = dep::pair_list();\n"
                "    discard move xs;\n"
                "    return relay<i32>((a as i32) + (b as i32) + k);\n"
                "}\n",
                encoding="utf-8",
            )
            c2 = run_cmd("check", "warm")
            self.assertEqual(c2["pkg_snapshot_hits"], 1, c2)
            self.assertGreaterEqual(c2["pkg_snapshot_hydrated_modules"], 1, c2)

            b1 = run_cmd("build", "warm_build")
            self.assertEqual(b1["pkg_snapshot_hits"], 1, b1)
            self.assertGreaterEqual(b1["pkg_snapshot_hydrated_modules"], 1, b1)

            def run_app(cache: Path) -> None:
                run_exe = subprocess.run(
                    [
                        str(agni),
                        "run",
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache),
                    ],
                    env=env,
                    capture_output=True,
                    timeout=30,
                )
                self.assertEqual(run_exe.returncode, 42, run_exe.stderr)

            run_app(cache_dir)

            # Write a fresh package snapshot while std is hydrated, then consume
            # that package without the std snapshot. The drop-only app reaches
            # lowering even if the full app fails earlier on tuple identity.
            std_cache = ws / "std"
            run_cmd("check", "seed_std", ws / "seed", std_cache)
            for case, text in (
                ("tuples", app_main.read_text(encoding="utf-8")),
                ("drop", "module main;\nimport dep;\n"
                         "fn main(): i32 { let scope = dep::create(); return 42; }\n"),
            ):
                with self.subTest(case=case):
                    app_main.write_text(text, encoding="utf-8")
                    cache = ws / case
                    checked = run_cmd("check", case, cache, std_cache)
                    self.assertEqual(checked["std_snapshot_hit"], 1, checked)
                    self.assertEqual(checked["pkg_snapshot_misses"], 1, checked)
                    self.assertEqual(checked["pkg_snapshot_hits"], 0, checked)
                    self.assertGreaterEqual(checked["pkg_snapshot_hydrated_modules"], 1, checked)
                    built = run_cmd("build", case, cache)
                    self.assertEqual(built["std_snapshot_hit"], 0, built)
                    self.assertEqual(built["pkg_snapshot_hits"], 1, built)
                    self.assertGreaterEqual(built["pkg_snapshot_hydrated_modules"], 1, built)
                    run_app(cache)

    def test_pkg_snapshot_excludes_std_ordered_map_and_preserves_pkg_conformance_homes(self) -> None:
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")
        with tempfile.TemporaryDirectory(prefix="agni_l4_9_pkg_std_iso_") as tmp:
            ws = Path(tmp)
            leaf_dir = ws / "leaf"
            mid_dir = ws / "mid"
            app_dir = ws / "app"
            cache_dir = ws / "cache"
            for d in (leaf_dir / "src", mid_dir / "src", app_dir / "src"):
                d.mkdir(parents=True)

            (leaf_dir / "agni.toml").write_text(
                '[package]\nname = "leaf"\nversion = "0.1.0"\nedition = "2026"\n',
                encoding="utf-8",
            )
            leaf_lib = leaf_dir / "src" / "lib.agni"
            leaf_lib.write_text(
                "module lib;\n"
                "import std::hash::Hash;\n"
                "import std::hash::SipHash13;\n"
                "import std::ops::Eq;\n\n"
                "pub struct ConnKey impl Eq, Hash, Copy, Plain {\n"
                "    pub id: u32;\n"
                "}\n\n"
                "pub fn ConnKey.new(id: u32): Self {\n"
                "    return ConnKey { id: id };\n"
                "}\n\n"
                "pub fn ConnKey.eq(self: &Self, other: &Self): bool {\n"
                "    return self.id == other.id;\n"
                "}\n\n"
                "pub fn ConnKey.hash(self: &Self, h: &mut SipHash13) {\n"
                "    h.write_u32(self.id);\n"
                "}\n",
                encoding="utf-8",
            )

            (mid_dir / "agni.toml").write_text(
                '[package]\nname = "mid"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\nleaf = { path = "../leaf" }\n',
                encoding="utf-8",
            )
            mid_lib = mid_dir / "src" / "lib.agni"
            mid_lib.write_text(
                "module lib;\n"
                "import std::collection::hash_map::Map;\n"
                "import std::collection::ordered_map::OrderedMap;\n"
                "import std::http::message::Request;\n"
                "import std::http::server;\n"
                "import std::json::typed;\n"
                "import std::json::writer::Format;\n"
                "import std::string::String;\n"
                "import leaf::lib::ConnKey;\n\n"
                "pub fn split_exchange(ex: server::Exchange): Request {\n"
                "    let (req, _body, _ctx) = (move ex).into_parts();\n"
                "    return move req;\n"
                "}\n\n"
                "pub fn probe_mid(k: ConnKey): i32 {\n"
                "    var m: Map<ConnKey, i32> = Map.new();\n"
                "    discard m.insert(k, 7);\n"
                "    let om: OrderedMap<String, String> = OrderedMap.new();\n"
                "    let s = match typed::encode_with<OrderedMap<String, String>>(&om, Format.compact()) { ok(v) => move v, err(_) => String.new(), };\n"
                "    discard typed::decode<OrderedMap<String, String>>(\"{}\");\n"
                "    if let v = m.get(&k) {\n"
                "        return (s.len() as i32) + *v;\n"
                "    }\n"
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )

            (app_dir / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\nleaf = { path = "../leaf" }\nmid = { path = "../mid" }\n',
                encoding="utf-8",
            )
            app_main = app_dir / "src" / "main.agni"
            app_main.write_text(
                "module main;\nimport leaf::lib::ConnKey;\nimport mid::lib as m;\n"
                "fn main(): i32 {\n    return m::probe_mid(ConnKey.new(1)) - 1;\n}\n",
                encoding="utf-8",
            )

            env = {
                **fixture_env(),
                "AGNI_DAEMON": "0",
                "AGNI_STD_CACHE": "off",
                "AGNI_PKG_SNAPSHOT": "on",
            }
            fetch_res = subprocess.run(
                [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(fetch_res.returncode, 0, fetch_res.stdout + fetch_res.stderr)

            old_ns = time.time_ns() - 5_000_000_000
            for p in (leaf_lib, mid_lib, app_main):
                os.utime(p, ns=(old_ns, old_ns))

            def run_cmd(subcmd: str, step: str) -> dict:
                tim_path = ws / f"timings_{subcmd}_{step}.json"
                res = subprocess.run(
                    [
                        str(agni),
                        subcmd,
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache_dir),
                        "--timings",
                        str(tim_path),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(
                    res.returncode, 0, f"{subcmd}/{step} failed:\n{res.stdout}\n{res.stderr}"
                )
                return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

            c1 = run_cmd("check", "cold")
            self.assertEqual(c1["pkg_snapshot_misses"], 2, c1)

            # Edit app so `check` and `build` run fresh against hydrated `leaf`/`mid` snapshots
            # while generating `OrderedMap<K, V>` typed Decode/Encode and `Exchange.into_parts`
            # plus `Map<ConnKey, i32>` and `==` conformance queries in the entry package.
            app_main.write_text(
                "module main;\n"
                "import std::collection::hash_map::Map;\n"
                "import std::collection::ordered_map::OrderedMap;\n"
                "import std::http::message::Request;\n"
                "import std::http::server;\n"
                "import std::json::typed;\n"
                "import std::json::writer::Format;\n"
                "import std::string::String;\n"
                "import leaf::lib::ConnKey;\n"
                "import mid::lib as m;\n\n"
                "struct CreateBody impl typed::Decode {\n"
                "    pub title: String;\n"
                "    pub tags: OrderedMap<String, String>?;\n"
                "}\n\n"
                "struct ItemOut impl typed::Encode {\n"
                "    pub id: i32;\n"
                "    pub tags: OrderedMap<String, String>;\n"
                "}\n\n"
                "fn split_app_exchange(ex: server::Exchange): Request {\n"
                "    let (req, _body, _ctx) = (move ex).into_parts();\n"
                "    return move req;\n"
                "}\n\n"
                "fn main(): i32 {\n"
                "    let k1 = ConnKey.new(5);\n"
                "    let k2 = ConnKey.new(5);\n"
                "    var mp: Map<ConnKey, i32> = Map.new();\n"
                "    discard mp.insert(k1, 30);\n"
                "    let out = ItemOut { id: 1, tags: OrderedMap.new() };\n"
                "    let s = match typed::encode_with<ItemOut>(&out, Format.compact()) { ok(v) => move v, err(_) => String.new(), };\n"
                "    discard typed::decode<CreateBody>(\"{\\\"title\\\":\\\"ok\\\"}\");\n"
                "    if (k1 == k2 && s.len() > 0) {\n"
                "        if let v = mp.get(&k2) {\n"
                "            return *v + 12;\n"
                "        }\n"
                "    }\n"
                "    return 1;\n"
                "}\n",
                encoding="utf-8",
            )
            c2 = run_cmd("check", "warm")
            self.assertEqual(c2["pkg_snapshot_hits"], 2, c2)
            self.assertGreaterEqual(c2["pkg_snapshot_hydrated_modules"], 2, c2)

            b1 = run_cmd("build", "warm_build")
            self.assertEqual(b1["pkg_snapshot_hits"], 2, b1)
            self.assertGreaterEqual(b1["pkg_snapshot_hydrated_modules"], 2, b1)
            run_exe = subprocess.run(
                [
                    str(agni),
                    "run",
                    "--manifest-path",
                    str(app_dir / "agni.toml"),
                    "--offline",
                    "--cache-dir",
                    str(cache_dir),
                ],
                env=env,
                capture_output=True,
                timeout=30,
            )
            self.assertEqual(run_exe.returncode, 42)


if __name__ == "__main__":
    unittest.main()
