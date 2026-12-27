import {
  REPO_EXAMPLES,
  REPO_EXAMPLE_CATEGORIES,
  type RepoExample,
  type RepoExampleCategory,
} from "../generated/repo-examples.ts";

export type VerificationStatus = "verified" | "check-only" | "local-only";

export type ExampleCategoryId = RepoExampleCategory | "packages";

export interface ExampleCategoryMeta {
  id: ExampleCategoryId;
  label: string;
  description: string;
}

export interface CuratedExample {
  slug: string;
  category: ExampleCategoryId;
  title: string;
  goal: string;
  prerequisites: string[];
  filename: string;
  relPath?: string;
  code: string;
  commands: string[];
  expectedOutput: string;
  verificationStatus: VerificationStatus;
  verificationNote: string;
  relatedDocs: { label: string; to: string }[];
  relatedErrors: { code: string; label: string }[];
  relatedPackages: string[];
  keywords: string[];
}

const CATEGORY_DOCS: Record<RepoExampleCategory, { label: string; to: string }[]> = {
  basics: [
    { label: "Tour · Getting Started", to: "/tour/01-getting-started" },
    { label: "Tour · Values & Types", to: "/tour/02-values-and-types" },
    { label: "Manual · Ch. 03 Types", to: "/docs/03-types" },
  ],
  data: [
    { label: "Tour · Structs & Methods", to: "/tour/05-structs-and-methods" },
    { label: "Tour · Enums & Optionals", to: "/tour/06-enums-and-optionals" },
    { label: "Manual · Ch. 11 Arrays & Views", to: "/docs/11-arrays-views" },
  ],
  errors: [
    { label: "Tour · Errors", to: "/tour/07-errors" },
    { label: "Manual · Ch. 09 Errors & Results", to: "/docs/09-errors" },
  ],
  memory: [
    { label: "Tour · Ownership & Moves", to: "/tour/08-ownership-and-moves" },
    { label: "Tour · Borrowing", to: "/tour/09-borrowing" },
    { label: "Manual · Ch. 05 Ownership", to: "/docs/05-ownership" },
  ],
  abstractions: [
    { label: "Tour · Generics & Interfaces", to: "/tour/11-generics-and-interfaces" },
    { label: "Manual · Ch. 16 Operators", to: "/docs/16-operators" },
    { label: "Manual · Ch. 18 Closures", to: "/docs/18-closures" },
  ],
  systems: [
    { label: "Tour · Cleanup & Concurrency", to: "/tour/12-cleanup-and-concurrency" },
    { label: "Manual · Ch. 23 Threads", to: "/docs/23-threads" },
    { label: "Manual · Ch. 26 Async", to: "/docs/26-async" },
  ],
};

const CATEGORY_ERRORS: Record<RepoExampleCategory, { code: string; label: string }[]> = {
  basics: [
    { code: "E0102", label: "Type mismatch / narrowing conversion" },
    { code: "E0104", label: "Assignment to immutable binding" },
  ],
  data: [
    { code: "E0103", label: "Missing struct field" },
    { code: "E0310", label: "Non-exhaustive match" },
  ],
  errors: [
    { code: "E0301", label: "Unhandled fails result" },
    { code: "E0302", label: "try outside fallible function" },
  ],
  memory: [
    { code: "E0201", label: "Use after move" },
    { code: "E0202", label: "Conflicting borrow" },
    { code: "E0204", label: "Dangling borrow" },
  ],
  abstractions: [
    { code: "E0412", label: "Missing interface method" },
    { code: "E0413", label: "Interface signature mismatch" },
  ],
  systems: [
    { code: "E0923", label: "Guard held across await" },
    { code: "E9002", label: "Native link failure" },
  ],
};

