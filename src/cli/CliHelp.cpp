#include "cli/CliHelp.hpp"

#include <cstddef>
#include <iostream>
#include <optional>
#include <string_view>

#include "config.hpp"
#include "DiagnosticRender.hpp"

namespace Agni
{
namespace
{

struct Topic
{
    std::string_view m_Name;
    std::string_view m_Summary;
    std::string_view m_Usage;
    std::string_view m_Details;
    std::string_view m_Example;
};

// Keep presentation independent of command recognition. A help request never
// opens the current project, starts a worker or runs an example.
constexpr Topic k_Topics[] = {
    {"check", "Check code without producing a program.", "check [FILE.agni] [options]",
     "A file checks its imports. Without a file, check the current package.\n"
     "  --lint             Include code quality warnings.\n"
     "  --deny-warnings    Fail the check if it emits warnings.\n"
     "  --doc-check        Check documentation.\n"
     "  --test             Include package tests in a project check.\n"
     "  --release          Check the release configuration.\n"
     "  --emit=KIND[,...]  Emit mir, llvm-ir, asm, obj, or dylib.\n"
     "  --emit-dir PATH    Directory for --emit outputs.\n"
     "  --emit-stdout      Write --emit output to stdout.\n"
     "  --include-fixes    Attach machine-applicable edits in JSON diagnostics.\n"
     "See agni help files, agni help projects and agni help output.",
     "agni check hello.agni --lint\nagni check --offline --locked"},
    {"build", "Compile a standalone file or the current package.", "build [FILE.agni] [--release] [-o PATH] [-j N]",
     "  -o PATH            Set the output location.\n"
     "  -j N               Set the number of code generation workers.\n"
     "  --release          Build with optimizations.\n"
     "  --lto=off|full     Enable full LLVM link-time optimization.\n"
     "  --pgo-generate=<dir> Emit PGO instrumentation writing .profraw to <dir>.\n"
     "  --pgo-use=<file>   Optimize using merged PGO profile <file>.\n"
     "  --emit=KIND[,...]  Emit mir, llvm-ir, asm, obj, or dylib.\n"
     "  --emit-dir PATH    Directory for --emit outputs.\n"
     "  --emit-stdout      Write --emit output to stdout.\n"
     "  --hot-reload       Build reloadable dynamic library with ABI patch table.\n"
     "  --timings PATH     Write timings as JSON.\n"
     "Strict project builds check lint and formatting without writing source.\n"
     "See agni help files for library and object output, agni help projects\n"
     "for package settings, and agni help codegen for optimization options.",
     "agni build hello.agni --release -o hello\nagni build --locked --offline"},
    {"run", "Build and launch a program using the current terminal.", "run [FILE.agni] [--release] [-o PATH] [-j N]",
     "Give a source file to run it directly. Omit it to run the package "
     "entry.\n"
     "For a project, use agni run [options] [-- ARGS...] to pass program "
     "arguments.\n"
     "A completed program returns its own exit status.\n"
     "See agni help codegen for build options and agni help cache for reuse.",
     "agni run hello.agni\nagni run --release -- input.txt"},
    {"test", "Run unit tests and standalone test programs in a package.",
     "test [FILTER] [--release] [-j N] [--test-jobs N]",
     "FILTER matches part of a module::name or the file stem of a program.\n"
     "  --exclude FILTER       Exclude matching names. Repeat as needed.\n"
     "  --tag TAG              Include tagged tests, skipping untagged "
     "programs.\n"
     "  --exclude-tag TAG      Skip tests with the given tag.\n"
     "  --list                 List matching tests without running them.\n"
     "  --failed               Rerun only previously failed tests.\n"
     "  --affected             Select tests impacted by recent edits.\n"
     "  --shard K/N            Run 1-based shard K of N.\n"
     "  --watch                Rerun tests when source files change.\n"
     "  --timings PATH         Write atomic JSON test timings to PATH.\n"
     "  --profile-tests        Include per-test timing attribution.\n"
     "  --no-cache             Bypass cached test discovery and verdicts.\n"
     "  --test-jobs N          Limit concurrent test execution.\n"
     "  --fail-fast            Stop on the first failure.\n"
     "  --separate-test-bins   Build separate test executables.\n"
     "  --format json          Emit structured per-test JSON results and summary.\n"
     "  --coverage             Enable LLVM source-based line and branch coverage.\n"
     "  --coverage-out PATH    Write coverage report to PATH.\n"
     "  --coverage-format FMT  Select json, lcov, or summary coverage output.\n"
     "Parallel tests precede @test::serial tests and tests/*.agni programs.",
     "agni test --offline --locked\nagni test parser --fail-fast"},
    {"lint", "Check a package for compiler warnings.",
     "lint [--test] [--deny-warnings] [--format json --include-fixes]\n"
     "lint --policy [FILE] [--json]",
     "Use --test to include tests. Use --deny-warnings to fail on warnings.\n"
     "Use --format json --include-fixes for machine-applicable byte-span edits.\n"
     "Use --policy to inspect effective agni-lint.toml settings.\n"
     "Strict builds check lint and formatting without editing source.\n"
     "For a standalone file, use agni check FILE.agni --lint.",
     "agni lint --test"},
    {"fix", "Review or apply compiler fixes in a package.", "fix [--dry-run] [--code CODE[,...]] [--test]",
     "Use --dry-run to inspect proposed edits. Omit it to apply normal fixes.\n"
     "For language migrations use --migrate ID or --migrate all. Add --apply\n"
     "only after reviewing the proposed changes.\n"
     "See agni help projects for profile and feature selection.",
     "agni fix --dry-run"},
    {"fmt", "Format source files or check their formatting.",
     "fmt [FILE|DIR|@LIST]... [--check] [--config PATH]\n"
     "fmt --stdin --stdin-filepath PATH",
     "With no operands, format the current package. Use --check to report\n"
     "changes without writing files. See agni fmt --help for all operands.",
     "agni fmt src --check"},
    {"doc", "Generate API documentation for a file or package.",
     "doc [--out DIR] [--open]\n"
     "doc FILE.agni [--format json] [--out PATH.json]\n"
     "doc FILE.agni --format html --out DIR",
     "Project mode builds a documentation site. Add --open to view it.\n"
     "For a standalone file, choose JSON or HTML and a destination.",
     "agni doc hello.agni --format html --out site"},
    {"new", "Start a project in a new directory.", "new DIRECTORY [--lib] [--agents]",
     "Use --lib for a library. Use --agents to write AGENTS.md.\n"
     "Run project commands inside the new directory.",
     "agni new hello"},
    {"add", "Add a dependency to a package.",
     "add PKG[@VER] [VER] [--registry R]\n"
     "add ALIAS --path DIR\n"
     "add ALIAS --git URL [--rev REV | --tag TAG | --branch NAME]",
     "Choose a registry release, a local directory or a Git source.\n"
     "Adding a dependency updates the package manifest and dependency "
     "selection.",
     "agni add math_lib --path ../math_lib"},
    {"fetch", "Prepare a project's dependencies.", "fetch [--manifest-path PATH] [--locked] [--offline]",
     "Use --locked to require the existing selection. Use --offline to work\n"
     "from local packages and previously downloaded dependencies.",
     "agni fetch --locked"},
    {"update", "Update dependency selections for a project.", "update [ALIAS] [--manifest-path PATH] [--offline]",
     "Specify an alias to update a single dependency. Review the lockfile\n"
     "after updating.",
     "agni update math_lib --offline"},
    {"plan", "Show the resolved package graph as a machine report.",
     "plan [--manifest-path PATH] [--locked] [--offline] --format json",
     "Use the packages field to inspect dependency selection without building.",
     "agni plan --locked --offline --format json"},
    {"clean", "Remove generated project build outputs.", "clean [--manifest-path PATH] [--build-dir PATH]",
     "Check the build directory before cleaning. See agni help projects for\n"
     "the project's build settings.",
     "agni clean"},
    {"bench", "Run package benchmarks or compare against a previous build.",
     "bench [FILTER] [--dev] [--ab OTHER_BIN] [--max-ratio R] [--save FILE]",
     "Benchmarks use release settings by default. Use --dev for development\n"
     "settings or --json for machine-readable results.",
     "agni bench --json"},
    {"fuzz", "Run a package fuzz target.", "fuzz MODULE::FN [--sanitize=fuzzer|address,fuzzer] [-- LIBFUZZER-ARGS]",
     "The default sanitizer set is address,fuzzer. Arguments after -- go to\n"
     "libFuzzer. The corpus lives in target/fuzz/MODULE.FN/corpus.",
     "agni fuzz parser::input -- -runs=10"},
    {"bind-c", "Generate Agni declarations from a C header.",
     "bind-c --header H --module M --target T --out F\n"
     "bind-c --vendor [--manifest-path PATH] [--target T]",
     "Use --vendor to generate the project's [c-import.*] outputs under\n"
     "vendor/c-import. See agni bind-c --help for overlays and native options.",
     "agni bind-c --help"},
    {"guide", "Read compact language and tooling guidance.",
     "guide [TOPIC] [--language legacy|2026] [--format text|json]\n"
     "guide --template agents",
     "Without a topic, show a short overview of rules and next commands.\n"
     "Use --template agents to print the AGENTS.md snippet without writing "
     "files.",
     "agni guide\nagni guide borrowing --format json\nagni guide --template agents"},
    {"examples", "List or retrieve packaged Agni examples.",
     "examples [TOPIC | --topic TOPIC] [--language legacy|2026] [--negative]\n"
     "         [--limit N] [--offset N] [--format text|json]\n"
     "examples --id ID [--format text|json]",
     "List verified examples with pagination. Negative examples are hidden\n"
     "unless --negative is passed. Use --id to retrieve all files in a group.",
     "agni examples --limit 8\nagni examples --id modules/reexports --format json"},
    {"api", "Inspect the exact signature, import, and contract of a symbol.",
     "api SYMBOL [--scope std|project|deps|all] [--dependency ALIAS]\n"
     "    [--source-file PATH | --manifest-path PATH] [--module-root DIR]\n"
     "    [--std-root DIR] [--target PROFILE] [--profile P | --release]\n"
     "    [--features F1,F2] [--all-features] [--no-default-features]\n"
     "    [--locked] [--language legacy|2026] [--format text|json]\n"
     "api --emit-std-index --out-dir DIR [--std-root DIR]",
     "Resolve a type, function, associated function, or method from the checked\n"
     "program and report its canonical import, signature, receiver, defaults,\n"
     "failure type, and dispatch origin. Use --scope std|project|deps|all or\n"
     "--dependency ALIAS to select project and dependency APIs, and --profile P\n"
     "or --features F1,F2 to match build configuration. Use --emit-std-index to\n"
     "generate std-index.json and std-coverage.json.",
     "agni api std::collection::ArrayList.try_push --format json\nagni api std::fs::read_to_string"},
    {"search", "Search public standard library and project APIs.",
     "search QUERY [--module PREFIX] [--scope std|project|deps|all]\n"
     "       [--dependency ALIAS] [--source-file PATH | --manifest-path PATH]\n"
     "       [--module-root DIR] [--std-root DIR] [--target PROFILE]\n"
     "       [--profile P | --release] [--features F1,F2] [--all-features]\n"
     "       [--no-default-features] [--locked] [--language legacy|2026]\n"
     "       [--limit N] [--offset N] [--format text|json]",
     "Rank deduplicated public symbols by name, signature, module path, and docs.\n"
     "Use --module to scope results to a namespace prefix, --scope or --dependency\n"
     "to select project and dependency APIs, --profile/--features for conditional\n"
     "items, and --limit/--offset to paginate.",
     "agni search \"read file\" --module std::fs --format json\nagni search \"ArrayList try_push\""},
    {"context", "Inspect project context or a token-budgeted slice.",
     "context [--manifest-path PATH] [--target PROFILE]\n"
     "        [--profile P | --release] [--features F1,F2] [--all-features]\n"
     "        [--no-default-features] [--locked] [--offline]\n"
     "        [--language legacy|2026] [--format text|json|markdown]\n"
     "context --for FILE:LINE --tokens N [--format json|markdown]",
     "Report read-only project and workspace discovery, effective language mode,\n"
     "profile chain, dependency aliases, lock state, and verification commands.\n"
     "Use --for FILE:LINE --tokens N for a strict token-budgeted semantic slice\n"
     "with enclosing item, referenced contracts, diagnostics and verify command.\n"
     "Never modifies files or rebuilds lockfiles.",
     "agni context --format json\n"
     "agni context --for src/main.agni:42 --tokens 1200 --format json"},
    {"inspect", "Inspect symbol contracts, type layouts, and ownership maps.",
     "inspect <pkg::Symbol | FILE:LINE:COL> [--format json]\n"
     "inspect --layout <Type | FILE> [--target PROFILE] [--format json]\n"
     "inspect --ownership <FILE> [--format json]",
     "Query exact compiler/LLVM ground truth without heuristics:\n"
     "  SYMBOL | FILE:LINE:COL  Signature, fields, variants, Copy/move, fails,\n"
     "                          visibility, import path, doc, and source span.\n"
     "  --layout TYPE|FILE      Size, align, target triple, 64B cache-line\n"
     "                          crossings, enum niche, and per-field offsets.\n"
     "  --ownership FILE        Verified borrows, moves, allocs, and drops.",
     "agni inspect src/main.agni:10:5 --format json\n"
     "agni inspect --layout src/types.agni --format json\n"
     "agni inspect --ownership src/main.agni --format json"},
    {"audit", "Audit package graphs for orphans, field issues, and cycles.",
     "audit --orphans [--manifest-path PATH] [--format json]",
     "Static whole-package/workspace audit reporting:\n"
     "  --orphans  Report unreachable pub functions/modules, write-only or\n"
     "             read-only struct fields, unused deps, and circular imports.",
     "agni audit --orphans --format json"},
    {"debug-probe", "Run a non-interactive debug capture at a break or panic.",
     "debug-probe <TARGET|FILE> --break FILE:LINE [--eval EXPR...] [--regs]\n"
     "            [--mem EXPR:LEN] [--stack] [--timeout-ms N] --format json",
     "Compiles with --debug=full, runs non-interactively under LLDB/DAP inside a\n"
     "managed process tree, captures locals, evaluated expressions, registers,\n"
     "hex memory and call stack on breakpoint or panic, terminates cleanly, and\n"
     "emits one JSON document.",
     "agni debug-probe app.agni --break app.agni:12 --eval x --stack --format json"},
    {"explain", "Look up a diagnostic code and its manual references.",
     "explain CODE [--format text|json] [--color=auto|always|never]",
     "Copy the code next to an error or warning. Use --format json for\n"
     "structured output with guide topics, example IDs and references.\n"
     "Use agni help output to choose how diagnostics are shown.",
     "agni explain E0202\nagni explain E0202 --format json\nagni explain W0925"},
    {"symbolize", "Map panic frames to function names and file locations.", "symbolize EXE [LOG]",
     "Use the executable that produced the trace. Omit LOG to read stdin.", "agni symbolize hello panic.log"},
    {"lsp", "Start the Agni language server for an editor.", "lsp [--stdio]",
     "The editor communicates over standard input and output. Use this\n"
     "command in the editor's language server configuration.",
     "agni lsp --stdio"},
    {"doctor", "Inspect host toolchain, runtime and SDK readiness.", "doctor [--verify] [--format json]",
     "Inspect host toolchain, runtime and SDK readiness.\n"
     "  --verify           Run inventory and end-to-end compile/link probes.\n"
     "  --target-sdk PATH  Override the inspected SDK directory.\n"
     "  --runner PATH      Specify an emulator runner for probe execution.\n"
     "  --format FMT       Output text, human or json (alias: --json).",
     "agni doctor\nagni doctor --verify --format json"},
    {"target", "Inspect or manage local cross-target SDKs.",
     "target doctor [--target P] [--target-sdk DIR] [--verify]\n"
     "target list [--format json|text]\n"
     "target add <profile> --from <bundle> [--format json|text]\n"
     "target remove <profile> [--id <id>] [--force] [--format json|text]",
     "Manage local cross-target SDKs without network access.\n"
     "  doctor             Inspect a target profile and optional SDK.\n"
     "  list               List bundled and user-installed local SDKs.\n"
     "  add                Import and verify an offline SDK bundle.\n"
     "  remove             Remove a user-installed SDK generation.\n"
     "Add --format json for machine-readable output.",
     "agni target doctor --target linux-x64 --verify --format json\n"
     "agni target list --format json\n"
     "agni target add linux-x64 --from ./linux-x64-sdk.tar.gz\n"
     "agni target remove linux-x64 --id <content-id>"},
    {"daemon", "Manage the resident compiler.",
     "daemon status [--format json]\ndaemon start [--idle-timeout=N] "
     "[--max-rss-mib=M]\n"
     "daemon stop",
     "Inspect the current worker state before starting or stopping a worker.\n"
     "Use --daemon or --no-daemon on a build to control reuse.",
     "agni daemon status"},
    {"capabilities", "Inspect compiler, package and target support.", "capabilities [--target PROFILE] [--format json]",
     "Without a target, report the host profile. The command returns JSON.\n"
     "Use the commands list to discover public verbs.",
     "agni capabilities --format json"},
    {"ui", "Choose a project action with the keyboard or mouse.", "ui",
     "Use Up or Down, a number, or the mouse wheel to select an action.\n"
     "Press ? or F1 for its guide. Press Escape to return or close the menu.\n"
     "Enter or Launch runs the selected command after restoring the terminal.\n"
     "Running agni alone opens this menu in an interactive terminal.",
     "agni ui"},
    {"help", "Find a command or a group of options.", "help [TOPIC] [--color=auto|always|never]",
     "Topics include every command and the files, projects, codegen, cache\n"
     "and output guides. Detailed tool help is available with\n"
     "agni fmt --help and agni bind-c --help.",
     "agni help build\nagni help output"},
    {"login", "Sign in to a package registry.", "login [--registry R] [--device | --token [TOK]]",
     "Prefer device sign-in where supported. Keep tokens out of command "
     "history.",
     "agni login --device"},
    {"logout", "Remove the saved login for a registry.", "logout [--registry R]",
     "Choose a registry with --registry R or use the default.", "agni logout"},
    {"publish", "Package a release for a registry.", "publish [--dry-run] [--allow-dirty] [--registry R]",
     "Use --dry-run to inspect the package before uploading. Review included\n"
     "files and the package version.",
     "agni publish --dry-run --offline"},
    {"yank", "Withdraw a registry release or undo a withdrawal.", "yank [--undo] PKG@VER [--reason R] [--registry R]",
     "Confirm the exact package, version and registry before changing a "
     "release.",
     "agni yank --help"},
    {"owner", "List or change a registry package's owners.", "owner (add|remove|list) PKG [LOGIN] [--registry R]",
     "List the current owners before changing their access.", "agni owner list PKG"},
    {"upgrade", "Check for or install an Agni update.", "upgrade [--check] [--version VER] [--force] [--stage-dir DIR]",
     "Use --check to see available updates. Use --repo OWNER/REPO or\n"
     "--api-url URL to select an alternate release source.\n"
     "Use --stage-dir DIR --expected-sha256 SHA256 to stage a verified\n"
     "portable install side-by-side without mutating the active root.",
     "agni upgrade --check"},
    {"files", "Work with a standalone source file.", "check|build|run|doc FILE.agni [options]",
     "Import and target settings\n"
     "  --module-root DIR | --source-plan INPUTS.toml\n"
     "  --std-root DIR   --target PROFILE   --cache-root DIR\n"
     "  --check-conventions                     Check and doc only.\n"
     "  --profile=NAME   --feature=NAME   --declare-feature=NAME\n"
     "  --cpu=x86-64-v3|native   --target-feature=+a,-b\n\n"
     "Build output\n"
     "  --emit-llvm                             Keep LLVM IR in the cache.\n"
     "  --emit-obj -o DIR                       Emit objects without linking.\n"
     "  --lib shared|static --emit-header PATH.h\n"
     "  --emit-layout PATH.json   --trace-resources   --error-traces\n"
     "  --remap-path-prefix=FROM=TO\n"
     "See agni help codegen for optimization and safety settings.",
     "agni check hello.agni --format json"},
    {"projects", "Use the current package or select a manifest.",
     "check|build|run|test [--manifest-path PATH] [--locked] [--offline]",
     "  --manifest-path PATH    Select an agni.toml or its directory.\n"
     "  --locked                Require the current dependency lock.\n"
     "  --offline               Use local inputs and the dependency cache.\n"
     "  --profile NAME          Select a build profile.\n"
     "  --features A,B          Enable named package features.\n"
     "  --no-default-features   Omit default features.\n"
     "  --all-features          Enable all package features.\n\n"
     "Build locations\n"
     "  --build-dir PATH        Override .agni/build for build, run, test,\n"
     "                          bench, fuzz and clean. Also AGNI_BUILD_DIR.\n"
     "  --copy-to PATH          Copy the build or run artifact and sidecars.\n"
     "Set dir and copy_to under [build] for project defaults.",
     "agni check --manifest-path app/agni.toml --locked --offline"},
    {"codegen", "Configure optimization, debug information and runtime checks.", "build|run [FILE.agni] [options]",
     "  --opt-level=0|1|2|3           Default 0 in dev and 2 in release.\n"
     "  --debug=none|lines|full       Select debug information.\n"
     "  --lto=off|full                Enable full LLVM link-time "
     "optimization.\n"
     "  --pgo-generate=<dir>          Emit PGO instrumentation into <dir>.\n"
     "  --pgo-use=<file>              Optimize using merged PGO profile <file>.\n"
     "  --backend=auto|fast|llvm      Select an O0 backend. Also "
     "AGNI_BACKEND.\n"
     "  --sanitize=address            Enable AddressSanitizer where "
     "supported.\n"
     "  --deny-panic-from=SYM,..      Check exported C functions for panics.\n"
     "  --panic-allowlist=FILE        Allow listed exceptions to that "
     "check.\n\n"
     "Standalone options\n"
     "  --unsafe-checks=on|off        P0008 pointer checks. Off in release.\n"
     "  --sanitize=fuzzer|address,fuzzer|thread   --fuzz-target=FN\n"
     "Use agni capabilities for the target's supported sanitizer sets.",
     "agni build hello.agni --release --debug=lines"},
    {"cache", "Control build reuse and investigate cache decisions.", "build|run [FILE.agni] [options]",
     "  --no-incremental       Build without reading cached outputs.\n"
     "  --verify-incremental   Compare with a clean shadow build.\n"
     "  --explain-cache        Show cache decisions on standard error.\n"
     "  --dev-shared-deps      Reuse stable dependencies in O0/O1 builds.\n"
     "  --no-dev-shared-deps   Disable shared dependency reuse.\n"
     "  --shared-dep NAME      Include dependency NAME in shared-deps DLL.\n"
     "  --no-shared-dep NAME   Keep dependency NAME statically linked.\n"
     "  --cache-dir PATH       Set the project compiler cache directory.\n"
     "  --cache-root DIR       Set the standalone compiler cache root.\n"
     "  --daemon | --no-daemon Use or bypass the resident compiler.\n\n"
     "Environment defaults\n"
     "  AGNI_CACHE_DIR   AGNI_NO_INCREMENTAL   AGNI_VERIFY_INCREMENTAL\n"
     "  AGNI_DEV_SHARED_DEPS   AGNI_DAEMON",
     "agni build --explain-cache"},
    {"output", "Choose human diagnostics or structured results.", "check|build [FILE.agni] [--format json] [options]",
     "  --diagnostic-style=auto|short|plain|rich\n"
     "    Short prints locations. Plain adds notes. Rich shows source spans.\n"
     "  --color=auto|always|never     Control ANSI styling.\n"
     "  --progress=auto|always|never  Control stage progress on stderr.\n"
     "  --diagnostics-version 1.1|1.2 Select the check or build JSON schema.\n"
     "  --error-limit N              Limit parser errors per file.\n"
     "  --borrow-work-scale N        Scale the borrow work budget per "
     "function.\n"
     "  --priority=below-normal|normal|high\n\n"
     "Project machine reports embed compiler JSON as compiler_report_json.\n"
     "Use NO_COLOR=1 to turn off automatic color. Set defaults via "
     "AGNI_COLOR,\n"
     "AGNI_DIAGNOSTIC_STYLE, AGNI_PROGRESS and AGNI_PRIORITY.",
     "agni check hello.agni --diagnostic-style=rich --color=never"},
};

auto Lookup(std::string_view name) -> const Topic*
{
    for (const auto& topic : k_Topics)
    {
        if (topic.m_Name == name)
        {
            return &topic;
        }
    }
    return nullptr;
}

void Examples(std::string_view lines, const AnsiPalette& p, bool usage)
{
    while (!lines.empty())
    {
        const auto k_N = lines.find('\n');
        std::cout << "  " << p.m_GreenBold << (usage ? "agni " : "") << lines.substr(0, k_N) << p.m_Reset << '\n';
        if (k_N == std::string_view::npos)
        {
            return;
        }
        lines.remove_prefix(k_N + 1);
    }
}

void ShowTopic(const Topic& topic, std::string_view color)
{
    const auto k_P = MakeAnsiPalette(ResolveColor(color, false, true));
    std::cout << k_P.m_CyanBold << "agni help " << topic.m_Name << k_P.m_Reset << "  " << topic.m_Summary << "\n\n"
              << k_P.m_Bold << "Usage" << k_P.m_Reset << '\n';
    Examples(topic.m_Usage, k_P, true);
    std::cout << '\n' << topic.m_Details << "\n\n" << k_P.m_Bold << "Examples" << k_P.m_Reset << '\n';
    Examples(topic.m_Example, k_P, false);
    std::cout << "\n" << k_P.m_CyanBold << "agni help" << k_P.m_Reset << "  All commands and guides\n";
}

auto UsageError(std::string_view message, std::string_view color) -> int
{
    const auto k_P = MakeAnsiPalette(ResolveColor(color, false));
    std::cerr << k_P.m_RedBold << "error:" << k_P.m_Reset << ' ' << message << '\n'
              << k_P.m_CyanBold << "usage:" << k_P.m_Reset << " agni help [TOPIC] [--color=auto|always|never]\n"
              << "Run agni help for the list of commands and guides.\n";
    return 2;
}
} // namespace

void PrintCliHelp(std::string_view colorFlag)
{
    const auto k_P = MakeAnsiPalette(ResolveColor(colorFlag, false, true));
    const auto k_Heading = [&](std::string_view title)
    {
        std::cout << '\n' << k_P.m_CyanBold << title << k_P.m_Reset << '\n';
    };
    const auto k_Item = [&](std::string_view command, std::string_view description)
    {
        std::cout << "  " << k_P.m_GreenBold << command << k_P.m_Reset;
        for (size_t i = command.size(); i < 30; ++i)
        {
            std::cout << ' ';
        }
        std::cout << "  " << description << '\n';
    };
    std::cout << k_P.m_YellowBold << "Agni " AGNI_COMPILER_VERSION << k_P.m_Reset
              << "  LLVM " AGNI_LLVM_VERSION "\n"
                 "Usage  agni COMMAND [options]\n";
    k_Heading("Get started");
    k_Item("agni ui", "Choose an action with keyboard or mouse");
    k_Item("agni check hello.agni", "Check a standalone file");
    k_Item("agni run hello.agni", "Build and run that file");
    k_Item("agni new hello", "Create a package");
    k_Item("agni run", "Run the current package");
    k_Item("agni help build", "See examples and options for a command");
    k_Heading("Commands");
    k_Item("Project", "new  add  fetch  update  plan  clean");
    k_Item("Development", "check  lint  fix  build  run  test  fmt  doc");
    k_Item("Analysis",
           "explain  guide  examples  api  search  context  inspect  audit  debug-probe  symbolize  bench  fuzz");
    k_Item("Tools", "ui  help  doctor  target  daemon  bind-c  lsp  capabilities");
    k_Item("Registry", "login  logout  publish  yank  owner");
    k_Item("Installation", "upgrade  --version");
    k_Heading("Quick reference");
    k_Item("agni doctor [--verify]", "Check host toolchain and SDK health");
    k_Item("agni target list|add|remove", "Manage local cross-target SDKs");
    k_Item("agni fmt [FILE|DIR|@LIST]...", "Format code, or add --check");
    k_Item("agni explain CODE", "Read about an error or warning");
    k_Item("agni guide [TOPIC]", "Compact rules, aliases and AGENTS template");
    k_Item("agni examples [--id ID]", "List or fetch verified example programs");
    k_Item("agni api SYMBOL", "Inspect a symbol's signature, import and contract");
    k_Item("agni search QUERY", "Search public stdlib and project APIs");
    k_Item("agni context", "Inspect project, dependencies and verification commands");
    k_Item("agni help files", "Standalone inputs, libraries and objects");
    k_Item("agni help projects", "Package paths, features and profiles");
    k_Item("agni help codegen", "Optimization, debugging and sanitizers");
    k_Item("agni help cache", "Incremental builds and daemon settings");
    k_Item("agni help output", "Colors, diagnostics and JSON");
    k_Heading("Common options");
    std::cout << "  -q, --quiet   -v, --verbose   --color=auto|always|never\n"
                 "  --diagnostic-style=auto|short|plain|rich   --format json\n"
                 "  --build-dir PATH   --copy-to PATH   [build] defaults and "
                 "AGNI_BUILD_DIR\n";
}

auto TryCliHelp(int argc, const char* const* argv) -> std::optional<int>
{
    if (argc < 2)
    {
        return std::nullopt;
    }
    const auto k_IsHelp = [](std::string_view arg)
    {
        return arg == "-h" || arg == "--help";
    };
    const std::string_view k_First = argv[1];
    const bool k_Dedicated = k_First == "help" || k_IsHelp(k_First);
    if (!k_Dedicated && (argc < 3 || !k_IsHelp(argv[2]) || !Lookup(k_First)))
    {
        return std::nullopt;
    }
    // These commands have richer domain-specific help. Preserve their own writer.
    if (!k_Dedicated && (k_First == "fmt" || k_First == "bind-c") && std::string_view(argv[2]) == "--help")
    {
        return std::nullopt;
    }
    std::string_view name = k_Dedicated ? std::string_view{} : k_First;
    std::string_view color;
    std::string_view problem;
    for (int i = k_Dedicated ? 2 : 3; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--format" || k_Arg == "--json" || k_Arg == "--stdio" || k_Arg == "--")
        {
            return std::nullopt;
        }
        if (k_Arg.starts_with("--color="))
        {
            if (ValidColorValue(k_Arg.substr(8)))
            {
                color = k_Arg.substr(8);
            }
            else
            {
                problem = "Choose auto, always or never for --color.";
            }
        }
        else if (k_IsHelp(k_Arg) && k_Dedicated && name.empty())
        {
            continue;
        }
        else if (k_Dedicated && name.empty() && !k_Arg.empty() && !k_Arg.starts_with('-'))
        {
            name = k_Arg;
        }
        else
        {
            problem = "Help accepts one topic and an optional color setting.";
        }
    }
    if (!problem.empty())
    {
        return UsageError(problem, color);
    }
    if (name.empty())
    {
        PrintCliHelp(color);
    }
    else if (const auto* topic = Lookup(name))
    {
        ShowTopic(*topic, color);
    }
    else
    {
        return UsageError("Unknown help topic.", color);
    }
    return 0;
}
} // namespace Agni
