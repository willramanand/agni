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

export const CURRENT_RELEASE_VERSION = "0.15.0";

export const RELEASES: ReleaseEntry[] = [
  {
    version: "0.15.0",
    label: "Agni 0.15.0",
    status: "current-snapshot",
    summary:
      "Latest changelog entry in this documentation snapshot. Introduces agent tooling query CLI commands, relocated compact std-index packaging, generic interface-bound inference, and Batch 8 borrow/sema/CI fixes.",
    highlights: [
      "Agent tooling CLI: agni context, agni guide, agni examples, agni search, agni api, and agni explain --format json.",
      "Relocated compact std-index serialization with selective parsing, faster lookup/search, and zero-DOM loader.",
      "Batch 8 fixes: infer unbound generic parameters from unique interface bounds, reject concrete/non-index linear associated types with E0126, allow linear ok type on non-dropping std::result methods, and ignore non-ref associated projections in borrow store plans.",
      "Added std::time Instant +/- Duration ops and documented if/if-let temporary drop timing.",
    ],
    assets: [
      {
        platform: "Windows x64",
        filename: "agni-0.15.0-windows-x64.zip",
        url: "https://github.com/willramanand/agni/releases/tag/v0.15.0",
      },
      {
        platform: "Linux x64",
        filename: "agni-0.15.0-linux-x64.tar.gz",
        url: "https://github.com/willramanand/agni/releases/tag/v0.15.0",
      },
      {
        platform: "Checksums",
        filename: "SHA256SUMS.txt",
        url: "https://github.com/willramanand/agni/releases/tag/v0.15.0",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.15.0",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#0150",
  },
  {
    version: "0.14.1",
    label: "Agni 0.14.1",
    status: "historical",
    summary:
      "Unified condition temporary drop timing across value if and if-let expressions, precise generic LoanDrop propagation, inline value if-let lowering, and tuple-field call fixes.",
    highlights: [
      "Breaking: value if (cond) now drops condition temporaries before entering the taken arm (matching statement if and if let).",
      "Precise generic DropReadsLoans / m_LoanDrop propagation while preserving loans on borrowing generic async fn operations.",
      "Inline value if let name = opt { a } else { b } lowering across sema, borrow checking, LLVM, and const fn.",
      "Direct calls on callable tuple fields (pair.1(2)) and E0100 hints when calling an imported module alias.",
    ],
    assets: [
      {
        platform: "Windows x64",
        filename: "agni-0.14.1-windows-x64.zip",
        url: "https://github.com/willramanand/agni/releases/tag/v0.14.1",
      },
      {
        platform: "Linux x64",
        filename: "agni-0.14.1-linux-x64.tar.gz",
        url: "https://github.com/willramanand/agni/releases/tag/v0.14.1",
      },
      {
        platform: "Checksums",
        filename: "SHA256SUMS.txt",
        url: "https://github.com/willramanand/agni/releases/tag/v0.14.1",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.14.1",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#0141",
  },
  {
    version: "0.14.0",
    label: "Agni 0.14.0",
    status: "historical",
    summary:
      "Early-exit optional guard bindings, copy-update record literals, StringView literal match, qualified shared interface references, and restored 0.12.1 bitwise-NOT/shift typing.",
    highlights: [
      "Breaking: restored 0.12.1 unary ~ and shift typing; implicit unsigned ~ widening now reports E0102.",
      "Early-exit optional guard bindings (let/var x = opt ?? return/break/continue) and copy-update record literals (S { field: val, ..base }).",
      "Ordered literal match on exact StringView, &(Interface + Share), and conditional ops::Eq for Option and shared Slice.",
      "Bound associated constants in const_eval, eager const for static_assert expansion, and f16/bf16 string interpolation.",
    ],
    assets: [
      {
        platform: "Windows x64",
        filename: "agni-0.14.0-windows-x64.zip",
        url: "https://github.com/willramanand/agni/releases/tag/v0.14.0",
      },
      {
        platform: "Linux x64",
        filename: "agni-0.14.0-linux-x64.tar.gz",
        url: "https://github.com/willramanand/agni/releases/tag/v0.14.0",
      },
      {
        platform: "Checksums",
        filename: "SHA256SUMS.txt",
        url: "https://github.com/willramanand/agni/releases/tag/v0.14.0",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.14.0",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#0140",
  },
  {
    version: "0.13.0",
    label: "Agni 0.13.0",
    status: "historical",
    summary:
      "Major stdlib roadmap expansion (S01–S16), post-quantum cryptography with AWS-LC 5.12.0, RFC 9881 ML-DSA X.509, hybrid TLS policy, and x87 sret lowering fix.",
    highlights: [
      "Stdlib S01–S16: bounded I/O, rooted fs/temp, allocation budgets, protected secrets, mTLS, AEAD/RSA/ECDSA, HTTP streaming, DNS/sockets, concurrency, streaming formats, and collections.",
      "Post-quantum crypto: std::crypto::mlkem, std::crypto::mldsa, RFC 9881 ML-DSA certificates, and strict TLS policy enforcement.",
      "Demoted >2 float/vector struct returns to sret to avoid x87 stack leaks (FR-633).",
    ],
    assets: [
      {
        platform: "Windows x64",
        filename: "agni-0.13.0-windows-x64.zip",
        url: "https://github.com/willramanand/agni/releases/tag/v0.13.0",
      },
      {
        platform: "Linux x64",
        filename: "agni-0.13.0-linux-x64.tar.gz",
        url: "https://github.com/willramanand/agni/releases/tag/v0.13.0",
      },
      {
        platform: "Checksums",
        filename: "SHA256SUMS.txt",
        url: "https://github.com/willramanand/agni/releases/tag/v0.13.0",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.13.0",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#0130",
  },
  {
    version: "0.12.1",
    label: "Agni 0.12.1",
    status: "historical",
    summary:
      "Kiln Batch 4 compiler, LLVM, formatter, sema, and lint fixes alongside zero-Worker static registry assets.",
    highlights: [
      "Resolved Kiln Batch 4 issues (FR-297, FR-307–FR-310, FR-317, FR-318).",
      "Served registry /config.json and /robots.txt via zero-Worker static assets.",
    ],
    assets: [
      {
        platform: "GitHub Releases",
        filename: "v0.12.1 archives",
        url: "https://github.com/willramanand/agni/releases/tag/v0.12.1",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.12.1",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#0121",
  },
  {
    version: "0.12.0",
    label: "Agni 0.12.0",
    status: "historical",
    summary:
      "Kiln Batch 3 compiler and stdlib improvements covering const-for export, borrows, match constants, SIMD masks, filesystem locks, and RefCell.",
    highlights: [
      "Kiln Batch 3 fixes across const-for export, borrows, match constants, SIMD fast/bitmask, fs locks, and RefCell.",
      "Aligned RefCell SAFETY(owner) tags, stdlib audit limits, and lang-item/naming/diagnostic checks.",
    ],
    assets: [
      {
        platform: "GitHub Releases",
        filename: "v0.12.0 archives",
        url: "https://github.com/willramanand/agni/releases/tag/v0.12.0",
      },
    ],
    releaseUrl: "https://github.com/willramanand/agni/releases/tag/v0.12.0",
    changelogUrl: "https://github.com/willramanand/agni/blob/main/CHANGELOG.md#0120",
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
  { prefix: "/ecosystem", version: "0.15.0", label: "Ecosystem guides" },
  { prefix: "/examples", version: "0.15.0", label: "Curated examples" },
  { prefix: "/releases", version: "0.15.0", label: "Release pages" },
  { prefix: "/support", version: "0.15.0", label: "Support matrix" },
  { prefix: "/learn", version: "0.15.0", label: "Learning paths" },
  { prefix: "/why", version: "0.15.0", label: "Why Agni?" },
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
