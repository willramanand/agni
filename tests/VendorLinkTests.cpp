// Vendored C link inputs + notices (history.md#vendored-c step 6 slice 1, D-C32):
// VendorLinkInputs / WriteThirdPartyNotices over a fake installed vendor root.
// Usage: crux-vendor-link-tests <work_dir>
#include "link/VendorNotices.hpp"
#include "platform/VendorCatalog.hpp"

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
int failures = 0;

void expect(const char* name, bool condition, const std::string& detail = {}) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", name);
    if (!condition) {
        ++failures;
        if (!detail.empty()) {
            std::printf("  %s\n", detail.c_str());
        }
    }
}

void write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

void lib(const fs::path& root, const std::string& name, const std::vector<std::string>& archives,
         const std::vector<std::string>& deps) {
    std::string listed, depends;
    for (const auto& archive : archives) {
        listed += archive + "\n";
        write(root / name / archive, "!<arch>\n");
    }
    for (const auto& dep : deps) {
        depends += dep + "\n";
    }
    write(root / name / "ARCHIVES", listed);
    write(root / name / "DEPS", depends);
    write(root / name / "NOTICE.txt", name + " license text\n");
}

std::string joined(const std::vector<std::string>& names) {
    std::string text;
    for (const auto& name : names) {
        text += (text.empty() ? "" : " ") + name;
    }
    return text;
}

std::string archive_names(const Agni::VendorLink& link) {
    std::vector<std::string> names;
    names.reserve(link.m_Archives.size());
    for (const auto& path : link.m_Archives) {
        names.push_back(path.filename().string());
    }
    return joined(names);
}
int run(int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const fs::path work = fs::absolute(argv[1]);
    fs::remove_all(work);
    const fs::path root = work / "lib" / "crux" / "vendor";
    lib(root, "aws-lc", {"aws-lc-ssl-5.12.0.a", "aws-lc-5.12.0.a"}, {});
    lib(root, "nghttp2", {"nghttp2-1.66.0.a"}, {});
    lib(root, "c-ares", {"c-ares-1.34.5.a"}, {});
    lib(root, "curl", {"curl-8.14.1.a"}, {"aws-lc", "nghttp2", "c-ares"});
    lib(root, "zlib-ng", {"zlib-ng-2.2.4.a"}, {});
    lib(root, "loop-a", {"loop-a-1.0.a"}, {"loop-b"});
    lib(root, "loop-b", {"loop-b-1.0.a"}, {"loop-a"});

    // Used -> each archive once, every lib before its deps.
    auto link = Agni::VendorLinkInputs({"curl"}, root);
    expect("curl closure", link.m_Error.empty() && joined(link.m_Libs) == "curl aws-lc nghttp2 c-ares",
           link.m_Error + joined(link.m_Libs));
    expect("curl archives ordered",
           archive_names(link) == "curl-8.14.1.a aws-lc-ssl-5.12.0.a aws-lc-5.12.0.a "
                                  "nghttp2-1.66.0.a c-ares-1.34.5.a",
           archive_names(link));
    link = Agni::VendorLinkInputs({"nghttp2", "curl", "zlib-ng", "curl", "nghttp2"}, root);
    // Order among independent libs is any valid one (deterministic for a given input); the rule
    // is each once + users before deps.
    expect("shared dep once, after its user",
           link.m_Error.empty() && joined(link.m_Libs) == "zlib-ng curl aws-lc c-ares nghttp2" &&
               link.m_Archives.size() == 6,
           link.m_Error + joined(link.m_Libs));
    // Unused -> nothing, and no file access at all (missing root is fine).
    link = Agni::VendorLinkInputs({}, work / "no-such-root");
    expect("unused -> no archives",
           link.m_Error.empty() && link.m_Libs.empty() && link.m_Archives.empty());
    link = Agni::VendorLinkInputs({"zlib-ng"}, root);
    expect("unrelated lib alone",
           joined(link.m_Libs) == "zlib-ng" && archive_names(link) == "zlib-ng-2.2.4.a");
    // Refusals.
    link = Agni::VendorLinkInputs({"openssl"}, root);
    expect("unknown lib refused", !link.m_Error.empty() && link.m_Archives.empty(), link.m_Error);
    link = Agni::VendorLinkInputs({"../curl"}, root);
    expect("path-like name refused", link.m_Error.find("invalid") != std::string::npos, link.m_Error);
    link = Agni::VendorLinkInputs({"loop-a"}, root);
    expect("dependency cycle refused", link.m_Error.find("cycle") != std::string::npos, link.m_Error);
    write(root / "broken" / "DEPS", "");
    write(root / "broken" / "ARCHIVES", "missing-1.0.a\n");
    link = Agni::VendorLinkInputs({"broken"}, root);
    expect("listed archive missing refused", link.m_Error.find("missing") != std::string::npos,
           link.m_Error);

    // Notices beside the output only when a vendored lib links.
    const fs::path out = work / "out" / "app.exe";
    fs::create_directories(out.parent_path());
    std::string error;
    const fs::path notices_file = out.parent_path() / "app.exe.THIRD_PARTY_NOTICES.txt";
    expect("notices named after the output (D-C34)",
           Agni::ThirdPartyNoticesPath(out) == notices_file);
    expect("no libs -> ok", Agni::WriteThirdPartyNotices(out, {}, root, error));
    expect("no libs -> no notices file", !fs::exists(notices_file));
    link = Agni::VendorLinkInputs({"curl"}, root);
    expect("notices written", Agni::WriteThirdPartyNotices(out, link.m_Libs, root, error), error);
    std::ostringstream text;
    {
        // Closed before remove_all: Windows refuses to delete an open file.
        std::ifstream in(notices_file, std::ios::binary);
        text << in.rdbuf();
    }
    const auto notices = text.str();
    expect("notices name app + every lib in order",
           notices.find("linked into app.exe") != std::string::npos &&
               notices.find("==== curl ====\ncurl license text") <
                   notices.find("==== aws-lc ====") &&
               notices.find("==== aws-lc ====") < notices.find("==== c-ares ====") &&
               notices.find("zlib-ng") == std::string::npos,
           notices);
    // A rebuild without vendored code retires our notices, never a file someone else wrote.
    expect("no libs again -> ok", Agni::WriteThirdPartyNotices(out, {}, root, error), error);
    expect("stale agni notices removed", !fs::exists(notices_file));
    write(notices_file, "my own notes\n");
    expect("foreign file -> ok", Agni::WriteThirdPartyNotices(out, {}, root, error), error);
    expect("foreign file kept", fs::exists(notices_file));
    // Depth bound has its own message (not "invalid name").
    for (int i = 0; i < 70; ++i) {
        write(root / ("deep" + std::to_string(i)) / "DEPS", "deep" + std::to_string(i + 1) + "\n");
    }
    link = Agni::VendorLinkInputs({"deep0"}, root);
    expect("depth limit refused", link.m_Error.find("deeper than 64") != std::string::npos,
           link.m_Error);
    expect("vendor root beside bin", Agni::VendorRootFor(fs::path("C:/t/bin/agni.exe")) ==
                                         fs::path("C:/t/lib/agni/vendor"));

    if (failures) {
        std::printf("vendor_link: %d failed\n", failures);
        return 1;
    }
    fs::remove_all(work);
    std::printf("vendor_link: ok\n");
    return 0;
}
} // namespace

// Filesystem setup throws on I/O errors: report and fail, never escape main.
int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "vendor_link: %s\n", error.what());
        return 1;
    }
}
