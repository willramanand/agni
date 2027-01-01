#include "cache/CguKeys.hpp"

#include "cache/CguKeyDelta.hpp"
#include "cache/CguKeysInternal.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/PartitionEffects.hpp"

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
#include "model/TestFilter.hpp"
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

struct CguKeyScratch
{
    std::unordered_map<const Function*, std::string> m_GenericTmplMemo;
    std::unordered_map<std::string, std::pair<Digest, uint64_t>> m_LayoutDigestMemo;
    std::string m_LayoutKeyBuf;
    std::string m_BitScratch;
    std::vector<size_t> m_CtxUnits;
    std::vector<size_t> m_Providers;
    std::vector<std::pair<size_t, const Function*>> m_Tmpls;
};

void HashCguKeyBase(Hasher& base, const CguKeyContext& context, const Partition& cgus)
{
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
    if (cgus.m_CrossUnitInline && cgus.m_CrossUnitBudget.m_ExplicitInlineOnly)
    {
        HashField(base, "explicit_inline_only=1");
    }
    HashField(base, cgus.m_ReachabilityPruned ? "reach=1" : "reach=0");
}

auto CanonicalUnitLess(const Program& program, size_t a, size_t b) -> bool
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
}

auto CanonicalGenericLess(const Program& program, const std::pair<size_t, const Function*>& a,
                          const std::pair<size_t, const Function*>& b) -> bool
{
    if (a.first != b.first)
    {
        return CanonicalUnitLess(program, a.first, b.first);
    }
    return a.second->m_LinkName < b.second->m_LinkName;
}

