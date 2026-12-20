#include "platform/Files.hpp"

#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "platform/Environment.hpp"
#include "platform/FileLock.hpp"
#include "platform/FileStat.hpp"
#include "platform/Subprocess.hpp"

namespace
{
namespace Fs = std::filesystem;

auto Require(bool condition, const char* reason) -> bool
{
    if (!condition)
    {
        std::fprintf(stderr, "%s\n", reason);
        return false;
    }
    return true;
}

auto TestFiles(const Fs::path& root) -> bool
{
    using Agni::BoundedRead;
    const Fs::path k_Lock = root / "work.lock";
    const Fs::path k_File = root / "input.bin";
    const std::string k_Bytes("a\0b", 3);
    {
        const auto k_Held = Agni::FileLock::TryAcquire(k_Lock);
        if (!Require(k_Held.has_value(), k_Held ? "" : k_Held.error().c_str()) ||
            !Require(!Agni::QueryFileStat(root) && !Agni::QueryFileStat(root / "missing"),
                     "directories and missing files have no regular file metadata"))
        {
            return false;
        }
        const auto k_Wrote = Agni::TryWriteWholeFile(k_File, k_Bytes);
        if (!Require(k_Wrote.has_value(), k_Wrote ? "" : k_Wrote.error().c_str()))
        {
            return false;
        }
        const auto k_Metadata = Agni::QueryFileStat(k_File);
        if (!Require(k_Metadata && k_Metadata->m_Size == k_Bytes.size() &&
                         Agni::QueryFileStat(root / "." / "input.bin") == k_Metadata,
                     "stable metadata and byte count for a regular file") ||
            !Require(Agni::ReadBounded(k_File, 2).m_Status == BoundedRead::Status::TooLarge, "bounded read"))
        {
            return false;
        }
        const auto k_Read = Agni::ReadBoundedConfined(k_File, k_Bytes.size(), root);
        if (!Require(k_Read.m_Status == BoundedRead::Status::Ok && k_Read.m_Text == k_Bytes, "confined exact limit"))
        {
            return false;
        }
        const auto k_Identity = Agni::GetFileIdentity(k_File);
        if (!Require(k_Identity.has_value() && Agni::GetFileIdentity(root / "." / "input.bin") == k_Identity,
                     "file identity") ||
            !Require(Agni::SamePath(k_File, root / "." / "input.bin"), "equivalent path"))
        {
            return false;
        }
    }
    {
        std::error_code error;
        if (!Require(Fs::exists(k_Lock, error) && !error, "persistent lock file"))
        {
            return false;
        }
        const auto k_Held = Agni::FileLock::TryAcquire(k_Lock);
        if (!Require(k_Held.has_value(), k_Held ? "" : k_Held.error().c_str()))
        {
            return false;
        }
        const auto k_Replaced = Agni::TryReplaceFileContents(k_File, "replacement");
        if (!Require(k_Replaced.has_value(), k_Replaced ? "" : k_Replaced.error().c_str()))
        {
            return false;
        }
        const auto k_Content = Agni::TryReadWholeFile(k_File);
        if (!Require(k_Content && *k_Content == "replacement", "published content") ||
            !Require(!Fs::exists(root / "input.bin.staged", error) && !error, "staging cleanup"))
        {
            return false;
        }
    }
    std::error_code ignored;
    Fs::remove(k_File, ignored);
    Fs::remove(k_Lock, ignored);
    return true;
}

auto TestEnvironment() -> bool
{
    const auto k_Env = Agni::TryAgniEnv("PLATFORM_TEST");
    if (!Require(k_Env && *k_Env == "example", "canonical environment"))
    {
        return false;
    }
    const auto k_EmptyEnv = Agni::TryAgniEnv("");
    if (!Require(k_EmptyEnv && !*k_EmptyEnv, "empty setting name"))
    {
        return false;
    }
    const bool k_Original = Agni::StderrIsTerminal();
    Agni::SetStderrIsTerminalOverride(!k_Original);
    if (!Require(Agni::StderrIsTerminal() != k_Original, "terminal override"))
    {
        return false;
    }
    Agni::SetStderrIsTerminalOverride(std::nullopt);
    return Require(Agni::StderrIsTerminal() == k_Original, "terminal restored");
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness)
auto main(int argc, char** argv) -> int
{
    if (argc == 3 && std::string_view(argv[1]) == "--child")
    {
        return std::string_view(argv[2]) == "two words" ? 7 : 1;
    }
    if (argc != 2)
    {
        return 2;
    }
    std::error_code error;
    const Fs::path k_Root = Fs::absolute(argv[1], error);
    if (error)
    {
        std::fprintf(stderr, "%s\n", error.message().c_str());
        return 1;
    }
    Fs::create_directories(k_Root, error);
    if (error)
    {
        std::fprintf(stderr, "%s\n", error.message().c_str());
        return 1;
    }
    const Fs::path k_Canonical = Fs::canonical(k_Root, error);
    if (error || !TestFiles(k_Canonical) || !TestEnvironment())
    {
        if (error)
        {
            std::fprintf(stderr, "%s\n", error.message().c_str());
        }
        return 1;
    }
    const auto k_Self = Agni::TryExecutablePath();
    if (!Require(k_Self.has_value(), k_Self ? "" : k_Self.error().c_str()))
    {
        return 1;
    }
    const auto k_ExitCode = Agni::TryRunProcess({k_Self->string(), "--child", "two words"}, 30000);
    return Require(k_ExitCode && *k_ExitCode == 7, "child exit or argv") ? 0 : 1;
}
