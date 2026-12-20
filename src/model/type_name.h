#ifndef AGNI_SRC_MODEL_TYPE_NAME_H_
#define AGNI_SRC_MODEL_TYPE_NAME_H_

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include "base/Interner.hpp"

namespace Agni {

// Hybrid 8-byte immutable spelling of a type.
// - Bit 0 == 1: interned SymbolId ((id << 1) | 1) in StringInterner for names
// <= 512 bytes
//   (zero heap allocation, zero atomic refcount, O(1) equality).
// - Bit 0 == 0: intrusive refcounted heap LongTypeName* for huge names > 512
// bytes (e.g. from
//   doubling aliases) so long temporary/alias spellings never accumulate in the
//   global interner and are freed deterministically when Types / memos drop.
class TypeName {
  struct LongTypeName {
    std::atomic<uint32_t> refs{1};
    std::string text;
  };
  static_assert(alignof(LongTypeName) >= 8,
                "LongTypeName alignment must leave TypeName tag bit 0 clear");

  static constexpr size_t kMaxInternedBytes = 512;
  static constexpr uintptr_t kInternedTag = uintptr_t{1};
  static constexpr uintptr_t kEmptyBits =
      (static_cast<uintptr_t>(k_EmptySymbolId) << 1) | kInternedTag;

  uintptr_t bits_ = kEmptyBits;

  struct RawTag {};
  TypeName(RawTag, uintptr_t bits) noexcept : bits_(bits) {}

  LongTypeName* long_ptr() const noexcept {
    // Only the untagged representation contains a LongTypeName pointer.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    return reinterpret_cast<LongTypeName*>(bits_);
  }

  static uintptr_t make_bits(std::string_view value) {
    if (value.empty()) {
      return kEmptyBits;
    }
    if (value.size() <= kMaxInternedBytes) {
      return (static_cast<uintptr_t>(StringInterner::Instance().Intern(value))
              << 1) |
             kInternedTag;
    }
    auto* p = new LongTypeName{1, std::string(value)};
    assert((reinterpret_cast<uintptr_t>(p) & kInternedTag) == 0);
    return reinterpret_cast<uintptr_t>(p);
  }

  void release() noexcept {
    if (!is_interned()) {
      LongTypeName* p = long_ptr();
      if (p && p->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete p;
      }
    }
  }

 public:
  TypeName() noexcept = default;
  TypeName(std::string_view value) : bits_(make_bits(value)) {}
  TypeName(const std::string& value)
      : bits_(make_bits(std::string_view(value))) {}
  TypeName(const char* value)
      : bits_(value ? make_bits(std::string_view(value)) : kEmptyBits) {}
  TypeName(const TypeName& other) noexcept : bits_(other.bits_) {
    if (!is_interned()) {
      long_ptr()->refs.fetch_add(1, std::memory_order_relaxed);
    }
  }
  TypeName(TypeName&& other) noexcept : bits_(other.bits_) {
    other.bits_ = kEmptyBits;
  }
  TypeName& operator=(const TypeName& other) noexcept {
    if (this != &other) {
      if (!other.is_interned()) {
        other.long_ptr()->refs.fetch_add(1, std::memory_order_relaxed);
      }
      release();
      bits_ = other.bits_;
    }
    return *this;
  }
  TypeName& operator=(TypeName&& other) noexcept {
    if (this != &other) {
      release();
      bits_ = other.bits_;
      other.bits_ = kEmptyBits;
    }
    return *this;
  }
  ~TypeName() { release(); }

