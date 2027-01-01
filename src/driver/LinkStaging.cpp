#include "driver/LinkStaging.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "platform/Files.hpp"
#include "platform/ProcessTuning.hpp"
#include "support/ToolName.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

ScratchDirectory::ScratchDirectory(Fs::path directory) : m_Path(std::move(directory))
{
    std::error_code ec;
    const auto k_Status = Fs::symlink_status(m_Path, ec);
    if (!ec && k_Status.type() != Fs::file_type::not_found)
    {
        (void)RemoveTreeOrWarn(m_Path);
    }
    ec.clear();
    Fs::create_directories(m_Path, ec);
    if (ec)
    {
        m_Error = "cannot create staging directory " + m_Path.string() + ": " + ec.message();
    }
}

ScratchDirectory::~ScratchDirectory()
{
    // RemoveTreeOrWarn uses error_code and never throws.
    (void)RemoveTreeOrWarn(m_Path);
}

RemoveOnExit::RemoveOnExit(Fs::path file) : m_Path(std::move(file))
{
    std::error_code ignored;
    Fs::remove(m_Path, ignored);
}
RemoveOnExit::~RemoveOnExit()
{
    std::error_code ignored;
    Fs::remove(m_Path, ignored);
}

auto UniqueStagingSuffix() -> std::string
{
    static std::atomic<unsigned long long> counter{0};
    const auto k_Next = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    return std::to_string(NativeProcessId()) + "-" + std::to_string(k_Next);
}

// D507: where `output` is linked before publication. The PDB of a Windows debug
// link records the staged executable and PDB paths, and /Brepro derives the
// exe's PDB GUID and timestamps from the PDB, so a per-process name made every
// debug rebuild differ. The caller holds the output lock (keyed by the output's
// file name, which this name embeds), so a fixed name has no other compiler
// writer: a regular file there is our own leftover and is removed. Anything
// else there (a directory, a link, a file that cannot be removed) falls back to
// a name unique to this process. The PDB name is appended to the staged prefix,
// never derived with replace_extension: for an output without an extension that
// would name `.<stem>.pdb`, a file this build does not own.
auto StageLinkOutput(const Fs::path& output) -> StagedLink
{
    const auto k_Parent = output.parent_path();
    const auto k_Ext = output.extension().string();
    const auto k_Stem = "." + output.filename().string() + (".agni-staged-");
    // Role-tagged names keep the staged executable and PDB disjoint even when
    // the requested output itself ends in `.pdb` (or `.PDB` on case-insensitive
    // filesystems).
    StagedLink fixed{k_Parent / (k_Stem + "link-exe" + k_Ext), k_Parent / (k_Stem + "link-pdb.pdb")};
    const auto k_Clear = [](const Fs::path& path)
    {
        std::error_code error;
        const auto k_Status = Fs::symlink_status(path, error);
        if (k_Status.type() == Fs::file_type::not_found)
        {
            return true;
        }
        return !error && k_Status.type() == Fs::file_type::regular && Fs::remove(path, error) && !error;
    };
    if (k_Clear(fixed.m_Executable) && k_Clear(fixed.m_Pdb))
    {
        return fixed;
    }
    std::fprintf(stderr,
                 "%s: note: %s is occupied; linking under a per-process name, so "
                 "this build "
                 "is not reproducible\n",
                 std::string(k_ToolName).c_str(), fixed.m_Executable.filename().string().c_str());
    const auto k_Unique = UniqueStagingSuffix();
    return {k_Parent / (k_Stem + "exe-" + k_Unique + k_Ext), k_Parent / (k_Stem + "pdb-" + k_Unique + ".pdb")};
}

} // namespace Agni
