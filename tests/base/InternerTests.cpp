#include "base/Interner.hpp"

#include <string>
#include <string_view>
#include <type_traits>

namespace {

using Agni::InternedString;
using Agni::StringInterner;

static_assert(std::is_convertible_v<const char*, InternedString>);
static_assert(std::is_convertible_v<std::string_view, InternedString>);
static_assert(std::is_convertible_v<const std::string&, InternedString>);
static_assert(std::is_convertible_v<InternedString, std::string_view>);
static_assert(std::is_convertible_v<InternedString, const std::string&>);

}  // namespace

int main() {
  StringInterner table;
  const std::string bytes("a\0b", 3);
  const auto id = table.Intern(bytes);
  const auto* original = &table.str(id);
  for (unsigned i = 0; i < StringInterner::kPageSize; ++i) {
    table.Intern(std::to_string(i));
  }
  if (original != &table.str(id) || *original != bytes ||
      table.Intern(bytes) != id) {
    return 1;
  }
  const InternedString handle = bytes;
  const std::string_view view = handle;
  const std::string& stored = handle;
  return view == bytes && view.data() == stored.data() &&
                 InternedString::FromId(handle.id()) == handle
             ? 0
             : 1;
}
