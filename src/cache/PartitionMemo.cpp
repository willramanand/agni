#include "cache/PartitionMemo.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "base/LengthPrefix.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Files.hpp"
#include "cache/PartitionEffects.hpp"
#include "cache/RecordFields.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Memo.hpp"
#include "partition/Reachability.hpp"
#include "platform/CacheLocation.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "target.hpp"

namespace Agni {

namespace fs = std::filesystem;

using cache_internal::AtomicWriteFile;
using cache_internal::DigestFromRaw;
using cache_internal::HashField;
using cache_internal::ParseHex;
using cache_internal::PartitionCompilerFingerprint;
using cache_internal::UnitPlacementDigest;

// --- L4.2b Partition & Instance Placement Memoization ---

namespace {
constexpr std::string_view kPartitionMemoHeader = "crux-partition-memo 1\n";
constexpr std::string_view kPartitionMemoMacDomain =
    "crux-partition-memo-mac-1\n";

Digest PartitionMemoMac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.Update(kPartitionMemoMacDomain).Update(body);
  return hasher.GetDigest();
}

bool ParseU64Decimal(std::string_view sv, uint64_t& out) {
  if (sv.empty()) {
    return false;
  }
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
  return ec == std::errc{} && ptr == sv.data() + sv.size();
}
}  // namespace

size_t PartitionMemoSizeBound(size_t units) {
  const uint64_t floor = uint64_t{16} << 20;
  const uint64_t scaled = floor + static_cast<uint64_t>(units) * 8192;
  return static_cast<size_t>(
      std::min<uint64_t>(scaled, kPartitionMemoMaxBytes));
}

bool PartitionMemoEnabled() {
  if (const auto val = TryEnvironmentValue("AGNI_INTERNAL_PARTITION_MEMO");
      val && *val) {
    if (**val == "off" || **val == "0" || **val == "false") {
      return false;
    }
  }
  return true;
}

std::optional<fs::path> PartitionMemoDirectory() {
  if (const auto val = TryAgniEnv("PARTITION_CACHE");
      val && *val && !(*val)->empty()) {
    return fs::path(**val).lexically_normal();
  }
  const auto secret_path = TryCacheSecretPath();
  if (!secret_path || secret_path->empty() ||
      secret_path->parent_path().empty()) {
    return std::nullopt;
  }
  return (secret_path->parent_path() / "partition-memo").lexically_normal();
}

Digest ComputePartitionSlotKey(const Digest& secret, const Program& program,
                               int opt_level,
                               const ReachabilityOptions& reach_opts) {
  Hasher hasher(secret);
  hasher.Update("crux-partition-slot-1\n");
  HashField(hasher, PartitionCompilerFingerprint(program));
  HashField(hasher, std::to_string(opt_level));
  const auto o2_env = TryEnvironmentValue("AGNI_INTERNAL_O2_CGUS");
  HashField(hasher, o2_env && *o2_env == "whole" ? "whole" : "module");
  const auto inst_env = TryEnvironmentValue("AGNI_INTERNAL_INSTANCES");
  HashField(hasher, inst_env && *inst_env == "copies" ? "copies" : "owned");
  HashField(hasher, reach_opts.m_Disabled ? "reach=0" : "reach=1");
  HashField(hasher, reach_opts.m_IsExec ? "exec=1" : "exec=0");
  HashField(hasher, reach_opts.m_Library ? "lib=1" : "lib=0");
  HashField(hasher, reach_opts.m_TestBuild ? "test=1" : "test=0");
  HashField(hasher, reach_opts.m_BenchBuild ? "bench=1" : "bench=0");
  HashField(hasher, reach_opts.m_WholeProgram ? "whole=1" : "whole=0");
  HashField(hasher, reach_opts.m_FuzzTarget);
  HashField(hasher,
            program.m_Target ? target_description_json(*program.m_Target) : "");
  if (!program.m_Units.empty()) {
    HashField(hasher, program.m_Units[0]->m_Source->m_Path);
    HashField(hasher, program.m_Units[0]->m_PackageId);
  }
  return hasher.GetDigest();
}

