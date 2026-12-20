#ifndef AGNI_SRC_CACHE_SNAPSHOT_BINARY_H_
#define AGNI_SRC_CACHE_SNAPSHOT_BINARY_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/string_hash.h"
#include "cache/snapshot/format.h"
#include "language/lang_items.h"
#include "model/traits.h"
#include "model/type_name.h"
#include "model/wide_constant.h"
#include "source/span.h"

namespace crux::snapshot_internal {

inline constexpr size_t max_vec_items = size_t{1} << 20;

inline void append_u32_le(std::string& out, uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFFu));
  out.push_back(static_cast<char>((v >> 8u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 16u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 24u) & 0xFFu));
}

inline void append_u64_le(std::string& out, uint64_t v) {
  for (unsigned i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((v >> (8u * i)) & 0xFFu));
  }
}

inline uint32_t read_u32_le_raw(const char* p) {
  return static_cast<uint32_t>(static_cast<unsigned char>(p[0])) |
         (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8u) |
         (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16u) |
         (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24u);
}

inline uint32_t pack_traits(const TypeTraits& t) {
  uint32_t bits = static_cast<uint32_t>(t.literal) << 20;
  if (t.copyable) {
    bits |= (1u << 0);
  }
  if (t.cleanup) {
    bits |= (1u << 1);
  }
  if (t.destructor) {
    bits |= (1u << 2);
  }
  if (t.enumeration) {
    bits |= (1u << 3);
  }
  if (t.results) {
    bits |= (1u << 4);
  }
  if (t.parametric) {
    bits |= (1u << 5);
  }
  if (t.never_drops) {
    bits |= (1u << 6);
  }
  if (t.interior_root) {
    bits |= (1u << 7);
  }
  if (t.interior) {
    bits |= (1u << 8);
  }
  if (t.borrows) {
    bits |= (1u << 9);
  }
  if (t.mutable_borrows) {
    bits |= (1u << 10);
  }
  if (t.loan_drop) {
    bits |= (1u << 11);
  }
  if (t.linear_root) {
    bits |= (1u << 12);
  }
  if (t.linear) {
    bits |= (1u << 13);
  }
  if (t.released_linear) {
    bits |= (1u << 14);
  }
  if (t.share) {
    bits |= (1u << 15);
  }
  if (t.transfer) {
    bits |= (1u << 16);
  }
  if (t.reload_safe) {
    bits |= (1u << 17);
  }
  if (t.plain) {
    bits |= (1u << 18);
  }
  if (t.zero_valid) {
    bits |= (1u << 19);
  }
  return bits;
}

inline TypeTraits unpack_traits(uint32_t bits) {
  TypeTraits t;
  t.literal = static_cast<LiteralRole>(bits >> 20);
  t.copyable = (bits & (1u << 0)) != 0;
  t.cleanup = (bits & (1u << 1)) != 0;
  t.destructor = (bits & (1u << 2)) != 0;
  t.enumeration = (bits & (1u << 3)) != 0;
  t.results = (bits & (1u << 4)) != 0;
  t.parametric = (bits & (1u << 5)) != 0;
  t.never_drops = (bits & (1u << 6)) != 0;
  t.interior_root = (bits & (1u << 7)) != 0;
  t.interior = (bits & (1u << 8)) != 0;
  t.borrows = (bits & (1u << 9)) != 0;
  t.mutable_borrows = (bits & (1u << 10)) != 0;
  t.loan_drop = (bits & (1u << 11)) != 0;
  t.linear_root = (bits & (1u << 12)) != 0;
  t.linear = (bits & (1u << 13)) != 0;
  t.released_linear = (bits & (1u << 14)) != 0;
  t.share = (bits & (1u << 15)) != 0;
  t.transfer = (bits & (1u << 16)) != 0;
  t.reload_safe = (bits & (1u << 17)) != 0;
  t.plain = (bits & (1u << 18)) != 0;
  t.zero_valid = (bits & (1u << 19)) != 0;
  return t;
}

// ============================================================================
// Bounded Binary Writer & Reader (with local interned string table)
// ============================================================================

class BinWriter {
 public:
  std::string buf;
  std::vector<std::string> strings;
  StringUnorderedMap<uint32_t> str_index;
  bool failed = false;
  bool skip_spans = false;
  bool normalize_locals = false;
  std::unordered_map<int64_t, uint32_t> local_sym_map;

  uint32_t intern(std::string_view s) {
    if (const auto it = str_index.find(s); it != str_index.end()) {
      return it->second;
    }
    const auto id = static_cast<uint32_t>(strings.size());
    strings.emplace_back(s);
    str_index.emplace(strings.back(), id);
    return id;
  }

