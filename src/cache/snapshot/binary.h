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

#include "base/StringHash.hpp"
#include "cache/snapshot/format.h"
#include "language/LangItems.hpp"
#include "model/Traits.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni::snapshot_internal {

inline constexpr size_t kMaxVecItems = size_t{1} << 20;

inline void AppendU32Le(std::string& out, uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFFu));
  out.push_back(static_cast<char>((v >> 8u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 16u) & 0xFFu));
  out.push_back(static_cast<char>((v >> 24u) & 0xFFu));
}

inline void AppendU64Le(std::string& out, uint64_t v) {
  for (unsigned i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((v >> (8u * i)) & 0xFFu));
  }
}

inline uint32_t ReadU32LeRaw(const char* p) {
  return static_cast<uint32_t>(static_cast<unsigned char>(p[0])) |
         (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8u) |
         (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16u) |
         (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24u);
}

inline uint32_t PackTraits(const TypeTraits& t) {
  uint32_t bits = static_cast<uint32_t>(t.m_Literal) << 20;
  if (t.m_Copyable) {
    bits |= (1u << 0);
  }
  if (t.m_Cleanup) {
    bits |= (1u << 1);
  }
  if (t.m_Destructor) {
    bits |= (1u << 2);
  }
  if (t.m_Enumeration) {
    bits |= (1u << 3);
  }
  if (t.m_Results) {
    bits |= (1u << 4);
  }
  if (t.m_Parametric) {
    bits |= (1u << 5);
  }
  if (t.m_NeverDrops) {
    bits |= (1u << 6);
  }
  if (t.m_InteriorRoot) {
    bits |= (1u << 7);
  }
  if (t.m_Interior) {
    bits |= (1u << 8);
  }
  if (t.m_Borrows) {
    bits |= (1u << 9);
  }
  if (t.m_MutableBorrows) {
    bits |= (1u << 10);
  }
  if (t.m_LoanDrop) {
    bits |= (1u << 11);
  }
  if (t.m_LinearRoot) {
    bits |= (1u << 12);
  }
  if (t.m_Linear) {
    bits |= (1u << 13);
  }
  if (t.m_ReleasedLinear) {
    bits |= (1u << 14);
  }
  if (t.m_Share) {
    bits |= (1u << 15);
  }
  if (t.m_Transfer) {
    bits |= (1u << 16);
  }
  if (t.m_ReloadSafe) {
    bits |= (1u << 17);
  }
  if (t.m_Plain) {
    bits |= (1u << 18);
  }
  if (t.m_ZeroValid) {
    bits |= (1u << 19);
  }
  return bits;
}

inline TypeTraits UnpackTraits(uint32_t bits) {
  TypeTraits t;
  t.m_Literal = static_cast<LiteralRole>(bits >> 20);
  t.m_Copyable = (bits & (1u << 0)) != 0;
  t.m_Cleanup = (bits & (1u << 1)) != 0;
  t.m_Destructor = (bits & (1u << 2)) != 0;
  t.m_Enumeration = (bits & (1u << 3)) != 0;
  t.m_Results = (bits & (1u << 4)) != 0;
  t.m_Parametric = (bits & (1u << 5)) != 0;
  t.m_NeverDrops = (bits & (1u << 6)) != 0;
  t.m_InteriorRoot = (bits & (1u << 7)) != 0;
  t.m_Interior = (bits & (1u << 8)) != 0;
  t.m_Borrows = (bits & (1u << 9)) != 0;
  t.m_MutableBorrows = (bits & (1u << 10)) != 0;
  t.m_LoanDrop = (bits & (1u << 11)) != 0;
  t.m_LinearRoot = (bits & (1u << 12)) != 0;
  t.m_Linear = (bits & (1u << 13)) != 0;
  t.m_ReleasedLinear = (bits & (1u << 14)) != 0;
  t.m_Share = (bits & (1u << 15)) != 0;
  t.m_Transfer = (bits & (1u << 16)) != 0;
  t.m_ReloadSafe = (bits & (1u << 17)) != 0;
  t.m_Plain = (bits & (1u << 18)) != 0;
  t.m_ZeroValid = (bits & (1u << 19)) != 0;
  return t;
}

// ============================================================================
// Bounded Binary Writer & Reader (with local interned string table)
// ============================================================================

class BinWriter {
 public:
  std::string buf_;
  std::vector<std::string> strings_;
  StringUnorderedMap<uint32_t> str_index_;
  bool failed_ = false;
  bool skip_spans_ = false;
  bool normalize_locals_ = false;
  std::unordered_map<int64_t, uint32_t> local_sym_map_;

  uint32_t Intern(std::string_view s) {
    if (const auto it = str_index_.find(s); it != str_index_.end()) {
      return it->second;
    }
    const auto id = static_cast<uint32_t>(strings_.size());
    strings_.emplace_back(s);
    str_index_.emplace(strings_.back(), id);
    return id;
  }