std::optional<PartitionMemoKeyInfo> ComputePartitionMemoKey(
    const Digest& secret, const Program& program, int opt_level,
    const ReachabilityOptions& reach_opts, const SummaryReachMap* summary_reach,
    const PartitionMemo* candidate) {
  PartitionMemoKeyInfo info;
  info.slot_key =
      ComputePartitionSlotKey(secret, program, opt_level, reach_opts);
  const size_t n = program.m_Units.size();
  info.unit_placements.resize(n);

  std::vector<size_t> missing_units;
  missing_units.reserve(n);
  const bool can_reuse_placements =
      candidate && candidate->m_UnitInputs.size() == n &&
      candidate->m_UnitPlacements.size() == n &&
      DigestEqual(candidate->m_SlotKey, info.slot_key);
  for (size_t u = 0; u < n; ++u) {
    if (can_reuse_placements && program.m_BodySummaries &&
        program.m_BodySummaries->Skips(u) && program.m_BodySummaries->m_Used[u] &&
        DigestEqual(program.m_BodySummaries->m_Used[u]->m_Input,
                    candidate->m_UnitInputs[u])) {
      info.unit_placements[u] = candidate->m_UnitPlacements[u];
    } else {
      missing_units.push_back(u);
    }
  }
  if (!missing_units.empty()) {
    if (const auto precomputed = PrecomputeInterfaceSurfaces(
            program, DefaultWorkers(missing_units.size()));
        !precomputed) {
      std::fprintf(stderr, "internal error: %s\n", precomputed.error().c_str());
      std::fflush(stderr);
      std::abort();
    }
    RunPool(DefaultWorkers(missing_units.size()), missing_units.size(),
            [&](size_t idx) {
              const size_t u = missing_units[idx];
              info.unit_placements[u] =
                  UnitPlacementDigest(secret, program, u, summary_reach);
              return true;
            });
  }

  if (!candidate) {
    info.unit_inputs.resize(n);
    if (n > 0) {
      const auto raw_inputs = UnitInputDigests(program, DefaultWorkers(n));
      for (size_t u = 0; u < n; ++u) {
        info.unit_inputs[u] = DigestFromRaw(raw_inputs[u]);
      }
    }
  }

  Hasher prog_hasher(secret);
  prog_hasher.Update("crux-partition-program-1\n");
  HashField(prog_hasher, info.slot_key);
  HashField(prog_hasher, std::to_string(program.m_Order.size()));
  for (const size_t u : program.m_Order) {
    const auto& unit = *program.m_Units[u];
    HashField(prog_hasher, std::to_string(u));
    HashField(prog_hasher, unit.m_Module.m_Name);
    HashField(prog_hasher, unit.m_PackageId);
    HashField(prog_hasher, unit.m_Source->m_Path);
    HashField(prog_hasher, unit.m_ShippedStd ? "std=1" : "std=0");
    HashField(prog_hasher, info.unit_placements[u]);
  }
  info.program_digest = prog_hasher.GetDigest();
  return info;
}