  void u8(uint8_t v) { buf.push_back(static_cast<char>(v)); }
  void b(bool v) { u8(v ? 1u : 0u); }
  void u16(uint16_t v) {
    u8(static_cast<uint8_t>(v & 0xFFu));
    u8(static_cast<uint8_t>((v >> 8u) & 0xFFu));
  }
  void u32(uint32_t v) { append_u32_le(buf, v); }
  void u64(uint64_t v) { append_u64_le(buf, v); }
  void i64(int64_t v) { u64(static_cast<uint64_t>(v)); }
  void varu(uint64_t v) {
    while (v >= 0x80u) {
      u8(static_cast<uint8_t>((v & 0x7Fu) | 0x80u));
      v >>= 7u;
    }
    u8(static_cast<uint8_t>(v));
  }
  void vari(int64_t v) {
    const uint64_t uv = static_cast<uint64_t>(v);
    const uint64_t zz = (uv << 1u) ^ static_cast<uint64_t>(v >> 63);
    varu(zz);
  }
  void f64(double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    u64(bits);
  }
  void bytes(const void* data, size_t n) {
    if (n > 0) {
      buf.append(reinterpret_cast<const char*>(data), n);
    }
  }
  void raw_str(std::string_view s) {
    varu(s.size());
    bytes(s.data(), s.size());
  }
  void str(std::string_view s) { varu(intern(s)); }
  void span(const Span& s) {
    if (skip_spans) {
      return;
    }
    varu(s.start);
    varu(s.end);
  }
  void local_sym(int64_t s) {
    if (!normalize_locals || s < 0) {
      vari(s);
      return;
    }
    auto [it, inserted] = local_sym_map.try_emplace(
        s, static_cast<uint32_t>(local_sym_map.size()));
    varu(it->second);
  }
  void wide(const Wide& w) {
    if (w >= static_cast<Wide>(INT64_MIN) &&
        w <= static_cast<Wide>(INT64_MAX)) {
      u8(0);
      vari(static_cast<int64_t>(w));
    } else {
      u8(1);
      using UWide = unsigned _BitInt(256);
      const UWide uw = static_cast<UWide>(w);
      for (unsigned k = 0; k < 4; ++k) {
        u64(static_cast<uint64_t>(uw >> (k * 64u)));
      }
    }
  }
  void wide_const(const WideConstant& c) {
    if (!c) {
      u8(0);
    } else {
      u8(1);
      wide(*c);
    }
  }

  // Finalizes into `[string_table][body]`.
  std::string finish_with_strings() const {
    BinWriter hdr;
    hdr.varu(strings.size());
    for (const auto& s : strings) {
      hdr.varu(s.size());
      hdr.bytes(s.data(), s.size());
    }
    std::string out;
    out.reserve(hdr.buf.size() + buf.size());
    out.append(hdr.buf);
    out.append(buf);
    return out;
  }
};

class BinReader {
 public:
  const uint8_t* ptr = nullptr;
  const uint8_t* end = nullptr;
  bool failed = false;
  size_t depth = 0;
  std::vector<std::string> strings;
  std::vector<std::optional<TypeName>> type_names;
  std::unordered_map<uint32_t, std::shared_ptr<TypeTraits>> shared_traits;

  BinReader(const char* data, size_t size)
      : ptr(reinterpret_cast<const uint8_t*>(data)),
        end(reinterpret_cast<const uint8_t*>(data) + size) {}

  [[nodiscard]] size_t remaining() const noexcept {
    return static_cast<size_t>(end - ptr);
  }
  void fail() noexcept { failed = true; }
  bool enter_depth() noexcept {
    if (failed || depth >= std_snapshot_max_depth) {
      failed = true;
      return false;
    }
    ++depth;
    return true;
  }
  void leave_depth() noexcept {
    if (depth > 0) {
      --depth;
    }
  }

