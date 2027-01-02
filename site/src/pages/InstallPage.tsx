import { useEffect, useRef, useState } from "react";
import { Link } from "react-router-dom";
import { highlightCode } from "../lib/highlight.tsx";

type InstallTabId = "windows" | "unix" | "manual" | "source";

const RELEASES_URL = "https://github.com/willramanand/agni/releases";
const LATEST_RELEASE_URL = "https://github.com/willramanand/agni/releases/latest";
const REPO_URL = "https://github.com/willramanand/agni";

function detectDefaultTab(): InstallTabId {
  if (typeof navigator === "undefined") return "windows";
  const ua = (navigator.userAgent || "").toLowerCase();
  if (ua.includes("windows")) return "windows";
  if (ua.includes("mac")) return "manual";
  if (ua.includes("linux") || ua.includes("x11")) return "unix";
  return "windows";
}

function CopyCommandBox({
  label,
  command,
  language = "sh",
}: {
  label?: string;
  command: string;
  language?: string;
}) {
  const [copied, setCopied] = useState(false);

  async function handleCopy() {
    try {
      await navigator.clipboard.writeText(command);
      setCopied(true);
      window.setTimeout(() => setCopied(false), 1600);
    } catch {
      // ignore clipboard errors
    }
  }

  return (
    <div className="overflow-hidden rounded-xl border border-neutral-700 bg-neutral-900">
      {label ? (
        <div className="flex items-center justify-between border-b border-neutral-800 bg-neutral-800/80 px-3.5 py-2">
          <span className="font-mono text-[11px] font-semibold uppercase tracking-wider text-agni-orange">
            {label}
          </span>
          <button
            type="button"
            onClick={() => void handleCopy()}
            className="rounded-md border border-neutral-600 bg-neutral-800 px-2.5 py-0.5 text-[11px] font-medium text-neutral-200 hover:border-agni-orange hover:text-white transition"
          >
            {copied ? "Copied" : "Copy"}
          </button>
        </div>
      ) : null}
      <div className="flex items-center justify-between gap-3 px-4 py-3">
        <pre className="min-w-0 flex-1 overflow-x-auto font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
          <code>{highlightCode(command, language)}</code>
        </pre>
        {!label ? (
          <button
            type="button"
            onClick={() => void handleCopy()}
            className="shrink-0 rounded-md border border-neutral-600 bg-neutral-800 px-2.5 py-1 text-[11px] font-medium text-neutral-200 hover:border-agni-orange hover:text-white transition"
          >
            {copied ? "Copied" : "Copy"}
          </button>
        ) : null}
      </div>
    </div>
  );
}

const TABS: { id: InstallTabId; label: string; subtitle: string }[] = [
  { id: "windows", label: "Windows PowerShell", subtitle: "Windows 10/11 x64" },
  { id: "unix", label: "Linux x64", subtitle: "POSIX shell (sh)" },
  { id: "manual", label: "Manual Downloads", subtitle: "Archives & SHA-256" },
  { id: "source", label: "Build from Source", subtitle: "CMake + Clang" },
];

const RELEASE_ASSETS = [
  {
    platform: "Windows (x64, Portable UCRT)",
    filename: "agni-<ver>-portable-windows-x64-ucrt.zip",
    notes: "Self-contained portable archive (private LLVM/Clang/LLD + UCRT SDK + 11 vendored libs; no Visual Studio or VC Redistributable)",
  },
  {
    platform: "Linux (x64, Portable)",
    filename: "agni-<ver>-portable-linux-x64-gnu.tar.gz",
    notes: "Self-contained portable archive (private LLVM/Clang/LLD + glibc SDK + 11 vendored libs; no system LLVM required)",
  },
  {
    platform: "Linux (ARM64, Portable)",
    filename: "agni-<ver>-portable-linux-arm64-gnu.tar.gz",
    notes: "Self-contained portable archive for native Linux ARM64 hosts (private LLVM/Clang/LLD + glibc SDK + 11 vendored libs)",
  },
  {
    platform: "Windows (x64, Legacy MSVC)",
    filename: "agni-<ver>-windows-x64.zip",
    notes: "bin/agni.exe, standard library, debugger support and native libraries (requires host LLVM 23 + MSVC Build Tools)",
  },
  {
    platform: "Linux (x64, Legacy)",
    filename: "agni-<ver>-linux-x64.tar.gz",
    notes: "bin/agni, standard library, debugger support and native libraries (requires host LLVM 23 + GCC/glibc dev)",
  },
  {
    platform: "Checksums & SBOM",
    filename: "SHA256SUMS.txt / SHA256SUMS-portable.txt",
    notes: "SHA-256 digests (<sha256>  <filename>) and SPDX SBOM (sbom.spdx.json) verified by installers and agni upgrade",
  },
];

