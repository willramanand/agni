#include "link/VendorNotices.hpp"

#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "platform/VendorCatalog.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

auto ThirdPartyNoticesPath(const Fs::path& output) -> Fs::path
{
    return output.parent_path() / (output.filename().string() + ".THIRD_PARTY_NOTICES.txt");
}

auto VendorNoopInputs(const VendorLink& link, const Fs::path& vendorRoot, const Fs::path& output)
    -> std::vector<Fs::path>
{
    std::vector<Fs::path> files;
    if (link.m_Libs.empty())
    {
        return files;
    }
    for (const auto& lib : link.m_Libs)
    {
        for (const char* name : {"DEPS", "ARCHIVES", "NOTICE.txt"})
        {
            files.push_back(vendorRoot / lib / name);
        }
    }
    files.insert(files.end(), link.m_Archives.begin(), link.m_Archives.end());
    files.push_back(ThirdPartyNoticesPath(output));
    return files;
}

auto WriteThirdPartyNotices(const Fs::path& output, const std::vector<std::string>& libs, const Fs::path& vendorRoot,
                            std::string& error) -> bool
{
    // First-line marker: only a file that starts with it is ours to remove.
    static constexpr std::string_view k_Marker = "Third-party software linked into ";
    const Fs::path k_Path = ThirdPartyNoticesPath(output);
    if (libs.empty())
    {
        std::string first;
        {
            std::ifstream in(k_Path, std::ios::binary);
            if (!in || !std::getline(in, first) || !first.starts_with(k_Marker))
            {
                return true;
            }
        }
        std::error_code removed;
        Fs::remove(k_Path, removed);
        if (removed)
        {
            error = "cannot remove stale " + k_Path.string();
            return false;
        }
        return true;
    }
    std::string text = std::string(k_Marker) + output.filename().string() + " (vendored by the Agni toolchain).\n";
    for (const auto& lib : libs)
    {
        const std::ifstream k_In(vendorRoot / lib / "NOTICE.txt", std::ios::binary);
        if (!k_In)
        {
            error = "vendored library '" + lib + "' has no NOTICE.txt";
            return false;
        }
        std::ostringstream body;
        body << k_In.rdbuf();
        text += "\n==== " + lib + " ====\n" + body.str();
        if (!text.empty() && text.back() != '\n')
        {
            text += '\n';
        }
    }
    std::ofstream out(k_Path, std::ios::binary | std::ios::trunc);
    out << text;
    if (!out.flush())
    {
        error = "cannot write " + k_Path.string();
        return false;
    }
    return true;
}

} // namespace Agni