void HashEntryMetadata(Hasher& hasher, const CguKeyContext& context, const Program& program, const Cgu& cgu)
{
    if (!cgu.m_Entry || program.m_Units.empty())
    {
        return;
    }
    if (context.m_TestBuild || context.m_BenchBuild)
    {
        const auto& root = *program.m_Units[0];
        HashField(hasher, context.m_BenchBuild ? "entry-benches" : "entry-tests");
        if (context.m_TestBuild && !context.m_TestFilter.empty())
        {
            HashPrefixedField(hasher, "test-filter=", context.m_TestFilter);
        }
        size_t filteredOut = 0;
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
                    if (!UnitTestMatchesFilter(*unit, f, context.m_TestFilter))
                    {
                        ++filteredOut;
                        continue;
                    }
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
                    if (context.m_TestBuild && !UnitTestMatchesFilter(*unit, f, context.m_TestFilter))
                    {
                        ++filteredOut;
                        continue;
                    }
                    HashField(hasher, "b");
                    HashField(hasher, unit->m_Module.m_Name);
                    HashField(hasher, f.m_LinkName);
                    HashField(hasher, f.m_TestName);
                }
            }
        }
        if (context.m_TestBuild && filteredOut > 0)
        {
            HashCountField(hasher, "filtered-out=", filteredOut);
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

auto LookupLayoutDigest(const Program& program, CguKeyScratch& scratch, const std::vector<std::string>& types)
    -> std::pair<Digest, uint64_t>
{
    size_t estimated = 0;
    for (const auto& t : types)
    {
        estimated += t.size() + 8;
    }
    scratch.m_LayoutKeyBuf.clear();
    scratch.m_LayoutKeyBuf.reserve(estimated);
    char numBuf[32];
    for (const auto& t : types)
    {
        const auto [k_NumEnd, k_Ec] = std::to_chars(numBuf, numBuf + sizeof(numBuf), t.size());
        const size_t k_NumLen = k_Ec == std::errc{} ? static_cast<size_t>(k_NumEnd - numBuf) : 0;
        scratch.m_LayoutKeyBuf.append(numBuf, k_NumLen);
        scratch.m_LayoutKeyBuf.push_back(':');
        scratch.m_LayoutKeyBuf.append(t);
    }
    auto it = scratch.m_LayoutDigestMemo.find(scratch.m_LayoutKeyBuf);
    if (it == scratch.m_LayoutDigestMemo.end())
    {
        const auto k_Layouts = LayoutText(program, types);
        it = scratch.m_LayoutDigestMemo
                 .emplace(scratch.m_LayoutKeyBuf, std::pair{HashBytes(k_Layouts), k_Layouts.size()})
                 .first;
    }
    return it->second;
}

void HashLayoutTypes(Hasher& hasher, const Program& program, const UnitInputs& unitInput, CguKeyScratch& scratch,
                     const std::vector<std::string>& types)
{
    if (types.empty())
    {
        return;
    }
    const auto k_LayoutEntry = LookupLayoutDigest(program, scratch, types);
    if (auto* counter = unitInput.BytesHashed())
    {
        *counter += k_LayoutEntry.second;
    }
    HashField(hasher, "layouts");
    HashField(hasher, k_LayoutEntry.first);
}

template <typename ProviderCtxFn>
auto ComputeSingleCguBaseKey(const Hasher& base, const CguKeyContext& context, const Program& program,
                             const Partition& cgus, const Cgu& cgu, UnitInputs& unitInput, CguKeyScratch& scratch,
                             ProviderCtxFn&& providerCtx) -> Digest
{
    const auto k_CachedGenericTemplateDigest = [&](size_t u, const Function& tmpl) -> const std::string&
    {
        auto it = scratch.m_GenericTmplMemo.find(&tmpl);
        if (it == scratch.m_GenericTmplMemo.end())
        {
            it = scratch.m_GenericTmplMemo
                     .emplace(&tmpl, GenericTemplateDigest(program, u, tmpl, unitInput, scratch.m_BitScratch))
                     .first;
        }
        return it->second;
    };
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
        HashEntryMetadata(hasher, context, program, cgu);
    }
    else
    {
        const auto k_UnitLess = [&](size_t a, size_t b)
        {
            return CanonicalUnitLess(program, a, b);
        };
        const auto k_GenericLess =
            [&](const std::pair<size_t, const Function*>& a, const std::pair<size_t, const Function*>& b)
        {
            return CanonicalGenericLess(program, a, b);
        };
        if (cgu.m_Instances)
        {
            // Phase 3A / 7B: an instance shard depends on its provider units'
            // declarations / non-plain-body context and the exact generic templates
            // it instantiates, not on unrelated plain function bodies in those
            // provider units. Sort provider contexts and generic templates by
            // canonical `(module.name, package_id, source->path[, link_name])`
            // rather than per-program unit indices so `AGNI_STD_CACHE` keys are
            // 100% independent of import order.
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
            scratch.m_CtxUnits.clear();
            scratch.m_CtxUnits.reserve(cgu.m_Providers.size() + 1);
            scratch.m_CtxUnits.insert(scratch.m_CtxUnits.end(), cgu.m_Providers.begin(), cgu.m_Providers.end());
            scratch.m_CtxUnits.push_back(cgu.m_Unit);
            std::sort(scratch.m_CtxUnits.begin(), scratch.m_CtxUnits.end());
            scratch.m_CtxUnits.erase(std::unique(scratch.m_CtxUnits.begin(), scratch.m_CtxUnits.end()),
                                     scratch.m_CtxUnits.end());
            std::sort(scratch.m_CtxUnits.begin(), scratch.m_CtxUnits.end(), k_UnitLess);
            HashCountField(hasher, "provider-ctxs=", scratch.m_CtxUnits.size());
            for (const auto k_Index : scratch.m_CtxUnits)
            {
                HashField(hasher, providerCtx(k_Index));
            }
            scratch.m_Tmpls.assign(cgu.m_GenericProviders.begin(), cgu.m_GenericProviders.end());
            std::sort(scratch.m_Tmpls.begin(), scratch.m_Tmpls.end(), k_GenericLess);
            HashCountField(hasher, "generic-templates=", scratch.m_Tmpls.size());
            for (const auto& [k_U, k_Tmpl] : scratch.m_Tmpls)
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
            scratch.m_Providers.assign(cgu.m_Providers.begin(), cgu.m_Providers.end());
            std::sort(scratch.m_Providers.begin(), scratch.m_Providers.end(), k_UnitLess);
            HashCountField(hasher, "providers=", scratch.m_Providers.size());
            for (const auto k_Index : scratch.m_Providers)
            {
                HashField(hasher, providerCtx(k_Index));
            }
            scratch.m_Tmpls.assign(cgu.m_GenericProviders.begin(), cgu.m_GenericProviders.end());
            std::sort(scratch.m_Tmpls.begin(), scratch.m_Tmpls.end(), k_GenericLess);
            HashCountField(hasher, "generic-templates=", scratch.m_Tmpls.size());
            for (const auto& [k_U, k_Tmpl] : scratch.m_Tmpls)
            {
                HashField(hasher, k_CachedGenericTemplateDigest(k_U, *k_Tmpl));
            }
        }
        // PF1.a (P-008): the transitive layout of the instances' type arguments.
        HashLayoutTypes(hasher, program, unitInput, scratch, cgu.m_LayoutTypes);
        HashEntryMetadata(hasher, context, program, cgu);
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
    return hasher.GetDigest();
}

auto ComputeCguStructDigest(const CguKeyContext& context, const Program& program, const Partition& cgus, const Cgu& cgu,
                            CguKeyScratch& scratch) -> Digest
{
    Hasher hasher;
    hasher.Update("agni-cgu-struct-1\n");
    HashField(hasher, cgu.m_WholeProgram ? "w=1" : "w=0");
    HashField(hasher, cgu.m_Instances ? "i=1" : "i=0");
    HashField(hasher, cgu.m_StdInstances ? "si=1" : "si=0");
    HashField(hasher, cgu.m_Entry ? "e=1" : "e=0");
    HashField(hasher, cgu.m_Statics ? "st=1" : "st=0");
    HashCountField(hasher, "u=", cgu.m_Unit);
    HashPairField(hasher, cgu.m_Bucket, '/', cgu.m_Buckets);
    if (cgu.m_WholeProgram)
    {
        HashCountField(hasher, "order=", program.m_Order.size());
        for (const auto k_Index : program.m_Order)
        {
            HashCountField(hasher, "o=", k_Index);
        }
        HashEntryMetadata(hasher, context, program, cgu);
    }
    else
    {
        const auto k_UnitLess = [&](size_t a, size_t b)
        {
            return CanonicalUnitLess(program, a, b);
        };
        const auto k_GenericLess =
            [&](const std::pair<size_t, const Function*>& a, const std::pair<size_t, const Function*>& b)
        {
            return CanonicalGenericLess(program, a, b);
        };
        if (cgu.m_Instances)
        {
            if (cgus.m_CrossUnitInline && !cgu.m_StdInstances && !program.m_Units.empty())
            {
                HashPrefixedField(hasher, "root=", program.m_Units[0]->m_PackageId);
            }
            scratch.m_CtxUnits.clear();
            scratch.m_CtxUnits.reserve(cgu.m_Providers.size() + 1);
            scratch.m_CtxUnits.insert(scratch.m_CtxUnits.end(), cgu.m_Providers.begin(), cgu.m_Providers.end());
            scratch.m_CtxUnits.push_back(cgu.m_Unit);
            std::sort(scratch.m_CtxUnits.begin(), scratch.m_CtxUnits.end());
            scratch.m_CtxUnits.erase(std::unique(scratch.m_CtxUnits.begin(), scratch.m_CtxUnits.end()),
                                     scratch.m_CtxUnits.end());
            std::sort(scratch.m_CtxUnits.begin(), scratch.m_CtxUnits.end(), k_UnitLess);
            HashCountField(hasher, "ctx=", scratch.m_CtxUnits.size());
            for (const auto k_Index : scratch.m_CtxUnits)
            {
                HashCountField(hasher, "c=", k_Index);
            }
        }
        else
        {
            if (cgus.m_CrossUnitInline && cgu.m_Unit < cgus.m_UnitOrigins.size())
            {
                static constexpr const char* k_Origins[] = {"origin=std", "origin=dep", "origin=root"};
                HashField(hasher, k_Origins[static_cast<size_t>(cgus.m_UnitOrigins[cgu.m_Unit])]);
            }
            scratch.m_Providers.assign(cgu.m_Providers.begin(), cgu.m_Providers.end());
            std::sort(scratch.m_Providers.begin(), scratch.m_Providers.end(), k_UnitLess);
            HashCountField(hasher, "pv=", scratch.m_Providers.size());
            for (const auto k_Index : scratch.m_Providers)
            {
                HashCountField(hasher, "p=", k_Index);
            }
        }
        scratch.m_Tmpls.assign(cgu.m_GenericProviders.begin(), cgu.m_GenericProviders.end());
        std::sort(scratch.m_Tmpls.begin(), scratch.m_Tmpls.end(), k_GenericLess);
        HashCountField(hasher, "gp=", scratch.m_Tmpls.size());
        for (const auto& [k_U, k_Tmpl] : scratch.m_Tmpls)
        {
            HashCountField(hasher, "gu=", k_U);
            HashField(hasher, k_Tmpl->m_LinkName);
        }
        HashCountField(hasher, "lt=", cgu.m_LayoutTypes.size());
        for (const auto& lt : cgu.m_LayoutTypes)
        {
            HashField(hasher, lt);
        }
        if (!cgu.m_LayoutTypes.empty())
        {
            const auto k_LayoutEntry = LookupLayoutDigest(program, scratch, cgu.m_LayoutTypes);
            HashField(hasher, "layout-digest");
            HashField(hasher, k_LayoutEntry.first);
        }
        HashEntryMetadata(hasher, context, program, cgu);
    }
    HashCountField(hasher, "fns=", cgu.m_Fns.size());
    for (const auto& f : cgu.m_Fns)
    {
        HashField(hasher, f.m_Function->m_LinkName);
    }
    return hasher.GetDigest();
}

} // namespace

