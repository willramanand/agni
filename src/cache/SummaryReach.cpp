#include "cache/SummaryReach.hpp"

#include <charconv>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Reachability.hpp"
#include "platform/Files.hpp"

namespace Agni {

using cache_internal::DigestBytes;

namespace {
constexpr std::string_view kReachHeader = "crux-summary-reach-1\n";
constexpr std::string_view kReachMacDomain = "crux-summary-reach-mac-1\n";
constexpr size_t kHexDigits = 2 * k_HashSize;

Digest ReachMac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.Update(kReachMacDomain).Update(body);
  return hasher.GetDigest();
}

std::optional<Digest> ParseDigestHex(std::string_view text) {
  if (text.size() != kHexDigits) {
    return std::nullopt;
  }
  Digest digest{};
  for (size_t i = 0; i < k_HashSize; ++i) {
    unsigned value = 0;
    for (size_t j = 0; j < 2; ++j) {
      const char c = text[2 * i + j];
      unsigned nibble = 0;
      if (c >= '0' && c <= '9') {
        nibble = static_cast<unsigned>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        nibble = static_cast<unsigned>(c - 'a' + 10);
      } else {
        return std::nullopt;
      }
      value = value * 16 + nibble;
    }
    digest[i] = static_cast<unsigned char>(value);
  }
  return digest;
}

std::optional<size_t> ParseUint(std::string_view text, size_t limit) {
  if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
    return std::nullopt;
  }
  size_t value = 0;
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() ||
      value > limit) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::string_view> NextLine(std::string_view& bytes) {
  const auto end = bytes.find('\n');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto line = bytes.substr(0, end);
  bytes.remove_prefix(end + 1);
  return line;
}

std::optional<std::string_view> NextWord(std::string_view& line) {
  const auto end = line.find(' ');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto token = line.substr(0, end);
  line.remove_prefix(end + 1);
  return token;
}

std::optional<std::string_view> ParseLenStr(std::string_view& bytes,
                                            size_t limit) {
  const auto colon = bytes.find(':');
  if (colon == std::string_view::npos) {
    return std::nullopt;
  }
  const auto len = ParseUint(bytes.substr(0, colon), limit);
  if (!len) {
    return std::nullopt;
  }
  bytes.remove_prefix(colon + 1);
  if (bytes.size() < *len) {
    return std::nullopt;
  }
  const auto str = bytes.substr(0, *len);
  bytes.remove_prefix(*len);
  return str;
}
}  // namespace

std::optional<SummaryReachMap> ParseSummaryReach(const Digest& secret,
                                                 std::string_view bytes,
                                                 size_t max_bytes) {
  if (bytes.size() > max_bytes || !bytes.starts_with(kReachHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kReachHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexDigits + 1 ||
      !bytes.starts_with(kMacTag) ||
      bytes[kMacTag.size() + kHexDigits] != '\n') {
    return std::nullopt;
  }
  const auto recorded =
      ParseDigestHex(bytes.substr(kMacTag.size(), kHexDigits));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexDigits + 1);
  if (!DigestEqual(*recorded, ReachMac(secret, bytes))) {
    return std::nullopt;
  }
  constexpr size_t kMinFnBytes = 9;    // "fn 0: 0 0\n"
  constexpr size_t kMinEdgeBytes = 5;  // "c 0:\n" or "t 0:\n"
  SummaryReachMap map;
  while (!bytes.empty()) {
    auto line = NextLine(bytes);
    if (!line || !line->starts_with("unit ") ||
        map.m_Units.size() >= kSummaryUnitLimit) {
      return std::nullopt;
    }
    line->remove_prefix(5);
    const auto predict_text = NextWord(*line);
    if (!predict_text) {
      return std::nullopt;
    }
    const auto predict = ParseDigestHex(*predict_text);
    const auto fn_count = ParseUint(*line, kSummaryFunctionLimit);
    if (!predict || !fn_count || *fn_count > bytes.size() / kMinFnBytes) {
      return std::nullopt;
    }
    auto& unit_map = map.m_Units[DigestBytes(*predict)];
    for (size_t i = 0; i < *fn_count; ++i) {
      auto fn_line = NextLine(bytes);
      if (!fn_line || !fn_line->starts_with("fn ")) {
        return std::nullopt;
      }
      fn_line->remove_prefix(3);
      const auto name = ParseLenStr(*fn_line, kSummaryNameLimit);
      if (!name || fn_line->empty() || (*fn_line)[0] != ' ') {
        return std::nullopt;
      }
      fn_line->remove_prefix(1);
      const auto n_callees = NextWord(*fn_line);
      if (!n_callees) {
        return std::nullopt;
      }
      const auto c_count = ParseUint(*n_callees, kSummaryFunctionLimit);
      const auto t_count = ParseUint(*fn_line, kSummaryFunctionLimit);
      if (!c_count || !t_count) {
        return std::nullopt;
      }
      const size_t max_edges = bytes.size() / kMinEdgeBytes;
      if (*c_count > max_edges || *t_count > max_edges ||
          *c_count + *t_count > max_edges) {
        return std::nullopt;
      }
      SummaryFunctionReach fn_reach;
      fn_reach.m_LinkName = std::string(*name);
      fn_reach.m_Callees.reserve(*c_count);
      fn_reach.m_NominalTypes.reserve(*t_count);
      for (size_t j = 0; j < *c_count; ++j) {
        auto c_line = NextLine(bytes);
        if (!c_line || !c_line->starts_with("c ")) {
          return std::nullopt;
        }
        c_line->remove_prefix(2);
        const auto c_name = ParseLenStr(*c_line, kSummaryNameLimit);
        if (!c_name || !c_line->empty()) {
          return std::nullopt;
        }
        fn_reach.m_Callees.emplace_back(*c_name);
      }
      for (size_t j = 0; j < *t_count; ++j) {
        auto t_line = NextLine(bytes);
        if (!t_line || !t_line->starts_with("t ")) {
          return std::nullopt;
        }
        t_line->remove_prefix(2);
        const auto t_name = ParseLenStr(*t_line, kSummaryNameLimit);
        if (!t_name || !t_line->empty()) {
          return std::nullopt;
        }
        fn_reach.m_NominalTypes.emplace_back(*t_name);
      }
      unit_map.emplace(fn_reach.m_LinkName, std::move(fn_reach));
    }
  }
  return map;
}