std::optional<std::string> FormatPartitionMemo(const Digest& secret,
                                               const PartitionMemo& memo) {
  if (memo.m_UnitInputs.size() > kPartitionMemoUnitLimit ||
      memo.m_UnitPlacements.size() != memo.m_UnitInputs.size() ||
      memo.m_Instances.size() > kPartitionMemoInstanceLimit ||
      memo.m_Cgus.size() > kPartitionMemoCguLimit) {
    return std::nullopt;
  }
  std::string body;
  body.reserve(4096 + memo.m_UnitInputs.size() * 140 +
               memo.m_Instances.size() * 128 + memo.m_Cgus.size() * 96);
  body += "slot " + ToHex(memo.m_SlotKey) + '\n';
  body += "program " + ToHex(memo.m_ProgramDigest) + '\n';
  body += "flags " + std::string(memo.m_InstancesOwned ? "1 " : "0 ") +
          (memo.m_CrossUnitInline ? "1 " : "0 ") +
          (memo.m_ReachabilityPruned ? "1 " : "0 ") +
          std::to_string(memo.m_InstancesPlaced) + '\n';

  body += "units " + std::to_string(memo.m_UnitInputs.size()) + '\n';
  for (size_t u = 0; u < memo.m_UnitInputs.size(); ++u) {
    body += "u " + ToHex(memo.m_UnitInputs[u]) + ' ' +
            ToHex(memo.m_UnitPlacements[u]) + '\n';
  }

  auto put_len_str = [&](std::string_view sv) {
    AppendLengthPrefixed(body, sv);
  };
  body += "exports " + std::to_string(memo.m_ExportedFns.size()) + '\n';
  for (const auto& name : memo.m_ExportedFns) {
    body += "x ";
    put_len_str(name);
    body.push_back('\n');
  }

  auto write_refs = [&](std::string_view sec, std::string_view tag,
                        const std::vector<MemoFnRef>& refs) {
    body += std::string(sec) + ' ' + std::to_string(refs.size()) + '\n';
    for (const auto& ref : refs) {
      body += std::string(tag) + ' ' + std::to_string(ref.m_Unit) + ' ';
      put_len_str(ref.m_LinkName);
      body.push_back('\n');
    }
  };
  write_refs("extfns", "ef", memo.m_ReachedExternFunctions);
  write_refs("extglobs", "eg", memo.m_ReachedExternGlobals);
  write_refs("constfor", "cf", memo.m_ConstForFns);

  body += "instances " + std::to_string(memo.m_Instances.size()) + '\n';
  for (const auto& inst : memo.m_Instances) {
    body +=
        "i " + std::to_string(inst.m_Unit) + (inst.m_IsAsyncPoll ? " 1 " : " 0 ");
    put_len_str(inst.m_TemplateLinkName);
    body.push_back(' ');
    put_len_str(inst.m_LinkName);
    body += ' ' + std::to_string(inst.m_EncodedArgs.size());
    for (const auto& a : inst.m_EncodedArgs) {
      body.push_back(' ');
      put_len_str(a);
    }
    body += ' ' + std::to_string(inst.m_LayoutTypes.size());
    for (const auto& lt : inst.m_LayoutTypes) {
      body.push_back(' ');
      put_len_str(lt);
    }
    body.push_back('\n');
  }

  body += "cgus " + std::to_string(memo.m_Cgus.size()) + '\n';
  for (const auto& cgu : memo.m_Cgus) {
    body += "c " + std::to_string(cgu.m_Unit) + ' ' + std::to_string(cgu.m_Bucket) +
            ' ' + std::to_string(cgu.m_Buckets) + (cgu.m_Entry ? " 1" : " 0") +
            (cgu.m_WholeProgram ? " 1" : " 0") + (cgu.m_Statics ? " 1" : " 0") +
            (cgu.m_Instances ? " 1" : " 0") +
            (cgu.m_StdInstances ? " 1 " : " 0 ") +
            std::to_string(cgu.m_NonGenericFns.size()) + ' ' +
            std::to_string(cgu.m_PlacedInstances.size()) + ' ' +
            std::to_string(cgu.m_Providers.size()) + ' ' +
            std::to_string(cgu.m_GenericProviders.size()) + ' ' +
            std::to_string(cgu.m_LayoutTypes.size()) + '\n';
    for (const auto& fn : cgu.m_NonGenericFns) {
      body += "fn " + std::to_string(fn.m_Unit) + ' ';
      put_len_str(fn.m_LinkName);
      body.push_back('\n');
    }
    for (const uint32_t idx : cgu.m_PlacedInstances) {
      body += "ii " + std::to_string(idx) + '\n';
    }
    for (const uint32_t p : cgu.m_Providers) {
      body += "pv " + std::to_string(p) + '\n';
    }
    for (const auto& gp : cgu.m_GenericProviders) {
      body += "gp " + std::to_string(gp.m_Unit) + ' ';
      put_len_str(gp.m_LinkName);
      body.push_back('\n');
    }
    for (const auto& lt : cgu.m_LayoutTypes) {
      body += "lt ";
      put_len_str(lt);
      body.push_back('\n');
    }
  }

  if (kPartitionMemoHeader.size() + 69 + body.size() > kPartitionMemoMaxBytes) {
    return std::nullopt;
  }
  return std::string(kPartitionMemoHeader) + "mac " +
         ToHex(PartitionMemoMac(secret, body)) + '\n' + body;
}

