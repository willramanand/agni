#include "base/StringHash.hpp"

#include <string>
#include <string_view>
#include <type_traits>

#include "base/Interner.hpp"

static_assert(requires(const Agni::StringUnorderedMap<int>& map,
                       std::string_view name) { map.find(name); });
static_assert(std::is_invocable_v<Agni::StringHash, std::string_view>);
static_assert(std::is_invocable_v<Agni::StringHash, const std::string&>);
static_assert(std::is_invocable_v<Agni::StringHash, const char*>);
static_assert(std::is_invocable_v<Agni::StringHash, Agni::InternedString>);
