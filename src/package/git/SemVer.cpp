#include "package/git/Internal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::project {
namespace {

using git_internal::is_digits;
using git_internal::max_git_selector_bytes;

std::optional<uint64_t> parse_u64_strict(std::string_view s) {
    if (s.empty() || s.size() > 18 || (s.size() > 1 && s.front() == '0') || !is_digits(s)) {
        return std::nullopt;
    }
    uint64_t val = 0;
    for (char c : s) {
        val = val * 10 + static_cast<uint64_t>(c - '0');
    }
    return val;
}

bool valid_semver_ident(std::string_view s, bool check_numeric_leading_zero) {
    if (s.empty()) {
        return false;
    }
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              c == '-')) {
            return false;
        }
    }
    if (check_numeric_leading_zero && is_digits(s) && s.size() > 1 && s.front() == '0') {
        return false;
    }
    return true;
}

bool parse_dot_idents(std::string_view s, std::vector<std::string>* out,
                      bool check_numeric_leading_zero) {
    if (s.empty()) {
        return false;
    }
    for (size_t start = 0;;) {
        const auto dot = s.find('.', start);
        const auto part =
            s.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        if (!valid_semver_ident(part, check_numeric_leading_zero)) {
            return false;
        }
        if (out) {
            out->emplace_back(part);
        }
        if (dot == std::string_view::npos) {
            return true;
        }
        start = dot + 1;
    }
}

struct SemVerComparator {
    enum class Op { Exact, Gt, Ge, Lt, Le, Tilde, Caret } op = Op::Caret;
    uint64_t major = 0, minor = 0, patch = 0;
    unsigned parts = 0; // 1, 2, or 3
    std::vector<std::string> pre;
};

std::string_view trim_spaces(std::string_view s) {
    while (!s.empty() && s.front() == ' ') {
        s.remove_prefix(1);
    }
    while (!s.empty() && s.back() == ' ') {
        s.remove_suffix(1);
    }
    return s;
}

