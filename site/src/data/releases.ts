export interface ReleaseEntry {
  version: string;
  label: string;
  status: "current-snapshot" | "historical";
  summary: string;
  highlights: string[];
  assets: {
    platform: string;
    filename: string;
    url: string;
  }[];
  releaseUrl: string;
  changelogUrl: string;
}

export const CURRENT_RELEASE_VERSION = "0.9.0";

export const RELEASES: ReleaseEntry[] = [
  {
    version: "0.9.0",
    label: "Agni 0.9.0",
    status: "current-snapshot",
    summary:
      "Latest changelog entry in this documentation snapshot. Focuses on zero-lint-diagnostic consumer verification, checked numeric bounds in lint, and slice-to-list copying helpers.",
    highlights: [
      "Copy slices into independent lists and prove integer bounds in lint analysis.",
      "Retain checked numeric bounds inside long dispatch chains.",
      "Exercise consumers against packages with zero lint diagnostics.",
    ],
    assets: [
      {
        platform: "Windows x64",
        filename: "agni-0.9.0-windows-x64.zip",
        url: "https://github.com/willramanand/agni/releases/tag/v0.9.0",
      },
      {
        platform: "Linux x64",
        filename: "agni-0.9.0-linux-x64.tar.gz",
        url: "https://github.com/willramanand/agni/releases/tag/v0.9.0",
      },
      {
        platform: "Checksums",
        filename: "SHA256SUMS.txt",
        url: "https://github.com/willramanand/agni/releases/tag/v0.9.0",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.9.0",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#090",
  },
  {
    version: "0.8.0",
    label: "Agni 0.8.0",
    status: "historical",
    summary:
      "Typed SQL column kinds, separated async state transitions, cross-target binding fixes, and verified Veyl sample pins.",
    highlights: [
      "Breaking (std): typed SQL column kinds and separated async state transitions.",
      "Keep Windows COM HRESULT signed and 32-bit under LP64 cross-checks.",
      "Verified mutable callback state and short-circuiting against pinned packages.",
    ],
    assets: [
      {
        platform: "Windows x64",
        filename: "agni-0.8.0-windows-x64.zip",
        url: "https://github.com/willramanand/agni/releases/tag/v0.8.0",
      },
      {
        platform: "Linux x64",
        filename: "agni-0.8.0-linux-x64.tar.gz",
        url: "https://github.com/willramanand/agni/releases/tag/v0.8.0",
      },
      {
        platform: "Checksums",
        filename: "SHA256SUMS.txt",
        url: "https://github.com/willramanand/agni/releases/tag/v0.8.0",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.8.0",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#080",
  },
  {
    version: "0.7.0",
    label: "Agni 0.7.0",
    status: "historical",
    summary:
      "Project lint policy enforcement, strict build formatting checks, named HTTP writer options, and public failure contract checking.",
    highlights: [
      "Breaking (std): named HTTP writer options and checked public failure contracts.",
      "Enforce project lint policy and formatting checks on strict builds.",
      "Distinct method anchors in generated docs and package source pages.",
    ],
    assets: [
      {
        platform: "Windows x64",
        filename: "agni-0.7.0-windows-x64.zip",
        url: "https://github.com/willramanand/agni/releases/tag/v0.7.0",
      },
      {
        platform: "Linux x64",
        filename: "agni-0.7.0-linux-x64.tar.gz",
        url: "https://github.com/willramanand/agni/releases/tag/v0.7.0",
      },
      {
        platform: "Checksums",
        filename: "SHA256SUMS.txt",
        url: "https://github.com/willramanand/agni/releases/tag/v0.7.0",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.7.0",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#070",
  },
  {
    version: "0.6.0",
    label: "Agni 0.6.0",
    status: "historical",
    summary:
      "Unified single agni executable for builds, formatting, LSP, package commands, and interactive terminal menu, plus optional Veyl UIX SDK 2 integration.",
    highlights: [
      "Single agni executable replacing split CLI tools, with interactive agni ui menu.",
      "Opt-in Veyl UIX SDK 2 bindings, editor navigation, and deployment checks.",
      "HTTP/2 framing, security wiping, and UDP native layout hardening.",
    ],
    assets: [
      {
        platform: "Windows x64",
        filename: "agni-0.6.0-windows-x64.zip",
        url: "https://github.com/willramanand/agni/releases/tag/v0.6.0",
      },
      {
        platform: "Linux x64",
        filename: "agni-0.6.0-linux-x64.tar.gz",
        url: "https://github.com/willramanand/agni/releases/tag/v0.6.0",
      },
      {
        platform: "Checksums",
        filename: "SHA256SUMS.txt",
        url: "https://github.com/willramanand/agni/releases/tag/v0.6.0",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.6.0",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#060",
  },
  {
    version: "0.5.0",
    label: "Agni 0.5.0",
    status: "historical",
    summary:
      "Language simplification roadmap (AS-01..AS-21), incremental compilation stabilization, and cross-platform verification gates.",
    highlights: [
      "Completed AS-01..AS-21 simplification roadmap.",
      "Stabilized incremental compilation, ownership checking, and tooling gates.",
      "Verified Linux compiler counters and isolated SDK headers.",
    ],
    assets: [
      {
        platform: "GitHub Releases",
        filename: "v0.5.0 archives",
        url: "https://github.com/willramanand/agni/releases/tag/v0.5.0",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.5.0",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#050",
  },
  {
    version: "0.4.1",
    label: "Agni 0.4.1",
    status: "historical",
    summary:
      "Earlier tagged release tracked in repository history with 29 manual chapters and 282 stdlib modules.",
    highlights: [
      "Tagged source snapshot indexed directly from git history (v0.4.1).",
      "Baseline stdlib and diagnostic index prior to v0.6.0–v0.9.0 additions.",
    ],
    assets: [
      {
        platform: "GitHub Releases",
        filename: "v0.4.1 archives",
        url: "https://github.com/willramanand/agni/releases/tag/v0.4.1",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.4.1",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md",
  },
];

export const RELEASE_BY_VERSION: Record<string, ReleaseEntry> = Object.assign(
  Object.create(null),
  Object.fromEntries(RELEASES.map((r) => [r.version, r])),
);

export function getReleaseEntry(version: string): ReleaseEntry | undefined {
  return Object.hasOwn(RELEASE_BY_VERSION, version)
    ? RELEASE_BY_VERSION[version]
    : undefined;
}

export const ROUTE_INTRODUCED_IN: { prefix: string; version: string; label: string }[] = [
  { prefix: "/ecosystem", version: "0.9.0", label: "Ecosystem guides" },
  { prefix: "/examples", version: "0.9.0", label: "Curated examples" },
  { prefix: "/releases", version: "0.9.0", label: "Release pages" },
  { prefix: "/support", version: "0.9.0", label: "Support matrix" },
  { prefix: "/learn", version: "0.9.0", label: "Learning paths" },
  { prefix: "/why", version: "0.9.0", label: "Why Agni?" },
];

export function compareVersions(a: string, b: string): number {
  const pa = a.split(".").map((n) => Number.parseInt(n, 10) || 0);
  const pb = b.split(".").map((n) => Number.parseInt(n, 10) || 0);
  for (let i = 0; i < Math.max(pa.length, pb.length); i++) {
    const diff = (pa[i] ?? 0) - (pb[i] ?? 0);
    if (diff !== 0) return diff;
  }
  return 0;
}
