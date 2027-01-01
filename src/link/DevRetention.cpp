#include "link/DevRetention.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni
{
namespace Fs = std::filesystem;

namespace LinkInternal
{
namespace
{
constexpr std::size_t k_DevDepsCacheMaxEntries = 8;
constexpr std::uint64_t k_DevDepsCacheMaxTotalBytes = std::uint64_t{512} << 20U; // 512 MiB

auto ExtractDevDepsGroupKey(std::string_view fname) -> std::optional<std::string>
{
    if (fname.empty() || fname.front() == '.')
    {
        return std::nullopt;
    }
    const auto k_IsHex32 = [](std::string_view s)
    {
        if (s.size() != 32U)
        {
            return false;
        }
        for (const char k_C : s)
        {
            if ((k_C < '0' || k_C > '9') && (k_C < 'a' || k_C > 'f'))
            {
                return false;
            }
        }
        return true;
    };
    const auto k_StripShardSuffix = [](std::string_view stem) -> std::string_view
    {
        if (stem.size() > 34U && stem[32] == '-' && stem[33] == 's')
        {
            const std::string_view k_Digits = stem.substr(34U);
            if (k_Digits.size() > 1U && k_Digits.front() == '0')
            {
                return stem;
            }
            bool allDigits = true;
            for (const char k_C : k_Digits)
            {
                if (k_C < '0' || k_C > '9')
                {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits)
            {
                return stem.substr(0, 32U);
            }
        }
        return stem;
    };
    if (fname.starts_with("dev-deps-") && (fname.ends_with(".dll") || fname.ends_with(".lib")))
    {
        const std::string_view k_K = k_StripShardSuffix(fname.substr(9, fname.size() - 13));
        return k_IsHex32(k_K) ? std::optional<std::string>(k_K) : std::nullopt;
    }
    if (fname.starts_with("libdevdeps-") && fname.ends_with(".so"))
    {
        const auto k_K = fname.substr(11, fname.size() - 14);
        return k_IsHex32(k_K) ? std::optional<std::string>(k_K) : std::nullopt;
    }
    if (fname.starts_with("idx-") && fname.ends_with(".idx"))
    {
        const auto k_K = fname.substr(4, fname.size() - 8);
        return k_IsHex32(k_K) ? std::optional<std::string>(k_K) : std::nullopt;
    }
    if (fname.ends_with(".sha"))
    {
        const std::string_view k_K = k_StripShardSuffix(fname.substr(0, fname.size() - 4));
        return k_IsHex32(k_K) ? std::optional<std::string>(k_K) : std::nullopt;
    }
    return std::nullopt;
}
} // namespace
void TrimDevDepsCache(const Fs::path& depsDir, std::string_view keepKey32)
{
    struct GroupFile
    {
        Fs::path m_Path;
        std::uint64_t m_Bytes = 0;
    };
    struct Group
    {
        std::string m_Key;
        std::vector<GroupFile> m_Files;
        Fs::file_time_type m_Newest{};
        bool m_HasTime = false;
    };
    std::unordered_map<std::string, Group> byKey;
    std::uint64_t grandTotal = 0;
    std::error_code ec;
    Fs::directory_iterator it(depsDir, ec);
    const Fs::directory_iterator k_End;
    while (!ec && it != k_End)
    {
        const auto& entry = *it;
        std::error_code stEc;
        if (entry.is_regular_file(stEc) && !stEc)
        {
            const std::string k_Fname = entry.path().filename().string();
            const auto k_Key = ExtractDevDepsGroupKey(k_Fname);
            if (k_Key)
            {
                const auto k_Sz = entry.file_size(stEc);
                const std::uint64_t k_Fsize = stEc ? 0 : static_cast<std::uint64_t>(k_Sz);
                stEc.clear();
                const auto k_Mt = entry.last_write_time(stEc);
                auto& g = byKey[*k_Key];
                g.m_Key = *k_Key;
                g.m_Files.push_back(GroupFile{entry.path(), k_Fsize});
                grandTotal += k_Fsize;
                if (!stEc && (!g.m_HasTime || k_Mt > g.m_Newest))
                {
                    g.m_Newest = k_Mt;
                    g.m_HasTime = true;
                }
            }
        }
        it.increment(ec);
    }
    if (ec)
    {
        std::cerr << "note: dev-deps cache trim incomplete (" << depsDir.string() << ": " << ec.message() << ")\n";
        return;
    }
    if (byKey.size() <= k_DevDepsCacheMaxEntries && grandTotal <= k_DevDepsCacheMaxTotalBytes)
    {
        return;
    }
    std::vector<Group> victims;
    victims.reserve(byKey.size());
    for (auto& [k_K, g] : byKey)
    {
        if (k_K != keepKey32)
        {
            victims.push_back(std::move(g));
        }
    }
    std::sort(victims.begin(), victims.end(),
              [](const Group& a, const Group& b)
              {
                  if (a.m_HasTime != b.m_HasTime)
                  {
                      return !a.m_HasTime;
                  }
                  if (a.m_Newest != b.m_Newest)
                  {
                      return a.m_Newest < b.m_Newest;
                  }
                  return a.m_Key < b.m_Key;
              });
    std::size_t remainingGroups = byKey.size();
    for (const auto& v : victims)
    {
        if (remainingGroups <= k_DevDepsCacheMaxEntries && grandTotal <= k_DevDepsCacheMaxTotalBytes)
        {
            break;
        }
        bool allRemoved = true;
        for (const auto& f : v.m_Files)
        {
            std::error_code rmEc;
            (void)Fs::remove(f.m_Path, rmEc);
            if (!rmEc)
            {
                grandTotal = grandTotal > f.m_Bytes ? grandTotal - f.m_Bytes : 0;
            }
            else
            {
                allRemoved = false;
            }
        }
        if (allRemoved && remainingGroups > 0)
        {
            --remainingGroups;
        }
    }
}
} // namespace LinkInternal

} // namespace Agni
