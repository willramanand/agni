#include "base/Interner.hpp"

#include <string>
#include <string_view>
#include <type_traits>

namespace
{

using Agni::InternedString;
using Agni::StringInterner;

static_assert(std::is_convertible_v<const char*, InternedString>);
static_assert(std::is_convertible_v<std::string_view, InternedString>);
static_assert(std::is_convertible_v<const std::string&, InternedString>);
static_assert(std::is_convertible_v<InternedString, std::string_view>);
static_assert(std::is_convertible_v<InternedString, const std::string&>);

auto RunTests() -> int
{
    StringInterner table;
    const std::string k_Bytes("a\0b", 3);
    const auto k_Id = table.Intern(k_Bytes);
    const auto* original = &table.Str(k_Id);
    for (unsigned i = 0; i < StringInterner::k_PageSize; ++i)
    {
        table.Intern(std::to_string(i));
    }
    if (original != &table.Str(k_Id) || *original != k_Bytes || table.Intern(k_Bytes) != k_Id)
    {
        return 1;
    }
    const InternedString k_Handle = k_Bytes;
    const std::string_view k_View = k_Handle;
    const std::string& stored = k_Handle;
    return k_View == k_Bytes && k_View.data() == stored.data() && InternedString::FromId(k_Handle.Id()) == k_Handle ? 0
                                                                                                                    : 1;
}

} // namespace

auto main() -> int
{
    return RunTests();
}
