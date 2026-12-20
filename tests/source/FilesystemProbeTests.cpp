#include "source/FilesystemProbe.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "base/Hash.hpp"
#include "source/InputProbe.hpp"

namespace
{
namespace Fs = std::filesystem;

void Require(bool condition, const char* reason)
{
    if (!condition)
    {
        std::fprintf(stderr, "%s\n", reason);
        std::exit(1);
    }
}

void CheckProbes(const Fs::path& root)
{
    using Agni::EvaluateProbe;
    using Agni::InputProbe;
    using Agni::ProbePathBytes;
    const auto k_File = root / "z";
    const auto k_Directory = root / "alpha";
    const auto k_Path = ProbePathBytes(k_File);
    const auto k_Where = ProbePathBytes(k_Directory);
    const auto k_Listing = InputProbe{InputProbe::Kind::DirListing, ProbePathBytes(root), {}, {}};
    Require(EvaluateProbe(k_Listing) == "!empty", "empty directory");
    Require(EvaluateProbe({InputProbe::Kind::Exists, k_Path, {}, {}}) == "0", "missing file");
    Require(EvaluateProbe({InputProbe::Kind::Canonical, k_Path, {}, {}}) == "!", "missing canonical path");
    Require(EvaluateProbe({InputProbe::Kind::WeaklyCanonical, k_Path, {}, {}}) == k_Path, "weak path");
    std::ofstream(k_File) << "contents";
    Fs::create_directory(k_Directory);
    Require(EvaluateProbe({InputProbe::Kind::Exists, k_Path, {}, {}}) == "1", "existing file");
    Require(EvaluateProbe({InputProbe::Kind::Exists, ProbePathBytes(root / "Z"), {}, {}}) == "0", "exact spelling");
    Require(EvaluateProbe({InputProbe::Kind::Regular, k_Path, {}, {}}) == "1", "regular file");
    Require(EvaluateProbe({InputProbe::Kind::Directory, k_Where, {}, {}}) == "1", "directory");
    const auto k_Alias = ProbePathBytes(k_Directory / ".." / "z");
    Require(EvaluateProbe({InputProbe::Kind::Equivalent, k_Path, k_Alias, {}}) == "1", "equivalent");
    Require(EvaluateProbe({InputProbe::Kind::Canonical, k_Alias, {}, {}}) == k_Path, "canonical");
    // Independent oracle for the stored directory probe. Sort the two names,
    // append NUL and the entry kind, then prefix each field with its byte count.
    const auto k_Expected = Agni::HashHex(std::string("7:alpha\0d3:z\0f", 14));
    Require(EvaluateProbe(k_Listing) == k_Expected, "listing bytes");
    Require(Agni::DirectoryListingProbe(k_File) == "!", "file as directory");
    Fs::remove(k_File);
    Fs::remove(k_Directory);
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness)
auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    std::error_code ec;
    const auto k_Root = std::filesystem::absolute(argv[1], ec);
    Require(!ec, "absolute root failed");
    std::filesystem::create_directories(k_Root, ec);
    Require(!ec, "create_directories failed");
    const auto k_Canonical = std::filesystem::canonical(k_Root, ec);
    Require(!ec, "canonical root failed");
    CheckProbes(k_Canonical);
    return 0;
}
