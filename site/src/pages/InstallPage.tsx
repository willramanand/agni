import { useEffect, useState } from "react";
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
  if (ua.includes("mac") || ua.includes("linux") || ua.includes("x11")) return "unix";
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
  { id: "unix", label: "Linux / macOS", subtitle: "POSIX shell (sh)" },
  { id: "manual", label: "Manual Downloads", subtitle: "Archives & SHA-256" },
  { id: "source", label: "Build from Source", subtitle: "CMake + Clang" },
];

const RELEASE_ASSETS = [
  {
    platform: "Windows (x64)",
    filename: "agni-<ver>-windows-x64.zip",
    notes: "Prebuilt agni.exe, agnic.exe, fmt-cx.exe, stdlib/, and vendored C libs",
  },
  {
    platform: "Linux (x64)",
    filename: "agni-<ver>-linux-x64.tar.gz",
    notes: "Prebuilt agni, agnic, fmt-cx, stdlib/, and vendored C libs",
  },
  {
    platform: "macOS (Apple Silicon)",
    filename: "agni-<ver>-macos-arm64.tar.gz",
    notes: "Target archive format for arm64 macOS releases",
  },
  {
    platform: "macOS (Intel)",
    filename: "agni-<ver>-macos-x64.tar.gz",
    notes: "Target archive format for x86_64 macOS releases",
  },
  {
    platform: "Checksums",
    filename: "SHA256SUMS.txt",
    notes: "SHA-256 digests (<sha256>  <filename>) verified by all installers and agni upgrade",
  },
];

