// Vendored C link inputs + notices (history.md#vendored-c step 6 slice 1, D-C32):
// VendorLinkInputs / WriteThirdPartyNotices over a fake installed vendor root.
// Usage: agni-vendor-link-tests <work_dir>
#include "link/VendorNotices.hpp"
#include "platform/VendorCatalog.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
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
    const auto k_NoticesValid = [](std::string_view notices, std::string_view appName,
                                   const std::vector<std::pair<std::string, std::string>>& sections,
                                   const std::vector<std::string>& forbidden) -> bool
    {
        if (notices.find("linked into " + std::string(appName)) == std::string_view::npos)
        {
            return false;
        }
        size_t previous = 0;
        bool hasPrevious = false;
        for (const auto& section : sections)
        {
            const std::string k_Header = "==== " + section.first + " ====\n";
            const size_t k_At = notices.find(k_Header);
            if (k_At == std::string_view::npos)
            {
                return false;
            }
            if (notices.find(k_Header, k_At + k_Header.size()) != std::string_view::npos)
            {
                return false;
            }
            if (notices.find(k_Header + section.second) != k_At)
            {
                return false;
            }
            if (hasPrevious && k_At <= previous)
            {
                return false;
            }
            previous = k_At;
            hasPrevious = true;
        }
        for (const auto& name : forbidden)
        {
            if (notices.find(name) != std::string_view::npos)
            {
                return false;
            }
        }
        return true;
    };
    const std::vector<std::pair<std::string, std::string>> k_ExpectedCurlNotices{
        {"curl", "curl license text\n"},
        {"aws-lc", "aws-lc license text\n"},
        {"nghttp2", "nghttp2 license text\n"},
        {"c-ares", "c-ares license text\n"},
    };
    const std::vector<std::string> k_ForbiddenCurlNotices{"zlib-ng"};
    const auto k_Notices = text.str();
    Expect("notices name app + every lib once in order",
           k_NoticesValid(k_Notices, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices), k_Notices);
    // Negative controls: omitting any single section (including the last) or reversing order must fail.
    for (size_t drop = 0; drop < k_ExpectedCurlNotices.size(); ++drop)
    {
        std::string omitted = "Third-party software linked into app.exe.\n";
        for (size_t i = 0; i < k_ExpectedCurlNotices.size(); ++i)
        {
            if (i != drop)
            {
                omitted += "\n==== " + k_ExpectedCurlNotices[i].first + " ====\n" + k_ExpectedCurlNotices[i].second;
            }
        }
        Expect("notices negative control: missing section fails",
               !k_NoticesValid(omitted, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices),
               k_ExpectedCurlNotices[drop].first);
    }
    std::string reversed = "Third-party software linked into app.exe.\n";
    for (const size_t k_Idx : {size_t{1}, size_t{0}, size_t{2}, size_t{3}})
    {
        reversed += "\n==== " + k_ExpectedCurlNotices[k_Idx].first + " ====\n" + k_ExpectedCurlNotices[k_Idx].second;
    }
    Expect("notices negative control: reversed order fails",
           !k_NoticesValid(reversed, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices));
    const std::string k_Duplicated = k_Notices + "\n==== c-ares ====\nc-ares license text\n";
    Expect("notices negative control: duplicate section fails",
           !k_NoticesValid(k_Duplicated, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices));
    const std::string k_WithForbidden = k_Notices + "\n==== zlib-ng ====\nzlib-ng license text\n";
    Expect("notices negative control: forbidden lib fails",
           !k_NoticesValid(k_WithForbidden, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices));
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
