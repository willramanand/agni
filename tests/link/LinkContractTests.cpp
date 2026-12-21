#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Products.hpp"
#include "link/DevDeps.hpp"
#include "link/ResponseFile.hpp"
#include "link/StdBundle.hpp"
#include "platform/Files.hpp"

namespace
{
namespace Fs = std::filesystem;

void Require(bool ok, const char* context)
{
    if (!ok)
    {
        std::fprintf(stderr, "link contract failed at %s\n", context);
        std::exit(EXIT_FAILURE);
    }
}

void CheckMetadata(const Fs::path& root)
{
    const Agni::Digest k_Secret = Agni::HashBytes("link contract fixture");
    std::vector<Agni::StdBundleMember> members;
    for (const std::string k_Data : {"even", "odd"})
    {
        const auto k_File = root / (k_Data + ".o");
        const auto k_Wrote = Agni::TryWriteWholeFile(k_File, k_Data);
        Require(k_Wrote.has_value(), "write member");
        members.push_back({Agni::HashBytes(k_Data), Agni::ProductDigest(k_Secret, k_Data), k_File});
    }
    const auto k_BundleKey = Agni::StdBundleKey(k_Secret, "x86_64-unknown-linux-gnu", "x86_64", members);
    const auto k_Bundle = Agni::WriteStdBundleArchive(k_Secret, members, root / "bundle.a", false);
    if (!k_Bundle)
    {
        std::fprintf(stderr, "link contract failed at archive emission\n");
        std::exit(EXIT_FAILURE);
    }
    const auto& bundleRef = *k_Bundle;
    const std::string k_Meta = Agni::FormatStdBundleMeta(k_Secret, bundleRef);
    Agni::DevDepsKeyInput deps;
    deps.m_Triple = "x86_64-pc-windows-msvc";
    deps.m_Arch = "x86_64";
    deps.m_DebugName = "lines";
    deps.m_LinkerIdentity = "test linker";
    deps.m_RuntimeFp = "runtime";
    deps.m_Int128Fp = "builtins";
    deps.m_SystemLinks = {"b", "a", "b"};
    deps.m_StdMembers = members;
    deps.m_VendorMembers = {{"z.lib", "z", {}}, {"a.lib", "a", {}}};
    deps.m_IncludeRuntime = true;
    const auto k_Key = Agni::DevDepsKey(k_Secret, deps);
    const Agni::DevDepsMeta k_Pair{bundleRef, {members.front().m_ProductDigest, 4}};
    const auto k_Sidecar = Agni::FormatDevDepsMeta(k_Secret, k_Pair);
    // Captured before extracting the native linker. The data is synthetic,
    // path-independent and identical on both supported hosts.
    Require(Agni::ToHex(k_BundleKey) == "f508a1bbe75a2054aa29e69c9a84abc2720c243f56cf3b0be036e0ca2d4673ac",
            "bundle key");
    Require(Agni::ToHex(bundleRef.m_Digest) == "6493d76c384b28a737fe9e4cf62b1e1f48c90240c889f7ba9954511e42448e0c",
            "archive bytes");
    Require(Agni::HashHex(k_Meta) == "8abaa1db18f21ec7fb956eea96246d45e080d63d1fb62ccd2951f7f692f30d95",
            "bundle metadata");
    Require(Agni::ToHex(k_Key) == "46ebad7a5efe1bba31ea498691ad75dc30dd196f5a2d4f8882c78ab6fd4b2768", "dev deps key");
    Require(Agni::HashHex(k_Sidecar) == "29c8e7eb3c2c42ebfb9299632ffa8b5ab7802fb937599fc0a04c78815432aeee",
            "dev deps metadata");
    Require(Agni::MatchesCachedProduct(k_Secret, nullptr, root / "bundle.a", bundleRef.m_Size, bundleRef),
            "verified archive");
    Require(!Agni::MatchesCachedProduct(k_Secret, nullptr, root / "bundle.a", bundleRef.m_Size - 1, bundleRef),
            "archive read bound");
    auto stale = bundleRef;
    ++stale.m_Size;
    Require(!Agni::MatchesCachedProduct(k_Secret, nullptr, root / "bundle.a", stale.m_Size, stale),
            "recorded size mismatch");
    const auto k_Wrong = Agni::HashBytes("different key");
    Require(!Agni::ParseStdBundleMeta(k_Wrong, k_Meta), "bundle under wrong key");
    Require(!Agni::ParseDevDepsMeta(k_Wrong, k_Sidecar), "pair under wrong key");
    deps.m_SystemLinks = {"a", "b"};
    std::swap(deps.m_StdMembers.front(), deps.m_StdMembers.back());
    std::swap(deps.m_VendorMembers.front(), deps.m_VendorMembers.back());
    Require(Agni::DevDepsKey(k_Secret, deps) == k_Key, "normalized dependency order");
    const auto k_Wrote = Agni::TryWriteWholeFile(members.back().m_Path, "bad");
    Require(k_Wrote.has_value(), "overwrite member");
    Require(!Agni::WriteStdBundleArchive(k_Secret, members, root / "stale.a", false), "same-size stale member");
}

void CheckQuoting()
{
    Require(Agni::ResponseFileArgument("") == "\"\"", "empty argument");
    Require(Agni::ResponseFileArgument("a b") == "\"a b\"", "spaces");
    Require(Agni::ResponseFileArgument("a\\") == "\"a\\\\\"", "trailing backslash");
    Require(Agni::ResponseFileArgument("a\\\"b") == "\"a\\\\\\\"b\"", "escaped quote");
#ifdef _WIN32
    Require(Agni::ResponseFileArgument("a\\b") == "\"a\\b\"", "Windows path");
#else
    Require(Agni::ResponseFileArgument("a\\b") == "\"a\\\\b\"", "GNU path");
#endif
}
} // namespace

// Standard main signature requires char**. NOLINTNEXTLINE(misc-const-correctness)
auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    const Fs::path k_Root(argv[1]);
    std::error_code ec;
    Fs::create_directories(k_Root, ec);
    if (ec)
    {
        std::fprintf(stderr, "%s\n", ec.message().c_str());
        return 1;
    }
    CheckMetadata(k_Root);
    CheckQuoting();
    return 0;
}
