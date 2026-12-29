#include "package/AccessPolicy.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "platform/Files.hpp"

namespace
{

using namespace Agni::Project;
namespace Fs = std::filesystem;

void Check(bool cond, const std::string& msg)
{
    if (!cond)
    {
        std::fprintf(stderr, "AccessPolicyTests FAIL: %s\n", msg.c_str());
        std::exit(1);
    }
}

void TestMalformedPoliciesRejected()
{
    Check(!ParseAccessPolicy("version = 2\nmode = \"enforce\"\n", "agni-access.toml").has_value(),
          "version != 1 must fail");
    Check(!ParseAccessPolicy("version = 1\nmode = \"warn\"\n", "agni-access.toml").has_value(),
          "invalid mode must fail");
    Check(!ParseAccessPolicy("version = 1\nmode = \"enforce\"\nunknown_key = true\n", "agni-access.toml").has_value(),
          "unknown top-level key must fail");
    Check(!ParseAccessPolicy("version = 1\nmode = \"enforce\"\n[[grant]]\npackage = \"a\"\nscope = \"runtime\"\nallow "
                             "= [\"fake.cat\"]\n",
                             "agni-access.toml")
               .has_value(),
          "unknown access category must fail");
    Check(!ParseAccessPolicy("version = 1\nmode = \"enforce\"\n[[grant]]\npackage = \"a\"\nscope = \"runtime\"\nallow "
                             "= [\"fs.read\"]\ndeny = [\"fs.read\"]\n",
                             "agni-access.toml")
               .has_value(),
          "conflicting allow+deny on same grant must fail");
}

void TestDiamondViaPathAndHardDenyPrecedence()
{
    const Fs::path k_Tmp = Fs::temp_directory_path() / "agni-i07-unit-diamond";
    std::error_code ec;
    Fs::remove_all(k_Tmp, ec);
    Fs::create_directories(k_Tmp / "server" / "src", ec);
    Fs::create_directories(k_Tmp / "storage" / "src", ec);
    Fs::create_directories(k_Tmp / "auth" / "src", ec);
    Fs::create_directories(k_Tmp / "driver" / "src", ec);

    // Same-spelled local function `read_file` without importing std::fs MUST NOT trigger fs.read!
    Check(Agni::TryWriteWholeFile(
              k_Tmp / "server" / "src" / "main.agni",
              "module main;\nfn read_file(): i32 { return 1; }\npub fn main(): i32 { return read_file(); }\n")
              .has_value(),
          "write server/main.agni");
    Check(Agni::TryWriteWholeFile(k_Tmp / "storage" / "src" / "lib.agni",
                                  "module storage;\npub fn ok(): i32 { return 1; }\n")
              .has_value(),
          "write storage/lib.agni");
    Check(Agni::TryWriteWholeFile(k_Tmp / "auth" / "src" / "lib.agni", "module auth;\npub fn ok(): i32 { return 1; }\n")
              .has_value(),
          "write auth/lib.agni");
    Check(Agni::TryWriteWholeFile(k_Tmp / "driver" / "src" / "lib.agni",
                                  "module driver;\nimport std::net;\npub fn dial() { discard net::connect(); }\n")
              .has_value(),
          "write driver/lib.agni");

    // Diamond graph: server -> storage -> driver AND server -> auth -> driver.
    Graph g;
    g.m_Root = k_Tmp / "server";
    g.m_Entry = "server";
    g.m_Members = {"server", "storage", "auth", "driver"};

    const auto k_MkPkg = [&](const std::string& id, const std::map<std::string, std::string>& deps)
    {
        Package p;
        p.m_Id = id;
        p.m_Name = id;
        p.m_Version = "0.1.0";
        p.m_Root = k_Tmp / id;
        p.m_SourceRoot = k_Tmp / id / "src";
        p.m_Dependencies = deps;
        g.m_Packages.emplace(id, std::move(p));
    };
    k_MkPkg("server", {{"storage", "storage"}, {"auth", "auth"}});
    k_MkPkg("storage", {{"driver", "driver"}});
    k_MkPkg("auth", {{"driver", "driver"}});
    k_MkPkg("driver", {});

    // 1. Verify same-spelled user fn has NO direct fs.read; server inherits net.connect transitively!
    const auto k_BaseRep = AnalyzeGraphAccess(g, "windows-x64", "dev", nullptr);
    Check(k_BaseRep.m_Packages.at("server").m_DirectRuntime.empty(), "user fn read_file must not trigger fs.read");
    Check(k_BaseRep.m_Packages.at("server").m_TransitiveRuntime.contains("net.connect"),
          "server must transitively inherit net.connect from driver");

    // 2. Grant driver ONLY via ["storage", "driver"] -> path server -> auth -> driver MUST STILL VIOLATE!
    const std::string k_PolOnePath = R"(
version = 1
mode = "enforce"
default = "deny"
unknown = "deny"

[[grant]]
member = "server"
via = ["storage", "driver"]
package = "driver"
scope = "runtime"
allow = ["net.connect"]
)";
    const auto k_Pol1 = ParseAccessPolicy(k_PolOnePath, k_Tmp / "agni-access.toml");
    Check(k_Pol1.has_value(), "valid policy must parse");
    const auto k_Rep1 = AnalyzeGraphAccess(g, "windows-x64", "dev", &*k_Pol1);
    Check(k_Rep1.m_EnforcedFailure, "unapproved diamond path server->auth->driver must fail enforcement");
    Check(k_Rep1.m_Violations.size() == 1, "exactly 1 unapproved diamond path violation");
    Check(k_Rep1.m_Violations[0].m_Path == std::vector<std::string>({"server", "auth", "driver"}),
          "violation must pinpoint exact unapproved path server -> auth -> driver");