auto CguKeys(const Digest& secret, const CguKeyContext& context, const Program& program, const Partition& cgus,
             UnitInputs& unitInput) -> std::vector<Digest>
{
    Hasher base(secret);
    HashCguKeyBase(base, context, cgus);
    std::vector<std::optional<std::string>> providerCtxMemo(program.m_Units.size());
    CguKeyScratch scratch;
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
        keys.push_back(ComputeSingleCguBaseKey(base, context, program, cgus, cgu, unitInput, scratch, k_ProviderCtx));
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

auto CguKeysDelta(const Digest& secret, const CguKeyContext& context, const Program& program, const Partition& cgus,
                  UnitInputs& unitInput, const CguKeyDeltaCache* previous, CguKeyDeltaMode mode,
                  CguKeyDeltaCache* nextCacheOut, CguKeyDeltaStats* statsOut) -> std::vector<Digest>
{
    CguKeyDeltaStats stats{};
    stats.m_TotalCgus = static_cast<uint64_t>(cgus.m_Cgus.size());
    if (mode == CguKeyDeltaMode::Off)
    {
        auto keys = CguKeys(secret, context, program, cgus, unitInput);
        stats.m_Recomputed = static_cast<uint64_t>(keys.size());
        stats.m_Reused = 0;
        if (nextCacheOut)
        {
            *nextCacheOut = {};
        }
        if (statsOut)
        {
            *statsOut = stats;
        }
        return keys;
    }

    Hasher base(secret);
    HashCguKeyBase(base, context, cgus);

    const size_t k_UnitCount = program.m_Units.size();
    const size_t k_CguCount = cgus.m_Cgus.size();

    Hasher ctxHasher = base;
    HashCountField(ctxHasher, "units=", k_UnitCount);
    const Digest k_ContextDigest = ctxHasher.GetDigest();

    std::vector<bool> unitReferencedByCgu(k_UnitCount, false);
    for (const auto& cgu : cgus.m_Cgus)
    {
        if (cgu.m_WholeProgram)
        {
            for (const auto k_Index : program.m_Order)
            {
                if (k_Index < k_UnitCount)
                {
                    unitReferencedByCgu[k_Index] = true;
                }
            }
        }
        else if (!cgu.m_Instances && cgu.m_Unit < k_UnitCount)
        {
            unitReferencedByCgu[cgu.m_Unit] = true;
        }
    }

    std::vector<Digest> curUnitInputs(k_UnitCount);
    for (size_t u = 0; u < k_UnitCount; ++u)
    {
        if (unitReferencedByCgu[u])
        {
            curUnitInputs[u] = CacheInternal::DigestFromRaw(unitInput(u));
        }
        else
        {
            curUnitInputs[u] = CacheInternal::DigestFromRaw(UnitInputDigest(program, u, nullptr));
        }
    }

    stats.m_CacheLoaded = (previous != nullptr);
    const bool k_CanReuse = previous != nullptr && DigestEqual(previous->m_ContextDigest, k_ContextDigest) &&
                            previous->m_UnitInputDigests.size() == k_UnitCount &&
                            previous->m_UnitProviderCtxDigests.size() == k_UnitCount &&
                            previous->m_UnitSurfaceDigests.size() == k_UnitCount &&
                            previous->m_Entries.size() == k_CguCount;
    stats.m_ContextMatched = k_CanReuse;

    std::vector<bool> unitDirty(k_UnitCount, false);
    std::vector<bool> providerCtxDirty(k_UnitCount, false);
    std::vector<Digest> curProviderCtx(k_UnitCount);
    std::vector<Digest> curSurface(k_UnitCount);
    std::vector<std::optional<std::string>> providerCtxMemo(k_UnitCount);
    bool anyUnitDirty = false;

    for (size_t u = 0; u < k_UnitCount; ++u)
    {
        const bool k_Dirty = !k_CanReuse || !DigestEqual(curUnitInputs[u], previous->m_UnitInputDigests[u]);
        unitDirty[u] = k_Dirty;
        if (k_Dirty)
        {
            anyUnitDirty = true;
            std::string rawCtx = UnitProviderContextDigest(program, u);
            curProviderCtx[u] = CacheInternal::DigestFromRaw(rawCtx);
            providerCtxMemo[u].emplace(std::move(rawCtx));

            const auto k_SurfRes = InterfaceSurfaceHash(program, u);
            if (!k_SurfRes)
            {
                std::fprintf(stderr, "internal error: %s\n", k_SurfRes.error().c_str());
                std::fflush(stderr);
                std::abort();
            }
            curSurface[u] = HashBytes(k_SurfRes->get());
        }
        else
        {
            curProviderCtx[u] = previous->m_UnitProviderCtxDigests[u];
            curSurface[u] = previous->m_UnitSurfaceDigests[u];
        }
        providerCtxDirty[u] = !k_CanReuse || !DigestEqual(curProviderCtx[u], previous->m_UnitProviderCtxDigests[u]);
    }

    const auto k_ProviderCtx = [&](size_t u) -> const std::string&
    {
        auto& slot = providerCtxMemo.at(u);
        if (!slot)
        {
            slot.emplace(CacheInternal::DigestBytes(curProviderCtx[u]));
        }
        return *slot;
    };

    CguKeyScratch scratch;
    std::vector<Digest> keys;
    keys.reserve(k_CguCount);
    std::vector<CguKeyDeltaEntry> entries;
    entries.reserve(k_CguCount);

    for (size_t i = 0; i < k_CguCount; ++i)
    {
        const auto& cgu = cgus.m_Cgus[i];
        const Digest k_StructDigest = ComputeCguStructDigest(context, program, cgus, cgu, scratch);
        bool cguDirty = !k_CanReuse || !DigestEqual(k_StructDigest, previous->m_Entries[i].m_StructureDigest);
        if (!cguDirty)
        {
            if (cgu.m_WholeProgram)
            {
                cguDirty = anyUnitDirty;
            }
            else if (cgu.m_Instances)
            {
                cguDirty = providerCtxDirty[cgu.m_Unit];
                if (!cguDirty)
                {
                    for (const auto k_P : cgu.m_Providers)
                    {
                        if (providerCtxDirty[k_P])
                        {
                            cguDirty = true;
                            break;
                        }
                    }
                }
                if (!cguDirty)
                {
                    for (const auto& [k_U, k_Tmpl] : cgu.m_GenericProviders)
                    {
                        (void)k_Tmpl;
                        if (unitDirty[k_U])
                        {
                            cguDirty = true;
                            break;
                        }
                    }
                }
            }
            else
            {
                cguDirty = unitDirty[cgu.m_Unit];
                if (!cguDirty)
                {
                    for (const auto k_P : cgu.m_Providers)
                    {
                        if (providerCtxDirty[k_P])
                        {
                            cguDirty = true;
                            break;
                        }
                    }
                }
                if (!cguDirty)
                {
                    for (const auto& [k_U, k_Tmpl] : cgu.m_GenericProviders)
                    {
                        (void)k_Tmpl;
                        if (unitDirty[k_U])
                        {
                            cguDirty = true;
                            break;
                        }
                    }
                }
            }
        }

        Digest key{};
        if (!cguDirty)
        {
            key = previous->m_Entries[i].m_BaseKey;
            ++stats.m_Reused;
        }
        else
        {
            key = ComputeSingleCguBaseKey(base, context, program, cgus, cgu, unitInput, scratch, k_ProviderCtx);
            ++stats.m_Recomputed;
            if (g_ActiveWork)
            {
                const bool k_Standard =
                    cgu.m_Instances ? cgu.m_StdInstances : program.m_Units[cgu.m_Unit]->m_ShippedStd;
                ++g_ActiveWork->ForUnit(k_Standard).m_PartitionKeysRecomputed;
            }
        }
        keys.push_back(key);
        entries.push_back({k_StructDigest, key});
    }

    if (mode == CguKeyDeltaMode::Verify)
    {
        auto* savedWork = g_ActiveWork;
        g_ActiveWork = nullptr;
        uint64_t* bytesCounter = unitInput.BytesHashed();
        const uint64_t k_SavedBytes = bytesCounter ? *bytesCounter : 0;
        auto fullKeys = CguKeys(secret, context, program, cgus, unitInput);
        if (bytesCounter)
        {
            *bytesCounter = k_SavedBytes;
        }
        g_ActiveWork = savedWork;

        if (fullKeys.size() != keys.size())
        {
            stats.m_VerifyMismatch = true;
            stats.m_MismatchIndex = 0;
            keys = std::move(fullKeys);
        }
        else
        {
            for (size_t i = 0; i < keys.size(); ++i)
            {
                if (!DigestEqual(keys[i], fullKeys[i]))
                {
                    stats.m_VerifyMismatch = true;
                    stats.m_MismatchIndex = i;
                    break;
                }
            }
            if (stats.m_VerifyMismatch)
            {
                keys = std::move(fullKeys);
                for (size_t i = 0; i < entries.size(); ++i)
                {
                    entries[i].m_BaseKey = keys[i];
                }
            }
        }
    }

    if (nextCacheOut)
    {
        nextCacheOut->m_ContextDigest = k_ContextDigest;
        nextCacheOut->m_UnitInputDigests = std::move(curUnitInputs);
        nextCacheOut->m_UnitProviderCtxDigests = std::move(curProviderCtx);
        nextCacheOut->m_UnitSurfaceDigests = std::move(curSurface);
        nextCacheOut->m_Entries = std::move(entries);
    }
    if (statsOut)
    {
        *statsOut = stats;
    }
    return keys;
}

namespace
{
void HashCalleeType(Hasher& hasher, const Type& t, int depth = 0)
{
    if (depth > 32)
    {
        HashField(hasher, "#depth");
        return;
    }
    HashCountField(hasher, "tf=", static_cast<size_t>(t.m_Form));
    HashField(hasher, t.m_Name.Str());
    HashCountField(hasher, "tl=", static_cast<size_t>(t.m_Length));
    HashField(hasher, t.m_Element ? "e=1" : "e=0");
    if (t.m_Element)
    {
        HashCalleeType(hasher, *t.m_Element, depth + 1);
    }
    HashField(hasher, t.m_Error ? "er=1" : "er=0");
    if (t.m_Error)
    {
        HashCalleeType(hasher, *t.m_Error, depth + 1);
    }
    const size_t k_ParamCount = t.m_Params ? t.m_Params->size() : 0;
    HashCountField(hasher, "tp=", k_ParamCount);
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            HashCalleeType(hasher, p, depth + 1);
        }
    }
}