const REPO_DOC_OVERRIDES: Partial<Record<string, { label: string; to: string }[]>> = {
  "basics-hello": [
    { label: "Tour · Getting Started", to: "/tour/01-getting-started" },
    { label: "Manual · Ch. 20 I/O & Formatting", to: "/docs/20-io" },
  ],
  "basics-formatting": [
    { label: "Tour · Values & Types", to: "/tour/02-values-and-types" },
    { label: "Manual · Ch. 29 Formatting", to: "/docs/29-formatting" },
  ],
  "basics-control-flow": [
    { label: "Tour · Control Flow", to: "/tour/03-control-flow" },
    { label: "Manual · Ch. 01 Overview", to: "/docs/01-tour" },
  ],
  "basics-functions": [
    { label: "Tour · Functions & Modules", to: "/tour/04-functions-and-modules" },
    { label: "Manual · Ch. 10 Modules", to: "/docs/10-modules" },
  ],
  "data-collections": [
    { label: "Tour · Slices & Collections", to: "/tour/10-slices-and-collections" },
    { label: "Manual · Ch. 19 Collections", to: "/docs/19-collections" },
  ],
  "memory-defer-drop": [
    { label: "Tour · Cleanup & Concurrency", to: "/tour/12-cleanup-and-concurrency" },
    { label: "Manual · Ch. 07 Cleanup", to: "/docs/07-cleanup" },
  ],
  "memory-interior-mut": [
    { label: "Manual · Ch. 15 Interior Mutability", to: "/docs/15-interior-mutability" },
  ],
  "abstractions-annotations": [
    { label: "Manual · Ch. 27 Annotations & meta", to: "/docs/27-annotations" },
  ],
  "systems-atomics": [{ label: "Manual · Ch. 22 Atomics", to: "/docs/22-atomics" }],
  "systems-c-interop": [{ label: "Manual · Ch. 17 C Interop", to: "/docs/17-c-interop" }],
  "systems-files-io": [
    { label: "Manual · Ch. 20 I/O", to: "/docs/20-io" },
    { label: "Manual · Ch. 21 OS & Files", to: "/docs/21-os-files" },
  ],
  "systems-simd": [{ label: "Manual · Ch. 24 SIMD", to: "/docs/24-simd" }],
};

function toCuratedExample(ex: RepoExample): CuratedExample {
  return {
    slug: ex.slug,
    category: ex.category,
    title: ex.title,
    goal: ex.summary,
    prerequisites: ["Agni toolchain on PATH"],
    filename: ex.filename,
    relPath: ex.relPath,
    code: ex.code,
    commands: [ex.command],
    expectedOutput:
      ex.commandKind === "check"
        ? "check passed (exit code 0)"
        : `Run \`${ex.command}\` from the repository root to execute this sample.`,
    verificationStatus: ex.commandKind === "check" ? "check-only" : "verified",
    verificationNote: `Synced directly from ${ex.relPath} in the Agni repository.`,
    relatedDocs: REPO_DOC_OVERRIDES[ex.slug] ?? CATEGORY_DOCS[ex.category],
    relatedErrors: CATEGORY_ERRORS[ex.category],
    relatedPackages: [],
    keywords: ex.keywords,
  };
}