  void WriteU8(uint8_t v) { buf_.push_back(static_cast<char>(v)); }
  void WriteBool(bool v) { WriteU8(v ? 1u : 0u); }
  void WriteU16(uint16_t v) {
    WriteU8(static_cast<uint8_t>(v & 0xFFu));
    WriteU8(static_cast<uint8_t>((v >> 8u) & 0xFFu));
  }
  void WriteU32(uint32_t v) { AppendU32Le(buf_, v); }
  void WriteU64(uint64_t v) { AppendU64Le(buf_, v); }
  void WriteI64(int64_t v) { WriteU64(static_cast<uint64_t>(v)); }
  void WriteVarUint(uint64_t v) {
    while (v >= 0x80u) {
      WriteU8(static_cast<uint8_t>((v & 0x7Fu) | 0x80u));
      v >>= 7u;
    }
    WriteU8(static_cast<uint8_t>(v));
  }
  void WriteVarInt(int64_t v) {
    const uint64_t uv = static_cast<uint64_t>(v);
    const uint64_t zz = (uv << 1u) ^ static_cast<uint64_t>(v >> 63);
    WriteVarUint(zz);
  }
  void WriteF64(double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    WriteU64(bits);
  }
  void Bytes(const void* data, size_t n) {
    if (n > 0) {
      buf_.append(reinterpret_cast<const char*>(data), n);
    }
  }
  void WriteRawString(std::string_view s) {
    WriteVarUint(s.size());
    Bytes(s.data(), s.size());
  }
  void WriteString(std::string_view s) { WriteVarUint(Intern(s)); }
  void WriteSpan(const Span& s) {
    if (skip_spans_) {
      return;
    }
    WriteVarUint(s.m_Start);
    WriteVarUint(s.m_End);
  }
  void LocalSym(int64_t s) {
    if (!normalize_locals_ || s < 0) {
      WriteVarInt(s);
      return;
    }
    auto [it, inserted] = local_sym_map_.try_emplace(
        s, static_cast<uint32_t>(local_sym_map_.size()));
    WriteVarUint(it->second);
  }
  void WriteWide(const Wide& w) {
    if (w >= static_cast<Wide>(INT64_MIN) &&
        w <= static_cast<Wide>(INT64_MAX)) {
      WriteU8(0);
      WriteVarInt(static_cast<int64_t>(w));
    } else {
      WriteU8(1);
      using UWide = unsigned _BitInt(256);
      const UWide uw = static_cast<UWide>(w);
      for (unsigned k = 0; k < 4; ++k) {
        WriteU64(static_cast<uint64_t>(uw >> (k * 64u)));
      }
    }
  }
  void WriteWideConst(const WideConstant& c) {
    if (!c) {
      WriteU8(0);
    } else {
      WriteU8(1);
      WriteWide(*c);
    }
  }

  // Finalizes into `[string_table][body]`.
  std::string FinishWithStrings() const {
    BinWriter hdr;
    hdr.WriteVarUint(strings_.size());
    for (const auto& s : strings_) {
      hdr.WriteVarUint(s.size());
      hdr.Bytes(s.data(), s.size());
    }
    std::string out;
    out.reserve(hdr.buf_.size() + buf_.size());
    out.append(hdr.buf_);
    out.append(buf_);
    return out;
  }
};

class BinReader {
 public:
  const uint8_t* ptr_ = nullptr;
  const uint8_t* end_ = nullptr;
  bool failed_ = false;
  size_t depth_ = 0;
  std::vector<std::string> strings_;
  std::vector<std::optional<TypeName>> type_names_;
  std::unordered_map<uint32_t, std::shared_ptr<TypeTraits>> shared_traits_;

  BinReader(const char* data, size_t size)
      : ptr_(reinterpret_cast<const uint8_t*>(data)),
        end_(reinterpret_cast<const uint8_t*>(data) + size) {}

  [[nodiscard]] size_t Remaining() const noexcept {
    return static_cast<size_t>(end_ - ptr_);
  }
  void Fail() noexcept { failed_ = true; }
  bool EnterDepth() noexcept {
    if (failed_ || depth_ >= kStdSnapshotMaxDepth) {
      failed_ = true;
      return false;
    }
    ++depth_;
    return true;
  }
  void LeaveDepth() noexcept {
    if (depth_ > 0) {
      --depth_;
    }
  }

