#include "driver/LinkStaging.hpp"

#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
namespace Fs = std::filesystem;

void Check(bool ok, const char* failure)
{
    if (!ok)
    {
        throw std::runtime_error(failure);
    }
}

void TestStaging(const Fs::path& root)
{
    const auto k_Output = root / "image";
    const auto k_Sibling = root / ".image.pdb";
    std::ofstream(k_Sibling) << "untouched";
    const auto k_Stable = Agni::StageLinkOutput(k_Output);
    Check(k_Stable.m_Executable == root / ".image.agni-staged-link", "name");
    Check(k_Stable.m_Pdb == root / ".image.agni-staged-link.pdb", "symbols");
    std::ofstream(k_Stable.m_Executable) << "stale executable";
    std::ofstream(k_Stable.m_Pdb) << "stale symbols";
    const auto k_Next = Agni::StageLinkOutput(k_Output);
    Check(k_Next.m_Executable == k_Stable.m_Executable && k_Next.m_Pdb == k_Stable.m_Pdb, "unstable staging path");
    Check(!Fs::exists(k_Next.m_Executable) && !Fs::exists(k_Next.m_Pdb), "leftovers");

    Fs::create_directory(k_Stable.m_Executable);
    const auto k_Other = Agni::StageLinkOutput(k_Output);
    Check(k_Other.m_Executable != k_Stable.m_Executable && k_Other.m_Pdb != k_Stable.m_Pdb, "fallback");
    Check(Fs::is_directory(k_Stable.m_Executable), "occupied staging path");
    {
        const Agni::RemoveOnExit k_File(k_Other.m_Executable);
        const Agni::RemoveOnExit k_Symbols(k_Other.m_Pdb);
        std::ofstream(k_File.m_Path) << "publish";
        std::ofstream(k_Symbols.m_Path) << "discard";
        Fs::rename(k_File.m_Path, k_Output);
    }
    Check(Fs::file_size(k_Output) == 7 && !Fs::exists(k_Other.m_Pdb), "cleanup");
    Check(Fs::file_size(k_Sibling) == 9, "unrelated debug file changed");

    std::array<std::string, 16> names;
    {
        std::array<std::jthread, 4> workers;
        for (std::size_t i = 0; i < workers.size(); ++i)
        {
            workers[i] = std::jthread(
                [&, i]
                {
                    for (std::size_t j = i; j < names.size(); j += workers.size())
                    {
                        names[j] = Agni::UniqueStagingSuffix();
                    }
                });
        }
    }
    Check(std::set<std::string>(names.begin(), names.end()).size() == names.size(), "duplicate suffix");
}
} // namespace

auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    try
    {
        const auto k_Root = Fs::absolute(argv[1]) / "scratch";
        Fs::create_directories(k_Root);
        std::ofstream(k_Root / "old") << "previous run";
        {
            const Agni::ScratchDirectory k_Scratch(k_Root);
            Check(Fs::is_empty(k_Scratch.m_Path), "scratch not cleared");
            TestStaging(k_Scratch.m_Path);
        }
        Check(!Fs::exists(k_Root), "scratch not removed");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
