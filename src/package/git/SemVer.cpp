#include "package/git/Internal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Project
{
namespace
{

using GitInternal::IsDigits;
using GitInternal::k_MaxGitSelectorBytes;

auto ParseU64Strict(std::string_view s) -> std::optional<uint64_t>
{
    if (s.empty() || s.size() > 18 || (s.size() > 1 && s.front() == '0') || !IsDigits(s))
    {
        return std::nullopt;
    }
    uint64_t val = 0;
    for (const char k_C : s)
    {
        val = val * 10 + static_cast<uint64_t>(k_C - '0');
    }
    return val;
}

auto ValidSemverIdent(std::string_view s, bool checkNumericLeadingZero) -> bool
{
    if (s.empty())
    {
        return false;
    }
    for (const char k_C : s)
    {
        if ((k_C < '0' || k_C > '9') && (k_C < 'a' || k_C > 'z') && (k_C < 'A' || k_C > 'Z') && k_C != '-')
        {
            return false;
        }
    }
    return !(checkNumericLeadingZero && IsDigits(s) && s.size() > 1 && s.front() == '0');
}

auto ParseDotIdents(std::string_view s, std::vector<std::string>* out, bool checkNumericLeadingZero) -> bool
{
    if (s.empty())
    {
        return false;
    }
    for (size_t start = 0;;)
    {
        const auto k_Dot = s.find('.', start);
        const auto k_Part = s.substr(start, k_Dot == std::string_view::npos ? std::string_view::npos : k_Dot - start);
        if (!ValidSemverIdent(k_Part, checkNumericLeadingZero))
        {
            return false;
        }
        if (out)
        {
            out->emplace_back(k_Part);
        }
        if (k_Dot == std::string_view::npos)
        {
            return true;
        }
        start = k_Dot + 1;
    }
}

struct SemVerComparator
{
    enum class Op
    {
        Exact,
        Gt,
        Ge,
        Lt,
        Le,
        Tilde,
        Caret
    } m_Op = Op::Caret;
    uint64_t m_Major = 0, m_Minor = 0, m_Patch = 0;
    unsigned m_Parts = 0; // 1, 2, or 3
    std::vector<std::string> m_Pre;
};

auto TrimSpaces(std::string_view s) -> std::string_view
{
    while (!s.empty() && s.front() == ' ')
    {
        s.remove_prefix(1);
    }
    while (!s.empty() && s.back() == ' ')
    {
        s.remove_suffix(1);
    }
    return s;
}

auto ParseSemverReq(std::string_view req, bool& isWildcard) -> std::optional<std::vector<SemVerComparator>>
{
    isWildcard = false;
    if (req.empty() || req.size() > k_MaxGitSelectorBytes || req.front() == '-' ||
        req.find("..") != std::string_view::npos)
    {
        return std::nullopt;
    }
    if (std::any_of(req.begin(), req.end(),
                    [](char c)
                    {
                        const auto k_B = static_cast<unsigned char>(c);
                        return k_B < 0x20 || k_B >= 0x7f;
                    }))
    {
        return std::nullopt;
    }
    req = TrimSpaces(req);
    if (req.empty())
    {
        return std::nullopt;
    }
    if (req == "*")
    {
        isWildcard = true;
        return std::vector<SemVerComparator>{};
    }
    std::vector<SemVerComparator> out;
    for (size_t start = 0;;)
    {
        const auto k_Comma = req.find(',', start);
        auto part =
            TrimSpaces(req.substr(start, k_Comma == std::string_view::npos ? std::string_view::npos : k_Comma - start));
        if (part.empty() || out.size() >= 16)
        {
            return std::nullopt;
        }
        SemVerComparator cmp;
        if (part.starts_with(">="))
        {
            cmp.m_Op = SemVerComparator::Op::Ge;
            part.remove_prefix(2);
        }
        else if (part.starts_with("<="))
        {
            cmp.m_Op = SemVerComparator::Op::Le;
            part.remove_prefix(2);
        }
        else if (part.starts_with('>'))
        {
            cmp.m_Op = SemVerComparator::Op::Gt;
            part.remove_prefix(1);
        }
        else if (part.starts_with('<'))
        {
            cmp.m_Op = SemVerComparator::Op::Lt;
            part.remove_prefix(1);
        }
        else if (part.starts_with('='))
        {
            cmp.m_Op = SemVerComparator::Op::Exact;
            part.remove_prefix(1);
        }
        else if (part.starts_with('^'))
        {
            cmp.m_Op = SemVerComparator::Op::Caret;
            part.remove_prefix(1);
        }
        else if (part.starts_with('~'))
        {
            cmp.m_Op = SemVerComparator::Op::Tilde;
            part.remove_prefix(1);
        }
        part = TrimSpaces(part);
        if (part.empty())
        {
            return std::nullopt;
        }
        const auto k_Plus = part.find('+');
        if (k_Plus != std::string_view::npos)
        {
            if (!ParseDotIdents(part.substr(k_Plus + 1), nullptr, false))
            {
                return std::nullopt;
            }
            part = part.substr(0, k_Plus);
        }
        const auto k_Dash = part.find('-');
        std::string_view preStr;
        if (k_Dash != std::string_view::npos)
        {
            preStr = part.substr(k_Dash + 1);
            if (!ParseDotIdents(preStr, &cmp.m_Pre, true))
            {
                return std::nullopt;
            }
            part = part.substr(0, k_Dash);
        }
        std::vector<uint64_t> nums;
        for (size_t p = 0;;)
        {
            const auto k_Dot = part.find('.', p);
            const auto k_Seg = part.substr(p, k_Dot == std::string_view::npos ? std::string_view::npos : k_Dot - p);
            const auto k_Num = ParseU64Strict(k_Seg);
            if (!k_Num || nums.size() >= 3)
            {
                return std::nullopt;
            }
            nums.push_back(*k_Num);
            if (k_Dot == std::string_view::npos)
            {
                break;
            }
            p = k_Dot + 1;
        }
        if (k_Dash != std::string_view::npos && nums.size() != 3)
        {
            return std::nullopt;
        }
        cmp.m_Parts = static_cast<unsigned>(nums.size());
        cmp.m_Major = nums[0];
        cmp.m_Minor = nums.size() >= 2 ? nums[1] : 0;
        cmp.m_Patch = nums.size() >= 3 ? nums[2] : 0;
        out.push_back(std::move(cmp));
        if (k_Comma == std::string_view::npos)
        {
            break;
        }
        start = k_Comma + 1;
    }
    return out;
}

auto ComparatorMatches(const SemVer& v, const SemVerComparator& c) -> bool
{
    const SemVer k_Base{c.m_Major, c.m_Minor, c.m_Patch, c.m_Pre};
    const SemVer k_NoPre{c.m_Major, c.m_Minor, c.m_Patch, {}};
    switch (c.m_Op)
    {
    case SemVerComparator::Op::Exact:
        if (c.m_Parts == 3)
        {
            return v == k_Base;
        }
        if (c.m_Parts == 2)
        {
            return v >= k_NoPre && v < SemVer{c.m_Major, c.m_Minor + 1, 0, {}};
        }
        return v >= k_NoPre && v < SemVer{c.m_Major + 1, 0, 0, {}};
    case SemVerComparator::Op::Gt:
        if (c.m_Parts == 3)
        {
            return v > k_Base;
        }
        if (c.m_Parts == 2)
        {
            return v >= SemVer{c.m_Major, c.m_Minor + 1, 0, {}};
        }
        return v >= SemVer{c.m_Major + 1, 0, 0, {}};
    case SemVerComparator::Op::Ge:
        return v >= (c.m_Parts == 3 ? k_Base : k_NoPre);
    case SemVerComparator::Op::Lt:
        return v < (c.m_Parts == 3 ? k_Base : k_NoPre);
    case SemVerComparator::Op::Le:
        if (c.m_Parts == 3)
        {
            return v <= k_Base;
        }
        if (c.m_Parts == 2)
        {
            return v < SemVer{c.m_Major, c.m_Minor + 1, 0, {}};
        }
        return v < SemVer{c.m_Major + 1, 0, 0, {}};
    case SemVerComparator::Op::Tilde:
        if (v < (c.m_Parts == 3 ? k_Base : k_NoPre))
        {
            return false;
        }
        if (c.m_Parts == 1)
        {
            return v < SemVer{c.m_Major + 1, 0, 0, {}};
        }
        return v < SemVer{c.m_Major, c.m_Minor + 1, 0, {}};
    case SemVerComparator::Op::Caret:
        if (v < (c.m_Parts == 3 ? k_Base : k_NoPre))
        {
            return false;
        }
        if (c.m_Parts == 1)
        {
            return v < SemVer{c.m_Major + 1, 0, 0, {}};
        }
        if (c.m_Parts == 2)
        {
            if (c.m_Major > 0)
            {
                return v < SemVer{c.m_Major + 1, 0, 0, {}};
            }
            return v < SemVer{0, c.m_Minor + 1, 0, {}};
        }
        if (c.m_Major > 0)
        {
            return v < SemVer{c.m_Major + 1, 0, 0, {}};
        }
        if (c.m_Minor > 0)
        {
            return v < SemVer{0, c.m_Minor + 1, 0, {}};
        }
        return v < SemVer{0, 0, c.m_Patch + 1, {}};
    }
    return false;
}

auto ParseTagVersion(std::string_view tag, std::string_view package) -> std::optional<std::pair<SemVer, bool>>
{
    if (!package.empty() && tag.size() > package.size() + 1 && tag.starts_with(package) && tag[package.size()] == '-')
    {
        auto rest = tag.substr(package.size() + 1);
        if (rest.starts_with('v'))
        {
            rest.remove_prefix(1);
        }
        if (auto sv = parse_semver(rest))
        {
            return std::pair{*sv, true};
        }
    }
    auto bare = tag;
    if (bare.starts_with('v'))
    {
        bare.remove_prefix(1);
    }
    if (auto sv = parse_semver(bare))
    {
        return std::pair{*sv, false};
    }
    return std::nullopt;
}

} // namespace

auto SemVer::operator==(const SemVer& other) const -> bool
{
    return major == other.major && minor == other.minor && patch == other.patch && pre == other.pre;
}

auto SemVer::operator<(const SemVer& other) const -> bool
{
    if (major != other.major)
    {
        return major < other.major;
    }
    if (minor != other.minor)
    {
        return minor < other.minor;
    }
    if (patch != other.patch)
    {
        return patch < other.patch;
    }
    if (pre.empty() != other.pre.empty())
    {
        return !pre.empty(); // prerelease < release
    }
    const size_t k_N = std::min(pre.size(), other.pre.size());
    for (size_t i = 0; i < k_N; ++i)
    {
        if (pre[i] == other.pre[i])
        {
            continue;
        }
        const bool k_ANum = IsDigits(pre[i]);
        const bool k_BNum = IsDigits(other.pre[i]);
        if (k_ANum != k_BNum)
        {
            return k_ANum; // numeric identifiers always have lower precedence than non-numeric
        }
        if (k_ANum)
        {
            if (pre[i].size() != other.pre[i].size())
            {
                return pre[i].size() < other.pre[i].size();
            }
            return pre[i] < other.pre[i];
        }
        return pre[i] < other.pre[i];
    }
    return pre.size() < other.pre.size();
}

auto parse_semver(std::string_view text) -> std::optional<SemVer>
{
    if (text.empty() || text.size() > k_MaxGitSelectorBytes)
    {
        return std::nullopt;
    }
    const auto k_Plus = text.find('+');
    if (k_Plus != std::string_view::npos)
    {
        if (!ParseDotIdents(text.substr(k_Plus + 1), nullptr, false))
        {
            return std::nullopt;
        }
        text = text.substr(0, k_Plus);
    }
    SemVer out;
    const auto k_Dash = text.find('-');
    if (k_Dash != std::string_view::npos)
    {
        if (!ParseDotIdents(text.substr(k_Dash + 1), &out.pre, true))
        {
            return std::nullopt;
        }
        text = text.substr(0, k_Dash);
    }
    const auto k_D1 = text.find('.');
    const auto k_D2 = k_D1 == std::string_view::npos ? std::string_view::npos : text.find('.', k_D1 + 1);
    if (k_D1 == std::string_view::npos || k_D2 == std::string_view::npos ||
        text.find('.', k_D2 + 1) != std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_Maj = ParseU64Strict(text.substr(0, k_D1));
    const auto k_Min = ParseU64Strict(text.substr(k_D1 + 1, k_D2 - k_D1 - 1));
    const auto k_Pat = ParseU64Strict(text.substr(k_D2 + 1));
    if (!k_Maj || !k_Min || !k_Pat)
    {
        return std::nullopt;
    }
    out.major = *k_Maj;
    out.minor = *k_Min;
    out.patch = *k_Pat;
    return out;
}

auto valid_semver_req(std::string_view req) -> bool
{
    bool wildcard = false;
    return ParseSemverReq(req, wildcard).has_value();
}

auto semver_req_matches(const SemVer& version, std::string_view req) -> bool
{
    bool wildcard = false;
    const auto k_Cmps = ParseSemverReq(req, wildcard);
    if (!k_Cmps)
    {
        return false;
    }
    if (wildcard)
    {
        return version.pre.empty();
    }
    for (const auto& c : *k_Cmps)
    {
        if (!ComparatorMatches(version, c))
        {
            return false;
        }
    }
    if (!version.pre.empty())
    {
        const bool k_SamePatchPre = std::any_of(k_Cmps->begin(), k_Cmps->end(),
                                                [&](const auto& c)
                                                {
                                                    return !c.m_Pre.empty() && c.m_Major == version.major &&
                                                           c.m_Minor == version.minor && c.m_Patch == version.patch;
                                                });
        if (!k_SamePatchPre)
        {
            return false;
        }
    }
    return true;
}

auto has_package_semver_tags(const std::vector<GitTagRef>& tags, std::string_view package) -> bool
{
    if (package.empty())
    {
        return false;
    }
    return std::any_of(tags.begin(), tags.end(),
                       [&](const GitTagRef& item)
                       {
                           const auto k_Parsed = ParseTagVersion(item.tag, package);
                           return k_Parsed && k_Parsed->second;
                       });
}

auto has_package_semver_tags(const std::vector<std::string>& tags, std::string_view package) -> bool
{
    if (package.empty())
    {
        return false;
    }
    return std::any_of(tags.begin(), tags.end(),
                       [&](const std::string& tag)
                       {
                           const auto k_Parsed = ParseTagVersion(tag, package);
                           return k_Parsed && k_Parsed->second;
                       });
}

auto tag_matches_semver_reqs(std::string_view tag, const std::vector<std::string>& reqs, std::string_view package,
                             bool hasPkgPrefixedTags) -> bool
{
    const auto k_Parsed = ParseTagVersion(tag, package);
    if (!k_Parsed)
    {
        return false;
    }
    if (hasPkgPrefixedTags && !k_Parsed->second)
    {
        return false;
    }
    return std::all_of(reqs.begin(), reqs.end(),
                       [&](const std::string& req)
                       {
                           return semver_req_matches(k_Parsed->first, req);
                       });
}

auto select_semver_tag(const std::vector<GitTagRef>& tags, const std::vector<std::string>& reqs,
                       std::string_view package, std::string_view subdir) -> std::optional<GitTagRef>
{
    const auto k_PickWith = [&](std::string_view pkgPrefix, bool onlyPrefixed)
    {
        std::optional<std::pair<SemVer, GitTagRef>> best;
        for (const auto& item : tags)
        {
            const auto k_Parsed = ParseTagVersion(item.tag, pkgPrefix);
            if (!k_Parsed || (onlyPrefixed && !k_Parsed->second))
            {
                continue;
            }
            const bool k_Ok = std::all_of(reqs.begin(), reqs.end(),
                                          [&](const std::string& req)
                                          {
                                              return semver_req_matches(k_Parsed->first, req);
                                          });
            if (!k_Ok)
            {
                continue;
            }
            if (!best || best->first < k_Parsed->first ||
                (best->first == k_Parsed->first && best->second.tag < item.tag))
            {
                best = {k_Parsed->first, item};
            }
        }
        return best ? std::optional<GitTagRef>(best->second) : std::nullopt;
    };
    if (!package.empty())
    {
        const bool k_PkgOnly = has_package_semver_tags(tags, package);
        return k_PickWith(package, k_PkgOnly);
    }
    const auto k_SubBase = git_subdir_basename(subdir);
    if (!k_SubBase.empty())
    {
        if (auto prefixed = k_PickWith(k_SubBase, true))
        {
            return prefixed;
        }
    }
    return k_PickWith("", false);
}

} // namespace Agni::Project
