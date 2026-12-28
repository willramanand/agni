#include "package/AccessPolicy.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "platform/Files.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project
{

namespace Fs = std::filesystem;

namespace
{

constexpr std::array<std::string_view, 15> k_ValidCategories{
    "fs.read",     "fs.write",  "net.connect", "net.listen",      "process.spawn",
    "env.read",    "env.write", "clock",       "random.os",       "stdio",
    "native.link", "ffi.call",  "dylib.load",  "unsafe.boundary", "unknown"};

auto Trim(std::string_view sv) -> std::string_view
{
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
    {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
    {
        sv.remove_suffix(1);
    }
    return sv;
}

auto StripLineComment(std::string_view line) -> std::string_view
{
    bool inStr = false;
    bool esc = false;
    for (size_t i = 0; i < line.size(); ++i)
    {
        const char k_C = line[i];
        if (inStr)
        {
            if (esc)
            {
                esc = false;
            }
            else if (k_C == '\\')
            {
                esc = true;
            }
            else if (k_C == '"')
            {
                inStr = false;
            }
            continue;
        }
        if (k_C == '"')
        {
            inStr = true;
            continue;
        }
        if (k_C == '/' && i + 1 < line.size() && line[i + 1] == '/')
        {
            return line.substr(0, i);
        }
    }
    return line;
}

auto ContainsIdentifierToken(std::string_view text, std::string_view token) -> bool
{
    if (token.empty())
    {
        return false;
    }
    size_t pos = 0;
    while ((pos = text.find(token, pos)) != std::string_view::npos)
    {
        const bool k_LeftOk = pos == 0 || (!std::isalnum(static_cast<unsigned char>(text[pos - 1])) && text[pos - 1] != '_');
        const size_t k_End = pos + token.size();
        const bool k_RightOk =
            k_End == text.size() || (!std::isalnum(static_cast<unsigned char>(text[k_End])) && text[k_End] != '_');
        if (k_LeftOk && k_RightOk)
        {
            return true;
        }
        pos += 1;
    }
    return false;
}

struct ImportBinding
{
    std::string m_CanonicalModule; // e.g. "std::fs"
    std::string m_Alias;           // e.g. "fs" or "f"
    std::string m_DirectItem;      // if importing a specific item e.g. "read_file"
};

auto ParseStdImport(std::string_view line) -> std::optional<ImportBinding>
{
    std::string_view s = Trim(line);
    if (s.starts_with("pub "))
    {
        s = Trim(s.substr(4));
    }
    if (!s.starts_with("import "))
    {
        return std::nullopt;
    }
    s = Trim(s.substr(7));
    if (!s.starts_with("std::"))
    {
        return std::nullopt;
    }
    size_t pathEnd = 0;
    while (pathEnd < s.size() &&
           (std::isalnum(static_cast<unsigned char>(s[pathEnd])) || s[pathEnd] == '_' || s[pathEnd] == ':'))
    {
        ++pathEnd;
    }
    if (pathEnd == 0)
    {
        return std::nullopt;
    }
    const std::string k_Full(s.substr(0, pathEnd));
    std::string alias;
    std::string_view rest = Trim(s.substr(pathEnd));
    if (rest.starts_with("as "))
    {
        rest = Trim(rest.substr(3));
        size_t aEnd = 0;
        while (aEnd < rest.size() && (std::isalnum(static_cast<unsigned char>(rest[aEnd])) || rest[aEnd] == '_'))
        {
            ++aEnd;
        }
        alias = std::string(rest.substr(0, aEnd));
    }
    const size_t k_LastSep = k_Full.rfind("::");
    const std::string k_Tail = k_LastSep == std::string::npos ? k_Full : k_Full.substr(k_LastSep + 2);
    if (alias.empty())
    {
        alias = k_Tail;
    }
    ImportBinding out;
    out.m_CanonicalModule = k_Full;
    out.m_Alias = alias;
    if (!k_Tail.empty() && std::isupper(static_cast<unsigned char>(k_Tail[0])))
    {
        out.m_DirectItem = k_Tail;
    }
    return out;
}

void ScanSourceFileForAccesses(const Fs::path& filePath, const std::string& relPath, const std::string& scope,
                               std::vector<AccessFact>& outFacts, std::string& hashAcc)
{
    const auto k_TextOpt = TryReadWholeFile(filePath);
    if (!k_TextOpt)
    {
        outFacts.push_back({"unknown", scope, "unreadable_source", relPath, 0});
        return;
    }
    hashAcc += relPath + "=" + HashHex(*k_TextOpt) + "\n";

    std::vector<ImportBinding> imports;
    std::vector<std::string> lines;
    {
        std::istringstream iss(*k_TextOpt);
        for (std::string line; std::getline(iss, line);)
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            lines.push_back(std::move(line));
        }
    }

    // Pass 1: collect resolved stdlib imports in this file.
    for (const auto& rawLine : lines)
    {
        const std::string_view k_Line = StripLineComment(rawLine);
        if (auto imp = ParseStdImport(k_Line))
        {
            imports.push_back(std::move(*imp));
        }
    }

    auto recordFact = [&](std::string cat, std::string sym, size_t lineNo)
    {
        AccessFact f{std::move(cat), scope, std::move(sym), relPath, lineNo};
        if (std::ranges::find(outFacts, f) == outFacts.end())
        {
            outFacts.push_back(std::move(f));
        }
    };

    const auto k_MatchesCallPrefix = [](std::string_view line, const std::string& alias,
                                        std::string_view member) -> bool
    {
        const std::string k_Pat = alias + "::" + std::string(member);
        return line.find(k_Pat) != std::string_view::npos;
    };

    // Pass 2: match canonical imported stdlib calls + language-level FFI/unsafe boundaries.
    for (size_t idx = 0; idx < lines.size(); ++idx)
    {
        const size_t k_LineNo = idx + 1;
        const std::string_view k_Line = StripLineComment(lines[idx]);
        if (Trim(k_Line).empty())
        {
            continue;
        }
        if (k_Line.find("extern C") != std::string_view::npos ||
            k_Line.find("extern \"C\"") != std::string_view::npos)
        {
            recordFact("ffi.call", "extern_c", k_LineNo);
        }
        if (ContainsIdentifierToken(k_Line, "unsafe"))
        {
            recordFact("unsafe.boundary", "unsafe", k_LineNo);
        }

        for (const auto& imp : imports)
        {
            const std::string_view k_Mod = imp.m_CanonicalModule;
            const std::string& al = imp.m_Alias;

            // Filesystem read / write (canonical std::fs)
            if (k_Mod == "std::fs" || k_Mod.starts_with("std::fs::"))
            {
                for (const std::string_view k_ReadOp :
                     {"read_file", "read_bytes", "read_to_string", "read_dir", "open", "metadata", "exists",
                      "canonical", "symlink_metadata"})
                {
                    if (k_MatchesCallPrefix(k_Line, al, k_ReadOp) || k_Mod == "std::fs::" + std::string(k_ReadOp))
                    {
                        recordFact("fs.read", "std::fs::" + std::string(k_ReadOp), k_LineNo);
                    }
                }
                for (const std::string_view k_WriteOp :
                     {"write_file", "write_atomic", "create", "remove_file", "create_dir", "create_dir_all",
                      "remove_dir", "rename", "TempFile", "TempDir"})
                {
                    if (k_MatchesCallPrefix(k_Line, al, k_WriteOp) || k_Mod == "std::fs::" + std::string(k_WriteOp))
                    {
                        recordFact("fs.write", "std::fs::" + std::string(k_WriteOp), k_LineNo);
                    }
                }
            }
            // Networking (canonical std::net)
            if (k_Mod == "std::net" || k_Mod.starts_with("std::net::"))
            {
                for (const std::string_view k_ConnOp : {"connect", "TcpStream", "UdpSocket", "resolve", "dns"})
                {
                    if (k_MatchesCallPrefix(k_Line, al, k_ConnOp) || ContainsIdentifierToken(k_Line, k_ConnOp))
                    {
                        recordFact("net.connect", "std::net::" + std::string(k_ConnOp), k_LineNo);
                    }
                }
                for (const std::string_view k_ListOp : {"listen", "bind", "TcpListener"})
                {
                    if (k_MatchesCallPrefix(k_Line, al, k_ListOp) || ContainsIdentifierToken(k_Line, k_ListOp))
                    {
                        recordFact("net.listen", "std::net::" + std::string(k_ListOp), k_LineNo);
                    }
                }
            }
            // Process spawn (canonical std::process)
            if (k_Mod == "std::process" || k_Mod.starts_with("std::process::"))
            {
                for (const std::string_view k_ProcOp : {"Command", "spawn", "run", "exec", "output"})
                {
                    if (k_MatchesCallPrefix(k_Line, al, k_ProcOp) || ContainsIdentifierToken(k_Line, k_ProcOp))
                    {
                        recordFact("process.spawn", "std::process::" + std::string(k_ProcOp), k_LineNo);
                    }
                }
            }
            // Environment read / write (canonical std::env)
            if (k_Mod == "std::env" || k_Mod.starts_with("std::env::"))
            {
                for (const std::string_view k_EnvRead : {"var_str", "var_os", "args", "vars", "current_dir"})
                {
                    if (k_MatchesCallPrefix(k_Line, al, k_EnvRead) || k_Mod == "std::env::" + std::string(k_EnvRead))
                    {
                        recordFact("env.read", "std::env::" + std::string(k_EnvRead), k_LineNo);
                    }
                }
                for (const std::string_view k_EnvWrite : {"set_var", "remove_var"})
                {
                    if (k_MatchesCallPrefix(k_Line, al, k_EnvWrite))
                    {
                        recordFact("env.write", "std::env::" + std::string(k_EnvWrite), k_LineNo);
                    }
                }
            }
            // Host clock (std::time::system / std::time::instant; ManualClock is pure!)
            if (k_Mod == "std::time::system" || k_Mod == "std::time::instant" || k_Mod == "std::time")
            {
                for (const std::string_view k_Clk : {"now", "SystemClock", "MonotonicClock"})
                {
                    if (k_MatchesCallPrefix(k_Line, al, k_Clk) || ContainsIdentifierToken(k_Line, k_Clk))
                    {
                        recordFact("clock", "std::time::" + std::string(k_Clk), k_LineNo);
                    }
                }
            }
            // OS entropy (std::random::os; SplitMix64 is pure!)
            if (k_Mod == "std::random::os" || k_Mod.starts_with("std::random::os::"))
            {
                recordFact("random.os", "std::random::os", k_LineNo);
            }
            // Stdio (std::io::stdio / std::io)
            if (k_Mod == "std::io::stdio" || k_Mod == "std::io")
            {
                for (const std::string_view k_StdioOp : {"print", "println", "eprint", "eprintln", "stdin", "stdout"})
                {
                    if (k_MatchesCallPrefix(k_Line, al, k_StdioOp))
                    {
                        recordFact("stdio", "std::io::stdio::" + std::string(k_StdioOp), k_LineNo);
                    }
                }
            }
            // Dynamic library loading (std::dylib -> dylib.load + unknown!)
            if (k_Mod == "std::dylib" || k_Mod.starts_with("std::dylib::"))
            {
                recordFact("dylib.load", "std::dylib", k_LineNo);
                recordFact("unknown", "std::dylib::opaque_code", k_LineNo);
            }
        }
    }
}

auto SourceKindOf(const Package& pkg, const Graph& graph) -> std::string
{
    if (!pkg.m_Registry.empty())
    {
        return "registry";
    }
    if (!pkg.m_Git.empty())
    {
        return "git";
    }
    if (pkg.m_Id == graph.m_Entry ||
        std::ranges::find(graph.m_Members, pkg.m_Id) != graph.m_Members.end())
    {
        return "workspace";
    }
    return "path";
}

auto CollectPackageSummary(const Package& pkg, const Graph& graph) -> PackageAccessSummary
{
    PackageAccessSummary sum;
    sum.m_PackageId = pkg.m_Id;
    sum.m_PackageName = pkg.m_Name;
    sum.m_Version = pkg.m_Version;
    sum.m_SourceKind = SourceKindOf(pkg, graph);

    std::string hashAcc = pkg.m_Id + "@" + pkg.m_Version + "\n";

    // Native link inputs in manifest (even without visible Agni FFI calls -> native.link + unknown).
    if (!pkg.m_Libraries.empty() || !pkg.m_CSources.empty() || !pkg.m_CImports.empty() || pkg.m_CInterop.m_Present)
    {
        sum.m_DirectFacts.push_back({"native.link", "runtime", "manifest.native_inputs", "agni.toml", 1});
        sum.m_DirectFacts.push_back({"unknown", "runtime", "manifest.opaque_native", "agni.toml", 1});
        hashAcc += "native=1\n";
    }

    const auto k_WalkDir = [&](const Fs::path& dir, const std::string& scope)
    {
        std::error_code ec;
        if (dir.empty() || !Fs::exists(dir, ec))
        {
            return;
        }
        std::vector<Fs::path> files;
        for (Fs::recursive_directory_iterator it(dir, Fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            if (it->is_regular_file(ec) && it->path().extension() == ".agni")
            {
                files.push_back(it->path());
            }
        }
        std::ranges::sort(files);
        for (const auto& f : files)
        {
            std::error_code relEc;
            const Fs::path k_Rel = Fs::relative(f, pkg.m_Root, relEc);
            const std::string k_RelStr = (relEc || k_Rel.empty() ? f : k_Rel).generic_string();
            ScanSourceFileForAccesses(f, k_RelStr, scope, sum.m_DirectFacts, hashAcc);
        }
    };

    k_WalkDir(pkg.m_SourceRoot.empty() ? (pkg.m_Root / "src") : pkg.m_SourceRoot, "runtime");
    k_WalkDir(pkg.m_Root / "tests", "test");

    sum.m_ImplementationDigest = HashHex(hashAcc);
    for (const auto& fact : sum.m_DirectFacts)
    {
        if (fact.m_Scope == "runtime")
        {
            sum.m_DirectRuntime.insert(fact.m_Category);
        }
        else
        {
            sum.m_DirectTest.insert(fact.m_Category);
        }
    }
    return sum;
}

auto ParseCategoryArray(const toml::node& node, std::string_view fieldName, std::set<std::string>& out)
    -> std::expected<void, Error>
{
    const auto* arr = node.as_array();
    if (arr == nullptr)
    {
        return std::unexpected(Error("PKG0950", "agni-access.toml: `" + std::string(fieldName) + "` must be an array of strings"));
    }
    for (const auto& elem : *arr)
    {
        const auto* str = elem.as_string();
        if (str == nullptr)
        {
            return std::unexpected(Error("PKG0950", "agni-access.toml: `" + std::string(fieldName) + "` entries must be strings"));
        }
        const std::string& val = str->get();
        if (!IsValidAccessCategory(val))
        {
            return std::unexpected(Error("PKG0950", "agni-access.toml: unknown access category `" + val + "`"));
        }
        out.insert(val);
    }
    return {};
}

// Finite prefix automaton state: for each grant g, tracks whether the current path from
// root matches g.m_Via[0..depth]. Merging identical (packageId, viaPrefixSignature) states
// prevents exponential path explosion on large diamond graphs while distinguishing path A vs path B!
auto GrantMatchesPathAndScope(const AccessGrant& grant, const std::string& rootName, const std::string& pkgName,
                              const std::string& sourceKind, const std::vector<std::string>& depChainNames,
                              const std::string& scope) -> bool
{
    if (!grant.m_Member.empty() && grant.m_Member != rootName)
    {
        return false;
    }
    if (grant.m_Package != pkgName)
    {
        return false;
    }
    if (!grant.m_Source.empty() && grant.m_Source != sourceKind)
    {
        return false;
    }
    if (grant.m_Scope != "all" && grant.m_Scope != scope)
    {
        return false;
    }
    // `via` specifies the exact dependency path after the root member.
    // Root package itself has empty depChainNames -> matches empty `via`.
    return grant.m_Via == depChainNames;
}

} // namespace

auto IsValidAccessCategory(std::string_view category) -> bool
{
    return std::ranges::find(k_ValidCategories, category) != k_ValidCategories.end();
}

auto ParseAccessPolicy(std::string_view tomlText, const Fs::path& sourcePath)
    -> std::expected<AccessPolicyConfig, Error>
{
    const toml::parse_result k_Parsed = toml::parse(tomlText, sourcePath.string());
    if (!k_Parsed)
    {
        return std::unexpected(Error("PKG0950", "invalid agni-access.toml: " + std::string(k_Parsed.error().description())));
    }
    const toml::table& tbl = k_Parsed.table();

    // Reject unknown top-level keys strictly.
    static const std::set<std::string_view> k_AllowedTop{"version", "mode", "default", "unknown", "deny", "grant"};
    for (const auto& [k_Key, k_Val] : tbl)
    {
        (void)k_Val;
        if (!k_AllowedTop.contains(k_Key.str()))
        {
            return std::unexpected(
                Error("PKG0950", "agni-access.toml: unknown top-level key `" + std::string(k_Key.str()) + "`"));
        }
    }

    AccessPolicyConfig cfg;
    cfg.m_SourcePath = sourcePath;

    const auto* verNode = tbl.get("version");
    if (verNode == nullptr || !verNode->is_integer() || verNode->as_integer()->get() != 1)
    {
        return std::unexpected(Error("PKG0950", "agni-access.toml: `version = 1` is required"));
    }
    cfg.m_Version = 1;

    const auto* modeNode = tbl.get("mode");
    if (modeNode == nullptr || !modeNode->is_string())
    {
        return std::unexpected(Error("PKG0950", "agni-access.toml: `mode` must be \"report\" or \"enforce\""));
    }
    const std::string& modeStr = modeNode->as_string()->get();
    if (modeStr == "report")
    {
        cfg.m_Mode = AccessPolicyMode::Report;
    }
    else if (modeStr == "enforce")
    {
        cfg.m_Mode = AccessPolicyMode::Enforce;
    }
    else
    {
        return std::unexpected(Error("PKG0950", "agni-access.toml: invalid mode `" + modeStr + "`"));
    }

    if (const auto* defNode = tbl.get("default"))
    {
        if (!defNode->is_string())
        {
            return std::unexpected(Error("PKG0950", "agni-access.toml: `default` must be \"deny\" or \"allow\""));
        }
        const std::string& v = defNode->as_string()->get();
        if (v == "deny")
        {
            cfg.m_Default = AccessDefaultDecision::Deny;
        }
        else if (v == "allow")
        {
            cfg.m_Default = AccessDefaultDecision::Allow;
        }
        else
        {
            return std::unexpected(Error("PKG0950", "agni-access.toml: invalid default `" + v + "`"));
        }
    }

    if (const auto* unkNode = tbl.get("unknown"))
    {
        if (!unkNode->is_string())
        {
            return std::unexpected(Error("PKG0950", "agni-access.toml: `unknown` must be \"deny\" or \"allow\""));
        }
        const std::string& v = unkNode->as_string()->get();
        if (v == "deny")
        {
            cfg.m_Unknown = AccessDefaultDecision::Deny;
        }
        else if (v == "allow")
        {
            cfg.m_Unknown = AccessDefaultDecision::Allow;
        }
        else
        {
            return std::unexpected(Error("PKG0950", "agni-access.toml: invalid unknown policy `" + v + "`"));
        }
    }

    if (const auto* denyNode = tbl.get("deny"))
    {
        if (auto ok = ParseCategoryArray(*denyNode, "deny", cfg.m_WorkspaceDeny); !ok)
        {
            return std::unexpected(ok.error());
        }
    }

    if (const auto* grantNode = tbl.get("grant"))
    {
        const auto* arr = grantNode->as_array();
        if (arr == nullptr)
        {
            return std::unexpected(Error("PKG0950", "agni-access.toml: `[[grant]]` must be an array of tables"));
        }
        static const std::set<std::string_view> k_AllowedGrant{"member", "via", "package", "source", "scope", "allow",
                                                               "deny"};
        for (const auto& item : *arr)
        {
            const auto* gTbl = item.as_table();
            if (gTbl == nullptr)
            {
                return std::unexpected(Error("PKG0950", "agni-access.toml: each `[[grant]]` entry must be a table"));
            }
            for (const auto& [k_Key, k_Val] : *gTbl)
            {
                (void)k_Val;
                if (!k_AllowedGrant.contains(k_Key.str()))
                {
                    return std::unexpected(Error("PKG0950", "agni-access.toml: unknown grant key `" +
                                                                std::string(k_Key.str()) + "`"));
                }
            }
            AccessGrant g;
            if (const auto* m = gTbl->get("member"))
            {
                if (!m->is_string())
                {
                    return std::unexpected(Error("PKG0950", "agni-access.toml: `grant.member` must be a string"));
                }
                g.m_Member = m->as_string()->get();
            }
            const auto* p = gTbl->get("package");
            if (p == nullptr || !p->is_string() || p->as_string()->get().empty())
            {
                return std::unexpected(Error("PKG0950", "agni-access.toml: `grant.package` is required"));
            }
            g.m_Package = p->as_string()->get();

            if (const auto* src = gTbl->get("source"))
            {
                if (!src->is_string())
                {
                    return std::unexpected(Error("PKG0950", "agni-access.toml: `grant.source` must be a string"));
                }
                const std::string& sv = src->as_string()->get();
                if (sv != "workspace" && sv != "path" && sv != "git" && sv != "registry")
                {
                    return std::unexpected(Error("PKG0950", "agni-access.toml: invalid grant.source `" + sv + "`"));
                }
                g.m_Source = sv;
            }

            const auto* sc = gTbl->get("scope");
            if (sc == nullptr || !sc->is_string())
            {
                return std::unexpected(
                    Error("PKG0950", "agni-access.toml: `grant.scope` must be \"runtime\", \"test\", or \"all\""));
            }
            g.m_Scope = sc->as_string()->get();
            if (g.m_Scope != "runtime" && g.m_Scope != "test" && g.m_Scope != "all")
            {
                return std::unexpected(Error("PKG0950", "agni-access.toml: invalid grant.scope `" + g.m_Scope + "`"));
            }

            if (const auto* via = gTbl->get("via"))
            {
                const auto* vArr = via->as_array();
                if (vArr == nullptr)
                {
                    return std::unexpected(
                        Error("PKG0950", "agni-access.toml: `grant.via` must be an array of strings"));
                }
                for (const auto& ve : *vArr)
                {
                    if (!ve.is_string() || ve.as_string()->get().empty())
                    {
                        return std::unexpected(
                            Error("PKG0950", "agni-access.toml: `grant.via` entries must be non-empty strings"));
                    }
                    g.m_Via.push_back(ve.as_string()->get());
                }
            }
            if (const auto* al = gTbl->get("allow"))
            {
                if (auto ok = ParseCategoryArray(*al, "grant.allow", g.m_Allow); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            if (const auto* dn = gTbl->get("deny"))
            {
                if (auto ok = ParseCategoryArray(*dn, "grant.deny", g.m_Deny); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            // Reject conflicting allow + deny on the same grant entry!
            for (const auto& cat : g.m_Allow)
            {
                if (g.m_Deny.contains(cat))
                {
                    return std::unexpected(
                        Error("PKG0950", "agni-access.toml: conflicting allow and deny for `" + cat + "` in grant"));
                }
            }
            cfg.m_Grants.push_back(std::move(g));
        }
    }
    return cfg;
}

auto LoadAccessPolicyIfPresent(const Fs::path& workspaceRoot) -> std::expected<std::optional<AccessPolicyConfig>, Error>
{
    const Fs::path k_PolicyPath = workspaceRoot / "agni-access.toml";
    std::error_code ec;
    if (!Fs::exists(k_PolicyPath, ec))
    {
        return std::nullopt;
    }
    const auto k_Read = ReadBounded(k_PolicyPath, 1024U * 1024U);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::unexpected(Error("PKG0950", "cannot read agni-access.toml"));
    }
    auto parsed = ParseAccessPolicy(k_Read.m_Text, k_PolicyPath);
    if (!parsed)
    {
        return std::unexpected(parsed.error());
    }
    return std::optional<AccessPolicyConfig>(std::move(*parsed));
}

auto AnalyzeGraphAccess(const Graph& graph, const std::string& targetName, const std::string& profileName,
                        const AccessPolicyConfig* policy) -> AccessReport
{
    AccessReport report;
    report.m_SchemaVersion = 1;
    report.m_EntryPackage = graph.m_Entry;
    report.m_Target = targetName;
    report.m_Profile = profileName;

    // 1. Collect direct accesses for every active package in the resolved graph.
    for (const auto& [k_Id, k_Pkg] : graph.m_Packages)
    {
        report.m_Packages.emplace(k_Id, CollectPackageSummary(k_Pkg, graph));
    }

    // 2. Fixed-point transitive propagation (cycle-safe; converges in <= |V| rounds)
    //    maintaining deterministic shortest witness paths!
    for (auto& [k_Id, k_Sum] : report.m_Packages)
    {
        k_Sum.m_TransitiveRuntime = k_Sum.m_DirectRuntime;
        for (const auto& cat : k_Sum.m_DirectRuntime)
        {
            k_Sum.m_WitnessPaths[cat] = {k_Sum.m_PackageName};
        }
    }

    bool changed = true;
    size_t rounds = 0;
    const size_t k_MaxRounds = report.m_Packages.size() + 2;
    while (changed && rounds++ < k_MaxRounds)
    {
        changed = false;
        for (auto& [k_Id, k_Sum] : report.m_Packages)
        {
            const auto k_PkgIt = graph.m_Packages.find(k_Id);
            if (k_PkgIt == graph.m_Packages.end())
            {
                continue;
            }
            for (const auto& [k_DepAlias, k_DepId] : k_PkgIt->second.m_Dependencies)
            {
                (void)k_DepAlias;
                const auto k_DepSumIt = report.m_Packages.find(k_DepId);
                if (k_DepSumIt == report.m_Packages.end())
                {
                    continue;
                }
                for (const auto& cat : k_DepSumIt->second.m_TransitiveRuntime)
                {
                    if (k_Sum.m_TransitiveRuntime.insert(cat).second)
                    {
                        changed = true;
                        std::vector<std::string> witness = {k_Sum.m_PackageName};
                        if (const auto k_Wit = k_DepSumIt->second.m_WitnessPaths.find(cat);
                            k_Wit != k_DepSumIt->second.m_WitnessPaths.end())
                        {
                            witness.insert(witness.end(), k_Wit->second.begin(), k_Wit->second.end());
                        }
                        else
                        {
                            witness.push_back(k_DepSumIt->second.m_PackageName);
                        }
                        k_Sum.m_WitnessPaths[cat] = std::move(witness);
                    }
                }
            }
        }
    }

    if (policy != nullptr)
    {
        report.m_HasPolicy = true;
        report.m_PolicyMode = policy->m_Mode;
        report.m_Violations = EvaluateAccessPolicy(graph, report, *policy);
        report.m_EnforcedFailure = (policy->m_Mode == AccessPolicyMode::Enforce && !report.m_Violations.empty());
    }
    return report;
}

auto EvaluateAccessPolicy(const Graph& graph, const AccessReport& report, const AccessPolicyConfig& policy)
    -> std::vector<AccessViolation>
{
    std::vector<AccessViolation> violations;
    const auto k_EntryIt = graph.m_Packages.find(graph.m_Entry);
    if (k_EntryIt == graph.m_Packages.end())
    {
        return violations;
    }
    const std::string& rootName = k_EntryIt->second.m_Name;

    // Build finite prefix automaton transitions over all declared `grant.via` prefixes.
    // Every distinct prefix present in `policy.m_Grants` gets a compact integer state ID;
    // state 0 = empty prefix (root), state -1 = unmatched sink state!
    std::map<std::vector<std::string>, int> prefixToState;
    prefixToState[{}] = 0;
    int nextState = 1;
    for (const auto& g : policy.m_Grants)
    {
        std::vector<std::string> pref;
        for (const auto& seg : g.m_Via)
        {
            pref.push_back(seg);
            if (!prefixToState.contains(pref))
            {
                prefixToState[pref] = nextState++;
            }
        }
    }

    // BFS over (packageId, automatonState, viaNames) merging equivalent (packageId, automatonState)
    // states so large diamonds remain polynomial while distinct grant-relevant paths stay separate!
    struct WalkState
    {
        std::string m_PkgId;
        int m_AutomatonState = 0;
        std::vector<std::string> m_ViaNames; // dependency names after root
        std::vector<std::string> m_DisplayChain;
    };

    std::set<std::pair<std::string, int>> visitedStates;
    std::deque<WalkState> queue;
    visitedStates.insert({graph.m_Entry, 0});
    queue.push_back({graph.m_Entry, 0, {}, {rootName}});

    std::set<std::tuple<std::string, std::string, std::string, std::vector<std::string>>> dedupViolations;

    while (!queue.empty())
    {
        const WalkState k_Cur = std::move(queue.front());
        queue.pop_front();

        const auto k_SumIt = report.m_Packages.find(k_Cur.m_PkgId);
        if (k_SumIt == report.m_Packages.end())
        {
            continue;
        }
        const PackageAccessSummary& sum = k_SumIt->second;

        // Evaluate every direct runtime access of this package along this path!
        for (const auto& fact : sum.m_DirectFacts)
        {
            if (fact.m_Scope != "runtime")
            {
                continue;
            }
            const std::string& cat = fact.m_Category;
            bool allowed = false;
            std::string reason;

            // 1. Hard workspace deny ALWAYS wins!
            if (policy.m_WorkspaceDeny.contains(cat))
            {
                allowed = false;
                reason = "denied by workspace hard deny list";
            }
            else
            {
                bool matchedGrantDeny = false;
                bool matchedGrantAllow = false;
                bool matchedTestOnly = false;
                for (const auto& g : policy.m_Grants)
                {
                    if (GrantMatchesPathAndScope(g, rootName, sum.m_PackageName, sum.m_SourceKind, k_Cur.m_ViaNames,
                                                 fact.m_Scope))
                    {
                        if (g.m_Deny.contains(cat))
                        {
                            matchedGrantDeny = true;
                        }
                        if (g.m_Allow.contains(cat))
                        {
                            matchedGrantAllow = true;
                        }
                    }
                    else if (GrantMatchesPathAndScope(g, rootName, sum.m_PackageName, sum.m_SourceKind,
                                                      k_Cur.m_ViaNames, "test") &&
                             g.m_Allow.contains(cat))
                    {
                        matchedTestOnly = true;
                    }
                }
                if (matchedGrantDeny)
                {
                    allowed = false;
                    reason = "denied by explicit grant deny rule";
                }
                else if (matchedGrantAllow)
                {
                    allowed = true;
                }
                else if (cat == "unknown")
                {
                    allowed = (policy.m_Unknown == AccessDefaultDecision::Allow);
                    if (!allowed)
                    {
                        reason = "unknown access denied by policy (`unknown = \"deny\"`)";
                    }
                }
                else if (policy.m_Default == AccessDefaultDecision::Allow)
                {
                    allowed = true;
                }
                else
                {
                    allowed = false;
                    reason = matchedTestOnly ? "grant applies only to test scope, not runtime"
                                             : "no matching runtime grant for path";
                }
            }

            if (!allowed)
            {
                auto dedupKey = std::make_tuple(sum.m_PackageId, cat, fact.m_Scope, k_Cur.m_DisplayChain);
                if (dedupViolations.insert(std::move(dedupKey)).second)
                {
                    AccessViolation v;
                    v.m_PackageId = sum.m_PackageId;
                    v.m_PackageName = sum.m_PackageName;
                    v.m_Category = cat;
                    v.m_Scope = fact.m_Scope;
                    v.m_Path = k_Cur.m_DisplayChain;
                    v.m_Reason = reason;
                    v.m_File = fact.m_File;
                    v.m_Line = fact.m_Line;
                    std::ostringstream rem;
                    rem << "add [[grant]] for package = \"" << sum.m_PackageName << "\", scope = \"runtime\", allow = [\""
                        << cat << "\"] in agni-access.toml if intended";
                    v.m_Remediation = rem.str();
                    violations.push_back(std::move(v));
                }
            }
        }

        // Advance along outgoing dependency edges using the prefix automaton.
        const auto k_PkgIt = graph.m_Packages.find(k_Cur.m_PkgId);
        if (k_PkgIt == graph.m_Packages.end())
        {
            continue;
        }
        for (const auto& [k_DepAlias, k_DepId] : k_PkgIt->second.m_Dependencies)
        {
            (void)k_DepAlias;
            const auto k_ChildPkgIt = graph.m_Packages.find(k_DepId);
            if (k_ChildPkgIt == graph.m_Packages.end())
            {
                continue;
            }
            const std::string& childName = k_ChildPkgIt->second.m_Name;
            // Guard against cycles in the display chain.
            if (std::ranges::find(k_Cur.m_DisplayChain, childName) != k_Cur.m_DisplayChain.end())
            {
                continue;
            }
            std::vector<std::string> nextVia = k_Cur.m_ViaNames;
            nextVia.push_back(childName);
            int nextAutoState = -1;
            if (k_Cur.m_AutomatonState >= 0)
            {
                if (const auto k_PrefIt = prefixToState.find(nextVia); k_PrefIt != prefixToState.end())
                {
                    nextAutoState = k_PrefIt->second;
                }
            }
            if (visitedStates.insert({k_DepId, nextAutoState}).second)
            {
                std::vector<std::string> nextChain = k_Cur.m_DisplayChain;
                nextChain.push_back(childName);
                queue.push_back({k_DepId, nextAutoState, std::move(nextVia), std::move(nextChain)});
            }
        }
    }

    return violations;
}

auto FormatAccessReportJson(const AccessReport& report) -> std::string
{
    std::ostringstream out;
    const auto k_WriteSet = [&](const std::set<std::string>& s)
    {
        out << '[';
        size_t i = 0;
        for (const auto& item : s)
        {
            if (i++ > 0)
            {
                out << ',';
            }
            out << Agni::Support::JsonString(item);
        }
        out << ']';
    };
    const auto k_WriteVec = [&](const std::vector<std::string>& v)
    {
        out << '[';
        for (size_t i = 0; i < v.size(); ++i)
        {
            if (i > 0)
            {
                out << ',';
            }
            out << Agni::Support::JsonString(v[i]);
        }
        out << ']';
    };

    out << "{\"schema\":\"agni-access-report/1\",\"catalog\":" << Agni::Support::JsonString(report.m_CatalogRevision)
        << ",\"entry\":" << Agni::Support::JsonString(report.m_EntryPackage)
        << ",\"target\":" << Agni::Support::JsonString(report.m_Target)
        << ",\"profile\":" << Agni::Support::JsonString(report.m_Profile)
        << ",\"complete\":" << (report.m_Complete ? "true" : "false")
        << ",\"has_policy\":" << (report.m_HasPolicy ? "true" : "false")
        << ",\"policy_mode\":"
        << Agni::Support::JsonString(report.m_PolicyMode == AccessPolicyMode::Enforce ? "enforce" : "report")
        << ",\"enforced_failure\":" << (report.m_EnforcedFailure ? "true" : "false") << ",\"packages\":{";
    size_t pIdx = 0;
    for (const auto& [k_Id, k_Sum] : report.m_Packages)
    {
        if (pIdx++ > 0)
        {
            out << ',';
        }
        out << Agni::Support::JsonString(k_Id) << ":{\"name\":" << Agni::Support::JsonString(k_Sum.m_PackageName)
            << ",\"version\":" << Agni::Support::JsonString(k_Sum.m_Version)
            << ",\"source\":" << Agni::Support::JsonString(k_Sum.m_SourceKind)
            << ",\"impl_digest\":" << Agni::Support::JsonString(k_Sum.m_ImplementationDigest)
            << ",\"direct_runtime\":";
        k_WriteSet(k_Sum.m_DirectRuntime);
        out << ",\"direct_test\":";
        k_WriteSet(k_Sum.m_DirectTest);
        out << ",\"transitive_runtime\":";
        k_WriteSet(k_Sum.m_TransitiveRuntime);
        out << ",\"witnesses\":{";
        size_t wIdx = 0;
        for (const auto& [k_Cat, k_Path] : k_Sum.m_WitnessPaths)
        {
            if (wIdx++ > 0)
            {
                out << ',';
            }
            out << Agni::Support::JsonString(k_Cat) << ':';
            k_WriteVec(k_Path);
        }
        out << "}}";
    }
    out << "},\"violations\":[";
    for (size_t i = 0; i < report.m_Violations.size(); ++i)
    {
        if (i > 0)
        {
            out << ',';
        }
        const auto& v = report.m_Violations[i];
        out << "{\"package\":" << Agni::Support::JsonString(v.m_PackageName)
            << ",\"category\":" << Agni::Support::JsonString(v.m_Category)
            << ",\"scope\":" << Agni::Support::JsonString(v.m_Scope) << ",\"path\":";
        k_WriteVec(v.m_Path);
        out << ",\"reason\":" << Agni::Support::JsonString(v.m_Reason)
            << ",\"remediation\":" << Agni::Support::JsonString(v.m_Remediation)
            << ",\"file\":" << Agni::Support::JsonString(v.m_File) << ",\"line\":" << v.m_Line << '}';
    }
    out << "]}\n";
    return out.str();
}

auto FormatAccessReportText(const AccessReport& report) -> std::string
{
    std::ostringstream out;
    out << "Dependency access report (target=" << report.m_Target << ", profile=" << report.m_Profile << ")\n";
    for (const auto& [k_Id, k_Sum] : report.m_Packages)
    {
        (void)k_Id;
        out << "  " << k_Sum.m_PackageName << " " << k_Sum.m_Version << " [" << k_Sum.m_SourceKind << "]";
        if (k_Sum.m_DirectRuntime.empty() && k_Sum.m_TransitiveRuntime.empty())
        {
            out << ": none\n";
            continue;
        }
        out << "\n";
        if (!k_Sum.m_DirectRuntime.empty())
        {
            out << "    direct runtime:";
            for (const auto& c : k_Sum.m_DirectRuntime)
            {
                out << ' ' << c;
            }
            out << '\n';
        }
        if (!k_Sum.m_TransitiveRuntime.empty())
        {
            out << "    transitive runtime:";
            for (const auto& c : k_Sum.m_TransitiveRuntime)
            {
                out << ' ' << c;
            }
            out << '\n';
        }
    }
    if (!report.m_Violations.empty())
    {
        out << "Policy violations (" << report.m_Violations.size() << "):\n";
        for (const auto& v : report.m_Violations)
        {
            out << "  - ";
            for (size_t i = 0; i < v.m_Path.size(); ++i)
            {
                if (i > 0)
                {
                    out << " -> ";
                }
                out << v.m_Path[i];
            }
            out << " requests " << v.m_Category << " (" << v.m_Scope << "): " << v.m_Reason << '\n';
        }
    }
    return out.str();
}

// Lightweight targeted JSON parser for previous `agni-access-report/1` packages section.
auto DiffAccessReportJson(std::string_view previousJson, const AccessReport& current)
    -> std::expected<AccessDiff, Error>
{
    if (previousJson.find("\"schema\":\"agni-access-report/1\"") == std::string_view::npos)
    {
        return std::unexpected(Error("PKG0950", "previous access report is not schema agni-access-report/1"));
    }
    // Extract per-package direct_runtime and transitive_runtime arrays by scanning `"packages":{...},"violations"`.
    const size_t k_PkgsAt = previousJson.find("\"packages\":{");
    const size_t k_ViolAt = previousJson.find("},\"violations\":");
    if (k_PkgsAt == std::string_view::npos || k_ViolAt == std::string_view::npos || k_ViolAt < k_PkgsAt)
    {
        return std::unexpected(Error("PKG0950", "malformed packages section in previous access report"));
    }

    auto readJsonString = [](std::string_view s, size_t& pos) -> std::optional<std::string>
    {
        if (pos >= s.size() || s[pos] != '"')
        {
            return std::nullopt;
        }
        ++pos;
        std::string res;
        bool esc = false;
        while (pos < s.size())
        {
            const char k_C = s[pos++];
            if (esc)
            {
                res.push_back(k_C);
                esc = false;
            }
            else if (k_C == '\\')
            {
                esc = true;
            }
            else if (k_C == '"')
            {
                return res;
            }
            else
            {
                res.push_back(k_C);
            }
        }
        return std::nullopt;
    };

    auto parseStringArrayAfter = [&](std::string_view chunk, std::string_view key) -> std::set<std::string>
    {
        std::set<std::string> items;
        const size_t k_At = chunk.find(key);
        if (k_At == std::string_view::npos)
        {
            return items;
        }
        size_t pos = k_At + key.size();
        while (pos < chunk.size() && chunk[pos] != '[')
        {
            ++pos;
        }
        if (pos >= chunk.size())
        {
            return items;
        }
        ++pos;
        while (pos < chunk.size() && chunk[pos] != ']')
        {
            if (chunk[pos] == '"')
            {
                if (auto s = readJsonString(chunk, pos))
                {
                    items.insert(std::move(*s));
                }
            }
            else
            {
                ++pos;
            }
        }
        return items;
    };

    struct PrevPkg
    {
        std::set<std::string> m_Direct;
        std::set<std::string> m_Transitive;
    };
    std::map<std::string, PrevPkg> prevPkgs;
    const std::string_view k_Body = previousJson.substr(k_PkgsAt + 12, k_ViolAt - (k_PkgsAt + 12));
    size_t pos = 0;
    while (pos < k_Body.size())
    {
        while (pos < k_Body.size() && (k_Body[pos] == ',' || std::isspace(static_cast<unsigned char>(k_Body[pos]))))
        {
            ++pos;
        }
        if (pos >= k_Body.size() || k_Body[pos] != '"')
        {
            break;
        }
        auto pkgId = readJsonString(k_Body, pos);
        if (!pkgId)
        {
            break;
        }
        while (pos < k_Body.size() && k_Body[pos] != '{')
        {
            ++pos;
        }
        if (pos >= k_Body.size())
        {
            break;
        }
        const size_t k_ObjStart = pos;
        int depth = 0;
        bool inStr = false;
        bool esc = false;
        while (pos < k_Body.size())
        {
            const char k_C = k_Body[pos++];
            if (inStr)
            {
                if (esc)
                {
                    esc = false;
                }
                else if (k_C == '\\')
                {
                    esc = true;
                }
                else if (k_C == '"')
                {
                    inStr = false;
                }
                continue;
            }
            if (k_C == '"')
            {
                inStr = true;
            }
            else if (k_C == '{')
            {
                ++depth;
            }
            else if (k_C == '}')
            {
                if (--depth == 0)
                {
                    break;
                }
            }
        }
        const std::string_view k_Chunk = k_Body.substr(k_ObjStart, pos - k_ObjStart);
        PrevPkg pp;
        pp.m_Direct = parseStringArrayAfter(k_Chunk, "\"direct_runtime\":");
        pp.m_Transitive = parseStringArrayAfter(k_Chunk, "\"transitive_runtime\":");
        prevPkgs.emplace(std::move(*pkgId), std::move(pp));
    }

    AccessDiff diff;
    for (const auto& [k_Id, k_Sum] : current.m_Packages)
    {
        const auto k_Pit = prevPkgs.find(k_Id);
        if (k_Pit == prevPkgs.end())
        {
            diff.m_AddedPackages.push_back(k_Id);
            if (!k_Sum.m_DirectRuntime.empty())
            {
                diff.m_AddedRuntime[k_Id] = k_Sum.m_DirectRuntime;
            }
            if (!k_Sum.m_TransitiveRuntime.empty())
            {
                diff.m_AddedTransitive[k_Id] = k_Sum.m_TransitiveRuntime;
            }
            continue;
        }
        for (const auto& c : k_Sum.m_DirectRuntime)
        {
            if (!k_Pit->second.m_Direct.contains(c))
            {
                diff.m_AddedRuntime[k_Id].insert(c);
            }
        }
        for (const auto& c : k_Pit->second.m_Direct)
        {
            if (!k_Sum.m_DirectRuntime.contains(c))
            {
                diff.m_RemovedRuntime[k_Id].insert(c);
            }
        }
        for (const auto& c : k_Sum.m_TransitiveRuntime)
        {
            if (!k_Pit->second.m_Transitive.contains(c))
            {
                diff.m_AddedTransitive[k_Id].insert(c);
            }
        }
        for (const auto& c : k_Pit->second.m_Transitive)
        {
            if (!k_Sum.m_TransitiveRuntime.contains(c))
            {
                diff.m_RemovedTransitive[k_Id].insert(c);
            }
        }
    }
    for (const auto& [k_Id, k_Prev] : prevPkgs)
    {
        (void)k_Prev;
        if (!current.m_Packages.contains(k_Id))
        {
            diff.m_RemovedPackages.push_back(k_Id);
        }
    }
    return diff;
}

auto FormatAccessDiffJson(const AccessDiff& diff) -> std::string
{
    std::ostringstream out;
    const auto k_WriteVec = [&](const std::vector<std::string>& v)
    {
        out << '[';
        for (size_t i = 0; i < v.size(); ++i)
        {
            if (i > 0)
            {
                out << ',';
            }
            out << Agni::Support::JsonString(v[i]);
        }
        out << ']';
    };
    const auto k_WriteMap = [&](const std::map<std::string, std::set<std::string>>& m)
    {
        out << '{';
        size_t i = 0;
        for (const auto& [k_K, k_Set] : m)
        {
            if (i++ > 0)
            {
                out << ',';
            }
            out << Agni::Support::JsonString(k_K) << ":[";
            size_t j = 0;
            for (const auto& item : k_Set)
            {
                if (j++ > 0)
                {
                    out << ',';
                }
                out << Agni::Support::JsonString(item);
            }
            out << ']';
        }
        out << '}';
    };
    out << "{\"schema\":\"agni-access-diff/1\",\"added_packages\":";
    k_WriteVec(diff.m_AddedPackages);
    out << ",\"removed_packages\":";
    k_WriteVec(diff.m_RemovedPackages);
    out << ",\"added_runtime\":";
    k_WriteMap(diff.m_AddedRuntime);
    out << ",\"removed_runtime\":";
    k_WriteMap(diff.m_RemovedRuntime);
    out << ",\"added_transitive\":";
    k_WriteMap(diff.m_AddedTransitive);
    out << ",\"removed_transitive\":";
    k_WriteMap(diff.m_RemovedTransitive);
    out << "}\n";
    return out.str();
}

auto FormatAccessDiffText(const AccessDiff& diff) -> std::string
{
    std::ostringstream out;
    out << "Dependency access diff:\n";
    for (const auto& p : diff.m_AddedPackages)
    {
        out << "  + package " << p << '\n';
    }
    for (const auto& p : diff.m_RemovedPackages)
    {
        out << "  - package " << p << '\n';
    }
    for (const auto& [k_Pkg, k_Cats] : diff.m_AddedRuntime)
    {
        for (const auto& c : k_Cats)
        {
            out << "  + " << k_Pkg << " direct runtime: " << c << '\n';
        }
    }
    for (const auto& [k_Pkg, k_Cats] : diff.m_RemovedRuntime)
    {
        for (const auto& c : k_Cats)
        {
            out << "  - " << k_Pkg << " direct runtime: " << c << '\n';
        }
    }
    return out.str();
}

} // namespace Agni::Project