  uint8_t ReadU8() noexcept {
    if (failed_ || Remaining() < 1) {
      failed_ = true;
      return 0;
    }
    return *ptr_++;
  }
  bool ReadBool() noexcept {
    const uint8_t v = ReadU8();
    if (v > 1) {
      failed_ = true;
      return false;
    }
    return v == 1;
  }
  uint16_t ReadU16() noexcept {
    if (failed_ || Remaining() < 2) {
      failed_ = true;
      return 0;
    }
    const uint16_t v =
        static_cast<uint16_t>(static_cast<uint32_t>(ptr_[0]) |
                              (static_cast<uint32_t>(ptr_[1]) << 8u));
    ptr_ += 2;
    return v;
  }
  uint32_t ReadU32() noexcept {
    if (failed_ || Remaining() < 4) {
      failed_ = true;
      return 0;
    }
    const uint32_t v = static_cast<uint32_t>(ptr_[0]) |
                       (static_cast<uint32_t>(ptr_[1]) << 8u) |
                       (static_cast<uint32_t>(ptr_[2]) << 16u) |
                       (static_cast<uint32_t>(ptr_[3]) << 24u);
    ptr_ += 4;
    return v;
  }
  uint64_t ReadU64() noexcept {
    if (failed_ || Remaining() < 8) {
      failed_ = true;
      return 0;
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) {
      v |= static_cast<uint64_t>(ptr_[i]) << (8u * i);
    }
    ptr_ += 8;
    return v;
  }
  int64_t ReadI64() noexcept { return static_cast<int64_t>(ReadU64()); }
  uint64_t ReadVarUint() noexcept {
    uint64_t result = 0;
    unsigned shift = 0;
    while (true) {
      if (failed_ || Remaining() < 1 || shift >= 64) {
        failed_ = true;
        return 0;
      }
      const uint8_t byte = *ptr_++;
      if (shift == 63 && byte > 1) {
        failed_ = true;
        return 0;
      }
      result |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
      if ((byte & 0x80u) == 0) {
        return result;
      }
      shift += 7;
    }
  }
  int64_t ReadVarInt() noexcept {
    const uint64_t zz = ReadVarUint();
    return static_cast<int64_t>((zz >> 1u) ^ (~(zz & 1u) + 1u));
  }
  double ReadF64() noexcept {
    const uint64_t bits = ReadU64();
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
  }
  bool ReadBytes(void* dst, size_t n) noexcept {
    if (failed_ || Remaining() < n) {
      failed_ = true;
      return false;
    }
    if (n > 0) {
      std::memcpy(dst, ptr_, n);
      ptr_ += n;
    }
    return true;
  }
  size_t Count(size_t max_items, size_t min_bytes_per_item = 1) noexcept {
    const uint64_t n = ReadVarUint();
    if (failed_ || n > max_items ||
        (min_bytes_per_item > 0 && n > Remaining() / min_bytes_per_item)) {
      failed_ = true;
      return 0;
    }
    return static_cast<size_t>(n);
  }
  std::string ReadRawString() {
    const size_t n = Count(kStdSnapshotMaxBytes, 1);
    if (failed_) {
      return {};
    }
    std::string s(reinterpret_cast<const char*>(ptr_), n);
    ptr_ += n;
    return s;
  }
  bool ReadStringTable() {
    const size_t n = Count(kStdSnapshotMaxStrings, 1);
    if (failed_) {
      return false;
    }
    strings_.resize(n);
    type_names_.resize(n);
    for (size_t i = 0; i < n; ++i) {
      strings_[i] = ReadRawString();
      if (failed_) {
        return false;
      }
    }
    return true;
  }
  const std::string& ReadStringRef() {
    static const std::string kEmpty;
    const uint64_t id = ReadVarUint();
    if (failed_ || id >= strings_.size()) {
      failed_ = true;
      return kEmpty;
    }
    return strings_[static_cast<size_t>(id)];
  }
  std::string ReadString() { return ReadStringRef(); }
  TypeName ReadTypeName() {
    const uint64_t id = ReadVarUint();
    if (failed_ || id >= strings_.size()) {
      failed_ = true;
      return {};
    }
    const auto idx = static_cast<size_t>(id);
    if (!type_names_[idx]) {
      type_names_[idx].emplace(strings_[idx]);
    }
    return *type_names_[idx];
  }
  std::shared_ptr<TypeTraits> InternTraits(uint32_t bits) {
    auto [it, fresh] = shared_traits_.try_emplace(bits);
    if (fresh) {
      it->second = std::make_shared<TypeTraits>(UnpackTraits(bits));
    }
    return it->second;
  }
  Span ReadSpan() noexcept {
    Span s;
    s.m_Start = static_cast<size_t>(ReadVarUint());
    s.m_End = static_cast<size_t>(ReadVarUint());
    return s;
  }
  Wide ReadWide() noexcept {
    const uint8_t tag = ReadU8();
    if (failed_) {
      return 0;
    }
    if (tag == 0) {
      return static_cast<Wide>(ReadVarInt());
    }
    if (tag == 1) {
      using UWide = unsigned _BitInt(256);
      UWide uw = 0;
      for (unsigned k = 0; k < 4; ++k) {
        const uint64_t limb = ReadU64();
        uw |= static_cast<UWide>(limb) << (k * 64u);
      }
      return static_cast<Wide>(uw);
    }
    failed_ = true;
    return 0;
  }
  WideConstant ReadWideConst() {
    const uint8_t tag = ReadU8();
    if (failed_) {
      return {};
    }
    if (tag == 0) {
      return {};
    }
    if (tag == 1) {
      return WideConstant(ReadWide());
    }
    failed_ = true;
    return {};
  }
};

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_BINARY_H_