export function InstallPage() {
  const [activeTab, setActiveTab] = useState<InstallTabId>("windows");
  const userSelectedTab = useRef(false);

  useEffect(() => {
    window.scrollTo({ top: 0 });
    if (!userSelectedTab.current) {
      setActiveTab(detectDefaultTab());
    }
  }, []);

  function selectTab(tab: InstallTabId) {
    userSelectedTab.current = true;
    setActiveTab(tab);
  }

  return (
    <main id="main-content">
      {/* Header */}
      <section className="hero-grid border-b border-border-subtle">
        <div className="mx-auto max-w-5xl px-4 py-12 sm:px-6 sm:py-16">
          <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
            Install the Agni toolchain
          </div>

          <h1 className="mt-4 font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
            Install <span className="agni-gradient-text">Agni</span>
          </h1>
          <p className="mt-3 max-w-2xl text-sm sm:text-base leading-relaxed text-text-secondary">
            The <code className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-xs">agni</code>{" "}
            executable includes the compiler, package manager, formatter and language server.
            Keep the executable and libraries together. Choose a release with an archive for
            your operating system and architecture.
          </p>

          <div className="mt-6 flex flex-wrap items-center gap-3">
            <a
              href={LATEST_RELEASE_URL}
              target="_blank"
              rel="noreferrer"
              className="agni-btn-chamfer px-5 py-2.5 text-sm"
            >
              Latest GitHub Release ↗
            </a>
            <a
              href={RELEASES_URL}
              target="_blank"
              rel="noreferrer"
              className="inline-flex items-center gap-1.5 rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-medium text-text-primary hover:border-agni-orange/60 transition"
            >
              All Releases ↗
            </a>
            <Link
              to="/docs/02-toolchain"
              className="inline-flex items-center gap-1.5 rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
            >
              Toolchain Manual →
            </Link>
          </div>
        </div>
      </section>

      {/* Main Content */}
      <div className="mx-auto max-w-5xl space-y-12 px-4 py-10 sm:px-6 sm:py-14">
        {/* OS Selector + Install Instructions */}
        <details className="rounded-xl border border-border-subtle bg-surface-elevated px-4 py-3 text-xs text-text-secondary">
          <summary className="cursor-pointer font-mono text-xs font-semibold text-text-primary hover:text-agni-orange">
            Quick commands for both platforms (Windows PowerShell &amp; Linux x64)
          </summary>
          <div className="mt-3 grid gap-3 sm:grid-cols-2">
            <CopyCommandBox
              label="Windows PowerShell (x64)"
              command="irm https://agnilang.org/install.ps1 | iex"
              language="pwsh"
            />
            <CopyCommandBox
              label="Linux x64 (POSIX sh)"
              command="curl -fsSL https://agnilang.org/install.sh | sh"
              language="sh"
            />
          </div>
        </details>

        <section aria-label="Install methods" className="agni-gradient-border overflow-hidden rounded-2xl">
          <div className="grid grid-cols-2 border-b border-border-subtle bg-surface-muted/60 sm:grid-cols-4">
            {TABS.map((tab) => {
              const isActive = tab.id === activeTab;
              return (
                <button
                  key={tab.id}
                  type="button"
                  onClick={() => selectTab(tab.id)}
                  className={`flex flex-col items-start px-4 py-3 text-left transition border-b-2 ${
                    isActive
                      ? "border-agni-orange bg-surface-elevated text-text-primary"
                      : "border-transparent text-text-secondary hover:bg-surface-elevated/50 hover:text-text-primary"
                  }`}
                >
                  <span className="font-display text-sm font-bold">{tab.label}</span>
                  <span className="font-mono text-[11px] text-text-muted">{tab.subtitle}</span>
                </button>
              );
            })}
          </div>

          <div className="bg-surface-elevated p-5 sm:p-7 space-y-6">
            {activeTab === "windows" ? (
              <div className="space-y-5">
                <div>
                  <h2 className="font-display text-xl font-bold text-text-primary">
                    Install on Windows with PowerShell
                  </h2>
                  <p className="mt-1 text-sm text-text-secondary">
                    Run the installer in PowerShell on Windows x64. It downloads the release ZIP and{" "}
                    <code className="font-mono text-xs">SHA256SUMS.txt</code>, verifies the SHA-256
                    digest, extracts to{" "}
                    <code className="font-mono text-xs">%LOCALAPPDATA%\agni</code>, and adds{" "}
                    <code className="font-mono text-xs">bin</code> to your User{" "}
                    <code className="font-mono text-xs">PATH</code>.
                  </p>
                </div>

                <CopyCommandBox
                  label="PowerShell One-Liner"
                  command="irm https://agnilang.org/install.ps1 | iex"
                  language="pwsh"
                />

                <div className="grid gap-4 sm:grid-cols-2">
                  <div className="rounded-xl border border-border-subtle bg-surface p-4 space-y-2">
                    <div className="font-mono text-xs font-semibold text-agni-orange">
                      Pin a specific version
                    </div>
                    <CopyCommandBox
                      command={`$env:AGNI_VERSION = Read-Host "Release version"\nirm https://agnilang.org/install.ps1 | iex`}
                      language="pwsh"
                    />
                  </div>
                  <div className="rounded-xl border border-border-subtle bg-surface p-4 space-y-2">
                    <div className="font-mono text-xs font-semibold text-agni-orange">
                      Custom install directory
                    </div>
                    <CopyCommandBox
                      command={`$env:AGNI_INSTALL_DIR = "C:\\tools\\agni"\nirm https://agnilang.org/install.ps1 | iex`}
                      language="pwsh"
                    />
                  </div>
                </div>

                <div className="rounded-xl border border-border-subtle bg-surface px-4 py-3 text-xs text-text-secondary">
                  <strong className="text-text-primary">For native builds</strong>{" "}
                  install LLVM 23, Visual Studio C++ Build Tools and a Windows SDK. Agni links
                  with LLVM’s lld-link and the MSVC runtime. For custom SDK layouts, use an
                  x64 Developer Command Prompt.
                </div>
              </div>
            ) : null}

            {activeTab === "unix" ? (
              <div className="space-y-5">
                <div>
                  <h2 className="font-display text-xl font-bold text-text-primary">
                    Install on Linux x64
                  </h2>
                  <p className="mt-1 text-sm text-text-secondary">
                    The POSIX installer verifies the archive digest against{" "}
                    <code className="font-mono text-xs">SHA256SUMS.txt</code>, installs under{" "}
                    <code className="font-mono text-xs">~/.local/share/agni</code>, and tries to link{" "}
                    <code className="font-mono text-xs">agni</code> in{" "}
                    <code className="font-mono text-xs">~/.local/bin</code>.
                    The published binaries target Windows x64 and Linux x64.
                    Linux x64 native builds require LLVM 23, Clang 23, LLD 23 and GCC and libc
                    development files. Install libclang 23 with resource headers for C bindings.
                  </p>
                </div>

                <CopyCommandBox
                  label="Shell One-Liner"
                  command="curl -fsSL https://agnilang.org/install.sh | sh"
                  language="sh"
                />

                <div className="grid gap-4 sm:grid-cols-2">
                  <div className="rounded-xl border border-border-subtle bg-surface p-4 space-y-2">
                    <div className="font-mono text-xs font-semibold text-agni-orange">
                      Pin a specific version
                    </div>
                    <CopyCommandBox
                      command={`printf 'Release version: '\nread -r version\ncurl -fsSL https://agnilang.org/install.sh | AGNI_VERSION="$version" sh`}
                      language="sh"
                    />
                  </div>
                  <div className="rounded-xl border border-border-subtle bg-surface p-4 space-y-2">
                    <div className="font-mono text-xs font-semibold text-agni-orange">
                      Custom install prefix
                    </div>
                    <CopyCommandBox
                      command={`curl -fsSL https://agnilang.org/install.sh | AGNI_INSTALL_DIR="$HOME/tools/agni" AGNI_BIN_DIR="$HOME/.local/bin" sh`}
                      language="sh"
                    />
                  </div>
                </div>

                <div className="rounded-xl border border-border-subtle bg-surface px-4 py-3 text-xs text-text-secondary">
                  <strong className="text-text-primary">Use the directory printed by the installer</strong> for{" "}
                  <code className="font-mono">PATH</code>. If you installed the default link, add{" "}
                  <code className="font-mono">export PATH=&quot;$HOME/.local/bin:$PATH&quot;</code>{" "}
                  to your shell profile. If another file already owns the link, use the installation’s{" "}
                  <code className="font-mono">bin</code> directory instead.
                </div>
              </div>
            ) : null}

            {activeTab === "manual" ? (
              <div className="space-y-5">
                <div className="flex flex-col gap-3 sm:flex-row sm:items-center sm:justify-between">
                  <div>
                    <h2 className="font-display text-xl font-bold text-text-primary">
                      Manual Archive Downloads &amp; Checksums
                    </h2>
                    <p className="mt-1 text-sm text-text-secondary">
                      Download the archive for your platform from GitHub Releases and
                      download SHA256SUMS.txt from the same release. Compare the digest for your
                      exact filename before extracting the full archive into a dedicated directory.
                      Add its bin directory to PATH.
                    </p>
                  </div>
                  <a
                    href={RELEASES_URL}
                    target="_blank"
                    rel="noreferrer"
                    className="agni-btn-chamfer shrink-0 px-4 py-2 text-xs"
                  >
                    Open GitHub Releases ↗
                  </a>
                </div>

                <div className="overflow-x-auto rounded-xl border border-border-subtle">
                  <table className="w-full text-left text-xs sm:text-sm">
                    <thead className="border-b border-border-subtle bg-surface-muted/70 font-mono text-[11px] uppercase tracking-wider text-text-muted">
                      <tr>
                        <th className="px-4 py-3">Platform</th>
                        <th className="px-4 py-3">Release Asset</th>
                        <th className="px-4 py-3">Contents</th>
                      </tr>
                    </thead>
                    <tbody className="divide-y divide-border-subtle/70 bg-surface">
                      {RELEASE_ASSETS.map((asset) => (
                        <tr key={asset.filename}>
                          <td className="px-4 py-3 font-medium text-text-primary whitespace-nowrap">
                            {asset.platform}
                          </td>
                          <td className="px-4 py-3 font-mono text-xs text-agni-orange whitespace-nowrap">
                            {asset.filename}
                          </td>
                          <td className="px-4 py-3 text-xs text-text-secondary">{asset.notes}</td>
                        </tr>
                      ))}
                    </tbody>
                  </table>
                </div>

                <div className="grid gap-4 sm:grid-cols-2">
                  <CopyCommandBox
                    label="Verify on Windows (PowerShell)"
                    command={`Get-FileHash .\\agni-*-windows-x64.zip -Algorithm SHA256\nGet-Content .\\SHA256SUMS.txt`}
                    language="pwsh"
                  />
                  <CopyCommandBox
                    label="Verify on Linux x64"
                    command={`if command -v sha256sum >/dev/null; then sha256sum agni-*.tar.gz; else shasum -a 256 agni-*.tar.gz; fi\ncat SHA256SUMS.txt`}
                    language="sh"
                  />
                </div>

                <div className="rounded-xl border border-border-subtle bg-surface p-4 text-xs text-text-secondary">
                  <div className="font-mono font-semibold text-text-primary mb-1.5">
                    Release archive contents
                  </div>
                  <code className="font-mono text-text-secondary">
                    bin/agni (bin/agni.exe on Windows), share/agni/stdlib/, share/agni/debug/, lib/agni/vendor/, share/licenses/agni/
                  </code>
                </div>
              </div>
            ) : null}

            {activeTab === "source" ? (
              <div className="space-y-5">
                <div className="flex flex-col gap-3 sm:flex-row sm:items-center sm:justify-between">
                  <div>
                    <h2 className="font-display text-xl font-bold text-text-primary">
                      Build &amp; Stage from Source
                    </h2>
                    <p className="mt-1 text-sm text-text-secondary">
                      Use Git, CMake 3.25+, Ninja and Python 3.11 or newer. Windows builds use LLVM 23.1.1,
                      Visual Studio C++ Build Tools and a Windows SDK. Linux builds use Clang 23.1.6
                      with native headers and a linker. Add the installed bin directory to PATH.
                    </p>
                  </div>
                  <a
                    href={`${REPO_URL}#build-the-toolchain`}
                    target="_blank"
                    rel="noreferrer"
                    className="inline-flex shrink-0 items-center gap-1.5 rounded-xl border border-border-subtle bg-surface px-4 py-2 text-xs font-semibold text-text-primary hover:border-agni-orange/60 transition"
                  >
                    Build instructions ↗
                  </a>
                </div>

                <CopyCommandBox
                  label="Windows (PowerShell)"
                  command={`git clone https://github.com/willramanand/agni.git\ncd agni\npwsh -File scripts/build.ps1 -Configuration Release -SkipTests\ncmake --install build-release --prefix "$env:LOCALAPPDATA\\agni"`}
                  language="pwsh"
                />

                <CopyCommandBox
                  label="Linux (Bash)"
                  command={`git clone https://github.com/willramanand/agni.git\ncd agni\nbash scripts/build-linux.sh --skip-tests Release\ncmake --install build-linux-release --prefix ~/.local/share/agni`}
                  language="sh"
                />
              </div>
            ) : null}
          </div>
        </section>

        {/* Verify & First Project */}
        <section className="grid gap-6 md:grid-cols-2">
          <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-4">
            <div className="font-mono text-xs uppercase tracking-widest text-agni-orange">
              1 · Verify Installation
            </div>
            <h2 className="font-display text-xl font-bold text-text-primary">
              Check your toolchain version
            </h2>
            <p className="text-sm text-text-secondary">
              Open a new terminal and check that <code className="font-mono text-xs">agni</code>{" "}
              is on your <code className="font-mono text-xs">PATH</code>. The capabilities report lists
              this compiler’s host, features and{" "}
              <Link className="font-medium text-agni-orange hover:underline" to="/docs/12-targets#--target-and-capabilities">
                target profiles
              </Link>. Only the host profile can link an executable.
            </p>
            <CopyCommandBox command={`agni --version\nagni --help\nagni capabilities --format json`} language="sh" />
          </div>

          <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-4">
            <div className="font-mono text-xs uppercase tracking-widest text-agni-orange">
              2 · First project
            </div>
            <h2 className="font-display text-xl font-bold text-text-primary">
              Create &amp; run your first project
            </h2>
            <p className="text-sm text-text-secondary">
              The new program exits with status zero and no output. In an interactive terminal,
              run <code className="font-mono text-xs">agni</code> or{" "}
              <code className="font-mono text-xs">agni ui</code> here to open the{" "}
              <Link className="font-medium text-agni-orange hover:underline" to="/docs/02-toolchain#terminal-menu">
                terminal menu
              </Link>. Choose a row with the arrow keys or mouse wheel. Press ? or click Guide for help,
              then Esc or Back to return. Press Enter or click Launch to run the selected action.
            </p>
            <CopyCommandBox
              command={`agni new hello\ncd hello\nagni check\nagni run`}
              language="sh"
            />
          </div>
        </section>

        <section className="grid items-center gap-5 rounded-2xl border border-border-subtle bg-surface-elevated p-6 md:grid-cols-2">
          <div className="space-y-2">
            <h2 className="font-display text-xl font-bold text-text-primary">Read errors and warnings</h2>
            <p className="text-sm leading-relaxed text-text-secondary">
              In your project, show the source around each diagnostic in plain text. Use{" "}
              <code className="font-mono text-xs">agni explain</code> with the code you see, or search the{" "}
              <Link className="font-medium text-agni-orange hover:underline" to="/errors">
                diagnostic index
              </Link>.
            </p>
            <p className="text-sm leading-relaxed text-text-secondary">
              Set <code className="font-mono text-xs">AGNI_COLOR=never</code> before opening the
              menu to turn off color. For scripts, use explicit commands and{" "}
              <Link className="font-medium text-agni-orange hover:underline" to="/docs/02-toolchain#color-and-diagnostics">
                JSON output
              </Link>.
            </p>
          </div>
          <CopyCommandBox
            label="Source spans and code lookup"
            command={`agni check --diagnostic-style=rich --color=never\nagni explain E0202`}
            language="sh"
          />
        </section>

        {/* Self-Update (`agni upgrade`) */}
        <section
          id="upgrade"
          className="scroll-mt-24 rounded-2xl border border-border-subtle bg-surface-elevated p-6 sm:p-8 space-y-5"
        >
          <div className="flex flex-col gap-3 sm:flex-row sm:items-center sm:justify-between">
            <div>
              <div className="inline-flex items-center gap-2 rounded-md border border-agni-orange/35 bg-agni-orange/10 px-2.5 py-0.5 font-mono text-[11px] font-semibold text-agni-orange">
                Built-in Self-Updater
              </div>
              <h2 className="mt-2 font-display text-2xl font-bold text-text-primary">
                Keep Agni up to date with <code className="font-mono text-agni-orange">agni upgrade</code>
              </h2>
            </div>
            <Link
              to="/docs/02-toolchain#agni-upgrade"
              className="text-xs font-semibold text-agni-orange hover:underline shrink-0"
            >
              Read the upgrade guide →
            </Link>
          </div>

          <p className="max-w-3xl text-sm leading-relaxed text-text-secondary">
            Run <code className="font-mono text-xs">agni upgrade --check</code> to check for an update.
            The upgrade command verifies the archive against{" "}
            <code className="font-mono text-xs">SHA256SUMS.txt</code> before replacing the
            installed executable and matching libraries. Choose a version from the published
            release assets for your platform.
          </p>

          <div className="grid gap-4 md:grid-cols-2">
            <CopyCommandBox
              label="Upgrade to latest release"
              command="agni upgrade"
              language="sh"
            />
            <CopyCommandBox
              label="Check without installing"
              command="agni upgrade --check"
              language="sh"
            />
            <CopyCommandBox
              label="See how to select a version"
              command="agni upgrade --help"
              language="sh"
            />
            <CopyCommandBox
              label="Force installation of the selected release"
              command="agni upgrade --force"
              language="sh"
            />
          </div>
        </section>

        {/* Next Steps */}
        <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6">
          <h2 className="font-display text-lg font-bold text-text-primary">Next steps</h2>
          <div className="mt-4 flex flex-wrap items-center gap-3 text-sm">
            <Link to="/examples/basics-hello" className="agni-btn-chamfer px-4 py-2 text-xs sm:text-sm">
              See Hello World
            </Link>
            <Link
              to="/tour"
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2 text-xs sm:text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
            >
              Take the Language Tour →
            </Link>
            <Link
              to="/learn"
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2 text-xs sm:text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
            >
              Guided Learning Paths
            </Link>
            <Link
              to="/support"
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2 text-xs sm:text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
            >
              Platform Support Matrix
            </Link>
          </div>
        </section>
      </div>
    </main>
  );
}