  uint8_t u8() noexcept {
    if (failed || remaining() < 1) {
      failed = true;
      return 0;
    }
    return *ptr++;
  }
  bool b() noexcept {
    const uint8_t v = u8();
    if (v > 1) {
      failed = true;
      return false;
    }
    return v == 1;
  }
  uint16_t u16() noexcept {
    if (failed || remaining() < 2) {
      failed = true;
      return 0;
    }
    const uint16_t v = static_cast<uint16_t>(
        static_cast<uint32_t>(ptr[0]) | (static_cast<uint32_t>(ptr[1]) << 8u));
    ptr += 2;
    return v;
  }
  uint32_t u32() noexcept {
    if (failed || remaining() < 4) {
      failed = true;
      return 0;
    }
    const uint32_t v = static_cast<uint32_t>(ptr[0]) |
                       (static_cast<uint32_t>(ptr[1]) << 8u) |
                       (static_cast<uint32_t>(ptr[2]) << 16u) |
                       (static_cast<uint32_t>(ptr[3]) << 24u);
    ptr += 4;
    return v;
  }
  uint64_t u64() noexcept {
    if (failed || remaining() < 8) {
      failed = true;
      return 0;
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) {
      v |= static_cast<uint64_t>(ptr[i]) << (8u * i);
    }
    ptr += 8;
    return v;
  }
  int64_t i64() noexcept { return static_cast<int64_t>(u64()); }
  uint64_t varu() noexcept {
    uint64_t result = 0;
    unsigned shift = 0;
    while (true) {
      if (failed || remaining() < 1 || shift >= 64) {
        failed = true;
        return 0;
      }
      const uint8_t byte = *ptr++;
      if (shift == 63 && byte > 1) {
        failed = true;
        return 0;
      }
      result |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
      if ((byte & 0x80u) == 0) {
        return result;
      }
      shift += 7;
    }
  }
  int64_t vari() noexcept {
    const uint64_t zz = varu();
    return static_cast<int64_t>((zz >> 1u) ^ (~(zz & 1u) + 1u));
  }
  double f64() noexcept {
    const uint64_t bits = u64();
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
  }
  bool read_bytes(void* dst, size_t n) noexcept {
    if (failed || remaining() < n) {
      failed = true;
      return false;
    }
    if (n > 0) {
      std::memcpy(dst, ptr, n);
      ptr += n;
    }
    return true;
  }
  size_t count(size_t max_items, size_t min_bytes_per_item = 1) noexcept {
    const uint64_t n = varu();
    if (failed || n > max_items ||
        (min_bytes_per_item > 0 && n > remaining() / min_bytes_per_item)) {
      failed = true;
      return 0;
    }
    return static_cast<size_t>(n);
  }
  std::string raw_str() {
    const size_t n = count(std_snapshot_max_bytes, 1);
    if (failed) {
      return {};
    }
    std::string s(reinterpret_cast<const char*>(ptr), n);
    ptr += n;
    return s;
  }
  bool read_string_table() {
    const size_t n = count(std_snapshot_max_strings, 1);
    if (failed) {
      return false;
    }
    strings.resize(n);
    type_names.resize(n);
    for (size_t i = 0; i < n; ++i) {
      strings[i] = raw_str();
      if (failed) {
        return false;
      }
    }
    return true;
  }
  const std::string& str_ref() {
    static const std::string empty;
    const uint64_t id = varu();
    if (failed || id >= strings.size()) {
      failed = true;
      return empty;
    }
    return strings[static_cast<size_t>(id)];
  }
  std::string str() { return str_ref(); }
  TypeName type_name() {
    const uint64_t id = varu();
    if (failed || id >= strings.size()) {
      failed = true;
      return {};
    }
    const auto idx = static_cast<size_t>(id);
    if (!type_names[idx]) {
      type_names[idx].emplace(strings[idx]);
    }
    return *type_names[idx];
  }
  std::shared_ptr<TypeTraits> intern_traits(uint32_t bits) {
    auto [it, fresh] = shared_traits.try_emplace(bits);
    if (fresh) {
      it->second = std::make_shared<TypeTraits>(unpack_traits(bits));
    }
    return it->second;
  }
  Span span() noexcept {
    Span s;
    s.start = static_cast<size_t>(varu());
    s.end = static_cast<size_t>(varu());
    return s;
  }
  Wide wide() noexcept {
    const uint8_t tag = u8();
    if (failed) {
      return 0;
    }
    if (tag == 0) {
      return static_cast<Wide>(vari());
    }
    if (tag == 1) {
      using UWide = unsigned _BitInt(256);
      UWide uw = 0;
      for (unsigned k = 0; k < 4; ++k) {
        const uint64_t limb = u64();
        uw |= static_cast<UWide>(limb) << (k * 64u);
      }
      return static_cast<Wide>(uw);
    }
    failed = true;
    return 0;
  }
  WideConstant wide_const() {
    const uint8_t tag = u8();
    if (failed) {
      return {};
    }
    if (tag == 0) {
      return {};
    }
    if (tag == 1) {
      return WideConstant(wide());
    }
    failed = true;
    return {};
  }
};

}  // namespace crux::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_BINARY_H_