std::optional<PartitionMemo> ParsePartitionMemo(const Digest& secret,
                                                std::string_view bytes,
                                                size_t max_bytes) {
  if (bytes.size() > max_bytes || !bytes.starts_with(kPartitionMemoHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kPartitionMemoHeader.size());
  if (!bytes.starts_with("mac ")) {
    return std::nullopt;
  }
  bytes.remove_prefix(4);
  const size_t mac_nl = bytes.find('\n');
  if (mac_nl == std::string_view::npos) {
    return std::nullopt;
  }
  const auto recorded_mac = ParseHex(bytes.substr(0, mac_nl));
  if (!recorded_mac) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_nl + 1);
  if (!DigestEqual(*recorded_mac, PartitionMemoMac(secret, bytes))) {
    return std::nullopt;
  }

  auto next_line = [&]() -> std::optional<std::string_view> {
    const size_t nl = bytes.find('\n');
    if (nl == std::string_view::npos) {
      return std::nullopt;
    }
    const std::string_view line = bytes.substr(0, nl);
    bytes.remove_prefix(nl + 1);
    return line;
  };
  auto next_token =
      [](std::string_view& line) -> std::optional<std::string_view> {
    while (!line.empty() && line.front() == ' ') {
      line.remove_prefix(1);
    }
    if (line.empty()) {
      return std::nullopt;
    }
    const size_t sp = line.find(' ');
    const std::string_view tok = line.substr(0, sp);
    line.remove_prefix(sp == std::string_view::npos ? line.size() : sp + 1);
    return tok;
  };
  auto parse_bool_tok = [](std::string_view tok, bool& out) -> bool {
    if (tok == "0") {
      out = false;
      return true;
    }
    if (tok == "1") {
      out = true;
      return true;
    }
    return false;
  };
  auto parse_u32_tok = [](std::string_view tok, uint32_t& out) -> bool {
    uint64_t val = 0;
    if (!ParseU64Decimal(tok, val) || val > UINT32_MAX) {
      return false;
    }
    out = static_cast<uint32_t>(val);
    return true;
  };
  auto take_len_field = [](std::string_view& line, std::string& out) -> bool {
    while (!line.empty() && line.front() == ' ') {
      line.remove_prefix(1);
    }
    const auto sv = TakeLengthPrefixed(line, k_SummaryEffectStrLimit);
    if (!sv) {
      return false;
    }
    out.assign(*sv);
    if (!line.empty() && line.front() == ' ') {
      line.remove_prefix(1);
    }
    return true;
  };

  PartitionMemo memo;
  auto l_slot = next_line();
  auto l_prog = next_line();
  auto l_flags = next_line();
  if (!l_slot || !l_prog || !l_flags || !l_slot->starts_with("slot ") ||
      !l_prog->starts_with("program ") || !l_flags->starts_with("flags ")) {
    return std::nullopt;
  }
  const auto d_slot = ParseHex(l_slot->substr(5));
  const auto d_prog = ParseHex(l_prog->substr(8));
  if (!d_slot || !d_prog) {
    return std::nullopt;
  }
  memo.m_SlotKey = *d_slot;
  memo.m_ProgramDigest = *d_prog;

  std::string_view fl = l_flags->substr(6);
  auto t0 = next_token(fl), t1 = next_token(fl), t2 = next_token(fl),
       t3 = next_token(fl);
  if (!t0 || !t1 || !t2 || !t3 || next_token(fl) ||
      !parse_bool_tok(*t0, memo.m_InstancesOwned) ||
      !parse_bool_tok(*t1, memo.m_CrossUnitInline) ||
      !parse_bool_tok(*t2, memo.m_ReachabilityPruned) ||
      !ParseU64Decimal(*t3, memo.m_InstancesPlaced)) {
    return std::nullopt;
  }

  auto l_units = next_line();
  uint64_t unit_count = 0;
  if (!l_units || !l_units->starts_with("units ") ||
      !ParseU64Decimal(l_units->substr(6), unit_count) ||
      unit_count > kPartitionMemoUnitLimit) {
    return std::nullopt;
  }
  memo.m_UnitInputs.reserve(static_cast<size_t>(unit_count));
  memo.m_UnitPlacements.reserve(static_cast<size_t>(unit_count));
  for (uint64_t u = 0; u < unit_count; ++u) {
    auto lu = next_line();
    if (!lu || !lu->starts_with("u ")) {
      return std::nullopt;
    }
    std::string_view sv = lu->substr(2);
    auto h0 = next_token(sv), h1 = next_token(sv);
    if (!h0 || !h1 || next_token(sv)) {
      return std::nullopt;
    }
    auto d0 = ParseHex(*h0), d1 = ParseHex(*h1);
    if (!d0 || !d1) {
      return std::nullopt;
    }
    memo.m_UnitInputs.push_back(*d0);
    memo.m_UnitPlacements.push_back(*d1);
  }

  auto l_exp = next_line();
  uint64_t exp_count = 0;
  if (!l_exp || !l_exp->starts_with("exports ") ||
      !ParseU64Decimal(l_exp->substr(8), exp_count) ||
      exp_count > kPartitionMemoFnLimit) {
    return std::nullopt;
  }
  memo.m_ExportedFns.reserve(static_cast<size_t>(exp_count));
  for (uint64_t i = 0; i < exp_count; ++i) {
    auto lx = next_line();
    if (!lx || !lx->starts_with("x ")) {
      return std::nullopt;
    }
    std::string_view sv = lx->substr(2);
    std::string name;
    if (!take_len_field(sv, name) || !sv.empty()) {
      return std::nullopt;
    }
    memo.m_ExportedFns.push_back(std::move(name));
  }

  auto read_refs = [&](std::string_view sec, std::string_view tag,
                       std::vector<MemoFnRef>& out) -> bool {
    auto lh = next_line();
    uint64_t cnt = 0;
    if (!lh || !lh->starts_with(sec) || lh->size() <= sec.size() ||
        (*lh)[sec.size()] != ' ' ||
        !ParseU64Decimal(lh->substr(sec.size() + 1), cnt) ||
        cnt > kPartitionMemoFnLimit) {
      return false;
    }
    out.reserve(static_cast<size_t>(cnt));
    for (uint64_t i = 0; i < cnt; ++i) {
      auto lr = next_line();
      if (!lr || !lr->starts_with(tag) || lr->size() <= tag.size() ||
          (*lr)[tag.size()] != ' ') {
        return false;
      }
      std::string_view sv = lr->substr(tag.size() + 1);
      auto ut = next_token(sv);
      MemoFnRef ref;
      if (!ut || !parse_u32_tok(*ut, ref.m_Unit) || ref.m_Unit >= unit_count ||
          !take_len_field(sv, ref.m_LinkName) || ref.m_LinkName.empty() ||
          !sv.empty()) {
        return false;
      }
      out.push_back(std::move(ref));
    }
    return true;
  };
  if (!read_refs("extfns", "ef", memo.m_ReachedExternFunctions) ||
      !read_refs("extglobs", "eg", memo.m_ReachedExternGlobals) ||
      !read_refs("constfor", "cf", memo.m_ConstForFns)) {
    return std::nullopt;
  }

  auto l_insts = next_line();
  uint64_t inst_count = 0;
  if (!l_insts || !l_insts->starts_with("instances ") ||
      !ParseU64Decimal(l_insts->substr(10), inst_count) ||
      inst_count > kPartitionMemoInstanceLimit) {
    return std::nullopt;
  }
  memo.m_Instances.reserve(static_cast<size_t>(inst_count));
  for (uint64_t i = 0; i < inst_count; ++i) {
    auto li = next_line();
    if (!li || !li->starts_with("i ")) {
      return std::nullopt;
    }
    std::string_view sv = li->substr(2);
    MemoInstanceSpec spec;
    auto ut = next_token(sv), pt = next_token(sv);
    if (!ut || !pt || !parse_u32_tok(*ut, spec.m_Unit) ||
        spec.m_Unit >= unit_count || !parse_bool_tok(*pt, spec.m_IsAsyncPoll) ||
        !take_len_field(sv, spec.m_TemplateLinkName) ||
        spec.m_TemplateLinkName.empty() ||
        !take_len_field(sv, spec.m_LinkName) || spec.m_LinkName.empty()) {
      return std::nullopt;
    }
    auto ac_tok = next_token(sv);
    uint64_t argc = 0;
    if (!ac_tok || !ParseU64Decimal(*ac_tok, argc) ||
        argc > k_SummaryEffectArgLimit) {
      return std::nullopt;
    }
    spec.m_EncodedArgs.resize(static_cast<size_t>(argc));
    for (uint64_t k = 0; k < argc; ++k) {
      if (!take_len_field(sv, spec.m_EncodedArgs[static_cast<size_t>(k)])) {
        return std::nullopt;
      }
    }
    auto lc_tok = next_token(sv);
    uint64_t layoutc = 0;
    if (!lc_tok || !ParseU64Decimal(*lc_tok, layoutc) ||
        layoutc > kPartitionMemoFnLimit) {
      return std::nullopt;
    }
    spec.m_LayoutTypes.resize(static_cast<size_t>(layoutc));
    for (uint64_t k = 0; k < layoutc; ++k) {
      if (!take_len_field(sv, spec.m_LayoutTypes[static_cast<size_t>(k)])) {
        return std::nullopt;
      }
    }
    if (!sv.empty()) {
      return std::nullopt;
    }
    memo.m_Instances.push_back(std::move(spec));
  }

  auto l_cgus = next_line();
  uint64_t cgu_count = 0;
  if (!l_cgus || !l_cgus->starts_with("cgus ") ||
      !ParseU64Decimal(l_cgus->substr(5), cgu_count) ||
      cgu_count > kPartitionMemoCguLimit) {
    return std::nullopt;
  }
  memo.m_Cgus.reserve(static_cast<size_t>(cgu_count));
  for (uint64_t c = 0; c < cgu_count; ++c) {
    auto lc = next_line();
    if (!lc || !lc->starts_with("c ")) {
      return std::nullopt;
    }
    std::string_view sv = lc->substr(2);
    MemoCguSpec cgu;
    auto tok_u = next_token(sv), tok_b = next_token(sv),
         tok_bs = next_token(sv);
    auto tok_en = next_token(sv), tok_wh = next_token(sv),
         tok_st = next_token(sv);
    auto tok_in = next_token(sv), tok_si = next_token(sv);
    auto tok_ng = next_token(sv), tok_pi = next_token(sv),
         tok_pv = next_token(sv);
    auto tok_gp = next_token(sv), tok_lt = next_token(sv);
    uint64_t ngc = 0, pic = 0, pvc = 0, gpc = 0, ltc = 0;
    if (!tok_u || !tok_b || !tok_bs || !tok_en || !tok_wh || !tok_st ||
        !tok_in || !tok_si || !tok_ng || !tok_pi || !tok_pv || !tok_gp ||
        !tok_lt || next_token(sv) || !parse_u32_tok(*tok_u, cgu.m_Unit) ||
        (unit_count > 0 && cgu.m_Unit >= unit_count) ||
        !parse_u32_tok(*tok_b, cgu.m_Bucket) ||
        !parse_u32_tok(*tok_bs, cgu.m_Buckets) ||
        !parse_bool_tok(*tok_en, cgu.m_Entry) ||
        !parse_bool_tok(*tok_wh, cgu.m_WholeProgram) ||
        !parse_bool_tok(*tok_st, cgu.m_Statics) ||
        !parse_bool_tok(*tok_in, cgu.m_Instances) ||
        !parse_bool_tok(*tok_si, cgu.m_StdInstances) ||
        !ParseU64Decimal(*tok_ng, ngc) || !ParseU64Decimal(*tok_pi, pic) ||
        !ParseU64Decimal(*tok_pv, pvc) || !ParseU64Decimal(*tok_gp, gpc) ||
        !ParseU64Decimal(*tok_lt, ltc) || ngc > kPartitionMemoFnLimit ||
        pic > kPartitionMemoInstanceLimit || pvc > kPartitionMemoUnitLimit ||
        gpc > kPartitionMemoFnLimit || ltc > kPartitionMemoFnLimit) {
      return std::nullopt;
    }
    cgu.m_NonGenericFns.reserve(static_cast<size_t>(ngc));
    for (uint64_t k = 0; k < ngc; ++k) {
      auto lf = next_line();
      if (!lf || !lf->starts_with("fn ")) {
        return std::nullopt;
      }
      std::string_view fsv = lf->substr(3);
      MemoFnRef ref;
      auto u_tok = next_token(fsv);
      if (!u_tok || !parse_u32_tok(*u_tok, ref.m_Unit) ||
          ref.m_Unit >= unit_count || !take_len_field(fsv, ref.m_LinkName) ||
          ref.m_LinkName.empty() || !fsv.empty()) {
        return std::nullopt;
      }
      cgu.m_NonGenericFns.push_back(std::move(ref));
    }
    cgu.m_PlacedInstances.reserve(static_cast<size_t>(pic));
    for (uint64_t k = 0; k < pic; ++k) {
      auto li = next_line();
      uint32_t idx = 0;
      if (!li || !li->starts_with("ii ") ||
          !parse_u32_tok(li->substr(3), idx) || idx >= inst_count) {
        return std::nullopt;
      }
      cgu.m_PlacedInstances.push_back(idx);
    }
    cgu.m_Providers.reserve(static_cast<size_t>(pvc));
    for (uint64_t k = 0; k < pvc; ++k) {
      auto lp = next_line();
      uint32_t pv = 0;
      if (!lp || !lp->starts_with("pv ") || !parse_u32_tok(lp->substr(3), pv) ||
          pv >= unit_count) {
        return std::nullopt;
      }
      cgu.m_Providers.push_back(pv);
    }
    cgu.m_GenericProviders.reserve(static_cast<size_t>(gpc));
    for (uint64_t k = 0; k < gpc; ++k) {
      auto lg = next_line();
      if (!lg || !lg->starts_with("gp ")) {
        return std::nullopt;
      }
      std::string_view gsv = lg->substr(3);
      MemoFnRef ref;
      auto u_tok = next_token(gsv);
      if (!u_tok || !parse_u32_tok(*u_tok, ref.m_Unit) ||
          ref.m_Unit >= unit_count || !take_len_field(gsv, ref.m_LinkName) ||
          ref.m_LinkName.empty() || !gsv.empty()) {
        return std::nullopt;
      }
      cgu.m_GenericProviders.push_back(std::move(ref));
    }
    cgu.m_LayoutTypes.reserve(static_cast<size_t>(ltc));
    for (uint64_t k = 0; k < ltc; ++k) {
      auto ll = next_line();
      if (!ll || !ll->starts_with("lt ")) {
        return std::nullopt;
      }
      std::string_view lsv = ll->substr(3);
      std::string lt;
      if (!take_len_field(lsv, lt) || lt.empty() || !lsv.empty()) {
        return std::nullopt;
      }
      cgu.m_LayoutTypes.push_back(std::move(lt));
    }
    memo.m_Cgus.push_back(std::move(cgu));
  }

  if (!bytes.empty()) {
    return std::nullopt;
  }
  return memo;
}

std::optional<PartitionMemo> ReadPartitionMemo(const Digest& secret,
                                               const fs::path& file,
                                               size_t max_bytes) {
  max_bytes = std::min(max_bytes, kPartitionMemoMaxBytes);
  if (file.empty() || !file.parent_path().empty()) {
    const fs::path parent = file.parent_path();
    if (!parent.empty()) {
      if (!TryRequireNoLinks(parent, file.filename(), "partition memo file")) {
        return std::nullopt;
      }
    }
  }
  const auto read = ReadBounded(file, max_bytes);
  if (read.m_Status != BoundedRead::Status::Ok) {
    return std::nullopt;
  }
  return ParsePartitionMemo(secret, read.m_Text, max_bytes);
}

bool WritePartitionMemo(const Digest& secret, const fs::path& dir,
                        const PartitionMemo& memo) {
  const auto formatted = FormatPartitionMemo(secret, memo);
  if (!formatted) {
    return false;
  }
  return AtomicWriteFile(dir, ToHex(memo.m_SlotKey) + ".pmem", "partition memo",
                         *formatted);
}

}  // namespace Agni
