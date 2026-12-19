#include "base/string_hash.h"

#include <string>
#include <string_view>
#include <type_traits>

#include "base/interner.h"

static_assert(requires(const crux::StringUnorderedMap<int>& map,
                       std::string_view name) { map.find(name); });
static_assert(std::is_invocable_v<crux::StringHash, std::string_view>);
static_assert(std::is_invocable_v<crux::StringHash, const std::string&>);
static_assert(std::is_invocable_v<crux::StringHash, const char*>);
static_assert(std::is_invocable_v<crux::StringHash, crux::InternedString>);
