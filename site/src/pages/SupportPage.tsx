import { useEffect } from "react";
import { Link } from "react-router-dom";

type EvidenceLevel =
  | "declared"
  | "type-checked"
  | "native-built"
  | "runtime-tested"
  | "unknown";

const LEVEL_STYLES: Record<EvidenceLevel, { label: string; className: string }> = {
  "runtime-tested": {
    label: "runtime-tested",
    className: "border-emerald-500/40 bg-emerald-500/10 text-emerald-700 dark:text-emerald-300",
  },
  "native-built": {
    label: "native-built",
    className: "border-sky-500/40 bg-sky-500/10 text-sky-700 dark:text-sky-300",
  },
  "type-checked": {
    label: "type-checked",
    className: "border-amber-500/40 bg-amber-500/10 text-amber-700 dark:text-amber-300",
  },
  declared: {
    label: "declared",
    className: "border-border-subtle bg-surface-muted text-text-secondary",
  },
  unknown: {
    label: "unknown",
    className: "border-border-subtle bg-surface text-text-muted",
  },
};

function LevelBadge({ level }: { level: EvidenceLevel }) {
  const s = LEVEL_STYLES[level];
  return (
    <span className={`inline-flex rounded-full border px-2.5 py-0.5 font-mono text-[11px] font-semibold ${s.className}`}>
      {s.label}
    </span>
  );
}

const PLATFORM_ROWS: {
  target: string;
  archive: string;
  status: EvidenceLevel;
  notes: string;
}[] = [
  {
    target: "Windows x64 (MSVC / lld-link)",
    archive: "agni-<ver>-windows-x64.zip",
    status: "runtime-tested",
    notes: "Primary host target. Requires LLVM 23, VS C++ Build Tools, and Windows SDK for native linking.",
  },
  {
    target: "Linux x64 (glibc / Clang 23)",
    archive: "agni-<ver>-linux-x64.tar.gz",
    status: "runtime-tested",
    notes: "Primary host target. Requires Clang 23, LLD 23, GCC/libc dev headers, and libclang 23 for bind-c.",
  },
  {
    target: "Non-host cross-target object emission",
    archive: "object (.o / .obj) only",
    status: "native-built",
    notes: "Cross-target checking and object emission are supported; linking requires a matching host profile.",
  },
  {
    target: "macOS (ARM64 / x64)",
    archive: "No prebuilt archive in snapshot",
    status: "unknown",
    notes: "Not published in current release archives. Unknown does not imply permanent incompatibility.",
  },
  {
    target: "WebAssembly / embedded targets",
    archive: "No prebuilt archive in snapshot",
    status: "unknown",
    notes: "Unverified in this release snapshot. Check agni capabilities --format json on your toolchain.",
  },
];

const FEATURE_ROWS: {
  area: string;
  windowsX64: EvidenceLevel;
  linuxX64: EvidenceLevel;
  crossCheck: EvidenceLevel;
  docPath: string;
}[] = [
  {
    area: "Ownership, borrowing, `from` return sources",
    windowsX64: "runtime-tested",
    linuxX64: "runtime-tested",
    crossCheck: "type-checked",
    docPath: "/docs/05-ownership",
  },
  {
    area: "Typed errors (`fails` / `try` / `wraps`)",
    windowsX64: "runtime-tested",
    linuxX64: "runtime-tested",
    crossCheck: "type-checked",
    docPath: "/docs/09-errors",
  },
  {
    area: "Interfaces, generics, const generics (limited)",
    windowsX64: "runtime-tested",
    linuxX64: "runtime-tested",
    crossCheck: "type-checked",
    docPath: "/docs/04-structs-methods",
  },
  {
    area: "C ABI interop & host C runtime calls",
    windowsX64: "runtime-tested",
    linuxX64: "runtime-tested",
    crossCheck: "type-checked",
    docPath: "/docs/17-c-interop",
  },
  {
    area: "C header bindings (`agni bind-c` + libclang)",
    windowsX64: "runtime-tested",
    linuxX64: "runtime-tested",
    crossCheck: "declared",
    docPath: "/docs/25-native-interop",
  },
  {
    area: "Native threads, scopes & atomics",
    windowsX64: "runtime-tested",
    linuxX64: "runtime-tested",
    crossCheck: "type-checked",
    docPath: "/docs/23-threads",
  },
  {
    area: "Async functions & local tasks (limited)",
    windowsX64: "runtime-tested",
    linuxX64: "runtime-tested",
    crossCheck: "type-checked",
    docPath: "/docs/26-async",
  },
  {
    area: "SIMD operations",
    windowsX64: "runtime-tested",
    linuxX64: "runtime-tested",
    crossCheck: "type-checked",
    docPath: "/docs/24-simd",
  },
  {
    area: "Optional Veyl UIX SDK 2 integration",
    windowsX64: "runtime-tested",
    linuxX64: "runtime-tested",
    crossCheck: "declared",
    docPath: "/docs/02-toolchain#optional-veyl-uix-projects",
  },
  {
    area: "Registry package installs (`pkg.agnilang.org`)",
    windowsX64: "declared",
    linuxX64: "declared",
    crossCheck: "unknown",
    docPath: "/ecosystem",
  },
];

