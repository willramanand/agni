#include "platform/Files.hpp"

#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "platform/Environment.hpp"
#include "platform/FileLock.hpp"
#include "platform/FileStat.hpp"
#include "platform/Subprocess.hpp"

namespace
{
namespace Fs = std::filesystem;

void Require(bool condition, const char* reason)
{
    if (!condition)
    {
        throw std::runtime_error(reason);
    }
}

void TestFiles(const Fs::path& root)
{
    using Agni::BoundedRead;
    const Fs::path k_Lock = root / "work.lock";
    const Fs::path k_File = root / "input.bin";
    const std::string k_Bytes("a\0b", 3);
    {
        const auto k_Held = Agni::FileLock::TryAcquire(k_Lock);
        Require(k_Held.has_value(), k_Held ? "" : k_Held.error().c_str());
        Require(!Agni::QueryFileStat(root) && !Agni::QueryFileStat(root / "missing"),
                "directories and missing files have no regular file metadata");
        const auto k_Wrote = Agni::TryWriteWholeFile(k_File, k_Bytes);
        Require(k_Wrote.has_value(), k_Wrote ? "" : k_Wrote.error().c_str());
        const auto k_Metadata = Agni::QueryFileStat(k_File);
        Require(k_Metadata && k_Metadata->m_Size == k_Bytes.size() &&
                    Agni::QueryFileStat(root / "." / "input.bin") == k_Metadata,
                "stable metadata and byte count for a regular file");
        Require(Agni::ReadBounded(k_File, 2).m_Status == BoundedRead::Status::TooLarge, "bounded read");
        const auto k_Read = Agni::ReadBoundedConfined(k_File, k_Bytes.size(), root);
        Require(k_Read.m_Status == BoundedRead::Status::Ok && k_Read.m_Text == k_Bytes, "confined exact limit");
        const auto k_Identity = Agni::GetFileIdentity(k_File);
        Require(k_Identity.has_value() && Agni::GetFileIdentity(root / "." / "input.bin") == k_Identity,
                "file identity");
        Require(Agni::SamePath(k_File, root / "." / "input.bin"), "equivalent path");
    }
    {
        Require(Fs::exists(k_Lock), "persistent lock file");
        const auto k_Held = Agni::FileLock::TryAcquire(k_Lock);
        Require(k_Held.has_value(), k_Held ? "" : k_Held.error().c_str());
        const auto k_Replaced = Agni::TryReplaceFileContents(k_File, "replacement");
        Require(k_Replaced.has_value(), k_Replaced ? "" : k_Replaced.error().c_str());
        const auto k_Content = Agni::TryReadWholeFile(k_File);
        Require(k_Content && *k_Content == "replacement", "published content");
        Require(!Fs::exists(root / "input.bin.staged"), "staging cleanup");
    }
    Fs::remove(k_File);
    Fs::remove(k_Lock);
}

void TestEnvironment()
{
    const auto k_Env = Agni::TryAgniEnv("PLATFORM_TEST");
    Require(k_Env && *k_Env == "example", "canonical environment");
    const auto k_EmptyEnv = Agni::TryAgniEnv("");
    Require(k_EmptyEnv && !*k_EmptyEnv, "empty setting name");
    const bool k_Original = Agni::StderrIsTerminal();
    Agni::SetStderrIsTerminalOverride(!k_Original);
    Require(Agni::StderrIsTerminal() != k_Original, "terminal override");
    Agni::SetStderrIsTerminalOverride(std::nullopt);
    Require(Agni::StderrIsTerminal() == k_Original, "terminal restored");
}
} // namespace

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
    try
    {
        const Fs::path k_Root = Fs::absolute(argv[1]);
        Fs::create_directories(k_Root);
        TestFiles(Fs::canonical(k_Root));
        TestEnvironment();
        const auto k_Self = Agni::TryExecutablePath();
        Require(k_Self.has_value(), k_Self ? "" : k_Self.error().c_str());
        const auto k_ExitCode = Agni::TryRunProcess({k_Self->string(), "--child", "two words"}, 30000);
        Require(k_ExitCode && *k_ExitCode == 7, "child exit or argv");
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
