#include "link/VendorNotices.hpp"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "platform/Files.hpp"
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
        std::error_code statusEc;
        const Fs::file_status k_Status = Fs::symlink_status(k_Path, statusEc);
        if (statusEc == std::errc::no_such_file_or_directory || statusEc == std::errc::not_a_directory ||
            (!statusEc && k_Status.type() == Fs::file_type::not_found))
        {
            return true;
        }
        if (statusEc)
        {
            error = "cannot inspect " + k_Path.string() + ": " + statusEc.message();
            return false;
        }
        if (!Fs::is_regular_file(k_Status))
        {
            error = "cannot read " + k_Path.string() + ": not a regular file";
            return false;
        }
        std::string first;
        {
            std::ifstream in(k_Path, std::ios::binary);
            if (!in)
            {
                error = "cannot read " + k_Path.string();
                return false;
            }
            std::getline(in, first);
            if (in.bad() || (in.fail() && !in.eof()))
            {
                error = "cannot read " + k_Path.string();
                return false;
            }
            if (!first.starts_with(k_Marker))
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
    constexpr std::size_t k_MaxNoticeBytes = std::size_t{256} * 1024 * 1024;
    std::string text = std::string(k_Marker) + output.filename().string() + " (vendored by the Agni toolchain).\n";
    for (const auto& lib : libs)
    {
        const Fs::path k_NoticePath = vendorRoot / lib / "NOTICE.txt";
        std::error_code statusEc;
        const Fs::file_status k_Status = Fs::status(k_NoticePath, statusEc);
        if (statusEc == std::errc::no_such_file_or_directory || statusEc == std::errc::not_a_directory ||
            (!statusEc && k_Status.type() == Fs::file_type::not_found))
        {
            error = "vendored library '" + lib + "' has no NOTICE.txt";
            return false;
        }
        if (statusEc)
        {
            error = "cannot inspect NOTICE.txt for vendored library '" + lib + "': " + statusEc.message();
            return false;
        }
        const auto k_Read = ReadBounded(k_NoticePath, k_MaxNoticeBytes);
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            error = "cannot read NOTICE.txt for vendored library '" + lib + "'";
            return false;
        }
        text += "\n==== " + lib + " ====\n" + k_Read.m_Text;
        if (!text.empty() && text.back() != '\n')
        {
            text += '\n';
        }
    }
    if (const auto k_Replaced = TryReplaceFileContents(k_Path, text); !k_Replaced)
    {
        error = k_Replaced.error();
        return false;
    }
    return true;
}

} // namespace Agni