export const PACKAGE_SHOWCASES: CuratedExample[] = [
  {
    slug: "web-api-weft",
    category: "packages",
    title: "Web API with Weft",
    goal: "Declare a Weft web service project and verify dependency wiring via pkg.agnilang.org.",
    prerequisites: [
      "Agni toolchain on PATH",
      "Access to pkg.agnilang.org or local package cache",
      "Weft package documentation for exact current handler signatures",
    ],
    filename: "agni.toml",
    code: `[package]
name = "hello-weft"
version = "0.1.0"

[dependencies]
weft = "0.3.0"
validate = "0.3.0"`,
    commands: ["agni fetch", "agni check", "agni run"],
    expectedOutput:
      "Consult https://pkg.agnilang.org/packages/weft for the current starter handler and response output.",
    verificationStatus: "local-only",
    verificationNote:
      "Illustrative package manifest. Verify current Weft version and route handler API on pkg.agnilang.org before copying into production.",
    relatedDocs: [
      { label: "Ecosystem · Weft Guide", to: "/ecosystem/weft" },
      { label: "Manual · Ch. 26 Async & Concurrency", to: "/docs/26-async" },
      { label: "Manual · Ch. 28 Networking, Crypto & Compression", to: "/docs/28-net-crypto-compress" },
    ],
    relatedErrors: [
      { code: "E0301", label: "Unhandled fails result" },
      { code: "E0923", label: "Guard held across await" },
    ],
    relatedPackages: ["weft", "validate", "loom"],
    keywords: ["web api", "web framework", "weft", "http", "server", "rest", "packages"],
  },
  {
    slug: "sqlite-warp",
    category: "packages",
    title: "SQLite with Warp",
    goal: "Pair Warp with the sql-sqlite driver for typed local database access.",
    prerequisites: [
      "Agni toolchain on PATH",
      "SQLite native development/link library if required by sql-sqlite",
      "Access to pkg.agnilang.org or local package cache",
    ],
    filename: "agni.toml",
    code: `[package]
name = "notes-sqlite"
version = "0.1.0"

[dependencies]
warp = "0.3.0"
sql-sqlite = "0.3.0"`,
    commands: ["agni fetch", "agni check", "agni run"],
    expectedOutput:
      "Consult https://pkg.agnilang.org/packages/warp and https://pkg.agnilang.org/packages/sql-sqlite for current query examples and native link prerequisites.",
    verificationStatus: "local-only",
    verificationNote:
      "Illustrative package manifest. Exact query builder signatures follow the published Warp and sql-sqlite package versions.",
    relatedDocs: [
      { label: "Ecosystem · Warp Guide", to: "/ecosystem/warp" },
      { label: "Manual · Ch. 09 Errors & Results", to: "/docs/09-errors" },
      { label: "Manual · Ch. 19 Collections", to: "/docs/19-collections" },
    ],
    relatedErrors: [
      { code: "E0301", label: "Unhandled database error" },
      { code: "E9002", label: "Missing native SQLite library at link time" },
    ],
    relatedPackages: ["warp", "sql-sqlite", "sql-table"],
    keywords: ["sql", "sqlite", "warp", "database", "storage", "packages"],
  },
  {
    slug: "cli-cord",
    category: "packages",
    title: "CLI with Cord",
    goal: "Set up a command-line utility project with Cord for typed flags and subcommands.",
    prerequisites: [
      "Agni toolchain on PATH",
      "Access to pkg.agnilang.org or local package cache",
    ],
    filename: "agni.toml",
    code: `[package]
name = "my-tool"
version = "0.1.0"

[dependencies]
cord = "0.3.0"
yaml = "0.3.0"`,
    commands: ["agni fetch", "agni check", "agni run -- --help"],
    expectedOutput: "Prints generated CLI usage and subcommand help from your Cord definition.",
    verificationStatus: "local-only",
    verificationNote:
      "Illustrative package manifest. Check https://pkg.agnilang.org/packages/cord for the current subcommand API.",
    relatedDocs: [
      { label: "Ecosystem · Cord Guide", to: "/ecosystem/cord" },
      { label: "Manual · Ch. 02 Toolchain & CLI", to: "/docs/02-toolchain" },
      { label: "Manual · Ch. 20 I/O & Formatting", to: "/docs/20-io" },
    ],
    relatedErrors: [
      { code: "E0301", label: "Unhandled parse/IO error" },
      { code: "E0005", label: "Invalid CLI/configuration input" },
    ],
    relatedPackages: ["cord", "yaml", "syn"],
    keywords: ["cli", "command line", "cord", "flags", "subcommands", "tool", "packages"],
  },
];

export const EXAMPLE_CATEGORIES: ExampleCategoryMeta[] = [
  ...REPO_EXAMPLE_CATEGORIES,
  {
    id: "packages",
    label: "Packages",
    description: "Illustrative agni.toml starters for official pkg.agnilang.org frameworks.",
  },
];

export const REPO_CURATED_EXAMPLES: CuratedExample[] = REPO_EXAMPLES.map(toCuratedExample);

export const CURATED_EXAMPLES: CuratedExample[] = [
  ...REPO_CURATED_EXAMPLES,
  ...PACKAGE_SHOWCASES,
];

export const LEGACY_EXAMPLE_ALIASES: Record<string, string> = {
  "hello-world": "basics-hello",
  "values-inference": "basics-types-casts",
  "structs-interfaces": "data-structs-methods",
  ownership: "memory-ownership-move",
  "error-handling": "errors-fails-try",
};

const baseBySlug: Record<string, CuratedExample> = Object.fromEntries(
  CURATED_EXAMPLES.map((ex) => [ex.slug, ex]),
);

export const EXAMPLE_BY_SLUG: Record<string, CuratedExample> = {
  ...baseBySlug,
  ...Object.fromEntries(
    Object.entries(LEGACY_EXAMPLE_ALIASES)
      .map(([alias, target]) => [alias, baseBySlug[target]])
      .filter((entry): entry is [string, CuratedExample] => Boolean(entry[1])),
  ),
};

export function resolveExample(slug: string | undefined): CuratedExample | undefined {
  if (!slug || !Object.prototype.hasOwnProperty.call(EXAMPLE_BY_SLUG, slug)) return undefined;
  return EXAMPLE_BY_SLUG[slug];
}

export { REPO_EXAMPLES, REPO_EXAMPLE_CATEGORIES };
