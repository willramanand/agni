#include "driver/LinkStaging.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <system_error>
#include <thread>

namespace
{
namespace Fs = std::filesystem;

auto ToLower(std::string text) -> std::string
{
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char ch)
                   {
                       return static_cast<char>(std::tolower(ch));
                   });
    return text;
}

auto Check(bool ok, const char* failure) -> bool
{
    if (!ok)
    {
        std::cerr << failure << '\n';
        return false;
    }
    return true;
}

auto TestStaging(const Fs::path& root) -> bool
{
    std::error_code ec;
    const auto k_Output = root / "image";
    const auto k_Sibling = root / ".image.pdb";
    std::ofstream(k_Sibling) << "untouched";
    const auto k_Stable = Agni::StageLinkOutput(k_Output);
    if (!Check(k_Stable.m_Executable == root / ".image.agni-staged-link-exe", "name") ||
        !Check(k_Stable.m_Pdb == root / ".image.agni-staged-link-pdb.pdb", "symbols"))
    {
        return false;
    }
    std::ofstream(k_Stable.m_Executable) << "stale executable";
    std::ofstream(k_Stable.m_Pdb) << "stale symbols";
    const auto k_Next = Agni::StageLinkOutput(k_Output);
    const bool k_ExecExists = Fs::exists(k_Next.m_Executable, ec);
    const bool k_ExecOk = !ec;
    const bool k_PdbExists = Fs::exists(k_Next.m_Pdb, ec);
    const bool k_PdbOk = !ec;
    if (!Check(k_Next.m_Executable == k_Stable.m_Executable && k_Next.m_Pdb == k_Stable.m_Pdb,
               "unstable staging path") ||
        !Check(k_ExecOk && !k_ExecExists && k_PdbOk && !k_PdbExists, "leftovers"))
    {
        return false;
    }

    Fs::create_directory(k_Stable.m_Executable, ec);
    if (!Check(!ec, "create staging dir"))
    {
        return false;
    }
    const auto k_Other = Agni::StageLinkOutput(k_Output);
    if (!Check(k_Other.m_Executable != k_Stable.m_Executable && k_Other.m_Pdb != k_Stable.m_Pdb, "fallback") ||
        !Check(Fs::is_directory(k_Stable.m_Executable, ec), "occupied staging path"))
    {
        return false;
    }
    {
        const Agni::RemoveOnExit k_File(k_Other.m_Executable);
        const Agni::RemoveOnExit k_Symbols(k_Other.m_Pdb);
        std::ofstream(k_File.m_Path) << "publish";
        std::ofstream(k_Symbols.m_Path) << "discard";
        Fs::rename(k_File.m_Path, k_Output, ec);
        if (!Check(!ec, "rename"))
        {
            return false;
        }
    }
    const auto k_OutputSize = Fs::file_size(k_Output, ec);
    const bool k_OutputSizeOk = !ec;
    const bool k_OtherPdbExists = Fs::exists(k_Other.m_Pdb, ec);
    const bool k_OtherPdbOk = !ec;
    const auto k_SiblingSize = Fs::file_size(k_Sibling, ec);
    const bool k_SiblingSizeOk = !ec;
    if (!Check(k_OutputSizeOk && k_OutputSize == 7 && k_OtherPdbOk && !k_OtherPdbExists, "cleanup") ||
        !Check(k_SiblingSizeOk && k_SiblingSize == 9, "unrelated debug file changed"))
    {
        return false;
    }

    // CR-108: executable and PDB staging paths must remain disjoint even when
    // the output itself has a `.pdb` / `.PDB` suffix (fixed and fallback).
    for (const char* name : {"symbols.pdb", "symbols.PDB", "app.exe", "lib.so"})
    {
        const auto k_Target = root / name;
        const auto k_Pair = Agni::StageLinkOutput(k_Target);
        if (!Check(ToLower(k_Pair.m_Executable.string()) != ToLower(k_Pair.m_Pdb.string()),
                   "disjoint fixed executable/pdb staging paths"))
        {
            return false;
        }
        Fs::create_directory(k_Pair.m_Executable, ec);
        if (!Check(!ec, "occupy role executable staging path"))
        {
            return false;
        }
        const auto k_Fallback = Agni::StageLinkOutput(k_Target);
        if (!Check(ToLower(k_Fallback.m_Executable.string()) != ToLower(k_Fallback.m_Pdb.string()),
                   "disjoint fallback executable/pdb staging paths") ||
            !Check(k_Fallback.m_Executable != k_Pair.m_Executable && k_Fallback.m_Pdb != k_Pair.m_Pdb,
                   "fallback must differ from occupied fixed staging paths"))
        {
            return false;
        }
        Fs::remove(k_Pair.m_Executable, ec);
    }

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
    return Check(std::set<std::string>(names.begin(), names.end()).size() == names.size(), "duplicate suffix");
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- standard main signature requires char**
auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    std::error_code ec;
    const auto k_Root = Fs::absolute(argv[1], ec) / "scratch";
    if (!Check(!ec, "absolute"))
    {
        return 1;
    }
    Fs::create_directories(k_Root, ec);
    if (!Check(!ec, "create scratch"))
    {
        return 1;
    }
    std::ofstream(k_Root / "old") << "previous run";
    {
        const Agni::ScratchDirectory k_Scratch(k_Root);
        if (!Check(Fs::is_empty(k_Scratch.m_Path, ec) && !ec, "scratch not cleared") || !TestStaging(k_Scratch.m_Path))
        {
            return 1;
        }
    }
    const bool k_RootExists = Fs::exists(k_Root, ec);
    return Check(!ec && !k_RootExists, "scratch not removed") ? 0 : 1;
}