export function InstallPage() {
  const [activeTab, setActiveTab] = useState<InstallTabId>(detectDefaultTab);

  useEffect(() => {
    document.title = "Install Agni — Agni";
    window.scrollTo({ top: 0 });
  }, []);

  return (
    <div>
      {/* Header */}
      <section className="hero-grid border-b border-border-subtle">
        <div className="mx-auto max-w-5xl px-4 py-12 sm:px-6 sm:py-16">
          <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
            Install Toolchain · Windows, Linux &amp; macOS
          </div>

          <h1 className="mt-4 font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
            Install <span className="agni-gradient-text">Agni</span>
          </h1>
          <p className="mt-3 max-w-2xl text-sm sm:text-base leading-relaxed text-text-secondary">
            Install the <code className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-xs">agni</code>{" "}
            project manager,{" "}
            <code className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-xs">agnic</code>{" "}
            compiler,{" "}
            <code className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-xs">fmt-cx</code>{" "}
            formatter, and full standard library with SHA-256 verification.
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
        <section aria-label="Install methods" className="agni-gradient-border overflow-hidden rounded-2xl">
          <div className="grid grid-cols-2 border-b border-border-subtle bg-surface-muted/60 sm:grid-cols-4">
            {TABS.map((tab) => {
              const isActive = tab.id === activeTab;
              return (
                <button
                  key={tab.id}
                  type="button"
                  onClick={() => setActiveTab(tab.id)}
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
                    Run in PowerShell (Windows 10/11 x64). Downloads the release zip and{" "}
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
                      command={`$env:AGNI_VERSION = "0.5.0"; irm https://agnilang.org/install.ps1 | iex`}
                      language="pwsh"
                    />
                  </div>
                  <div className="rounded-xl border border-border-subtle bg-surface p-4 space-y-2">
                    <div className="font-mono text-xs font-semibold text-agni-orange">
                      Custom install directory
                    </div>
                    <CopyCommandBox
                      command={`$env:AGNI_INSTALL_DIR = "C:\\tools\\agni"; irm https://agnilang.org/install.ps1 | iex`}
                      language="pwsh"
                    />
                  </div>
                </div>

                <div className="rounded-xl border border-border-subtle bg-surface px-4 py-3 text-xs text-text-secondary">
                  <strong className="text-text-primary">Native linking prerequisite:</strong>{" "}
                  Building native binaries on Windows uses the MSVC linker and Windows SDK
                  (Visual Studio Build Tools with &ldquo;Desktop development with C++&rdquo;).
                </div>
              </div>
            ) : null}

            {activeTab === "unix" ? (
              <div className="space-y-5">
                <div>
                  <h2 className="font-display text-xl font-bold text-text-primary">
                    Install on Linux or macOS
                  </h2>
                  <p className="mt-1 text-sm text-text-secondary">
                    POSIX <code className="font-mono text-xs">sh</code> installer. Verifies{" "}
                    <code className="font-mono text-xs">SHA256SUMS.txt</code> via{" "}
                    <code className="font-mono text-xs">sha256sum</code> or{" "}
                    <code className="font-mono text-xs">shasum -a 256</code>, extracts to{" "}
                    <code className="font-mono text-xs">~/.local/share/agni</code>, and links{" "}
                    <code className="font-mono text-xs">agni</code> /{" "}
                    <code className="font-mono text-xs">agnic</code> into{" "}
                    <code className="font-mono text-xs">~/.local/bin</code>.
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
                      command="AGNI_VERSION=0.5.0 curl -fsSL https://agnilang.org/install.sh | sh"
                      language="sh"
                    />
                  </div>
                  <div className="rounded-xl border border-border-subtle bg-surface p-4 space-y-2">
                    <div className="font-mono text-xs font-semibold text-agni-orange">
                      Custom install prefix
                    </div>
                    <CopyCommandBox
                      command="AGNI_INSTALL_DIR=/opt/agni AGNI_BIN_DIR=/usr/local/bin curl -fsSL https://agnilang.org/install.sh | sh"
                      language="sh"
                    />
                  </div>
                </div>

                <div className="rounded-xl border border-border-subtle bg-surface px-4 py-3 text-xs text-text-secondary">
                  <strong className="text-text-primary">Ensure PATH includes ~/.local/bin:</strong>{" "}
                  If <code className="font-mono">agni</code> is not found after installing, add{" "}
                  <code className="font-mono">export PATH=&quot;$HOME/.local/bin:$PATH&quot;</code>{" "}
                  to your shell profile.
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
                      Download the archive for your platform directly from GitHub Releases and verify
                      its SHA-256 checksum before extracting.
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
                    command={`Get-FileHash .\\agni-0.5.0-windows-x64.zip -Algorithm SHA256\nGet-Content .\\SHA256SUMS.txt`}
                    language="pwsh"
                  />
                  <CopyCommandBox
                    label="Verify on Linux / macOS"
                    command={`sha256sum --check --ignore-missing SHA256SUMS.txt\ntar -xzf agni-0.5.0-linux-x64.tar.gz -C ~/.local/share/agni`}
                    language="sh"
                  />
                </div>

                <div className="rounded-xl border border-border-subtle bg-surface p-4 text-xs text-text-secondary">
                  <div className="font-mono font-semibold text-text-primary mb-1.5">
                    Archive layout (extracts directly into install root):
                  </div>
                  <code className="font-mono text-text-secondary">
                    bin/agni(.exe), bin/agnic(.exe), bin/fmt-cx(.exe), stdlib/, lib/, share/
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
                      Requires Git, CMake 3.25+, Ninja, LLVM/Clang 23.1.x, and Python 3 (plus
                      Visual Studio Build Tools on Windows).
                    </p>
                  </div>
                  <a
                    href={REPO_URL}
                    target="_blank"
                    rel="noreferrer"
                    className="inline-flex shrink-0 items-center gap-1.5 rounded-xl border border-border-subtle bg-surface px-4 py-2 text-xs font-semibold text-text-primary hover:border-agni-orange/60 transition"
                  >
                    willramanand/agni ↗
                  </a>
                </div>

                <CopyCommandBox
                  label="Windows (PowerShell)"
                  command={`git clone https://github.com/willramanand/agni.git\ncd agni\npwsh -File scripts/build.ps1 Release -SkipTests\ncmake --install build-release --prefix "$env:LOCALAPPDATA\\agni"`}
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
              Confirm <code className="font-mono text-xs">agni</code> and{" "}
              <code className="font-mono text-xs">agnic</code> are on your{" "}
              <code className="font-mono text-xs">PATH</code>:
            </p>
            <CopyCommandBox command={`agni --version\nagnic --version`} language="sh" />
          </div>

          <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-4">
            <div className="font-mono text-xs uppercase tracking-widest text-agni-orange">
              2 · Hello World
            </div>
            <h2 className="font-display text-xl font-bold text-text-primary">
              Create &amp; run your first project
            </h2>
            <p className="text-sm text-text-secondary">
              Scaffold an <code className="font-mono text-xs">agni.toml</code> project and run it
              in one step:
            </p>
            <CopyCommandBox
              command={`agni new hello\ncd hello\nagni run`}
              language="sh"
            />
          </div>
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
              to="/docs/02-toolchain"
              className="text-xs font-semibold text-agni-orange hover:underline shrink-0"
            >
              Read Toolchain Docs →
            </Link>
          </div>

          <p className="max-w-3xl text-sm leading-relaxed text-text-secondary">
            Once installed, you do not need to re-run the install script.{" "}
            <code className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-xs">
              agni upgrade
            </code>{" "}
            (or alias{" "}
            <code className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-xs">
              agni self-update
            </code>
            ) fetches the latest GitHub Release from{" "}
            <code className="font-mono text-xs">willramanand/agni</code>, verifies{" "}
            <code className="font-mono text-xs">SHA256SUMS.txt</code>, and atomically replaces{" "}
            <code className="font-mono text-xs">agni</code>,{" "}
            <code className="font-mono text-xs">agnic</code>, and{" "}
            <code className="font-mono text-xs">stdlib/</code> in place.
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
              label="Install or switch to specific version"
              command="agni upgrade --version 0.5.0"
              language="sh"
            />
            <CopyCommandBox
              label="Force reinstall current version"
              command="agni upgrade --force"
              language="sh"
            />
          </div>
        </section>
      </div>
    </div>
  );
}
