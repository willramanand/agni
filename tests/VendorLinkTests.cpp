// Vendored C link inputs + notices (history.md#vendored-c step 6 slice 1, D-C32):
// VendorLinkInputs / WriteThirdPartyNotices over a fake installed vendor root.
// Usage: crux-vendor-link-tests <work_dir>
#include "link/VendorNotices.hpp"
#include "platform/VendorCatalog.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

namespace Fs = std::filesystem;

namespace
{
auto Failures() -> int&
{
    static int count = 0;
    return count;
}

void Expect(const char* name, bool condition, const std::string& detail = {})
{
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", name);
    if (!condition)
    {
        ++Failures();
        if (!detail.empty())
        {
            std::printf("  %s\n", detail.c_str());
        }
    }
}

void Write(const Fs::path& path, const std::string& text)
{
    std::error_code ec;
    Fs::create_directories(path.parent_path(), ec);
    Expect("create parent directory", !ec, ec.message());
    std::ofstream(path, std::ios::binary) << text;
}

void Lib(const Fs::path& root, const std::string& name, const std::vector<std::string>& archives,
         const std::vector<std::string>& deps)
{
    std::string listed;
    std::string depends;
    for (const auto& archive : archives)
    {
        listed += archive + "\n";
        Write(root / name / archive, "!<arch>\n");
    }
    for (const auto& dep : deps)
    {
        depends += dep + "\n";
    }
    Write(root / name / "ARCHIVES", listed);
    Write(root / name / "DEPS", depends);
    Write(root / name / "NOTICE.txt", name + " license text\n");
}

auto Joined(const std::vector<std::string>& names) -> std::string
{
    std::string text;
    for (const auto& name : names)
    {
        text += (text.empty() ? "" : " ") + name;
    }
    return text;
}

auto ArchiveNames(const Agni::VendorLink& link) -> std::string
{
    std::vector<std::string> names;
    names.reserve(link.m_Archives.size());
    for (const auto& path : link.m_Archives)
    {
        names.push_back(path.filename().string());
    }
    return Joined(names);
}
auto Run(int argc, const char* const* argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    std::error_code ec;
    const Fs::path k_Work = Fs::absolute(argv[1], ec);
    if (ec)
    {
        std::fprintf(stderr, "vendor_link: %s\n", ec.message().c_str());
        return 1;
    }
    Fs::remove_all(k_Work, ec);
    if (ec)
    {
        std::fprintf(stderr, "vendor_link: %s\n", ec.message().c_str());
        return 1;
    }
    const Fs::path k_Root = k_Work / "lib" / "crux" / "vendor";
    Lib(k_Root, "aws-lc", {"aws-lc-ssl-5.12.0.a", "aws-lc-5.12.0.a"}, {});
    Lib(k_Root, "nghttp2", {"nghttp2-1.66.0.a"}, {});
    Lib(k_Root, "c-ares", {"c-ares-1.34.5.a"}, {});
    Lib(k_Root, "curl", {"curl-8.14.1.a"}, {"aws-lc", "nghttp2", "c-ares"});
    Lib(k_Root, "zlib-ng", {"zlib-ng-2.2.4.a"}, {});
    Lib(k_Root, "loop-a", {"loop-a-1.0.a"}, {"loop-b"});
    Lib(k_Root, "loop-b", {"loop-b-1.0.a"}, {"loop-a"});

    // Used -> each archive once, every lib before its deps.
    auto link = Agni::VendorLinkInputs({"curl"}, k_Root);
    Expect("curl closure", link.m_Error.empty() && Joined(link.m_Libs) == "curl aws-lc nghttp2 c-ares",
           link.m_Error + Joined(link.m_Libs));
    Expect("curl archives ordered",
           ArchiveNames(link) == "curl-8.14.1.a aws-lc-ssl-5.12.0.a aws-lc-5.12.0.a "
                                 "nghttp2-1.66.0.a c-ares-1.34.5.a",
           ArchiveNames(link));
    link = Agni::VendorLinkInputs({"nghttp2", "curl", "zlib-ng", "curl", "nghttp2"}, k_Root);
    // Order among independent libs is any valid one (deterministic for a given input); the rule
    // is each once + users before deps.
    Expect("shared dep once, after its user",
           link.m_Error.empty() && Joined(link.m_Libs) == "zlib-ng curl aws-lc c-ares nghttp2" &&
               link.m_Archives.size() == 6,
           link.m_Error + Joined(link.m_Libs));
    // Unused -> nothing, and no file access at all (missing root is fine).
    link = Agni::VendorLinkInputs({}, k_Work / "no-such-root");
    Expect("unused -> no archives", link.m_Error.empty() && link.m_Libs.empty() && link.m_Archives.empty());
    link = Agni::VendorLinkInputs({"zlib-ng"}, k_Root);
    Expect("unrelated lib alone", Joined(link.m_Libs) == "zlib-ng" && ArchiveNames(link) == "zlib-ng-2.2.4.a");
    // Refusals.
    link = Agni::VendorLinkInputs({"openssl"}, k_Root);
    Expect("unknown lib refused", !link.m_Error.empty() && link.m_Archives.empty(), link.m_Error);
    link = Agni::VendorLinkInputs({"../curl"}, k_Root);
    Expect("path-like name refused", link.m_Error.find("invalid") != std::string::npos, link.m_Error);
    link = Agni::VendorLinkInputs({"loop-a"}, k_Root);
    Expect("dependency cycle refused", link.m_Error.find("cycle") != std::string::npos, link.m_Error);
    Write(k_Root / "broken" / "DEPS", "");
    Write(k_Root / "broken" / "ARCHIVES", "missing-1.0.a\n");
    link = Agni::VendorLinkInputs({"broken"}, k_Root);
    Expect("listed archive missing refused", link.m_Error.find("missing") != std::string::npos, link.m_Error);

    // Notices beside the output only when a vendored lib links.
    const Fs::path k_Out = k_Work / "out" / "app.exe";
    Fs::create_directories(k_Out.parent_path(), ec);
    Expect("create output directory", !ec, ec.message());
    std::string error;
    const Fs::path k_NoticesFile = k_Out.parent_path() / "app.exe.THIRD_PARTY_NOTICES.txt";
    Expect("notices named after the output (D-C34)", Agni::ThirdPartyNoticesPath(k_Out) == k_NoticesFile);
    Expect("no libs -> ok", Agni::WriteThirdPartyNotices(k_Out, {}, k_Root, error));
    const bool k_HasInitialNotices = Fs::exists(k_NoticesFile, ec);
    Expect("no libs -> no notices file", !ec && !k_HasInitialNotices, ec.message());
    link = Agni::VendorLinkInputs({"curl"}, k_Root);
    Expect("notices written", Agni::WriteThirdPartyNotices(k_Out, link.m_Libs, k_Root, error), error);
    std::ostringstream text;
    {
        // Closed before remove_all: Windows refuses to delete an open file.
        const std::ifstream k_In(k_NoticesFile, std::ios::binary);
        text << k_In.rdbuf();
    }
    const auto k_Notices = text.str();
    Expect("notices name app + every lib in order",
           k_Notices.find("linked into app.exe") != std::string::npos &&
               k_Notices.find("==== curl ====\ncurl license text") < k_Notices.find("==== aws-lc ====") &&
               k_Notices.find("==== aws-lc ====") < k_Notices.find("==== c-ares ====") &&
               k_Notices.find("zlib-ng") == std::string::npos,
           k_Notices);
    // A rebuild without vendored code retires our notices, never a file someone else wrote.
    Expect("no libs again -> ok", Agni::WriteThirdPartyNotices(k_Out, {}, k_Root, error), error);
    const bool k_HasStaleNotices = Fs::exists(k_NoticesFile, ec);
    Expect("stale agni notices removed", !ec && !k_HasStaleNotices, ec.message());
    Write(k_NoticesFile, "my own notes\n");
    Expect("foreign file -> ok", Agni::WriteThirdPartyNotices(k_Out, {}, k_Root, error), error);
    const bool k_HasForeignNotices = Fs::exists(k_NoticesFile, ec);
    Expect("foreign file kept", !ec && k_HasForeignNotices, ec.message());
    // Depth bound has its own message (not "invalid name").
    for (int i = 0; i < 70; ++i)
    {
        Write(k_Root / ("deep" + std::to_string(i)) / "DEPS", "deep" + std::to_string(i + 1) + "\n");
    }
    link = Agni::VendorLinkInputs({"deep0"}, k_Root);
    Expect("depth limit refused", link.m_Error.find("deeper than 64") != std::string::npos, link.m_Error);
    Expect("vendor root beside bin",
           Agni::VendorRootFor(Fs::path("C:/t/bin/agni.exe")) == Fs::path("C:/t/lib/agni/vendor"));

    if (Failures() != 0)
    {
        std::printf("vendor_link: %d failed\n", Failures());
        return 1;
    }
    Fs::remove_all(k_Work, ec);
    if (ec)
    {
        std::fprintf(stderr, "vendor_link: %s\n", ec.message().c_str());
        return 1;
    }
    std::printf("vendor_link: ok\n");
    return 0;
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    return Run(argc, argv);
}
