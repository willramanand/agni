#include "package/git/Internal.hpp"

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace Agni::project {
namespace {

using git_internal::lower_hex;
using git_internal::max_git_selector_bytes;
using git_internal::max_git_url;

bool is_ssh_user_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '_' || c == '-';
}

bool is_ssh_host_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '-';
}

bool valid_ssh_host(std::string_view host) {
    return !host.empty() && host.front() != '-' && host.front() != '.' && host.back() != '.' &&
           host.find("..") == std::string_view::npos &&
           std::all_of(host.begin(), host.end(), is_ssh_host_char);
}

bool valid_ssh_user(std::string_view user) {
    return !user.empty() && user.front() != '-' &&
           std::all_of(user.begin(), user.end(), is_ssh_user_char);
}

bool valid_ssh_authority(std::string_view authority) {
    if (authority.empty() || authority.find('[') != std::string_view::npos ||
        authority.find(']') != std::string_view::npos) {
        return false;
    }
    std::string_view hostport = authority;
    if (const auto at = authority.find('@'); at != std::string_view::npos) {
        if (authority.find('@', at + 1) != std::string_view::npos) {
            return false;
        }
        if (!valid_ssh_user(authority.substr(0, at))) {
            return false;
        }
        hostport = authority.substr(at + 1);
    }
    if (const auto colon = hostport.find(':'); colon != std::string_view::npos) {
        if (hostport.find(':', colon + 1) != std::string_view::npos) {
            return false;
        }
        const auto port = hostport.substr(colon + 1);
        if (port.empty() || port.size() > 5 || port.front() == '0' ||
            !std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            return false;
        }
        unsigned port_num = 0;
        for (char c : port) {
            port_num = port_num * 10 + static_cast<unsigned>(c - '0');
        }
        if (port_num == 0 || port_num > 65535) {
            return false;
        }
        hostport = hostport.substr(0, colon);
    }
    return valid_ssh_host(hostport);
}

} // namespace

bool valid_git_url(std::string_view url) {
    if (url.empty() || url.size() > max_git_url || url.front() == '-') {
        return false;
    }
    if (std::any_of(url.begin(), url.end(), [](char c) {
            const auto byte = static_cast<unsigned char>(c);
            return byte <= 0x20 || byte >= 0x7f || c == '\\'; // safe printable ASCII, no '\'
        })) {
        return false;
    }
    if (url.starts_with("file://")) {
        return url.size() > 7;
    }
    if (url.starts_with("https://")) {
        const auto rest = url.substr(8);
        if (rest.empty()) {
            return false;
        }
        const auto end_auth = rest.find_first_of("/?#");
        const auto authority = end_auth == std::string_view::npos ? rest : rest.substr(0, end_auth);
        if (authority.empty() || authority.front() == '-') {
            return false;
        }
        if (const auto at = authority.rfind('@'); at != std::string_view::npos) {
            const auto user = authority.substr(0, at);
            const auto hostport = authority.substr(at + 1);
            if (user.empty() || user.front() == '-' || hostport.empty() ||
                hostport.front() == '-') {
                return false;
            }
        }
        return true;
    }
    if (url.starts_with("ssh://")) {
        const auto rest = url.substr(6);
        const auto slash = rest.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 >= rest.size()) {
            return false;
        }
        return valid_ssh_authority(rest.substr(0, slash));
    }
    if (url.find("://") != std::string_view::npos || url.find('[') != std::string_view::npos ||
        url.find(']') != std::string_view::npos) {
        return false;
    }
    // SCP-style private SSH URL: <user>@<host>:<repo_path>
    const auto at = url.find('@');
    const auto colon = url.find(':');
    if (at == std::string_view::npos || colon == std::string_view::npos || colon <= at + 1 ||
        url.find('@', at + 1) != std::string_view::npos ||
        url.find(':', colon + 1) != std::string_view::npos) {
        return false;
    }
    const auto user = url.substr(0, at);
    const auto host = url.substr(at + 1, colon - (at + 1));
    const auto path = url.substr(colon + 1);
    if (!valid_ssh_user(user) || !valid_ssh_host(host)) {
        return false;
    }
    return !path.empty() && path.front() != '-' && path.find("..") == std::string_view::npos;
}

bool valid_git_rev(std::string_view rev) {
    return (rev.size() == 40 || rev.size() == 64) && lower_hex(rev);
}

bool valid_git_rev_spec(std::string_view rev) {
    return rev.size() >= 7 && rev.size() <= 64 && lower_hex(rev);
}

bool valid_git_ref(std::string_view ref) {
    if (ref.empty() || ref.size() > max_git_selector_bytes || ref.front() == '-' ||
        ref.front() == '/' || ref.back() == '/' || ref.back() == '.') {
        return false;
    }
    if (ref.find("..") != std::string_view::npos || ref.find("//") != std::string_view::npos ||
        ref.find("@{") != std::string_view::npos || ref.ends_with(".lock") ||
        ref.find(".lock/") != std::string_view::npos) {
        return false;
    }
    return std::all_of(ref.begin(), ref.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte >= 0x7f) {
            return false;
        }
        return c != '~' && c != '^' && c != ':' && c != '?' && c != '*' && c != '[' && c != '\\';
    });
}

bool valid_git_subdir(std::string_view subdir) {
    if (subdir.empty() || subdir.size() > max_git_selector_bytes || subdir.front() == '-') {
        return false;
    }
    for (size_t start = 0; start <= subdir.size();) {
        auto end = subdir.find('/', start);
        if (end == std::string_view::npos) {
            end = subdir.size();
        }
        const auto seg = subdir.substr(start, end - start);
        if (seg.empty() || seg == "." || seg == ".." || seg.front() == '-' ||
            std::any_of(seg.begin(), seg.end(), [](char c) {
                const auto byte = static_cast<unsigned char>(c);
                return byte <= 0x20 || byte >= 0x7f || c == '\\' || c == ':';
            })) {
            return false;
        }
        if (end == subdir.size()) {
            break;
        }
        start = end + 1;
    }
    return true;
}

bool valid_git_package_name(std::string_view package) {
    if (package.empty() || package.size() > max_git_selector_bytes || package.front() == '-' ||
        package.find("..") != std::string_view::npos) {
        return false;
    }
    return std::all_of(package.begin(), package.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    });
}

std::string_view git_subdir_basename(std::string_view subdir) {
    while (!subdir.empty() && subdir.back() == '/') {
        subdir.remove_suffix(1);
    }
    const auto slash = subdir.rfind('/');
    return slash == std::string_view::npos ? subdir : subdir.substr(slash + 1);
}

} // namespace Agni::project