std::optional<std::vector<SemVerComparator>> parse_semver_req(std::string_view req,
                                                              bool& is_wildcard) {
    is_wildcard = false;
    if (req.empty() || req.size() > max_git_selector_bytes || req.front() == '-' ||
        req.find("..") != std::string_view::npos) {
        return std::nullopt;
    }
    if (std::any_of(req.begin(), req.end(), [](char c) {
            const auto b = static_cast<unsigned char>(c);
            return b < 0x20 || b >= 0x7f;
        })) {
        return std::nullopt;
    }
    req = trim_spaces(req);
    if (req.empty()) {
        return std::nullopt;
    }
    if (req == "*") {
        is_wildcard = true;
        return std::vector<SemVerComparator>{};
    }
    std::vector<SemVerComparator> out;
    for (size_t start = 0;;) {
        const auto comma = req.find(',', start);
        auto part = trim_spaces(req.substr(
            start, comma == std::string_view::npos ? std::string_view::npos : comma - start));
        if (part.empty() || out.size() >= 16) {
            return std::nullopt;
        }
        SemVerComparator cmp;
        if (part.starts_with(">=")) {
            cmp.op = SemVerComparator::Op::Ge;
            part.remove_prefix(2);
        } else if (part.starts_with("<=")) {
            cmp.op = SemVerComparator::Op::Le;
            part.remove_prefix(2);
        } else if (part.starts_with('>')) {
            cmp.op = SemVerComparator::Op::Gt;
            part.remove_prefix(1);
        } else if (part.starts_with('<')) {
            cmp.op = SemVerComparator::Op::Lt;
            part.remove_prefix(1);
        } else if (part.starts_with('=')) {
            cmp.op = SemVerComparator::Op::Exact;
            part.remove_prefix(1);
        } else if (part.starts_with('^')) {
            cmp.op = SemVerComparator::Op::Caret;
            part.remove_prefix(1);
        } else if (part.starts_with('~')) {
            cmp.op = SemVerComparator::Op::Tilde;
            part.remove_prefix(1);
        }
        part = trim_spaces(part);
        if (part.empty()) {
            return std::nullopt;
        }
        const auto plus = part.find('+');
        if (plus != std::string_view::npos) {
            if (!parse_dot_idents(part.substr(plus + 1), nullptr, false)) {
                return std::nullopt;
            }
            part = part.substr(0, plus);
        }
        const auto dash = part.find('-');
        std::string_view pre_str;
        if (dash != std::string_view::npos) {
            pre_str = part.substr(dash + 1);
            if (!parse_dot_idents(pre_str, &cmp.pre, true)) {
                return std::nullopt;
            }
            part = part.substr(0, dash);
        }
        std::vector<uint64_t> nums;
        for (size_t p = 0;;) {
            const auto dot = part.find('.', p);
            const auto seg =
                part.substr(p, dot == std::string_view::npos ? std::string_view::npos : dot - p);
            const auto num = parse_u64_strict(seg);
            if (!num || nums.size() >= 3) {
                return std::nullopt;
            }
            nums.push_back(*num);
            if (dot == std::string_view::npos) {
                break;
            }
            p = dot + 1;
        }
        if (dash != std::string_view::npos && nums.size() != 3) {
            return std::nullopt;
        }
        cmp.parts = static_cast<unsigned>(nums.size());
        cmp.major = nums[0];
        cmp.minor = nums.size() >= 2 ? nums[1] : 0;
        cmp.patch = nums.size() >= 3 ? nums[2] : 0;
        out.push_back(std::move(cmp));
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

bool comparator_matches(const SemVer& v, const SemVerComparator& c) {
    const SemVer base{c.major, c.minor, c.patch, c.pre};
    const SemVer no_pre{c.major, c.minor, c.patch, {}};
    switch (c.op) {
    case SemVerComparator::Op::Exact:
        if (c.parts == 3) {
            return v == base;
        }
        if (c.parts == 2) {
            return v >= no_pre && v < SemVer{c.major, c.minor + 1, 0, {}};
        }
        return v >= no_pre && v < SemVer{c.major + 1, 0, 0, {}};
    case SemVerComparator::Op::Gt:
        if (c.parts == 3) {
            return v > base;
        }
        if (c.parts == 2) {
            return v >= SemVer{c.major, c.minor + 1, 0, {}};
        }
        return v >= SemVer{c.major + 1, 0, 0, {}};
    case SemVerComparator::Op::Ge:
        return v >= (c.parts == 3 ? base : no_pre);
    case SemVerComparator::Op::Lt:
        return v < (c.parts == 3 ? base : no_pre);
    case SemVerComparator::Op::Le:
        if (c.parts == 3) {
            return v <= base;
        }
        if (c.parts == 2) {
            return v < SemVer{c.major, c.minor + 1, 0, {}};
        }
        return v < SemVer{c.major + 1, 0, 0, {}};
    case SemVerComparator::Op::Tilde:
        if (v < (c.parts == 3 ? base : no_pre)) {
            return false;
        }
        if (c.parts == 1) {
            return v < SemVer{c.major + 1, 0, 0, {}};
        }
        return v < SemVer{c.major, c.minor + 1, 0, {}};
    case SemVerComparator::Op::Caret:
        if (v < (c.parts == 3 ? base : no_pre)) {
            return false;
        }
        if (c.parts == 1) {
            return v < SemVer{c.major + 1, 0, 0, {}};
        }
        if (c.parts == 2) {
            if (c.major > 0) {
                return v < SemVer{c.major + 1, 0, 0, {}};
            }
            return v < SemVer{0, c.minor + 1, 0, {}};
        }
        if (c.major > 0) {
            return v < SemVer{c.major + 1, 0, 0, {}};
        }
        if (c.minor > 0) {
            return v < SemVer{0, c.minor + 1, 0, {}};
        }
        return v < SemVer{0, 0, c.patch + 1, {}};
    }
    return false;
}

std::optional<std::pair<SemVer, bool>> parse_tag_version(std::string_view tag,
                                                         std::string_view package) {
    if (!package.empty() && tag.size() > package.size() + 1 && tag.starts_with(package) &&
        tag[package.size()] == '-') {
        auto rest = tag.substr(package.size() + 1);
        if (rest.starts_with('v')) {
            rest.remove_prefix(1);
        }
        if (auto sv = parse_semver(rest)) {
            return std::pair{*sv, true};
        }
    }
    auto bare = tag;
    if (bare.starts_with('v')) {
        bare.remove_prefix(1);
    }
    if (auto sv = parse_semver(bare)) {
        return std::pair{*sv, false};
    }
    return std::nullopt;
}

} // namespace

bool SemVer::operator==(const SemVer& other) const {
    return major == other.major && minor == other.minor && patch == other.patch && pre == other.pre;
}

bool SemVer::operator<(const SemVer& other) const {
    if (major != other.major) {
        return major < other.major;
    }
    if (minor != other.minor) {
        return minor < other.minor;
    }
    if (patch != other.patch) {
        return patch < other.patch;
    }
    if (pre.empty() != other.pre.empty()) {
        return !pre.empty(); // prerelease < release
    }
    const size_t n = std::min(pre.size(), other.pre.size());
    for (size_t i = 0; i < n; ++i) {
        if (pre[i] == other.pre[i]) {
            continue;
        }
        const bool a_num = is_digits(pre[i]);
        const bool b_num = is_digits(other.pre[i]);
        if (a_num != b_num) {
            return a_num; // numeric identifiers always have lower precedence than non-numeric
        }
        if (a_num) {
            if (pre[i].size() != other.pre[i].size()) {
                return pre[i].size() < other.pre[i].size();
            }
            return pre[i] < other.pre[i];
        }
        return pre[i] < other.pre[i];
    }
    return pre.size() < other.pre.size();
}

std::optional<SemVer> parse_semver(std::string_view text) {
    if (text.empty() || text.size() > max_git_selector_bytes) {
        return std::nullopt;
    }
    const auto plus = text.find('+');
    if (plus != std::string_view::npos) {
        if (!parse_dot_idents(text.substr(plus + 1), nullptr, false)) {
            return std::nullopt;
        }
        text = text.substr(0, plus);
    }
    SemVer out;
    const auto dash = text.find('-');
    if (dash != std::string_view::npos) {
        if (!parse_dot_idents(text.substr(dash + 1), &out.pre, true)) {
            return std::nullopt;
        }
        text = text.substr(0, dash);
    }
    const auto d1 = text.find('.');
    const auto d2 = d1 == std::string_view::npos ? std::string_view::npos : text.find('.', d1 + 1);
    if (d1 == std::string_view::npos || d2 == std::string_view::npos ||
        text.find('.', d2 + 1) != std::string_view::npos) {
        return std::nullopt;
    }
    const auto maj = parse_u64_strict(text.substr(0, d1));
    const auto min = parse_u64_strict(text.substr(d1 + 1, d2 - d1 - 1));
    const auto pat = parse_u64_strict(text.substr(d2 + 1));
    if (!maj || !min || !pat) {
        return std::nullopt;
    }
    out.major = *maj;
    out.minor = *min;
    out.patch = *pat;
    return out;
}

bool valid_semver_req(std::string_view req) {
    bool wildcard = false;
    return parse_semver_req(req, wildcard).has_value();
}

bool semver_req_matches(const SemVer& version, std::string_view req) {
    bool wildcard = false;
    const auto cmps = parse_semver_req(req, wildcard);
    if (!cmps) {
        return false;
    }
    if (wildcard) {
        return version.pre.empty();
    }
    for (const auto& c : *cmps) {
        if (!comparator_matches(version, c)) {
            return false;
        }
    }
    if (!version.pre.empty()) {
        const bool same_patch_pre = std::any_of(cmps->begin(), cmps->end(), [&](const auto& c) {
            return !c.pre.empty() && c.major == version.major && c.minor == version.minor &&
                   c.patch == version.patch;
        });
        if (!same_patch_pre) {
            return false;
        }
    }
    return true;
}

bool has_package_semver_tags(const std::vector<GitTagRef>& tags, std::string_view package) {
    if (package.empty()) {
        return false;
    }
    return std::any_of(tags.begin(), tags.end(), [&](const GitTagRef& item) {
        const auto parsed = parse_tag_version(item.tag, package);
        return parsed && parsed->second;
    });
}

bool has_package_semver_tags(const std::vector<std::string>& tags, std::string_view package) {
    if (package.empty()) {
        return false;
    }
    return std::any_of(tags.begin(), tags.end(), [&](const std::string& tag) {
        const auto parsed = parse_tag_version(tag, package);
        return parsed && parsed->second;
    });
}

bool tag_matches_semver_reqs(std::string_view tag, const std::vector<std::string>& reqs,
                             std::string_view package, bool has_pkg_prefixed_tags) {
    const auto parsed = parse_tag_version(tag, package);
    if (!parsed) {
        return false;
    }
    if (has_pkg_prefixed_tags && !parsed->second) {
        return false;
    }
    return std::all_of(reqs.begin(), reqs.end(), [&](const std::string& req) {
        return semver_req_matches(parsed->first, req);
    });
}

std::optional<GitTagRef> select_semver_tag(const std::vector<GitTagRef>& tags,
                                           const std::vector<std::string>& reqs,
                                           std::string_view package, std::string_view subdir) {
    const auto pick_with = [&](std::string_view pkg_prefix, bool only_prefixed) {
        std::optional<std::pair<SemVer, GitTagRef>> best;
        for (const auto& item : tags) {
            const auto parsed = parse_tag_version(item.tag, pkg_prefix);
            if (!parsed || (only_prefixed && !parsed->second)) {
                continue;
            }
            const bool ok = std::all_of(reqs.begin(), reqs.end(), [&](const std::string& req) {
                return semver_req_matches(parsed->first, req);
            });
            if (!ok) {
                continue;
            }
            if (!best || best->first < parsed->first ||
                (best->first == parsed->first && best->second.tag < item.tag)) {
                best = {parsed->first, item};
            }
        }
        return best ? std::optional<GitTagRef>(best->second) : std::nullopt;
    };
    if (!package.empty()) {
        const bool pkg_only = has_package_semver_tags(tags, package);
        return pick_with(package, pkg_only);
    }
    const auto sub_base = git_subdir_basename(subdir);
    if (!sub_base.empty()) {
        if (auto prefixed = pick_with(sub_base, true)) {
            return prefixed;
        }
    }
    return pick_with("", false);
}

} // namespace crux::project