export function SupportPage() {
  useEffect(() => {
    document.title = "Platform & Feature Support Matrix — Agni";
    window.scrollTo({ top: 0 });
  }, []);

  return (
    <main className="mx-auto max-w-6xl px-4 py-10 sm:px-6 sm:py-14 space-y-10">
      <section className="space-y-4">
        <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
          Support Matrix
        </div>
        <h1 className="font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
          Platform &amp; Feature <span className="agni-gradient-text">Support</span>
        </h1>
        <p className="max-w-3xl text-base text-text-secondary leading-relaxed">
          Evidence levels distinguish what is declared in metadata from what is type-checked,
          native-built, runtime-tested, or currently unknown. An <strong>unknown</strong> cell
          means this snapshot lacks verification evidence — it does not mean failure or permanent
          exclusion.
        </p>

        <div className="flex flex-wrap gap-2 pt-1">
          {(["runtime-tested", "native-built", "type-checked", "declared", "unknown"] as EvidenceLevel[]).map(
            (lvl) => (
              <LevelBadge key={lvl} level={lvl} />
            ),
          )}
        </div>
      </section>

      <section className="rounded-2xl border border-border-subtle bg-surface-elevated overflow-hidden">
        <div className="border-b border-border-subtle px-6 py-4">
          <h2 className="font-display text-xl font-bold text-text-primary">Target platforms</h2>
        </div>
        <div className="overflow-x-auto">
          <table className="w-full text-left text-sm">
            <thead className="border-b border-border-subtle bg-surface-muted/60 font-mono text-[11px] uppercase tracking-wider text-text-muted">
              <tr>
                <th className="px-6 py-3">Platform / Profile</th>
                <th className="px-6 py-3">Archive</th>
                <th className="px-6 py-3">Evidence</th>
                <th className="px-6 py-3">Notes</th>
              </tr>
            </thead>
            <tbody className="divide-y divide-border-subtle/70">
              {PLATFORM_ROWS.map((row) => (
                <tr key={row.target}>
                  <td className="px-6 py-3.5 font-medium text-text-primary">{row.target}</td>
                  <td className="px-6 py-3.5 font-mono text-xs text-text-secondary">{row.archive}</td>
                  <td className="px-6 py-3.5">
                    <LevelBadge level={row.status} />
                  </td>
                  <td className="px-6 py-3.5 text-xs text-text-secondary">{row.notes}</td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      </section>

      <section className="rounded-2xl border border-border-subtle bg-surface-elevated overflow-hidden">
        <div className="border-b border-border-subtle px-6 py-4">
          <h2 className="font-display text-xl font-bold text-text-primary">Feature matrix</h2>
        </div>
        <div className="overflow-x-auto">
          <table className="w-full text-left text-sm">
            <thead className="border-b border-border-subtle bg-surface-muted/60 font-mono text-[11px] uppercase tracking-wider text-text-muted">
              <tr>
                <th className="px-6 py-3">Feature Area</th>
                <th className="px-6 py-3">Windows x64</th>
                <th className="px-6 py-3">Linux x64</th>
                <th className="px-6 py-3">Cross-target</th>
                <th className="px-6 py-3">Docs</th>
              </tr>
            </thead>
            <tbody className="divide-y divide-border-subtle/70">
              {FEATURE_ROWS.map((row) => (
                <tr key={row.area}>
                  <td className="px-6 py-3 font-medium text-text-primary">{row.area}</td>
                  <td className="px-6 py-3">
                    <LevelBadge level={row.windowsX64} />
                  </td>
                  <td className="px-6 py-3">
                    <LevelBadge level={row.linuxX64} />
                  </td>
                  <td className="px-6 py-3">
                    <LevelBadge level={row.crossCheck} />
                  </td>
                  <td className="px-6 py-3">
                    <Link to={row.docPath} className="text-xs font-semibold text-agni-orange hover:underline">
                      Read →
                    </Link>
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      </section>
    </main>
  );
}
