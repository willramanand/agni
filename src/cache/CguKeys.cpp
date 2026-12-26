#include "cache/CguKeys.hpp"
#include "cache/CguKeysInternal.hpp"
#include "cache/DigestBytes.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/RecordFields.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"
#include "WorkCounts.hpp"

namespace Agni
{

using CacheInternal::AppendImportedSurfaces;
using CacheInternal::CollectBodyCallsStmt;
using CacheInternal::HashField;
using CacheInternal::LayoutText;

namespace
{
void HashPrefixedField(Hasher& hasher, std::string_view prefix, std::string_view value)
{
    char lenBuf[32];
    const size_t k_TotalLen = prefix.size() + value.size();
    const auto [k_LenEnd, k_Ec] = std::to_chars(lenBuf, lenBuf + sizeof(lenBuf) - 1, k_TotalLen);
    size_t lenChars = k_Ec == std::errc{} ? static_cast<size_t>(k_LenEnd - lenBuf) : 0;
    lenBuf[lenChars++] = ':';
    hasher.Update(lenBuf, lenChars).Update(prefix).Update(value);
}

void HashCountField(Hasher& hasher, std::string_view prefix, size_t count)
{
    char numBuf[32];
    const auto [k_NumEnd, k_Ec] = std::to_chars(numBuf, numBuf + sizeof(numBuf), count);
    const size_t k_NumLen = k_Ec == std::errc{} ? static_cast<size_t>(k_NumEnd - numBuf) : 0;
    HashPrefixedField(hasher, prefix, std::string_view(numBuf, k_NumLen));
}

void HashPairField(Hasher& hasher, size_t first, char sep, size_t second)
{
    char buf[64];
    const auto [k_FirstEnd, k_FirstEc] = std::to_chars(buf, buf + 20, first);
    size_t len = k_FirstEc == std::errc{} ? static_cast<size_t>(k_FirstEnd - buf) : 0;
    buf[len++] = sep;
    const auto [k_SecondEnd, k_SecondEc] = std::to_chars(buf + len, buf + sizeof(buf), second);
    if (k_SecondEc == std::errc{})
    {
        len = static_cast<size_t>(k_SecondEnd - buf);
    }
    HashField(hasher, std::string_view(buf, len));
}

void HashBitStringField(Hasher& hasher, const std::vector<bool>& bits, std::string& scratch)
{
    if (bits.size() <= 64)
    {
        char buf[64];
        size_t len = 0;
        for (const bool k_Bit : bits)
        {
            buf[len++] = k_Bit ? '1' : '0';
        }
        HashField(hasher, std::string_view(buf, len));
        return;
    }
    scratch.clear();
    scratch.reserve(bits.size());
    for (const bool k_Bit : bits)
    {
        scratch.push_back(k_Bit ? '1' : '0');
    }
    HashField(hasher, scratch);
}
} // namespace

auto UnitInputDigest(const Program& program, size_t index, uint64_t* sourceBytesHashed) -> std::string
{
    const auto& unit = *program.m_Units.at(index);
    const auto& text = unit.m_Source->m_Text;
    if (sourceBytesHashed)
    {
        *sourceBytesHashed += text.size();
    }
    Hasher hasher;
    hasher.Update("agni-cgu-unit-4\n"); // 4: import surfaces (P2 b5), 3: R5.3d
    HashField(hasher, unit.m_Source->m_Path);
    HashField(hasher, unit.m_PackageId);
    HashField(hasher, unit.m_RuntimePath);
    HashField(hasher, unit.m_Module.m_Name);
    HashField(hasher, HashBytes(text));
    // L4 (D642): each embedded file's path and bytes, so an edit rebuilds the
    // unit. Only units that embed add fields, so every other key stays as before.
    if (!unit.m_Embedded.empty())
    {
        HashCountField(hasher, "embeds=", unit.m_Embedded.size());
        for (const auto& file : unit.m_Embedded)
        {
            if (sourceBytesHashed)
            {
                *sourceBytesHashed += file.m_Bytes.size();
            }
            HashField(hasher, file.m_Path);
            HashField(hasher, HashBytes(file.m_Bytes));
        }
    }
    // H5.3a slice 2 (D-H5.8): the build evaluations its selection read, so a
    // profile / feature toggle misses exactly the units whose selection it can
    // change.
    if (!unit.m_Module.m_ConditionInputs.empty())
    {
        HashCountField(hasher, "conditions=", unit.m_Module.m_ConditionInputs.size());
        for (const auto& input : unit.m_Module.m_ConditionInputs)
        {
            HashField(hasher, input);
        }
    }
    // R5.3d: what each symbol import resolves to (a facade rebinding changes it
    // while the importer's text and every imported interface stay the same).
    const auto k_IdentitiesRes = ImportedSymbolIdentities(program, index, false);
    if (!k_IdentitiesRes)
    {
        std::fprintf(stderr, "internal error: %s\n", k_IdentitiesRes.error().c_str());
        std::fflush(stderr);
        std::abort();
    }
    HashField(hasher, *k_IdentitiesRes);
    AppendImportedSurfaces(hasher, program, index);
    const auto k_Digest = hasher.GetDigest();
    return CacheInternal::DigestBytes(k_Digest);
}

UnitInputs::UnitInputs(const Program& program, uint64_t* sourceBytesHashed, const std::vector<std::string>* precomputed)
    : m_Program(program), m_SourceBytesHashed(sourceBytesHashed), m_Precomputed(precomputed),
      m_Inputs(program.m_Units.size())
{
}
auto UnitInputs::operator()(size_t unit) -> const std::string&
{
    auto& slot = m_Inputs.at(unit);
    if (!slot)
    {
        if (m_Precomputed && unit < m_Precomputed->size())
        {
            slot.emplace((*m_Precomputed)[unit]);
        }
        else
        {
            slot.emplace(UnitInputDigest(m_Program, unit, m_SourceBytesHashed));
        }
    }
    return *slot;
}

auto UnitInputDigests(const Program& program, size_t workers, uint64_t* sourceBytesHashed) -> std::vector<std::string>
{
    const size_t k_Count = program.m_Units.size();
    // Phase 5B: compute per-unit interface_text + fingerprint + prefix hash in
    // parallel, then fold surface hashes in the exact serial post-order before
    // concurrent unit_input_digest reads.
    if (const auto k_Precomputed = PrecomputeInterfaceSurfaces(program, workers); !k_Precomputed)
    {
        std::fprintf(stderr, "internal error: %s\n", k_Precomputed.error().c_str());
        std::fflush(stderr);
        std::abort();
    }
    std::vector<std::string> digests(k_Count);
    std::vector<uint64_t> bytes(k_Count, 0);
    RunPool(workers, k_Count,
            [&](size_t i)
            {
                digests[i] = UnitInputDigest(program, i, &bytes[i]);
                return true;
            });
    if (sourceBytesHashed)
    {
        for (const auto k_B : bytes)
        {
            *sourceBytesHashed += k_B;
        }
    }
    return digests;
}

namespace
{

// Phase 3A: per-function digest of one generic template (`span` + `body` slice
// + exact start line/col so panic/debug locations match clean builds
// byte-for-byte; falls back to full `unit_input` for synthetic/out-of-range
// spans).
auto GenericTemplateDigest(const Program& program, size_t unitIndex, const Function& tmpl, UnitInputs& unitInput,
                           std::string& bitScratch) -> std::string
{
    const auto& unit = *program.m_Units.at(unitIndex);
    const auto& text = unit.m_Source->m_Text;
    const bool k_HasSpan = tmpl.m_Span.m_Start < tmpl.m_Span.m_End && tmpl.m_Span.m_End <= text.size();
    const bool k_HasBody = tmpl.m_Body && tmpl.m_Body->m_Span.m_Start < tmpl.m_Body->m_Span.m_End &&
                           tmpl.m_Body->m_Span.m_End <= text.size();
    Hasher hasher;
    hasher.Update("agni-cgu-generic-tmpl-1\n");
    HashField(hasher, tmpl.m_LinkName);
    if (!k_HasSpan || !k_HasBody)
    {
        HashField(hasher, "full-unit");
        HashField(hasher, unitInput(unitIndex));
    }
    else
    {
        const auto [k_FnLine, k_FnCol] = unit.m_Source->Position(tmpl.m_Span.m_Start);
        const auto [k_BodyLine, k_BodyCol] = unit.m_Source->Position(tmpl.m_Body->m_Span.m_Start);
        HashPairField(hasher, k_FnLine, ':', k_FnCol);
        HashPairField(hasher, k_BodyLine, ':', k_BodyCol);
        const size_t k_SliceStart = std::min(tmpl.m_Span.m_Start, tmpl.m_Body->m_Span.m_Start);
        const size_t k_SliceEnd = std::max(tmpl.m_Span.m_End, tmpl.m_Body->m_Span.m_End);
        HashField(hasher, std::string_view(text.data() + k_SliceStart, k_SliceEnd - k_SliceStart));
        HashField(hasher, tmpl.m_InlineHint);
        HashBitStringField(hasher, tmpl.m_ReplacesParameters, bitScratch);
        for (const auto& tf : tmpl.m_TargetFeatures)
        {
            HashField(hasher, tf);
        }
    }
    const auto k_Digest = hasher.GetDigest();
    return CacheInternal::DigestBytes(k_Digest);
}
} // namespace

auto CguKeys(const Digest& secret, const CguKeyContext& context, const Program& program, const Partition& cgus,
             UnitInputs& unitInput) -> std::vector<Digest>
{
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
    base.Update("agni-cgu-22\n");
    HashField(base, context.m_BuildId);
    HashField(base, context.m_LlvmIdentity);
    HashField(base, context.m_TargetJson);
    HashField(base, context.m_Triple);
    HashField(base, context.m_Option.substr(1));
    if (context.m_Option != "-O0")
    {
        // P2 a3: one whole-program CGU, or unit CGUs importing small callee bodies.
        HashPrefixedField(base, "cgus=", context.m_Cgus);
    }
    HashField(base, context.m_TraceResources ? "trace=1" : "trace=0");
    HashField(base, context.m_EmitLlvm ? "emit_llvm=1" : "emit_llvm=0");
    HashPrefixedField(base, "debug=", context.m_Debug);
    HashField(base, context.m_Remap);
    if (!context.m_Sanitize.empty())
    {
        HashPrefixedField(base, "sanitize=", context.m_Sanitize);
    }
    if (!context.m_UnsafeChecks.empty())
    {
        HashPrefixedField(base, "unsafe-checks=", context.m_UnsafeChecks);
    }
    if (!context.m_Library.empty())
    {
        HashPrefixedField(base, "library=", context.m_Library);
    }
    if (!context.m_Lto.empty())
    {
        HashPrefixedField(base, "lto=", context.m_Lto);
    }
    if (!context.m_Backend.empty())
    {
        HashPrefixedField(base, "backend=", context.m_Backend);
    }
    // P2 b7 (D-P2.49): a CGU calling owned instances declares them instead of
    // holding copies.
    HashField(base, cgus.m_InstancesOwned ? "instances=owned" : "instances=copies");
    HashField(base, cgus.m_CrossUnitInline ? "cross_unit=1" : "cross_unit=0");
    HashField(base, cgus.m_ReachabilityPruned ? "reach=1" : "reach=0");
    std::vector<std::optional<std::string>> providerCtxMemo(program.m_Units.size());
    std::unordered_map<const Function*, std::string> genericTmplMemo;
    std::unordered_map<std::string, std::pair<Digest, uint64_t>> layoutDigestMemo;
    std::string layoutKeyBuf;
    std::string bitScratch;
    std::vector<size_t> ctxUnits;
    std::vector<size_t> providers;
    std::vector<std::pair<size_t, const Function*>> tmpls;
    const auto k_HashLayoutTypes = [&](Hasher& hasher, const std::vector<std::string>& types)
    {
        if (types.empty())
        {
            return;
        }
        size_t estimated = 0;
        for (const auto& t : types)
        {
            estimated += t.size() + 8;
        }
        layoutKeyBuf.clear();
        layoutKeyBuf.reserve(estimated);
        char numBuf[32];
        for (const auto& t : types)
        {
            const auto [k_NumEnd, k_Ec] = std::to_chars(numBuf, numBuf + sizeof(numBuf), t.size());
            const size_t k_NumLen = k_Ec == std::errc{} ? static_cast<size_t>(k_NumEnd - numBuf) : 0;
            layoutKeyBuf.append(numBuf, k_NumLen);
            layoutKeyBuf.push_back(':');
            layoutKeyBuf.append(t);
        }
        auto it = layoutDigestMemo.find(layoutKeyBuf);
        if (it == layoutDigestMemo.end())
        {
            const auto k_Layouts = LayoutText(program, types);
            it = layoutDigestMemo.emplace(layoutKeyBuf, std::pair{HashBytes(k_Layouts), k_Layouts.size()}).first;
        }
        if (auto* counter = unitInput.BytesHashed())
        {
            *counter += it->second.second;
        }
        HashField(hasher, "layouts");
        HashField(hasher, it->second.first);
    };
    const auto k_CachedGenericTemplateDigest = [&](size_t u, const Function& tmpl) -> const std::string&
    {
        auto it = genericTmplMemo.find(&tmpl);
        if (it == genericTmplMemo.end())
        {
            it = genericTmplMemo.emplace(&tmpl, GenericTemplateDigest(program, u, tmpl, unitInput, bitScratch)).first;
        }
        return it->second;
    };
    const auto k_ProviderCtx = [&](size_t u) -> const std::string&
    {
        auto& slot = providerCtxMemo.at(u);
        if (!slot)
        {
            slot.emplace(UnitProviderContextDigest(program, u));
        }
        return *slot;
    };
    std::vector<Digest> keys;
    keys.reserve(cgus.m_Cgus.size());
    for (const auto& cgu : cgus.m_Cgus)
    {
        Hasher hasher = base;
        if (cgu.m_WholeProgram)
        {
            HashField(hasher, "whole_program");
            HashCountField(hasher, {}, program.m_Order.size());
            for (const auto k_Index : program.m_Order)
            {
                HashField(hasher, unitInput(k_Index));
            }
            HashField(hasher, cgu.m_Statics ? "statics=1" : "statics=0");
            HashCountField(hasher, "fns=", cgu.m_Fns.size());
            for (const auto& f : cgu.m_Fns)
            {
                HashField(hasher, f.m_Function->m_LinkName);
            }
        }
        else
        {
            auto canonicalUnitLess = [&](size_t a, size_t b)
            {
                const auto& ua = *program.m_Units[a];
                const auto& ub = *program.m_Units[b];
                if (ua.m_Module.m_Name != ub.m_Module.m_Name)
                {
                    return ua.m_Module.m_Name < ub.m_Module.m_Name;
                }
                if (ua.m_PackageId != ub.m_PackageId)
                {
                    return ua.m_PackageId < ub.m_PackageId;
                }
                return ua.m_Source->m_Path < ub.m_Source->m_Path;
            };
            const auto k_CanonicalGenericLess =
                [&](const std::pair<size_t, const Function*>& a, const std::pair<size_t, const Function*>& b)
            {
                if (a.first != b.first)
                {
                    return canonicalUnitLess(a.first, b.first);
                }
                return a.second->m_LinkName < b.second->m_LinkName;
            };
            if (cgu.m_Instances)
            {
                // Phase 3A / 7B: an instance shard depends on its provider units'
                // declarations / non-plain-body context and the exact generic templates
                // it instantiates, not on unrelated plain function bodies in those
                // provider units. Sort provider contexts and generic templates by
                // canonical
                // `(module.name, package_id, source->path[, link_name])` rather than
                // per-program unit indices so `AGNI_STD_CACHE` keys are 100%
                // independent of import order.
                HashField(hasher, cgu.m_StdInstances ? "std_instance_shard" : "instance_shard");
                if (cgus.m_CrossUnitInline && !cgu.m_StdInstances && !program.m_Units.empty())
                {
                    // G0.3 A3: instances may call into any package; which one is the root
                    // decides their callees' copy class. A pure-std shard only calls std.
                    HashPrefixedField(hasher, "root=", program.m_Units[0]->m_PackageId);
                }
                HashCountField(hasher, "instances=", cgu.m_Fns.size());
                for (const auto& f : cgu.m_Fns)
                {
                    HashField(hasher, f.m_Function->m_LinkName);
                }
                ctxUnits.clear();
                ctxUnits.reserve(cgu.m_Providers.size() + 1);
                ctxUnits.insert(ctxUnits.end(), cgu.m_Providers.begin(), cgu.m_Providers.end());
                ctxUnits.push_back(cgu.m_Unit);
                std::sort(ctxUnits.begin(), ctxUnits.end());
                ctxUnits.erase(std::unique(ctxUnits.begin(), ctxUnits.end()), ctxUnits.end());
                std::sort(ctxUnits.begin(), ctxUnits.end(), canonicalUnitLess);
                HashCountField(hasher, "provider-ctxs=", ctxUnits.size());
                for (const auto k_Index : ctxUnits)
                {
                    HashField(hasher, k_ProviderCtx(k_Index));
                }
                tmpls.assign(cgu.m_GenericProviders.begin(), cgu.m_GenericProviders.end());
                std::sort(tmpls.begin(), tmpls.end(), k_CanonicalGenericLess);
                HashCountField(hasher, "generic-templates=", tmpls.size());
                for (const auto& [k_U, k_Tmpl] : tmpls)
                {
                    HashField(hasher, k_CachedGenericTemplateDigest(k_U, *k_Tmpl));
                }
            }
            else
            {
                HashField(hasher, "unit");
                HashField(hasher, unitInput(cgu.m_Unit));
                if (cgus.m_CrossUnitInline && cgu.m_Unit < cgus.m_UnitOrigins.size())
                {
                    // G0.3 A3: copy thresholds hang on the callee's origin class. A unit
                    // calls only its own package and its dependencies, so its own class
                    // fixes the class of every callee (a dependency object serves any
                    // root but itself).
                    static constexpr const char* k_Origins[] = {"origin=std", "origin=dep", "origin=root"};
                    HashField(hasher, k_Origins[static_cast<size_t>(cgus.m_UnitOrigins[cgu.m_Unit])]);
                }
                HashField(hasher, cgu.m_Statics ? "statics=1" : "statics=0");
                HashCountField(hasher, "fns=", cgu.m_Fns.size());
                for (const auto& f : cgu.m_Fns)
                {
                    HashField(hasher, f.m_Function->m_LinkName);
                }
                providers.assign(cgu.m_Providers.begin(), cgu.m_Providers.end());
                std::sort(providers.begin(), providers.end(), canonicalUnitLess);
                HashCountField(hasher, "providers=", providers.size());
                for (const auto k_Index : providers)
                {
                    HashField(hasher, k_ProviderCtx(k_Index));
                }
                tmpls.assign(cgu.m_GenericProviders.begin(), cgu.m_GenericProviders.end());
                std::sort(tmpls.begin(), tmpls.end(), k_CanonicalGenericLess);
                HashCountField(hasher, "generic-templates=", tmpls.size());
                for (const auto& [k_U, k_Tmpl] : tmpls)
                {
                    HashField(hasher, k_CachedGenericTemplateDigest(k_U, *k_Tmpl));
                }
            }
            // PF1.a (P-008): the transitive layout of the instances' type arguments.
            k_HashLayoutTypes(hasher, cgu.m_LayoutTypes);
            if (cgu.m_Entry && !program.m_Units.empty())
            {
                if (context.m_TestBuild || context.m_BenchBuild)
                {
                    const auto& root = *program.m_Units[0];
                    HashField(hasher, context.m_BenchBuild ? "entry-benches" : "entry-tests");
                    for (const auto& unit : program.m_Units)
                    {
                        if (unit->m_ShippedStd || unit->m_PackageId != root.m_PackageId)
                        {
                            continue;
                        }
                        for (const auto& f : unit->m_Module.m_Functions)
                        {
                            if (context.m_TestBuild && f.m_Test)
                            {
                                HashField(hasher, "t");
                                HashField(hasher, unit->m_Module.m_Name);
                                HashField(hasher, f.m_LinkName);
                                HashField(hasher, f.m_TestPanics);
                                HashField(hasher, f.m_TestName);
                                HashField(hasher, f.m_TestSerial ? "1" : "0");
                                for (const auto& tag : f.m_TestTags)
                                {
                                    HashField(hasher, "tag");
                                    HashField(hasher, tag);
                                }
                            }
                            else if ((context.m_TestBuild || context.m_BenchBuild) && f.m_Bench)
                            {
                                HashField(hasher, "b");
                                HashField(hasher, unit->m_Module.m_Name);
                                HashField(hasher, f.m_LinkName);
                                HashField(hasher, f.m_TestName);
                            }
                        }
                    }
                }
                else if (context.m_Library.empty())
                {
                    const bool k_Posix = program.m_Target && std::string_view{program.m_Target->m_Os} != "windows";
                    bool args = false;
                    bool ignoreSigpipe = false;
                    bool mainThread = false;
                    bool executable = false;
                    for (const auto& unit : program.m_Units)
                    {
                        if (!unit->m_ShippedStd)
                        {
                            continue;
                        }
                        for (const auto& f : unit->m_Module.m_Functions)
                        {
                            for (const auto& a : f.m_Annotations)
                            {
                                if (a.m_Space != "runtime" || a.m_Name != "hook" || !a.m_Text)
                                {
                                    continue;
                                }
                                if (*a.m_Text == "args")
                                {
                                    args = args || k_Posix;
                                }
                                else if (*a.m_Text == "ignore_sigpipe")
                                {
                                    ignoreSigpipe = ignoreSigpipe || k_Posix;
                                }
                                else if (*a.m_Text == "main_thread")
                                {
                                    mainThread = true;
                                }
                                else if (*a.m_Text == "executable")
                                {
                                    executable = true;
                                }
                            }
                        }
                    }
                    std::string_view panicHook;
                    bool panicHookExternal = false;
                    for (const auto& unit : program.m_Units)
                    {
                        for (const auto& f : unit->m_Module.m_Functions)
                        {
                            if (f.m_PanicHook)
                            {
                                panicHook = f.m_LinkName;
                                panicHookExternal = std::none_of(cgu.m_Fns.begin(), cgu.m_Fns.end(),
                                                                 [&](const auto& entry)
                                                                 {
                                                                     return entry.m_Function == &f;
                                                                 });
                                break;
                            }
                        }
                        if (!panicHook.empty())
                        {
                            break;
                        }
                    }
                    HashField(hasher, "entry-hooks");
                    const char k_Flags[5] = {
                        args ? '1' : '0',       ignoreSigpipe ? '1' : '0',     mainThread ? '1' : '0',
                        executable ? '1' : '0', panicHookExternal ? '1' : '0',
                    };
                    HashField(hasher, std::string_view(k_Flags, sizeof(k_Flags)));
                    HashField(hasher, panicHook);
                }
            }
        }
        HashField(hasher, cgu.m_Entry ? "entry=1" : "entry=0");
        if (cgu.m_StdInstances)
        {
            // Canonical pure-`shipped_std` shard key is independent of
            // project-specific shard ordinal / total shard count so unrelated
            // projects hit `AGNI_STD_CACHE`.
            HashField(hasher, "std_bucket=canonical");
        }
        else
        {
            HashPairField(hasher, cgu.m_Bucket, '/', cgu.m_Buckets);
        }
        keys.push_back(hasher.GetDigest());
        if (g_ActiveWork)
        {
            // A mixed instance shard belongs to the project, even if its first
            // template happens to be std. A whole-program key belongs to the entry
            // module.
            const bool k_Standard = cgu.m_Instances ? cgu.m_StdInstances : program.m_Units[cgu.m_Unit]->m_ShippedStd;
            ++g_ActiveWork->ForUnit(k_Standard).m_PartitionKeysRecomputed;
        }
    }
    return keys;
}

namespace
{
// G0.3 A5: per-callee closure digest so editing an unrelated uncopied function
// in the provider unit keeps caller CGUs cached while preserving byte-identical
// codegen and panic/debug lines.
auto CopiedFunctionDigest(const Program& program, const Partition& cgus, size_t unitIdx, const Function& root,
                          UnitInputs& inputs, std::unordered_map<size_t, std::string>& providerCtxMemo,
                          std::vector<const Function*>& worklist, std::unordered_set<const Function*>& visited,
                          std::vector<std::string_view>& called, std::string& bitScratch) -> std::string
{
    auto& ctx = providerCtxMemo[unitIdx];
    if (ctx.empty())
    {
        ctx = UnitProviderContextDigest(program, unitIdx);
    }
    const auto& unit = *program.m_Units.at(unitIdx);
    const auto& text = unit.m_Source->m_Text;
    Hasher hasher;
    hasher.Update("agni-cgu-copied-fn-1\n");
    HashField(hasher, ctx);

    worklist.clear();
    worklist.push_back(&root);
    visited.clear();
    visited.insert(&root);
    const size_t k_Buckets = unitIdx < cgus.m_UnitBuckets.size() ? cgus.m_UnitBuckets[unitIdx] : 1;
    for (size_t wi = 0; wi < worklist.size(); ++wi)
    {
        const Function& cur = *worklist[wi];
        HashField(hasher, cur.m_LinkName);
        const bool k_HasSpan = cur.m_Span.m_Start < cur.m_Span.m_End && cur.m_Span.m_End <= text.size();
        const bool k_HasBody = cur.m_Body && cur.m_Body->m_Span.m_Start < cur.m_Body->m_Span.m_End &&
                               cur.m_Body->m_Span.m_End <= text.size();
        if (!k_HasSpan || !k_HasBody)
        {
            HashField(hasher, "full-unit");
            HashField(hasher, inputs(unitIdx));
        }
        else
        {
            const auto [k_FnLine, k_FnCol] = unit.m_Source->Position(cur.m_Span.m_Start);
            const auto [k_BodyLine, k_BodyCol] = unit.m_Source->Position(cur.m_Body->m_Span.m_Start);
            HashPairField(hasher, k_FnLine, ':', k_FnCol);
            HashPairField(hasher, k_BodyLine, ':', k_BodyCol);
            const size_t k_SliceStart = std::min(cur.m_Span.m_Start, cur.m_Body->m_Span.m_Start);
            const size_t k_SliceEnd = std::max(cur.m_Span.m_End, cur.m_Body->m_Span.m_End);
            const std::string_view k_Slice(text.data() + k_SliceStart, k_SliceEnd - k_SliceStart);
            if (auto* counter = inputs.BytesHashed())
            {
                *counter += k_Slice.size();
            }
            HashField(hasher, k_Slice);
            HashField(hasher, cur.m_InlineHint);
            HashBitStringField(hasher, cur.m_ReplacesParameters, bitScratch);
            for (const auto& tf : cur.m_TargetFeatures)
            {
                HashField(hasher, tf);
            }
        }
        if (cur.m_Body)
        {
            called.clear();
            CollectBodyCallsStmt(*cur.m_Body, called);
            for (const auto k_CalleeName : called)
            {
                const auto k_It = cgus.m_Functions.find(k_CalleeName);
                if (k_It == cgus.m_Functions.end() || !k_It->second)
                {
                    continue;
                }
                const Function* next = k_It->second;
                const auto k_Nu = cgus.m_FunctionUnits.find(next);
                if (k_Nu != cgus.m_FunctionUnits.end() && k_Nu->second == unitIdx &&
                    !CguVisible(cgus, *next, k_Buckets) && visited.insert(next).second)
                {
                    worklist.push_back(next);
                }
            }
        }
        if (cur.m_DefaultTemplate)
        {
            const auto k_Nu = cgus.m_FunctionUnits.find(cur.m_DefaultTemplate);
            if (k_Nu != cgus.m_FunctionUnits.end() && k_Nu->second == unitIdx &&
                visited.insert(cur.m_DefaultTemplate).second)
            {
                worklist.push_back(cur.m_DefaultTemplate);
            }
        }
    }
    const auto k_Digest = hasher.GetDigest();
    return CacheInternal::DigestBytes(k_Digest);
}
} // namespace

auto CopyKey(const Digest& secret, const Digest& base, const Program& program, const Partition& cgus,
             const std::vector<std::string>& callees, UnitInputs& inputs, size_t cguUnit) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-cgu-copy-3\n");
    HashField(hasher, base);
    HashCountField(hasher, {}, callees.size());
    std::unordered_map<size_t, std::string> providerCtxMemo;
    std::vector<const Function*> worklist;
    std::unordered_set<const Function*> visited;
    std::vector<std::string_view> called;
    std::string bitScratch;
    for (const auto& entryName : callees)
    {
        HashField(hasher, entryName);
        const auto [k_Name, k_LoopHot] = DecodeCrossUnitCallee(entryName);
        const auto k_Found = cgus.m_Functions.find(k_Name);
        const auto k_Unit =
            k_Found == cgus.m_Functions.end() ? cgus.m_FunctionUnits.end() : cgus.m_FunctionUnits.find(k_Found->second);
        if (k_Unit == cgus.m_FunctionUnits.end())
        {
            HashField(hasher,
                      "unknown"); // the program no longer has it: never a recorded answer
            continue;
        }
        const Function& f = *k_Found->second;
        const auto k_From = CopiedFrom(cgus, f, k_LoopHot, 0);
        if (!k_From)
        {
            // A call to the external symbol: only its signature (and the callee's
            // flags the call reads) is lowered here, masked by the consumer's split
            // surface facets when known.
            HashField(hasher, "call");
            if (cguUnit < program.m_Units.size() && program.m_Units[cguUnit] &&
                !program.m_Units[cguUnit]->m_ShippedStd && cguUnit < program.m_ConsumedSurfaces.size() &&
                !program.m_ConsumedSurfaces[cguUnit].empty())
            {
                const auto k_Mit = program.m_ConsumedSurfaces[cguUnit].find(k_Unit->second);
                const uint8_t k_Mask =
                    (k_Mit != program.m_ConsumedSurfaces[cguUnit].end() && ValidSurfaceMask(k_Mit->second))
                        ? k_Mit->second
                        : SurfaceFacetMask(SurfaceFacet::Decl);
                const auto k_SplitRes = UnitSplitSurfaceHash(program, k_Unit->second);
                if (!k_SplitRes)
                {
                    std::fprintf(stderr, "internal error: %s\n", k_SplitRes.error().c_str());
                    std::fflush(stderr);
                    std::abort();
                }
                HashField(hasher, ConsumedSurfaceDigest({}, UnitSurfaceKey(program, k_Unit->second), k_Mask,
                                                        UnitHasReplaceBit(program, k_Unit->second), *k_SplitRes));
            }
            else
            {
                const auto k_HashRes = InterfaceSurfaceHash(program, k_Unit->second);
                if (!k_HashRes)
                {
                    std::fprintf(stderr, "internal error: %s\n", k_HashRes.error().c_str());
                    std::fflush(stderr);
                    std::abort();
                }
                HashField(hasher, k_HashRes->get());
            }
            continue;
        }
        // G0.3 A5: hash the copied callee's per-fn body closure + provider unit
        // context instead of the entire provider unit's source bytes.
        HashField(hasher, "copy");
        HashField(hasher, CopiedFunctionDigest(program, cgus, *k_From, f, inputs, providerCtxMemo, worklist, visited,
                                               called, bitScratch));
        if (f.m_Instance)
        {
            // PF1.a: the clone's code depends on its type arguments' layouts.
            const auto k_Index = cgus.m_InstanceIndices.find(&f);
            const auto k_Layouts =
                k_Index != cgus.m_InstanceIndices.end() && k_Index->second < cgus.m_InstanceLayoutTypes.size()
                    ? LayoutText(program, cgus.m_InstanceLayoutTypes[k_Index->second])
                    : std::string();
            if (auto* counter = inputs.BytesHashed())
            {
                *counter += k_Layouts.size();
            }
            HashField(hasher, HashBytes(k_Layouts));
        }
    }
    return hasher.GetDigest();
}

} // namespace Agni