void HashCopiedCalleeSignature(Hasher& hasher, const Function& fn, std::string& bitScratch)
{
    HashField(hasher, "callee-sig");
    HashField(hasher, fn.m_LinkName);
    std::string flags;
    flags.reserve(9);
    flags += fn.m_PublicSymbol ? '1' : '0';
    flags += fn.m_Closure ? '1' : '0';
    flags += fn.m_NeverResult ? '1' : '0';
    flags += fn.m_UnsafeFunction ? '1' : '0';
    flags += fn.m_FreshLoan ? '1' : '0';
    flags += fn.m_CarriedView ? '1' : '0';
    flags += fn.m_LinearConsumer ? '1' : '0';
    flags += fn.m_ScopeBody ? '1' : '0';
    flags += static_cast<char>('0' + static_cast<int>(fn.m_CAbi));
    HashField(hasher, flags);
    HashCountField(hasher, "abi=", static_cast<size_t>(fn.m_Abi));
    HashField(hasher, fn.m_InlineHint);
    HashField(hasher, fn.m_DestructorTarget);
    HashCalleeType(hasher, fn.m_Result);
    HashCountField(hasher, "params=", fn.m_Parameters.size());
    for (const auto& p : fn.m_Parameters)
    {
        HashCalleeType(hasher, p.m_Type);
        std::string pflags;
        pflags.reserve(4);
        pflags += p.m_Params ? '1' : '0';
        pflags += p.m_RawAddress ? '1' : '0';
        pflags += p.m_Pinning ? '1' : '0';
        pflags += p.m_MutableBinding ? '1' : '0';
        HashField(hasher, pflags);
    }
    HashBitStringField(hasher, fn.m_ReplacesParameters, bitScratch);
    HashCountField(hasher, "tf=", fn.m_TargetFeatures.size());
    for (const auto& tf : fn.m_TargetFeatures)
    {
        HashField(hasher, tf);
    }
}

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
    hasher.Update("agni-cgu-copied-fn-2\n");
    HashField(hasher, ctx);

    worklist.clear();
    worklist.push_back(&root);
    visited.clear();
    visited.insert(&root);
    std::unordered_set<const Function*> hashedVisible;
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
                if (k_Nu != cgus.m_FunctionUnits.end() && k_Nu->second == unitIdx)
                {
                    if (!CguVisible(cgus, *next, k_Buckets))
                    {
                        if (visited.insert(next).second)
                        {
                            worklist.push_back(next);
                        }
                    }
                    else if (hashedVisible.insert(next).second)
                    {
                        HashCopiedCalleeSignature(hasher, *next, bitScratch);
                    }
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
             const std::vector<std::string>& callees, UnitInputs& inputs, size_t cguUnit, CopyKeyMemo& memo) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-cgu-copy-3\n");
    HashField(hasher, base);
    HashCountField(hasher, {}, callees.size());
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
        // context instead of the entire provider unit's source bytes. Memoize
        // per copied function across all CGUs so O2 cross-unit keys stay O(N).
        HashField(hasher, "copy");
        auto& fnDigest = memo.m_CopiedFnDigest[&f];
        if (fnDigest.empty())
        {
            fnDigest = CopiedFunctionDigest(program, cgus, *k_From, f, inputs, memo.m_ProviderCtx, memo.m_Worklist,
                                            memo.m_Visited, memo.m_Called, memo.m_BitScratch);
        }
        HashField(hasher, fnDigest);
        if (f.m_Instance)
        {
            // PF1.a: the clone's code depends on its type arguments' layouts.
            const auto k_Index = cgus.m_InstanceIndices.find(&f);
            if (k_Index != cgus.m_InstanceIndices.end() && k_Index->second < cgus.m_InstanceLayoutTypes.size())
            {
                const size_t k_InstIdx = k_Index->second;
                auto [it, inserted] = memo.m_InstanceLayoutDigest.emplace(k_InstIdx, Digest{});
                if (inserted)
                {
                    const auto k_Layouts = LayoutText(program, cgus.m_InstanceLayoutTypes[k_InstIdx]);
                    if (auto* counter = inputs.BytesHashed())
                    {
                        *counter += k_Layouts.size();
                    }
                    it->second = HashBytes(k_Layouts);
                }
                HashField(hasher, it->second);
            }
            else
            {
                HashField(hasher, HashBytes(std::string_view{}));
            }
        }
    }
    return hasher.GetDigest();
}

auto CopyKey(const Digest& secret, const Digest& base, const Program& program, const Partition& cgus,
             const std::vector<std::string>& callees, UnitInputs& inputs, size_t cguUnit) -> Digest
{
    CopyKeyMemo memo;
    return CopyKey(secret, base, program, cgus, callees, inputs, cguUnit, memo);
}

} // namespace Agni