  static TypeName from_symbol_id(SymbolId id) noexcept {
    return TypeName(RawTag{}, (static_cast<uintptr_t>(id) << 1) | kInternedTag);
  }
  static const TypeName& void_name() noexcept {
    static const TypeName v = from_symbol_id(k_VoidSymbolId);
    return v;
  }
  constexpr bool is_interned() const noexcept {
    return (bits_ & kInternedTag) != 0;
  }
  constexpr std::optional<SymbolId> symbol_id() const noexcept {
    return is_interned()
               ? std::optional<SymbolId>(static_cast<SymbolId>(bits_ >> 1))
               : std::nullopt;
  }
  // Disjoint 64-bit identity key for caches/memos: odd for interned SymbolId,
  // even aligned pointer for LongTypeName* (callers must keep TypeName alive in
  // the memo to prevent ABA).
  uint64_t memo_key() const noexcept { return static_cast<uint64_t>(bits_); }
  operator const std::string&() const noexcept { return str(); }
  const std::string& str() const noexcept {
    if (is_interned()) {
      return StringInterner::Instance().Str(static_cast<SymbolId>(bits_ >> 1));
    }
    return long_ptr()->text;
  }
  // Same interned id or shared LongTypeName allocation: O(1) without comparing
  // text.
  constexpr bool shares(const TypeName& other) const noexcept {
    return bits_ == other.bits_;
  }
  const std::string* identity() const noexcept { return &str(); }
  void swap(TypeName& other) noexcept { std::swap(bits_, other.bits_); }
  size_t size() const noexcept { return str().size(); }
  constexpr bool empty() const noexcept { return bits_ == kEmptyBits; }
  char operator[](size_t index) const noexcept { return str()[index]; }
  const char* c_str() const noexcept { return str().c_str(); }
  bool starts_with(std::string_view prefix) const noexcept {
    return str().starts_with(prefix);
  }
  bool starts_with(char prefix) const noexcept {
    return str().starts_with(prefix);
  }
  bool ends_with(std::string_view suffix) const noexcept {
    return str().ends_with(suffix);
  }
  bool ends_with(char suffix) const noexcept { return str().ends_with(suffix); }
  size_t find(std::string_view needle, size_t from = 0) const noexcept {
    return str().find(needle, from);
  }
  size_t find(char needle, size_t from = 0) const noexcept {
    return str().find(needle, from);
  }
  size_t rfind(char needle, size_t from = std::string::npos) const noexcept {
    return str().rfind(needle, from);
  }
  std::string substr(size_t from, size_t count = std::string::npos) const {
    return str().substr(from, count);
  }
  auto begin() const noexcept { return str().begin(); }
  auto end() const noexcept { return str().end(); }
  friend bool operator==(const TypeName& a, const TypeName& b) noexcept {
    if (a.bits_ == b.bits_) {
      return true;
    }
    if (a.is_interned() != b.is_interned() || a.is_interned()) {
      return false;
    }
    return a.long_ptr()->text == b.long_ptr()->text;
  }
  friend bool operator==(const TypeName& a, InternedString b) noexcept {
    if (a.is_interned()) {
      return static_cast<SymbolId>(a.bits_ >> 1) == b.Id();
    }
    return a.long_ptr()->text == b.Str();
  }
  friend bool operator==(const TypeName& a, std::string_view b) noexcept {
    return std::string_view(a.str()) == b;
  }
  friend bool operator==(const TypeName& a, const char* b) noexcept {
    return b ? a.str() == b : a.empty();
  }
  friend bool operator==(const TypeName& a, const std::string& b) noexcept {
    return a.str() == b;
  }
  friend auto operator<=>(const TypeName& a, const TypeName& b) noexcept {
    return a.bits_ == b.bits_
               ? std::strong_ordering::equal
               : (std::string_view(a.str()) <=> std::string_view(b.str()));
  }
  friend auto operator<=>(const TypeName& a, const std::string& b) noexcept {
    return std::string_view(a.str()) <=> std::string_view(b);
  }
  friend auto operator<=>(const TypeName& a, std::string_view b) noexcept {
    return std::string_view(a.str()) <=> b;
  }
  friend auto operator<=>(const TypeName& a, const char* b) noexcept {
    return std::string_view(a.str()) <=>
           (b ? std::string_view(b) : std::string_view{});
  }
  friend std::string operator+(const TypeName& a, const std::string& b) {
    return a.str() + b;
  }
  friend std::string operator+(const std::string& a, const TypeName& b) {
    return a + b.str();
  }
  friend std::string operator+(const TypeName& a, const char* b) {
    return a.str() + (b ? b : "");
  }
  friend std::string operator+(const char* a, const TypeName& b) {
    return std::string(a ? a : "") + b.str();
  }
  friend std::string operator+(const TypeName& a, char b) {
    return a.str() + b;
  }
  friend std::string operator+(char a, const TypeName& b) {
    return a + b.str();
  }
  friend std::string operator+(const TypeName& a, const TypeName& b) {
    return a.str() + b.str();
  }
  friend std::ostream& operator<<(std::ostream& out, const TypeName& name) {
    return out << name.str();
  }
};
static_assert(sizeof(TypeName) == sizeof(uintptr_t),
              "TypeName must remain 8 bytes");
// 4-byte interned string replacing cold heap strings in Type and Stmt while
// remaining drop-in compatible with read/assign/compare operations.
using CompactString = InternedString;

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_TYPE_NAME_H_