    // 3. Grant BOTH paths -> clean pass!
    const std::string k_PolBoth = k_PolOnePath + R"(
[[grant]]
member = "server"
via = ["auth", "driver"]
package = "driver"
scope = "runtime"
allow = ["net.connect"]
)";
    const auto k_Pol2 = ParseAccessPolicy(k_PolBoth, k_Tmp / "agni-access.toml");
    Check(k_Pol2.has_value(), "both-path policy must parse");
    const auto k_Rep2 = AnalyzeGraphAccess(g, "windows-x64", "dev", &*k_Pol2);
    Check(!k_Rep2.m_EnforcedFailure && k_Rep2.m_Violations.empty(), "granting both paths must pass");

    // 4. Hard workspace deny MUST override explicit grants!
    const std::string k_PolHardDeny = "version = 1\nmode = \"enforce\"\ndefault = \"allow\"\ndeny = [\"net.connect\"]\n"
                                      "[[grant]]\nvia = [\"storage\", \"driver\"]\npackage = \"driver\"\nscope = "
                                      "\"runtime\"\nallow = [\"net.connect\"]\n";
    const auto k_Pol3 = ParseAccessPolicy(k_PolHardDeny, k_Tmp / "agni-access.toml");
    Check(k_Pol3.has_value(), "hard deny policy must parse");
    const auto k_Rep3 = AnalyzeGraphAccess(g, "windows-x64", "dev", &*k_Pol3);
    Check(k_Rep3.m_EnforcedFailure && k_Rep3.m_Violations.size() == 2,
          "hard workspace deny must win over grants on all paths");

    // 5. Diff test: add fs.write to driver -> DiffAccessReportJson reports added runtime fs.write!
    const std::string k_PrevJson = FormatAccessReportJson(k_BaseRep);
    Check(Agni::TryWriteWholeFile(k_Tmp / "driver" / "src" / "lib.agni",
                                  "module driver;\nimport std::net;\nimport std::fs;\npub fn dial() { discard "
                                  "net::connect(); discard fs::write_file(\"a\", \"\".bytes()); }\n")
              .has_value(),
          "update driver/lib.agni");
    const auto k_NextRep = AnalyzeGraphAccess(g, "windows-x64", "dev", nullptr);
    const auto k_Diff = DiffAccessReportJson(k_PrevJson, k_NextRep);
    Check(k_Diff.has_value(), "DiffAccessReportJson must succeed");
    Check(k_Diff->m_AddedRuntime.at("driver").contains("fs.write"), "diff must detect new direct fs.write in driver");
    Check(k_Diff->m_AddedTransitive.at("server").contains("fs.write"),
          "diff must detect new transitive fs.write in server");

    Fs::remove_all(k_Tmp, ec);
}

} // namespace

auto main() -> int
{
    TestMalformedPoliciesRejected();
    TestDiamondViaPathAndHardDenyPrecedence();
    std::printf("AccessPolicyTests PASS\n");
    return 0;
}
