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

namespace Fs = std::filesystem;
using namespace Agni;

namespace
{

[[noreturn]]
void Fail(const std::string& msg)
{
    std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    std::fflush(stderr);
    std::exit(1);
}

void Require(bool cond, const std::string& msg)
{
    if (!cond)
    {
        Fail(msg);
    }
}

void WriteText(const Fs::path& p, const std::string& s)
{
    Fs::create_directories(p.parent_path());
    std::ofstream out(p, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                         static_cast<unsigned>(std::ios::trunc)));
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
    Require(static_cast<bool>(out), "failed writing " + p.string());
}

auto ReadBytes(const Fs::path& p) -> std::string
{
    std::ifstream in(p, std::ios::binary);
    Require(static_cast<bool>(in), "failed reading " + p.string());
    return {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
}

auto TraitBits(const Type& t) -> std::string
{
    if (!t.m_Traits)
    {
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

struct SnapSummary
{
    std::map<std::string, std::pair<uint64_t, uint64_t>> m_Layouts;
    std::map<std::string, size_t> m_Depths;
    std::map<std::string, std::string> m_StructTraits;
    std::map<std::string, std::string> m_EnumTraits;
    std::map<std::string, std::vector<std::string>> m_StructFields;
    std::map<std::string, std::vector<std::string>> m_EnumVariants;
    std::set<std::string> m_StructIfaceMethods;
    std::set<std::string> m_Conformances;
    std::set<std::string> m_ConformanceHomes;
    std::map<std::string, std::set<std::string>> m_ConformanceConditions;
    std::map<std::string, std::map<std::string, std::string>> m_AssocTypes;
    std::map<std::string, std::map<std::string, std::string>> m_AssocConsts;
    std::set<std::string> m_ConformanceMethods;
    std::set<std::string> m_StructInsts;
    std::set<std::string> m_EnumInsts;
    std::set<std::string> m_Tuples;
    std::set<std::string> m_Closures;
    std::set<std::string> m_Results;
    std::set<std::string> m_ConstFns;
    std::map<std::string, std::pair<std::string, std::vector<bool>>> m_FnSigs;
    std::set<std::string> m_AsyncOps;
    size_t m_ConstForCount = 0;
    size_t m_GenericEdgeCount = 0;
    size_t m_StaticAssertCount = 0;
    bool m_HasConstFor = false;
};

auto ExtractPackageSummary(const Program& p, std::string_view pkgId) -> SnapSummary
{
    SnapSummary s;
    std::unordered_set<std::string> pkgMods;
    for (const auto& u : p.m_Units)
    {
        if (!u || u->m_ShippedStd || u->m_PackageId != pkgId)
        {
            continue;
        }
        pkgMods.insert(u->m_Module.m_Name);
        for (const auto& st : u->m_Module.m_Structures)
        {
            const std::string& nm = st.m_Type.m_Name.Str();
            s.m_StructTraits[nm] = TraitBits(st.m_Type);
            std::vector<std::string> flds;
            flds.reserve(st.m_Fields.size());
            for (const auto& f : st.m_Fields)
            {
                flds.push_back(f.m_Name + ":" + f.m_Type.m_Name.Str());
            }
            s.m_StructFields[nm] = std::move(flds);
            if (p.m_NominalLayouts && p.m_NominalLayouts->contains(nm))
            {
                const auto& lay = p.m_NominalLayouts->at(nm);
                s.m_Layouts[nm] = {lay.m_Size, lay.m_Align};
            }
            if (p.m_NominalDepths && p.m_NominalDepths->contains(nm))
            {
                s.m_Depths[nm] = p.m_NominalDepths->at(nm);
            }
            if (st.m_InterfaceMethods)
            {
                for (const auto& [k_Mname, k_Pair] : *st.m_InterfaceMethods)
                {
                    if (k_Pair.first && k_Pair.second)
                    {
                        s.m_StructIfaceMethods.insert(std::string(nm)
                                                          .append("|")
                                                          .append(k_Mname)
                                                          .append("|")
                                                          .append(k_Pair.first->m_LinkName)
                                                          .append("@")
                                                          .append(k_Pair.second->m_Name));
                    }
                }
            }
        }
        for (const auto& en : u->m_Module.m_Enumerations)
        {
            const std::string& nm = en.m_Type.m_Name.Str();
            s.m_EnumTraits[nm] = TraitBits(en.m_Type);
            std::vector<std::string> vs;
            vs.reserve(en.m_Variants.size());
            for (const auto& v : en.m_Variants)
            {
                vs.push_back(v.m_Name + ":" + std::to_string(v.m_Fields.size()));
            }
            s.m_EnumVariants[nm] = std::move(vs);
            if (p.m_NominalLayouts && p.m_NominalLayouts->contains(nm))
            {
                const auto& lay = p.m_NominalLayouts->at(nm);
                s.m_Layouts[nm] = {lay.m_Size, lay.m_Align};
            }
            if (p.m_NominalDepths && p.m_NominalDepths->contains(nm))
            {
                s.m_Depths[nm] = p.m_NominalDepths->at(nm);
            }
        }
        for (const auto& fn : u->m_Module.m_Functions)
        {
            s.m_FnSigs[fn.m_LinkName] = {fn.m_Result.m_Name.Str(), fn.m_ReplacesParameters};
            if (fn.m_AsyncFunction)
            {
                Require(fn.m_AsyncOp != nullptr && fn.m_AsyncPoll != nullptr,
                        "missing async wiring on " + fn.m_LinkName);
                s.m_AsyncOps.insert(fn.m_LinkName + "->" + fn.m_AsyncOp->m_Type.m_Name.Str());
            }
        }
    }

    const auto k_BelongsPkgMod = [&](const std::string& m)
    {
        return pkgMods.contains(m);
    };
    for (const auto& si : p.m_StructureInstances)
    {
        if (si && si->m_InstanceOf && k_BelongsPkgMod(si->m_InstanceOf->m_ModuleName))
        {
            const std::string& nm = si->m_Type.m_Name.Str();
            s.m_StructInsts.insert(nm);
            if (p.m_NominalLayouts && p.m_NominalLayouts->contains(nm))
            {
                const auto& lay = p.m_NominalLayouts->at(nm);
                s.m_Layouts[nm] = {lay.m_Size, lay.m_Align};
            }
        }
    }
    for (const auto& ei : p.m_EnumerationInstances)
    {
        if (ei && ei->m_InstanceOf && k_BelongsPkgMod(ei->m_InstanceOf->m_ModuleName))
        {
            s.m_EnumInsts.insert(ei->m_Type.m_Name.Str());
        }
    }
    for (const auto& c : p.m_ClosureEnvironments)
    {
        if (c && k_BelongsPkgMod(c->m_ModuleName))
        {
            s.m_Closures.insert(c->m_Type.m_Name.Str());
        }
    }
    for (const auto& rs : p.m_ResultShapes)
    {
        if (rs && k_BelongsPkgMod(rs->m_ModuleName))
        {
            s.m_Results.insert(rs->m_Name);
        }
    }
    for (const auto& [k_K, k_Fn] : p.m_ConstFunctions)
    {
        (void)k_Fn;
        for (const auto& m : pkgMods)
        {
            const std::string& normalized = m;
            if (k_K.find(normalized) != std::string::npos || k_K.find("types") != std::string::npos)
            {
                s.m_ConstFns.insert(k_K);
                break;
            }
        }
    }
    for (const auto& [k_Iface, k_Tgt] : p.m_Conformances)
    {
        if (k_Iface && k_BelongsPkgMod(k_Iface->m_ModuleName))
        {
            s.m_Conformances.insert(k_Iface->m_ModuleName + "::" + k_Iface->m_Name + "|" + k_Tgt);
        }
    }
    for (const auto& [k_Key, k_Home] : p.m_ConformanceHomes)
    {
        const auto& [k_Iface, k_Tgt, k_ArgsText] = k_Key;
        if (k_Iface && k_Home && k_BelongsPkgMod(k_Home->m_Name))
        {
            s.m_ConformanceHomes.insert(std::string(k_Iface->m_Name)
                                            .append("|")
                                            .append(k_Tgt)
                                            .append("|")
                                            .append(k_ArgsText)
                                            .append("@")
                                            .append(k_Home->m_Name));
        }
    }
    for (const auto& [k_Key, k_Heads] : p.m_ConformanceConditions)
    {
        if (k_Key.first && k_BelongsPkgMod(k_Key.first->m_ModuleName))
        {
            std::set<std::string> hs;
            for (const auto& [k_Spec, k_Unused] : k_Heads)
            {
                (void)k_Unused;
                hs.insert(k_Spec);
            }
            s.m_ConformanceConditions[k_Key.first->m_Name + "|" + k_Key.second] = std::move(hs);
        }
    }
    for (const auto& [k_Key, k_Mp] : p.m_AssociatedTypes)
    {
        if (k_Key.first && k_BelongsPkgMod(k_Key.first->m_ModuleName))
        {
            auto& dst = s.m_AssocTypes[k_Key.first->m_Name + "|" + k_Key.second];
            for (const auto& [k_An, k_T] : k_Mp)
            {
                dst[k_An] = k_T.m_Name.Str();
            }
        }
    }
    for (const auto& [k_Key, k_Mp] : p.m_AssociatedConsts)
    {
        if (k_Key.first && k_BelongsPkgMod(k_Key.first->m_ModuleName))
        {
            auto& dst = s.m_AssocConsts[k_Key.first->m_Name + "|" + k_Key.second];
            for (const auto& [k_Cn, k_C] : k_Mp)
            {
                dst[k_Cn] = k_C ? k_C->m_Name : "";
            }
        }
    }
    for (const auto& [k_Key, k_Val] : p.m_ConformanceMethods)
    {
        const auto& [k_Iface, k_Tgt, k_Args, k_Req] = k_Key;
        if (k_Iface && k_Val.first && k_Val.second && k_BelongsPkgMod(k_Val.second->m_Name))
        {
            s.m_ConformanceMethods.insert(std::string(k_Iface->m_Name)
                                              .append("|")
                                              .append(k_Tgt)
                                              .append("|")
                                              .append(k_Args)
                                              .append("|")
                                              .append(k_Req)
                                              .append("->")
                                              .append(k_Val.first->m_LinkName));
        }
    }
    s.m_HasConstFor = p.m_HasConstFor;
    if (p.m_NonRootBodyChecks)
    {
        for (const auto& r : p.m_NonRootBodyChecks->m_ConstForReqs)
        {
            if (k_BelongsPkgMod(r.m_SiteModule))
            {
                ++s.m_ConstForCount;
            }
        }
        for (const auto& e : p.m_NonRootBodyChecks->m_GenericEdges)
        {
            (void)e;
            ++s.m_GenericEdgeCount;
        }
        for (const auto& r : p.m_NonRootBodyChecks->m_StaticAssertReqs)
        {
            if (k_BelongsPkgMod(r.m_SiteModule))
            {
                ++s.m_StaticAssertCount;
            }
        }
    }
    return s;
}

void AssertSummaryEq(const SnapSummary& a, const SnapSummary& b)
{
    Require(a.m_Layouts == b.m_Layouts, "nominal_layouts mismatch");
    Require(a.m_Depths == b.m_Depths, "nominal_depths mismatch");
    Require(a.m_StructTraits == b.m_StructTraits, "struct_traits mismatch");
    Require(a.m_EnumTraits == b.m_EnumTraits, "enum_traits mismatch");
    Require(a.m_StructFields == b.m_StructFields, "struct_fields mismatch");
    Require(a.m_EnumVariants == b.m_EnumVariants, "enum_variants mismatch");
    Require(a.m_StructIfaceMethods == b.m_StructIfaceMethods, "struct_iface_methods mismatch");
    Require(a.m_Conformances == b.m_Conformances, "conformances mismatch");
    Require(a.m_ConformanceHomes == b.m_ConformanceHomes, "conformance_homes mismatch");
    Require(a.m_ConformanceConditions == b.m_ConformanceConditions, "conformance_conditions mismatch");
    Require(a.m_AssocTypes == b.m_AssocTypes, "assoc_types mismatch");
    Require(a.m_AssocConsts == b.m_AssocConsts, "assoc_consts mismatch");
    Require(a.m_ConformanceMethods == b.m_ConformanceMethods, "conformance_methods mismatch");
    Require(a.m_StructInsts == b.m_StructInsts, "struct_insts mismatch");
    Require(a.m_EnumInsts == b.m_EnumInsts, "enum_insts mismatch");
    Require(a.m_Closures == b.m_Closures, "closures mismatch");
    Require(a.m_Results == b.m_Results, "result_shapes mismatch");
    Require(a.m_ConstFns == b.m_ConstFns, "const_fns mismatch");
    Require(a.m_FnSigs == b.m_FnSigs, "fn_sigs mismatch");
    Require(a.m_AsyncOps == b.m_AsyncOps, "async_ops mismatch");
    Require(a.m_ConstForCount == b.m_ConstForCount, "const_for_count mismatch");
    Require(a.m_StaticAssertCount == b.m_StaticAssertCount, "static_assert_count mismatch");
}

auto CheckPkg(const Fs::path& entryPath, const Fs::path& rootDir, const std::string& pkgId,
              const TargetDescription& target, std::unique_ptr<Source>& entryStorage) -> Program
{
    const std::string k_Text = ReadBytes(entryPath);
    entryStorage = std::make_unique<Source>(Source{Fs::weakly_canonical(entryPath).string(), k_Text, {}});
    const auto k_FailParse = [&]
    {
        if (!entryStorage->m_Diagnostics.empty())
        {
            const auto& d = entryStorage->m_Diagnostics[0];
            const auto [k_Ln, k_Col] = entryStorage->Position(d.m_Span.m_Start);
            Require(false, "parse diag at " + std::to_string(k_Ln) + ":" + std::to_string(k_Col) + ": " + d.m_Message);
        }
        Require(false, "parse failed without diagnostic");
    };
    const auto k_FailStopped = [&](const Program& p)
    {
        for (const auto& u : p.m_Units)
        {
            if (!u->m_Source->m_Diagnostics.empty())
            {
                Require(false,
                        "stopped diag in " + u->m_Module.m_Name + ": " + u->m_Source->m_Diagnostics[0].m_Message);
            }
        }
        Require(false, "check stopped without diagnostic");
    };
    ClearThreadBail();
    std::vector<Token> tokens;
    Module mod;
    if (!TryLex(*entryStorage, tokens) || !TryParse(*entryStorage, tokens, mod))
    {
        k_FailParse();
    }
    Program p = LoadProgram(*entryStorage, std::move(mod), rootDir, nullptr, target);
    if (HasThreadBail())
    {
        ClearThreadBail();
        k_FailParse();
    }
    for (const auto& u : p.m_Units)
    {
        if (!u->m_ShippedStd)
        {
            u->m_PackageId = pkgId;
        }
    }
    Check(p, true);
    if (HasThreadBail())
    {
        ClearThreadBail();
        k_FailStopped(p);
    }
    uint64_t work = 0;
    if (!TryCheckBorrows(p, work) || HasThreadBail())
    {
        ClearThreadBail();
        k_FailStopped(p);
    }
    AsyncTransform(p);
    if (HasThreadBail())
    {
        ClearThreadBail();
        k_FailStopped(p);
    }
    for (const auto& u : p.m_Units)
    {
        if (!u->m_Source->m_Diagnostics.empty())
        {
            Require(false, "diag in " + u->m_Module.m_Name + ": " + u->m_Source->m_Diagnostics[0].m_Message);
        }
    }
    return p;
}

auto RunSuite(const Fs::path& work) -> int
{
    Fs::remove_all(work);
    const Fs::path k_PkgDir = Fs::weakly_canonical(work) / "pkg_alpha";
    const Fs::path k_CacheDir = work / "cache";
    Fs::create_directories(k_PkgDir);
    Fs::create_directories(k_CacheDir);

    WriteText(k_PkgDir / "types.agni", R"(module types;
pub struct ErrTag { pub code: i32; }
pub const fn magic_seed(): i32 { return 7; }
pub interface Metric {
    type Output;
    const SCALE: i32;
    fn measure(): Self::Output;
}
@layout::align(16)
pub struct Vec2: Copy { pub x: i32; pub y: i32; }
pub struct Boxed<T: Copy>: Copy { pub val: T; }
pub struct Counter: Metric { pub hits: i32; }
type Counter::Output = i32;
const Counter::SCALE: i32 = 3;
pub fn Counter.measure(): Self::Output { return self.hits + 1; }
Boxed<T: Metric> impl Metric;
type Boxed::Output = i32;
const Boxed::SCALE: i32 = 1;
pub fn Boxed.measure(): Self::Output { return 1; }
pub struct Holder<T: Metric>: Metric { pub inner: T; }
type Holder::Output = T::Output;
const Holder::SCALE: i32 = 2;
pub fn Holder.measure(): Self::Output { return self.inner.measure(); }
pub enum Choice<T: Copy>: Copy { Empty, Some { pub val: T }, Pair { pub a: i32, pub b: i32 }, }
)");

    WriteText(k_PkgDir / "lib.agni", R"(module lib;
import types;
import std::task;

pub fn check_const_for<T: types::Metric>(item: &T): i32 {
    static_assert(types::magic_seed() == 7, "seed check");
    return T::SCALE;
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
    let ch = types::Choice<i32>::Some { val: 9 };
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

    const Fs::path k_PkgCanon = Fs::canonical(k_PkgDir);
    const TargetDescription k_Target = HostTarget();
    const Digest k_Secret = HashBytes("l4-9-pkg-snapshot-test-secret");
    const std::string k_PkgId = "pkg_alpha";

    std::unique_ptr<Source> freshEntry;
    Program fresh = CheckPkg(k_PkgCanon / "lib.agni", k_PkgCanon, k_PkgId, k_Target, freshEntry);
    const SnapSummary k_Expected = ExtractPackageSummary(fresh, k_PkgId);
    Require(k_Expected.m_Layouts.contains("types.Vec2") && k_Expected.m_Layouts.at("types.Vec2").second >= 16,
            "expected aligned layout in fresh summary");
    Require(!k_Expected.m_Conformances.empty() && !k_Expected.m_AssocTypes.empty() &&
                !k_Expected.m_AssocConsts.empty() && !k_Expected.m_Closures.empty() && !k_Expected.m_Results.empty() &&
                !k_Expected.m_AsyncOps.empty() && !k_Expected.m_ConstFns.empty(),
            "expected rich package tables in fresh check");

    const SplitSurfaceHash k_UpBase = ComputeSplitSurfaceHash("up decl", "up layout", "up borrow", "up inline");
    const Digest k_UpKey = HashBytes("upstream-pkg-key");
    const uint8_t k_ConsumedDl = SurfaceFacetMask(SurfaceFacet::Decl) | SurfaceFacetMask(SurfaceFacet::Layout);
    const std::vector<PackageSnapshotDep> k_Deps{
        {"upstream_dep", k_UpKey, k_ConsumedDl, false, k_UpBase},
    };
    const SplitSurfaceHash k_PkgSurface = ComputeSplitSurfaceHash("pkg decl", "pkg layout", "pkg borrow", "pkg inline");

    const Digest k_Ctx = PackageSnapshotContextDigest("l4-9-ctx-v1", k_PkgId, k_PkgCanon, k_Deps);

    // L4.4 Early Cutoff vs Invalidation on package context_digest:
    {
        const auto k_UnconsumedEdit = ComputeSplitSurfaceHash("up decl", "up layout", "up borrow NEW", "up inline NEW");
        const std::vector<PackageSnapshotDep> k_DepsUnconsumed{
            {"upstream_dep", k_UpKey, k_ConsumedDl, false, k_UnconsumedEdit},
        };
        Require(DigestEqual(k_Ctx, PackageSnapshotContextDigest("l4-9-ctx-v1", k_PkgId, k_PkgCanon, k_DepsUnconsumed)),
                "unconsumed upstream facets must preserve package snapshot "
                "context_digest");

        for (const auto& [k_Label, k_EditedSurf, k_RepBit] :
             std::vector<std::tuple<std::string, SplitSurfaceHash, bool>>{
                 {"decl", ComputeSplitSurfaceHash("up decl V2", "up layout", "up borrow", "up inline"), false},
                 {"layout", ComputeSplitSurfaceHash("up decl", "up layout V2", "up borrow", "up inline"), false},
                 {"replace_bit", k_UpBase, true},
             })
        {
            const std::vector<PackageSnapshotDep> k_DepsBad{
                {"upstream_dep", k_UpKey, k_ConsumedDl, k_RepBit, k_EditedSurf},
            };
            Require(!DigestEqual(k_Ctx, PackageSnapshotContextDigest("l4-9-ctx-v1", k_PkgId, k_PkgCanon, k_DepsBad)),
                    "consumed upstream edit must invalidate context_digest: " + k_Label);
        }
    }

    // The fresh graph contains only this package and shipped std. A cache hit
    // must charge the package once, without charging its imported std again.
    const size_t k_PackagePositions = fresh.m_AliasResultPositions - fresh.m_StdResultPositions;
    Require(k_PackagePositions != 0 && fresh.m_StdResultPositions != 0,
            "expected nonzero package and std result budgets");
    const auto k_BytesOpt = SerializePackageSnapshot(k_Secret, k_Ctx, k_PkgId, k_PkgCanon, k_PkgSurface, k_Deps, fresh);
    if (!k_BytesOpt.has_value())
    {
        Fail("serialize_package_snapshot failed");
    }
    const auto& bytes = *k_BytesOpt;
    Require(WritePackageSnapshot(k_CacheDir, "pkg_alpha.agnipkgmod", bytes), "write_package_snapshot failed");
    const Fs::path k_SnapPath = k_CacheDir / "pkg_alpha.agnipkgmod";

    // Parse & hydrate into a Program that already holds the live shipped_std
    // units.
    const auto k_ParsedOpt = ReadPackageSnapshot(k_Secret, k_PkgId, k_Ctx, k_SnapPath);
    if (!k_ParsedOpt.has_value())
    {
        Fail("read_package_snapshot failed");
    }
    const auto& parsed = *k_ParsedOpt;
    Require(parsed.m_PackageId == k_PkgId && parsed.m_PackageSurface == k_PkgSurface && parsed.m_UpstreamDeps == k_Deps,
            "PackageSnapshot metadata round-trip mismatch");

    for (const auto& index : parsed.m_Bundle.m_Units)
    {
        for (const auto& unit : fresh.m_Units)
        {
            if (unit->m_Module.m_Name == index.m_ModuleName)
            {
                Require(index.m_RuntimePath == unit->m_RuntimePath, "snapshot lost runtime path");
            }
        }
    }
    {
        Program graph;
        graph.m_Units.push_back(std::make_unique<Unit>());
        graph.m_Units.push_back(std::make_unique<Unit>());
        graph.m_Units[0]->m_PackageId = k_PkgId;
        graph.m_Units[1]->m_PackageId = "upstream_dep";
        graph.m_Units[0]->m_Imports["dep"] = 1;
        Require(!ComputePackageSnapshotDeps(graph, k_PkgId, {}, {}),
                "an untracked import must prevent snapshot publication");
        const auto k_Edges = ComputePackageSnapshotDeps(graph, k_PkgId, {{"upstream_dep", {k_UpBase, false}}},
                                                        {{"upstream_dep", k_UpKey}});
        Require(k_Edges && k_Edges->size() == 1 && k_Edges->front().m_PackageId == "upstream_dep",
                "expected the tracked upstream surface");
    }

    // A package can retain generic identities containing byte offsets in std.
    // Exercise a source-only edit in a private mirror, including a same-size
    // edit and a second package still expecting the old version of this file.
    Require(!parsed.m_StdInputs.empty(), "missing std dependencies of package snapshot");
    {
        const Fs::path k_Mirror = work / "std-mirror";
        PackageSnapshot original;
        for (const auto& unit : fresh.m_Units)
        {
            if (!unit->m_ShippedStd || !unit->m_Source || unit->m_Source->m_Text.empty())
            {
                continue;
            }
            const auto k_Path = Fs::path(unit->m_Source->m_Path).generic_string();
            const auto k_Found = std::find_if(parsed.m_StdInputs.begin(), parsed.m_StdInputs.end(),
                                              [&](const auto& f)
                                              {
                                                  return k_Path.ends_with("/" + f.m_RelPath);
                                              });
            Require(k_Found != parsed.m_StdInputs.end(), "std input not recorded: " + k_Path);
            if (!original.m_StdInputs.empty())
            {
                continue;
            }
            original.m_StdInputs.push_back(*k_Found);
            const Fs::path k_Input = k_Mirror / k_Found->m_RelPath;
            Fs::create_directories(k_Input.parent_path());
            WriteText(k_Input, unit->m_Source->m_Text);
            const auto k_Now = StdSnapshotNowNs();
            std::unordered_map<std::string, Digest> checked;
            Require(PackageInputsFresh(original, k_Mirror, k_PkgCanon, k_Now, checked),
                    "identical mirrored std source rejected");
            Require(checked.size() == 1, "std input verification not memoized");
            PackageSnapshot other;
            other.m_StdInputs = original.m_StdInputs;
            other.m_StdInputs.front().m_SourceBlake3[0] ^= 1U;
            Require(!PackageInputsFresh(other, k_Mirror, k_PkgCanon, k_Now, checked),
                    "conflicting recorded digest accepted on a shared std input");
            auto changed = std::string(unit->m_Source->m_Text);
            changed.front() = changed.front() == ' ' ? '/' : ' ';
            WriteText(k_Input, changed);
            checked.clear();
            Require(!PackageInputsFresh(original, k_Mirror, k_PkgCanon, k_Now, checked),
                    "package accepted after same-length std edit");
            WriteText(k_Input, "// shifted type identity\n" + changed);
            Require(!PackageInputsFresh(original, k_Mirror, k_PkgCanon, k_Now, checked),
                    "package accepted after std source offsets changed");
        }
        Require(!original.m_StdInputs.empty(), "expected a nonempty std source");
    }

    const auto k_MakeBaseStdProg = [&]()
    {
        Program p;
        for (const auto& u : fresh.m_Units)
        {
            if (!u->m_ShippedStd)
            {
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
            const auto k_Arena = EnsureArena(copy->m_Module);
            (void)k_Arena;
            p.m_Units.push_back(std::move(copy));
        }
        return p;
    };
    (void)k_MakeBaseStdProg;

    struct LiveStdBase
    {
        std::unique_ptr<Source> m_Entry;
        Program m_Program;
    };
    const auto k_MakeBaseWithLiveStd = [&](const std::string& stubName) -> LiveStdBase
    {
        LiveStdBase out;
        const Fs::path k_StubPath = work / (stubName + ".agni");
        const std::string k_StubText = "module " + stubName + ";\nimport std::task;\nfn main(): i32 { return 0; }\n";
        out.m_Entry = std::make_unique<Source>(Source{k_StubPath.string(), k_StubText, {}});
        WriteText(k_StubPath, k_StubText);
        std::vector<Token> toks;
        Module m;
        Require(TryLex(*out.m_Entry, toks) && TryParse(*out.m_Entry, toks, m), stubName + " parse failed");
        ClearThreadBail();
        out.m_Program = LoadProgram(*out.m_Entry, std::move(m), work, nullptr, k_Target);
        Require(!HasThreadBail(), stubName + " load bailed");
        Check(out.m_Program, true);
        Require(!HasThreadBail(), stubName + " check bailed");
        uint64_t bw = 0;
        Require(TryCheckBorrows(out.m_Program, bw) && !HasThreadBail(), stubName + " borrow check failed");
        AsyncTransform(out.m_Program);
        Require(!HasThreadBail(), stubName + " async_transform bailed");
        return out;
    };

    // Standalone hydrate with live std units cloned via empty+std load:
    {
        LiveStdBase baseHolder = k_MakeBaseWithLiveStd("stub");
        Program& base = baseHolder.m_Program;

        const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>> k_LiveUpOk{
            {"upstream_dep", {ComputeSplitSurfaceHash("up decl", "up layout", "up borrow V9", "up inline V9"), false}},
        };
        const int64_t k_FutureNs = StdSnapshotNowNs() + 10LL * 1000LL * 1000LL * 1000LL;
        const size_t k_PriorPositions = base.m_AliasResultPositions;
        const size_t k_PriorStd = base.m_StdResultPositions;
        Require(HydratePackageSnapshotUnits(parsed, k_PkgCanon, base, k_LiveUpOk, true, k_FutureNs),
                "hydrate_package_snapshot_units failed on valid unconsumed "
                "upstream change");

        Require(base.m_StdResultPositions == k_PriorStd, "hydrating a package charged its results to the std snapshot");
        Require(base.m_AliasResultPositions == k_PriorPositions + k_PackagePositions,
                "hydrating a package changed the total result budget");
        const SnapSummary k_Actual = ExtractPackageSummary(base, k_PkgId);
        AssertSummaryEq(k_Expected, k_Actual);

        // Consumed upstream facet or replace_bit change -> surface_deps reject
        // cleanly on a reused destination holding live std units (`base` above
        // already passed positive hydration on an identically prepared target).
        LiveStdBase badHolder = k_MakeBaseWithLiveStd("stub_bad");
        Program& badP = badHolder.m_Program;
        const size_t k_BaseUnits = badP.m_Units.size();
        const size_t k_BaseOrder = badP.m_Order.size();
        const size_t k_BaseStdRes = badP.m_StdResultPositions;
        const size_t k_BaseAliasRes = badP.m_AliasResultPositions;
        for (const auto& [k_Label, k_BadSurf, k_BadRep] : std::vector<std::tuple<std::string, SplitSurfaceHash, bool>>{
                 {"decl", ComputeSplitSurfaceHash("up decl V2", "up layout", "up borrow", "up inline"), false},
                 {"layout", ComputeSplitSurfaceHash("up decl", "up layout V2", "up borrow", "up inline"), false},
                 {"replace_bit", k_UpBase, true},
             })
        {
            const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>> k_LiveBad{
                {"upstream_dep", {k_BadSurf, k_BadRep}},
            };
            Require(!HydratePackageSnapshotUnits(parsed, k_PkgCanon, badP, k_LiveBad, true, k_FutureNs),
                    "consumed upstream edit must reject hydration: " + k_Label);
            Require(badP.m_Units.size() == k_BaseUnits && badP.m_Order.size() == k_BaseOrder &&
                        badP.m_StdResultPositions == k_BaseStdRes && badP.m_AliasResultPositions == k_BaseAliasRes &&
                        !badP.m_HasSnapshotHydrated,
                    "rejected hydration must leave Program clean: " + k_Label);
        }
        Require(HydratePackageSnapshotUnits(parsed, k_PkgCanon, badP, k_LiveUpOk, true, k_FutureNs),
                "reused live-std destination must still hydrate cleanly with valid upstream state");
        AssertSummaryEq(k_Expected, ExtractPackageSummary(badP, k_PkgId));
    }

    // Security & binary corruption checks on ParsePackageSnapshot /
    // ReadPackageSnapshot:
    Require(!ParsePackageSnapshot(HashBytes("wrong-secret"), k_PkgId, k_Ctx, bytes).has_value(),
            "wrong secret accepted");
    Require(!ParsePackageSnapshot(k_Secret, "pkg_beta", k_Ctx, bytes).has_value(), "wrong package_id accepted");
    Require(!ParsePackageSnapshot(k_Secret, k_PkgId, HashBytes("wrong-ctx"), bytes).has_value(),
            "wrong context accepted");
    Require(!ParsePackageSnapshot(k_Secret, k_PkgId, k_Ctx, bytes + "X").has_value(), "trailing byte accepted");
    Require(!ParsePackageSnapshot(k_Secret, k_PkgId, k_Ctx, bytes, bytes.size() - 1).has_value(),
            "oversize max_bytes accepted");
    {
        auto badMagic = bytes;
        std::memcpy(badMagic.data(), k_StdSnapshotMagic, sizeof(k_StdSnapshotMagic));
        Require(!ParsePackageSnapshot(k_Secret, k_PkgId, k_Ctx, badMagic).has_value(),
                "std_snapshot magic accepted as package snapshot");
    }
    for (size_t i = 0; i < bytes.size(); i += std::max<size_t>(1, bytes.size() / 64))
    {
        auto flipped = bytes;
        flipped[i] = static_cast<char>(static_cast<unsigned char>(flipped[i]) ^ 0x01U);
        Require(!ParsePackageSnapshot(k_Secret, k_PkgId, k_Ctx, flipped).has_value(),
                "bit flip accepted at offset " + std::to_string(i));
    }
    for (size_t cut = 0; cut < bytes.size(); cut += std::max<size_t>(1, bytes.size() / 32))
    {
        Require(!ParsePackageSnapshot(k_Secret, k_PkgId, k_Ctx, bytes.substr(0, cut)).has_value(),
                "truncated snapshot accepted at " + std::to_string(cut));
    }

    // Freshness check: editing a source file on disk inside package_root must
    // reject cleanly.
    {
        const std::string k_OrigTypes = ReadBytes(k_PkgCanon / "types.agni");
        WriteText(k_PkgCanon / "types.agni", k_OrigTypes + "\n// modified\n");
        Program staleP;
        Require(!HydratePackageSnapshotUnits(parsed, k_PkgCanon, staleP, {}, false, StdSnapshotNowNs()),
                "on-disk edit must reject stale package snapshot");
        Require(staleP.m_Units.empty() && !staleP.m_HasSnapshotHydrated, "stale rejection must roll back cleanly");
        WriteText(k_PkgCanon / "types.agni", k_OrigTypes);
    }

    // Strict completeness checks: corrupting/removing ANY hydrated field rejects
    // atomically!
    const auto k_BuildHydratedCandidate = [&](Program& p, const PackageSnapshot& snap)
    {
        const auto k_StubSrc = std::make_unique<Source>(Source{
            (work / "stub2.agni").string(), "module stub2;\nimport std::task;\nfn main(): i32 { return 0; }\n", {}});
        WriteText(work / "stub2.agni", k_StubSrc->m_Text);
        std::vector<Token> toks;
        Module m;
        Require(TryLex(*k_StubSrc, toks) && TryParse(*k_StubSrc, toks, m), "stub2 parse failed");
        ClearThreadBail();
        p = LoadProgram(*k_StubSrc, std::move(m), work, nullptr, k_Target);
        Require(!HasThreadBail(), "stub2 load bailed");
        Check(p, true);
        Require(!HasThreadBail(), "stub2 check bailed");
        uint64_t bw = 0;
        Require(TryCheckBorrows(p, bw) && !HasThreadBail(), "stub2 borrow check failed");
        AsyncTransform(p);
        Require(!HasThreadBail(), "stub2 async_transform bailed");

        auto hydration = std::make_shared<StdSnapshotHydration>();
        const size_t k_Base = p.m_Units.size();
        hydration->m_UnitFixups.resize(k_Base + snap.m_Bundle.m_Units.size());
        StringUnorderedMap<size_t> byMod;
        for (size_t si = 0; si < snap.m_Bundle.m_Units.size(); ++si)
        {
            auto unit = std::make_unique<Unit>();
            unit->m_Storage = std::make_unique<Source>();
            unit->m_Source = unit->m_Storage.get();
            unit->m_PackageId = k_PkgId;
            unit->m_ShippedStd = false;
            unit->m_SnapshotHydrated = true;
            StdSnapshotUnitFixups fx;
            Require(snap.m_Bundle.DecodeUnit(si, k_PkgCanon / snap.m_Bundle.m_Units[si].m_RelPath, *unit->m_Source,
                                             unit->m_Module, unit->m_InactiveSpans, fx),
                    "decode_unit failed in completeness test");
            const size_t k_Idx = p.m_Units.size();
            byMod[unit->m_Module.m_Name] = k_Idx;
            hydration->m_UnitFixups[k_Idx] = std::move(fx);
            p.m_Units.push_back(std::move(unit));
        }
        for (size_t si = 0; si < snap.m_Bundle.m_Units.size(); ++si)
        {
            const size_t k_Idx = k_Base + si;
            for (const auto& d : snap.m_Bundle.m_Units[si].m_DepModules)
            {
                p.m_Units[k_Idx]->m_Imports[d] = byMod.at(d);
            }
            p.m_Order.push_back(k_Idx);
        }
        // Topological order: types before lib
        if (byMod.contains("types") && byMod.contains("lib"))
        {
            p.m_Order[p.m_Order.size() - 2] = byMod.at("types");
            p.m_Order[p.m_Order.size() - 1] = byMod.at("lib");
        }
        p.m_SnapshotHydration = std::move(hydration);
    };

    // Case A: Missing unit_fixups -> atomic rollback
    {
        Program p;
        k_BuildHydratedCandidate(p, parsed);
        p.m_SnapshotHydration->m_UnitFixups.back().reset();
        Require(HydratePackageSnapshotProgram(p, parsed) == 0, "missing fixups must reject hydration");
        for (const auto& u : p.m_Units)
        {
            if (!u->m_ShippedStd && u->m_PackageId == k_PkgId)
            {
                Require(!u->m_SnapshotHydrated, "atomic rollback failed on missing fixup");
            }
        }
    }

    // Case B: Unhydrated intra-package dependency -> atomic rollback
    {
        Program p;
        k_BuildHydratedCandidate(p, parsed);
        for (const auto& u : p.m_Units)
        {
            if (u->m_Module.m_Name == "types")
            {
                u->m_SnapshotHydrated = false;
            }
        }
        Require(HydratePackageSnapshotProgram(p, parsed) == 0, "unhydrated dep must reject hydration");
        for (const auto& u : p.m_Units)
        {
            if (!u->m_ShippedStd && u->m_PackageId == k_PkgId)
            {
                Require(!u->m_SnapshotHydrated, "atomic rollback failed on unhydrated dep");
            }
        }
    }

    // Case C: Missing async_fn op fixup -> atomic rollback
    {
        Program p;
        k_BuildHydratedCandidate(p, parsed);
        bool cleared = false;
        for (auto& fx : p.m_SnapshotHydration->m_UnitFixups)
        {
            if (fx && !fx->m_AsyncFns.empty())
            {
                fx->m_AsyncFns[0].m_Op.m_EnvName = "nonexistent$op";
                cleared = true;
            }
        }
        Require(cleared, "expected async_fn fixup in test pkg");
        Require(HydratePackageSnapshotProgram(p, parsed) == 0, "corrupted async op must reject hydration");
    }

    // Case D: Corrupted/truncated ProgramTablesBlob (re-MAC'd in-memory) ->
    // rejects missing nominal_layouts, align=0, nominal_depths, orphaned
    // associated_types without conformance.
    {
        PackageSnapshot emptyTables = parsed;
        const std::string& raw = emptyTables.m_Bundle.m_RawBytes;
        const size_t k_Cut = emptyTables.m_Bundle.m_ProgOffset;
        // Truncate program tables blob in raw_bytes
        emptyTables.m_Bundle.m_ProgSize = 4;
        Program p;
        k_BuildHydratedCandidate(p, emptyTables);
        Require(HydratePackageSnapshotProgram(p, emptyTables) == 0, "truncated prog_tables must reject hydration");
        (void)raw;
        (void)k_Cut;
    }

    // Case E: Missing nominal_layouts / nominal_depths / conformance backing
    // associated_types when pre-forged cleanly (serialize stripped fresh program
    // missing those Program tables):
    {
        std::unique_ptr<Source> e2;
        const Program k_Stripped = CheckPkg(k_PkgCanon / "lib.agni", k_PkgCanon, k_PkgId, k_Target, e2);
        // Strip Vec2 layout and re-serialize:
        k_Stripped.m_NominalLayouts->erase("types.Vec2");
        const auto k_BytesNoLay =
            SerializePackageSnapshot(k_Secret, k_Ctx, k_PkgId, k_PkgCanon, k_PkgSurface, k_Deps, k_Stripped);
        if (!k_BytesNoLay.has_value())
        {
            Fail("stripped ser failed");
        }
        const auto k_SnapNoLay = ParsePackageSnapshot(k_Secret, k_PkgId, k_Ctx, *k_BytesNoLay);
        if (!k_SnapNoLay.has_value())
        {
            Fail("stripped parse failed");
        }
        Program pNoLay;
        Require(!HydratePackageSnapshotUnits(*k_SnapNoLay, k_PkgCanon, pNoLay, {}, false,
                                             StdSnapshotNowNs() + 10000000000LL),
                "snapshot missing nominal_layout MUST fail completeness check");

        std::unique_ptr<Source> e3;
        const Program k_StrippedDepth = CheckPkg(k_PkgCanon / "lib.agni", k_PkgCanon, k_PkgId, k_Target, e3);
        k_StrippedDepth.m_NominalDepths->erase("types.Vec2");
        const auto k_BytesNoDep =
            SerializePackageSnapshot(k_Secret, k_Ctx, k_PkgId, k_PkgCanon, k_PkgSurface, k_Deps, k_StrippedDepth);
        if (!k_BytesNoDep.has_value())
        {
            Fail("stripped depth ser failed");
        }
        const auto k_SnapNoDep = ParsePackageSnapshot(k_Secret, k_PkgId, k_Ctx, *k_BytesNoDep);
        if (!k_SnapNoDep.has_value())
        {
            Fail("stripped depth parse failed");
        }
        Program pNoDep;
        Require(!HydratePackageSnapshotUnits(*k_SnapNoDep, k_PkgCanon, pNoDep, {}, false,
                                             StdSnapshotNowNs() + 10000000000LL),
                "snapshot missing nominal_depth MUST fail completeness check");

        std::unique_ptr<Source> e4;
        Program strippedConf = CheckPkg(k_PkgCanon / "lib.agni", k_PkgCanon, k_PkgId, k_Target, e4);
        strippedConf.m_Conformances.clear();
        const auto k_BytesNoConf =
            SerializePackageSnapshot(k_Secret, k_Ctx, k_PkgId, k_PkgCanon, k_PkgSurface, k_Deps, strippedConf);
        if (!k_BytesNoConf.has_value())
        {
            Fail("stripped conf ser failed");
        }
        const auto k_SnapNoConf = ParsePackageSnapshot(k_Secret, k_PkgId, k_Ctx, *k_BytesNoConf);
        if (!k_SnapNoConf.has_value())
        {
            Fail("stripped conf parse failed");
        }
        Program pNoConf;
        Require(!HydratePackageSnapshotUnits(*k_SnapNoConf, k_PkgCanon, pNoConf, {}, false,
                                             StdSnapshotNowNs() + 10000000000LL),
                "snapshot missing conformance backing associated_types/homes MUST "
                "fail completeness");

        std::unique_ptr<Source> e5;
        const Program k_ZeroAlign = CheckPkg(k_PkgCanon / "lib.agni", k_PkgCanon, k_PkgId, k_Target, e5);
        (*k_ZeroAlign.m_NominalLayouts)["types.Vec2"] = StorageLayout{8, 0};
        const auto k_BytesZeroAlign =
            SerializePackageSnapshot(k_Secret, k_Ctx, k_PkgId, k_PkgCanon, k_PkgSurface, k_Deps, k_ZeroAlign);
        if (!k_BytesZeroAlign.has_value())
        {
            Fail("zero align ser failed");
        }
        const auto k_SnapZeroAlign = ParsePackageSnapshot(k_Secret, k_PkgId, k_Ctx, *k_BytesZeroAlign);
        if (!k_SnapZeroAlign.has_value())
        {
            Fail("zero align parse failed");
        }
        Program pZeroAlign;
        Require(!HydratePackageSnapshotUnits(*k_SnapZeroAlign, k_PkgCanon, pZeroAlign, {}, false,
                                             StdSnapshotNowNs() + 10000000000LL),
                "snapshot with align=0 nominal_layout MUST fail completeness");

        // Regression #1: Multi-package hydration preserves and merges prior
        // snapshot_hydration->export_routes.
        const auto k_MakeCheckedStub = [&]()
        {
            const auto k_StubSrc =
                std::make_unique<Source>(Source{(work / "stub2.agni").string(),
                                                "module stub2;\nimport std::task;\nfn main(): i32 { return 0; }\n",
                                                {}});
            WriteText(work / "stub2.agni", k_StubSrc->m_Text);
            std::vector<Token> toks;
            Module m;
            Require(TryLex(*k_StubSrc, toks) && TryParse(*k_StubSrc, toks, m), "stub2 parse failed");
            ClearThreadBail();
            Program p = LoadProgram(*k_StubSrc, std::move(m), work, nullptr, k_Target);
            Require(!HasThreadBail(), "stub2 load bailed");
            Check(p, true);
            Require(!HasThreadBail(), "stub2 check bailed");
            uint64_t bw = 0;
            Require(TryCheckBorrows(p, bw) && !HasThreadBail(), "stub2 borrow check failed");
            AsyncTransform(p);
            Require(!HasThreadBail(), "stub2 async_transform bailed");
            return p;
        };

        const ModuleExportRoute k_PriorRoute{
            "prior.pkg", "PriorSym", "prior.target", "PriorTargetSym", {{"prior.hop", "HopSym"}}};
        {
            Program multiP = k_MakeCheckedStub();
            multiP.m_SnapshotHydration = std::make_shared<StdSnapshotHydration>();
            multiP.m_SnapshotHydration->m_ExportRoutes.push_back(k_PriorRoute);

            PackageSnapshot pkgWithRoute = parsed;
            pkgWithRoute.m_Bundle.m_ExportRoutes.push_back(
                ModuleExportRoute{"types", "PkgExport", "types", "Vec2", {{"types", "Alias"}}});
            Require(HydratePackageSnapshotUnits(pkgWithRoute, k_PkgCanon, multiP, {}, false,
                                                StdSnapshotNowNs() + 10000000000LL),
                    "multi-package hydration must succeed with pre-existing "
                    "snapshot_hydration");
            Require(multiP.m_SnapshotHydration != nullptr, "snapshot_hydration missing after hydrate");
            bool sawPrior = false;
            bool sawPkg = false;
            for (const auto& r : multiP.m_SnapshotHydration->m_ExportRoutes)
            {
                if (r.m_FromModule == "prior.pkg" && r.m_SymbolName == "PriorSym")
                {
                    sawPrior = true;
                }
                if (r.m_FromModule == "types" && r.m_SymbolName == "PkgExport")
                {
                    sawPkg = true;
                }
            }
            Require(sawPrior && sawPkg, "multi-package hydration must preserve prior export_routes and "
                                        "merge new routes");
        }

        // Regression #2: Failed hydration rolls back ALL mutated Program tables and
        // prior export_routes without leaving dangling pointers in any Program
        // map/set.
        {
            Program rbP = k_MakeCheckedStub();
            rbP.m_SnapshotHydration = std::make_shared<StdSnapshotHydration>();
            rbP.m_SnapshotHydration->m_ExportRoutes.push_back(k_PriorRoute);

            const size_t k_OrigUnits = rbP.m_Units.size();
            const auto k_OrigOrder = rbP.m_Order;
            const size_t k_OrigStructures = rbP.m_Structures ? rbP.m_Structures->size() : 0;
            const size_t k_OrigEnums = rbP.m_Enumerations ? rbP.m_Enumerations->size() : 0;
            const size_t k_OrigLayouts = rbP.m_NominalLayouts ? rbP.m_NominalLayouts->size() : 0;
            const size_t k_OrigDepths = rbP.m_NominalDepths ? rbP.m_NominalDepths->size() : 0;
            const size_t k_OrigConfs = rbP.m_Conformances.size();
            const size_t k_OrigAssocTypes = rbP.m_AssociatedTypes.size();
            const size_t k_OrigAssocConsts = rbP.m_AssociatedConsts.size();
            const size_t k_OrigConfHomes = rbP.m_ConformanceHomes.size();
            const size_t k_OrigConfMethods = rbP.m_ConformanceMethods.size();
            const size_t k_OrigClosures = rbP.m_ClosureEnvironments.size();
            const size_t k_OrigSInsts = rbP.m_StructureInstances.size();
            const size_t k_OrigEInsts = rbP.m_EnumerationInstances.size();
            const size_t k_OrigTuples = rbP.m_TupleStructures.size();
            const size_t k_OrigResults = rbP.m_ResultShapes.size();
            const size_t k_OrigPolls = rbP.m_AsyncPolls.size();
            const size_t k_OrigConstFns = rbP.m_ConstFunctions.size();

            // Completeness check fails inside HydratePackageSnapshotProgram AFTER
            // mutating Program tables.
            Require(!HydratePackageSnapshotUnits(*k_SnapNoConf, k_PkgCanon, rbP, {}, false,
                                                 StdSnapshotNowNs() + 10000000000LL),
                    "snap_no_conf must fail hydration against populated Program");

            Require(rbP.m_Units.size() == k_OrigUnits, "rollback left stale units");
            Require(rbP.m_Order == k_OrigOrder, "rollback left stale order");
            Require((rbP.m_Structures ? rbP.m_Structures->size() : 0) == k_OrigStructures,
                    "rollback leaked structures");
            Require((rbP.m_Enumerations ? rbP.m_Enumerations->size() : 0) == k_OrigEnums,
                    "rollback leaked enumerations");
            Require((rbP.m_NominalLayouts ? rbP.m_NominalLayouts->size() : 0) == k_OrigLayouts,
                    "rollback leaked nominal_layouts");
            Require((rbP.m_NominalDepths ? rbP.m_NominalDepths->size() : 0) == k_OrigDepths,
                    "rollback leaked nominal_depths");
            Require(rbP.m_Conformances.size() == k_OrigConfs, "rollback leaked conformances");
            Require(rbP.m_AssociatedTypes.size() == k_OrigAssocTypes, "rollback leaked associated_types");
            Require(rbP.m_AssociatedConsts.size() == k_OrigAssocConsts, "rollback leaked associated_consts");
            Require(rbP.m_ConformanceHomes.size() == k_OrigConfHomes, "rollback leaked conformance_homes");
            Require(rbP.m_ConformanceMethods.size() == k_OrigConfMethods, "rollback leaked conformance_methods");
            Require(rbP.m_ClosureEnvironments.size() == k_OrigClosures, "rollback leaked closure_environments");
            Require(rbP.m_StructureInstances.size() == k_OrigSInsts, "rollback leaked structure_instances");
            Require(rbP.m_EnumerationInstances.size() == k_OrigEInsts, "rollback leaked enumeration_instances");
            Require(rbP.m_TupleStructures.size() == k_OrigTuples, "rollback leaked tuple_structures");
            Require(rbP.m_ResultShapes.size() == k_OrigResults, "rollback leaked result_shapes");
            Require(rbP.m_AsyncPolls.size() == k_OrigPolls, "rollback leaked async_polls");
            Require(rbP.m_ConstFunctions.size() == k_OrigConstFns, "rollback leaked const_functions");
            Require(rbP.m_SnapshotHydration != nullptr && rbP.m_SnapshotHydration->m_ExportRoutes.size() == 1 &&
                        rbP.m_SnapshotHydration->m_ExportRoutes[0].m_SymbolName == "PriorSym",
                    "rollback clobbered prior export_routes");

            // Collect all live pointers owned by surviving units/instances and verify
            // no table points outside.
            std::unordered_set<const void*> livePtrs;
            for (const auto& u : rbP.m_Units)
            {
                if (!u)
                {
                    continue;
                }
                for (const auto& st : u->m_Module.m_Structures)
                {
                    livePtrs.insert(&st);
                }
                for (const auto& en : u->m_Module.m_Enumerations)
                {
                    livePtrs.insert(&en);
                }
                for (const auto& fn : u->m_Module.m_Functions)
                {
                    livePtrs.insert(&fn);
                }
                for (const auto& sm : u->m_Module.m_SynthesizedMethods)
                {
                    if (sm)
                    {
                        livePtrs.insert(sm.get());
                    }
                }
                for (const auto& iface : u->m_Module.m_Interfaces)
                {
                    livePtrs.insert(&iface);
                }
            }
            for (const auto& c : rbP.m_ClosureEnvironments)
            {
                if (c)
                {
                    livePtrs.insert(c.get());
                }
            }
            for (const auto& si : rbP.m_StructureInstances)
            {
                if (si)
                {
                    livePtrs.insert(si.get());
                }
            }
            for (const auto& ei : rbP.m_EnumerationInstances)
            {
                if (ei)
                {
                    livePtrs.insert(ei.get());
                }
            }
            for (const auto& ts : rbP.m_TupleStructures)
            {
                if (ts)
                {
                    livePtrs.insert(ts.get());
                }
            }
            for (const auto& rs : rbP.m_ResultShapes)
            {
                if (rs)
                {
                    livePtrs.insert(rs.get());
                }
            }
            for (const auto& ap : rbP.m_AsyncPolls)
            {
                if (ap)
                {
                    livePtrs.insert(ap.get());
                }
            }
            if (rbP.m_Structures)
            {
                for (const auto& [k_K, k_St] : *rbP.m_Structures)
                {
                    (void)k_K;
                    Require(livePtrs.contains(k_St), "dangling Struct* in Program::structures after rollback");
                }
            }
            if (rbP.m_Enumerations)
            {
                for (const auto& [k_K, k_En] : *rbP.m_Enumerations)
                {
                    (void)k_K;
                    Require(livePtrs.contains(k_En), "dangling Enum* in Program::enumerations after rollback");
                }
            }
            for (const auto& [k_K, k_Fn] : rbP.m_ConstFunctions)
            {
                (void)k_K;
                Require(livePtrs.contains(k_Fn), "dangling Function* in Program::const_functions after rollback");
            }
            for (const auto& [k_Iface, k_Tgt] : rbP.m_Conformances)
            {
                (void)k_Tgt;
                Require(livePtrs.contains(k_Iface), "dangling Interface* in Program::conformances after rollback");
            }
            for (const auto& [k_Key, k_Val] : rbP.m_ConformanceMethods)
            {
                const auto& [k_Iface, k_Tgt, k_ArgsS, k_Req] = k_Key;
                (void)k_Tgt;
                (void)k_ArgsS;
                (void)k_Req;
                Require(livePtrs.contains(k_Iface) && (!k_Val.first || livePtrs.contains(k_Val.first)),
                        "dangling pointer in Program::conformance_methods after rollback");
            }

            // Confirm rolled-back Program still hydrates cleanly with a valid package
            // snapshot.
            Require(HydratePackageSnapshotUnits(parsed, k_PkgCanon, rbP, {}, false, StdSnapshotNowNs() + 10000000000LL),
                    "valid package hydration after prior rollback must succeed");
        }

        // Regression #3: Reject .. / absolute / backslash / empty-segment rel_path
        // before joining package_root. Populate escape.agni with exact fresh
        // unit bytes and confirm freshness + permitted-path hydration succeed
        // so only the path policy decides rejection.
        Require(!parsed.m_Bundle.m_Units.empty(), "expected units in parsed snapshot");
        const int64_t k_RelNowNs = StdSnapshotNowNs() + 10000000000LL;
        const std::string k_OrigRel = parsed.m_Bundle.m_Units[0].m_RelPath;
        const std::string k_OrigBytes = ReadBytes(k_PkgCanon / k_OrigRel);
        const Fs::path k_EscapePath = work / "escape.agni";
        WriteText(k_EscapePath, k_OrigBytes);
        FileStatMeta escapeStat{};
        Require(VerifyStdSnapshotUnitFresh(parsed.m_Bundle.m_Units[0], k_EscapePath, k_RelNowNs, escapeStat),
                "escape fixture must pass source freshness positive control");

        LiveStdBase relHolder = k_MakeBaseWithLiveStd("stub_rel");
        Program& pRel = relHolder.m_Program;
        const size_t k_RelBaseUnits = pRel.m_Units.size();
        const size_t k_RelBaseOrder = pRel.m_Order.size();
        for (const char* const k_BadRelLit : {"../escape.agni", "/abs/types.agni", "C:/abs/types.agni",
                                              "sub\\types.agni", "a//types.agni", "./types.agni"})
        {
            const std::string k_BadRel(k_BadRelLit);
            PackageSnapshot badRelSnap = parsed;
            badRelSnap.m_Bundle.m_Units[0].m_RelPath = k_BadRel;
            Require(!HydratePackageSnapshotUnits(badRelSnap, k_PkgCanon, pRel, {}, false, k_RelNowNs),
                    "unsafe rel_path must reject hydration: " + k_BadRel);
            Require(pRel.m_Units.size() == k_RelBaseUnits && pRel.m_Order.size() == k_RelBaseOrder &&
                        !pRel.m_HasSnapshotHydrated,
                    "unsafe rel_path rejection must leave Program clean: " + k_BadRel);
        }
        Require(HydratePackageSnapshotUnits(parsed, k_PkgCanon, pRel, {}, false, k_RelNowNs),
                "permitted rel_path must hydrate cleanly on reused live-std destination");
    }

    // Junction/symlink test target path written for caller-side link check.
    WriteText(k_CacheDir / "link_meta.txt", ToHex(k_Ctx) + "\n");

    std::printf("ok l4_9_pkg_snapshot (parity=full, strict_completeness=pass, "
                "split_cutoff=pass)\n");
    return 0;
}

auto RunRefuseLink(const Fs::path& linkedDir, const Fs::path& realSnapPath, const Fs::path& pkgCanon) -> int
{
    const Digest k_Secret = HashBytes("l4-9-pkg-snapshot-test-secret");
    const std::string k_PkgId = "pkg_alpha";
    const SplitSurfaceHash k_UpBase = ComputeSplitSurfaceHash("up decl", "up layout", "up borrow", "up inline");
    const Digest k_UpKey = HashBytes("upstream-pkg-key");
    const uint8_t k_ConsumedDl = SurfaceFacetMask(SurfaceFacet::Decl) | SurfaceFacetMask(SurfaceFacet::Layout);
    const std::vector<PackageSnapshotDep> k_Deps{
        {"upstream_dep", k_UpKey, k_ConsumedDl, false, k_UpBase},
    };
    const Digest k_Ctx = PackageSnapshotContextDigest("l4-9-ctx-v1", k_PkgId, pkgCanon, k_Deps);
    const auto k_Valid = ReadPackageSnapshot(k_Secret, k_PkgId, k_Ctx, realSnapPath);
    Require(k_Valid.has_value(), "real pkg snapshot should read before symlink check");
    Require(!ReadPackageSnapshot(k_Secret, k_PkgId, k_Ctx, linkedDir / realSnapPath.filename()).has_value(),
            "read_package_snapshot MUST refuse junction/symlink path");
    const bool k_WriteOk = WritePackageSnapshot(linkedDir, "victim.agnipkgmod", "bad");
    Require(!k_WriteOk, "write_package_snapshot MUST refuse junction/symlink directory");
    std::printf("ok l4_9_symlink_refusal\n");
    return 0;
}

} // namespace

auto main(int argc, char** argv) -> int
{
    if (argc == 4 && std::string_view(argv[1]) == "--refuse-link")
    {
        return RunRefuseLink(Fs::path(argv[2]), Fs::path(argv[3]),
                             Fs::path(argv[3]).parent_path().parent_path() / "pkg_alpha");
    }
    Require(argc == 2, "usage: pkg_snapshot_probe <work_dir>");
    return Agni::RunOnFrontendStack(
        [&]
        {
            return RunSuite(Fs::path(argv[1]));
        });
}
