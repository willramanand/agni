#include "package/git/Internal.hpp"

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace Agni::Project
{
namespace
{

using GitInternal::k_MaxGitSelectorBytes;
using GitInternal::k_MaxGitUrl;
using GitInternal::LowerHex;

auto IsSshUserChar(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
           c == '-';
}

auto IsSshHostChar(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
}

auto ValidSshHost(std::string_view host) -> bool
{
    return !host.empty() && host.front() != '-' && host.front() != '.' && host.back() != '.' &&
           host.find("..") == std::string_view::npos && std::all_of(host.begin(), host.end(), IsSshHostChar);
}

auto ValidSshUser(std::string_view user) -> bool
{
    return !user.empty() && user.front() != '-' && std::all_of(user.begin(), user.end(), IsSshUserChar);
}

auto ValidSshAuthority(std::string_view authority) -> bool
{
    if (authority.empty() || authority.find('[') != std::string_view::npos ||
        authority.find(']') != std::string_view::npos)
    {
        return false;
    }
    std::string_view hostport = authority;
    if (const auto k_At = authority.find('@'); k_At != std::string_view::npos)
    {
        if (authority.find('@', k_At + 1) != std::string_view::npos)
        {
            return false;
        }
        if (!ValidSshUser(authority.substr(0, k_At)))
        {
            return false;
        }
        hostport = authority.substr(k_At + 1);
    }
    if (const auto k_Colon = hostport.find(':'); k_Colon != std::string_view::npos)
    {
        if (hostport.find(':', k_Colon + 1) != std::string_view::npos)
        {
            return false;
        }
        const auto k_Port = hostport.substr(k_Colon + 1);
        if (k_Port.empty() || k_Port.size() > 5 || k_Port.front() == '0' ||
            !std::all_of(k_Port.begin(), k_Port.end(),
                         [](char c)
                         {
                             return c >= '0' && c <= '9';
                         }))
        {
            return false;
        }
        unsigned portNum = 0;
        for (const char k_C : k_Port)
        {
            portNum = portNum * 10 + static_cast<unsigned>(k_C - '0');
        }
        if (portNum == 0 || portNum > 65535)
        {
            return false;
        }
        hostport = hostport.substr(0, k_Colon);
    }
    return ValidSshHost(hostport);
}

} // namespace

auto valid_git_url(std::string_view url) -> bool
{
    if (url.empty() || url.size() > k_MaxGitUrl || url.front() == '-')
    {
        return false;
    }
    if (std::any_of(url.begin(), url.end(),
                    [](char c)
                    {
                        const auto k_Byte = static_cast<unsigned char>(c);
                        return k_Byte <= 0x20 || k_Byte >= 0x7f || c == '\\'; // safe printable ASCII, no '\'
                    }))
    {
        return false;
    }
    if (url.starts_with("file://"))
    {
        return url.size() > 7;
    }
    if (url.starts_with("https://"))
    {
        const auto k_Rest = url.substr(8);
        if (k_Rest.empty())
        {
            return false;
        }
        const auto k_EndAuth = k_Rest.find_first_of("/?#");
        const auto k_Authority = k_EndAuth == std::string_view::npos ? k_Rest : k_Rest.substr(0, k_EndAuth);
        if (k_Authority.empty() || k_Authority.front() == '-')
        {
            return false;
        }
        if (const auto k_At = k_Authority.rfind('@'); k_At != std::string_view::npos)
        {
            const auto k_User = k_Authority.substr(0, k_At);
            const auto k_Hostport = k_Authority.substr(k_At + 1);
            if (k_User.empty() || k_User.front() == '-' || k_Hostport.empty() || k_Hostport.front() == '-')
            {
                return false;
            }
        }
        return true;
    }
    if (url.starts_with("ssh://"))
    {
        const auto k_Rest = url.substr(6);
        const auto k_Slash = k_Rest.find('/');
        if (k_Slash == std::string_view::npos || k_Slash == 0 || k_Slash + 1 >= k_Rest.size())
        {
            return false;
        }
        return ValidSshAuthority(k_Rest.substr(0, k_Slash));
    }
    if (url.find("://") != std::string_view::npos || url.find('[') != std::string_view::npos ||
        url.find(']') != std::string_view::npos)
    {
        return false;
    }
    // SCP-style private SSH URL: <user>@<host>:<repo_path>
    const auto k_At = url.find('@');
    const auto k_Colon = url.find(':');
    if (k_At == std::string_view::npos || k_Colon == std::string_view::npos || k_Colon <= k_At + 1 ||
        url.find('@', k_At + 1) != std::string_view::npos || url.find(':', k_Colon + 1) != std::string_view::npos)
    {
        return false;
    }
    const auto k_User = url.substr(0, k_At);
    const auto k_Host = url.substr(k_At + 1, k_Colon - (k_At + 1));
    const auto k_Path = url.substr(k_Colon + 1);
    if (!ValidSshUser(k_User) || !ValidSshHost(k_Host))
    {
        return false;
    }
    return !k_Path.empty() && k_Path.front() != '-' && k_Path.find("..") == std::string_view::npos;
}

auto valid_git_rev(std::string_view rev) -> bool
{
    return (rev.size() == 40 || rev.size() == 64) && LowerHex(rev);
}

auto valid_git_rev_spec(std::string_view rev) -> bool
{
    return rev.size() >= 7 && rev.size() <= 64 && LowerHex(rev);
}

auto valid_git_ref(std::string_view ref) -> bool
{
    if (ref.empty() || ref.size() > k_MaxGitSelectorBytes || ref.front() == '-' || ref.front() == '/' ||
        ref.back() == '/' || ref.back() == '.')
    {
        return false;
    }
    if (ref.find("..") != std::string_view::npos || ref.find("//") != std::string_view::npos ||
        ref.find("@{") != std::string_view::npos || ref.ends_with(".lock") ||
        ref.find(".lock/") != std::string_view::npos)
    {
        return false;
    }
    return std::all_of(ref.begin(), ref.end(),
                       [](char c)
                       {
                           const auto k_Byte = static_cast<unsigned char>(c);
                           if (k_Byte <= 0x20 || k_Byte >= 0x7f)
                           {
                               return false;
                           }
                           return c != '~' && c != '^' && c != ':' && c != '?' && c != '*' && c != '[' && c != '\\';
                       });
}

auto valid_git_subdir(std::string_view subdir) -> bool
{
    if (subdir.empty() || subdir.size() > k_MaxGitSelectorBytes || subdir.front() == '-')
    {
        return false;
    }
    for (size_t start = 0; start <= subdir.size();)
    {
        auto end = subdir.find('/', start);
        if (end == std::string_view::npos)
        {
            end = subdir.size();
        }
        const auto k_Seg = subdir.substr(start, end - start);
        if (k_Seg.empty() || k_Seg == "." || k_Seg == ".." || k_Seg.front() == '-' ||
            std::any_of(k_Seg.begin(), k_Seg.end(),
                        [](char c)
                        {
                            const auto k_Byte = static_cast<unsigned char>(c);
                            return k_Byte <= 0x20 || k_Byte >= 0x7f || c == '\\' || c == ':';
                        }))
        {
            return false;
        }
        if (end == subdir.size())
        {
            break;
        }
        start = end + 1;
    }
    return true;
}

auto valid_git_package_name(std::string_view package) -> bool
{
    if (package.empty() || package.size() > k_MaxGitSelectorBytes || package.front() == '-' ||
        package.find("..") != std::string_view::npos)
    {
        return false;
    }
    return std::all_of(package.begin(), package.end(),
                       [](char c)
                       {
                           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                  c == '_' || c == '-';
                       });
}

auto git_subdir_basename(std::string_view subdir) -> std::string_view
{
    while (!subdir.empty() && subdir.back() == '/')
    {
        subdir.remove_suffix(1);
    }
    const auto k_Slash = subdir.rfind('/');
    return k_Slash == std::string_view::npos ? subdir : subdir.substr(k_Slash + 1);
}

} // namespace Agni::Project