std::optional<SummaryReachMap> ReadSummaryReach(
    const Digest& secret, const std::filesystem::path& file, size_t max_bytes) {
  const auto read = ReadBounded(file, max_bytes);
  if (read.m_Status != BoundedRead::Status::Ok) {
    return std::nullopt;
  }
  return ParseSummaryReach(secret, read.m_Text, max_bytes);
}

std::string FormatSummaryReach(const Digest& secret, const Program& program,
                               const BodySummaries& summaries,
                               const SummaryReachMap* previous) {
  std::string body;
  std::unordered_set<std::string> seen_predict;
  for (size_t index = 0; index < program.m_Units.size(); ++index) {
    if (summaries.m_Tainted[index] || index >= summaries.m_Predict.size()) {
      continue;
    }
    const std::string pbytes = DigestBytes(summaries.m_Predict[index]);
    if (!seen_predict.insert(pbytes).second) {
      continue;
    }
    const auto& functions = program.m_Units[index]->m_Module.m_Functions;
    std::vector<SummaryFunctionReach> entries;
    const std::unordered_map<std::string, SummaryFunctionReach>* prev_unit =
        nullptr;
    if (previous) {
      if (const auto found = previous->m_Units.find(pbytes);
          found != previous->m_Units.end()) {
        prev_unit = &found->second;
      }
    }
    bool ok = true;
    for (const auto& f : functions) {
      if (!SummaryPlainFunction(f)) {
        continue;
      }
      if (f.m_LinkName.size() > kSummaryNameLimit) {
        ok = false;
        break;
      }
      if (f.m_SummarySkipped) {
        if (!prev_unit) {
          ok = false;
          break;
        }
        const auto found = prev_unit->find(f.m_LinkName);
        if (found == prev_unit->end()) {
          ok = false;
          break;
        }
        entries.push_back(found->second);
      } else {
        entries.push_back(ExtractFunctionReach(program, f));
      }
    }
    if (!ok) {
      continue;
    }
    body += "unit " + ToHex(summaries.m_Predict[index]) + ' ' +
            std::to_string(entries.size()) + '\n';
    for (const auto& e : entries) {
      body += "fn " + std::to_string(e.m_LinkName.size()) + ':' + e.m_LinkName +
              ' ' + std::to_string(e.m_Callees.size()) + ' ' +
              std::to_string(e.m_NominalTypes.size()) + '\n';
      for (const auto& c : e.m_Callees) {
        body += "c " + std::to_string(c.size()) + ':' + c + '\n';
      }
      for (const auto& t : e.m_NominalTypes) {
        body += "t " + std::to_string(t.size()) + ':' + t + '\n';
      }
    }
  }
  return std::string(kReachHeader) + "mac " + ToHex(ReachMac(secret, body)) +
         '\n' + body;
}

}  // namespace Agni
