import type { PackageCategory } from "../lib/search.ts";

export interface GoalCard {
  id: string;
  title: string;
  summary: string;
  category: PackageCategory;
  primaryPackages: string[];
  guideSlug?: string;
  exampleSlug?: string;
  docPath: string;
}

export interface EcosystemGuide {
  slug: string;
  name: string;
  tagline: string;
  description: string;
  category: PackageCategory;
  registryUrl: string;
  packageVersion: string;
  externalNote?: string;
  whenToUse: string[];
  keyCapabilities: string[];
  relatedPackages: string[];
  relatedDocs: { label: string; to: string }[];
  relatedExampleSlug?: string;
  keywords: string[];
  snippet: {
    filename: string;
    code: string;
    note: string;
  };
}

export const PACKAGE_CATEGORIES: { id: PackageCategory | "all"; label: string }[] = [
  { id: "all", label: "All packages" },
  { id: "web", label: "Web & HTTP" },
  { id: "database", label: "Databases & SQL" },
  { id: "desktop-ui", label: "Desktop UI" },
  { id: "graphics", label: "Graphics" },
  { id: "cli", label: "CLI & Parsing" },
  { id: "services", label: "Services" },
  { id: "networking", label: "Networking & Storage" },
];

export const GOAL_CARDS: GoalCard[] = [
  {
    id: "web-api",
    title: "Web API",
    summary: "Async HTTP services with typed routing, middleware, HTML templates, and input validation.",
    category: "web",
    primaryPackages: ["weft", "validate", "loom", "http-conditional"],
    guideSlug: "weft",
    exampleSlug: "web-api-weft",
    docPath: "/docs/26-async",
  },
  {
    id: "desktop-app",
    title: "Desktop App",
    summary: "Native windows via Seam paired with external Veyl typed UIX interfaces and matched native SDK.",
    category: "desktop-ui",
    primaryPackages: ["seam", "veyl"],
    guideSlug: "seam",
    docPath: "/docs/02-toolchain#optional-veyl-uix-projects",
  },
  {
    id: "graphics",
    title: "Graphics",
    summary: "Direct 2D/3D GPU rendering, shaders, and frame presentation via Rhift inside native windows.",
    category: "graphics",
    primaryPackages: ["rhift", "seam"],
    guideSlug: "rhift",
    docPath: "/docs/24-simd",
  },
  {
    id: "databases",
    title: "Databases",
    summary: "Typed SQL queries, pooling, embedded SQLite, ODBC bridges, and wire-protocol codecs.",
    category: "database",
    primaryPackages: ["warp", "sql-sqlite", "sql-wire", "sql-odbc", "sql-table"],
    guideSlug: "warp",
    exampleSlug: "sqlite-warp",
    docPath: "/docs/19-collections",
  },
  {
    id: "cli",
    title: "CLI",
    summary: "Subcommands, typed flags, YAML configuration, and custom DSL parsers.",
    category: "cli",
    primaryPackages: ["cord", "yaml", "syn"],
    guideSlug: "cord",
    exampleSlug: "cli-cord",
    docPath: "/docs/20-io",
  },
  {
    id: "services",
    title: "Services",
    summary: "Background jobs, lifecycle wiring, event pipelines, durable spooling, and metrics.",
    category: "services",
    primaryPackages: ["jobs", "knot", "skein", "spool", "tally"],
    docPath: "/docs/23-threads",
  },
  {
    id: "networking-storage",
    title: "Networking & Storage",
    summary: "HTTP/3, QUIC, S3 object storage, Redis caching, and SMTP email clients.",
    category: "networking",
    primaryPackages: ["http3", "quic", "s3", "redis", "smtp"],
    docPath: "/docs/28-net-crypto-compress",
  },
];

export const ECOSYSTEM_GUIDES: EcosystemGuide[] = [
  {
    slug: "weft",
    name: "Weft",
    tagline: "Async HTTP web framework",
    description:
      "Weft provides typed HTTP routing, middleware composition, request extraction, and streaming responses built on Agni's ownership model and async runtime.",
    category: "web",
    registryUrl: "https://pkg.agnilang.org/packages/weft",
    packageVersion: "0.3.0",
    whenToUse: [
      "Building JSON REST APIs or internal microservices in Agni.",
      "Composing typed middleware pipelines with explicit error propagation.",
      "Serving Server-rendered HTML when paired with Loom templates.",
    ],
    keyCapabilities: [
      "Typed route handlers and middleware",
      "Explicit request/response ownership and streaming bodies",
      "Pairs cleanly with validate, loom, warp, and http-conditional",
    ],
    relatedPackages: ["validate", "loom", "http-conditional", "warp", "tally"],
    relatedDocs: [
      { label: "Ch. 26 · Async & Concurrency", to: "/docs/26-async" },
      { label: "Ch. 28 · Networking, Crypto & Compression", to: "/docs/28-net-crypto-compress" },
      { label: "Ch. 09 · Errors & Results", to: "/docs/09-errors" },
    ],
    relatedExampleSlug: "web-api-weft",
    keywords: ["web framework", "web api", "http", "router", "middleware", "server", "rest"],
    snippet: {
      filename: "agni.toml",
      note: "Check pkg.agnilang.org/packages/weft for the current published version and API signatures.",
      code: `[package]
name = "my-api"
version = "0.1.0"

[dependencies]
weft = "0.3.0"
validate = "0.3.0"`,
    },
  },
  {
    slug: "warp",
    name: "Warp",
    tagline: "Typed SQL & query layer",
    description:
      "Warp sits above Agni SQL drivers such as sql-sqlite, sql-wire, and sql-odbc to provide typed query construction, schema mapping, and connection management.",
    category: "database",
    registryUrl: "https://pkg.agnilang.org/packages/warp",
    packageVersion: "0.3.0",
    whenToUse: [
      "Querying relational databases with typed columns instead of untyped row maps.",
      "Sharing query logic across embedded SQLite and remote SQL drivers.",
      "Structuring migrations and repository modules with checked failures.",
    ],
    keyCapabilities: [
      "Typed SQL column kinds and explicit error contracts",
      "Works with sql-sqlite for embedded local storage",
      "Integrates with sql-table, sql-wire, and sql-odbc",
    ],
    relatedPackages: ["sql-sqlite", "sql-table", "sql-wire", "sql-odbc", "weft"],
    relatedDocs: [
      { label: "Ch. 08 · Optionals & Enums", to: "/docs/08-optionals-enums" },
      { label: "Ch. 09 · Errors & Results", to: "/docs/09-errors" },
      { label: "Ch. 19 · Collections", to: "/docs/19-collections" },
    ],
    relatedExampleSlug: "sqlite-warp",
    keywords: ["sql", "database", "sqlite", "query builder", "orm", "migrations"],
    snippet: {
      filename: "agni.toml",
      note: "Check pkg.agnilang.org/packages/warp and sql-sqlite for the exact current API.",
      code: `[package]
name = "notes-db"
version = "0.1.0"

[dependencies]
warp = "0.3.0"
sql-sqlite = "0.3.0"`,
    },
  },
  {
    slug: "cord",
    name: "Cord",
    tagline: "Command-line parser & subcommands",
    description:
      "Cord builds structured CLIs with typed flags, nested subcommands, argument validation, and consistent help and error output.",
    category: "cli",
    registryUrl: "https://pkg.agnilang.org/packages/cord",
    packageVersion: "0.3.0",
    whenToUse: [
      "Shipping developer tools, build utilities, or admin CLIs with subcommands.",
      "Parsing typed options and flags with clear validation failures.",
      "Combining CLI configuration with yaml config files.",
    ],
    keyCapabilities: [
      "Subcommand trees and positional/named flags",
      "Typed parsing and explicit error reporting",
      "Pairs with yaml and syn for config and DSL tooling",
    ],
    relatedPackages: ["yaml", "syn", "validate"],
    relatedDocs: [
      { label: "Ch. 02 · Toolchain & CLI", to: "/docs/02-toolchain" },
      { label: "Ch. 20 · I/O & Formatting", to: "/docs/20-io" },
      { label: "Ch. 21 · OS & Files", to: "/docs/21-os-files" },
    ],
    relatedExampleSlug: "cli-cord",
    keywords: ["command line", "cli", "flags", "subcommands", "arguments", "terminal"],
    snippet: {
      filename: "agni.toml",
      note: "Check pkg.agnilang.org/packages/cord for the current published API.",
      code: `[package]
name = "my-cli"
version = "0.1.0"

[dependencies]
cord = "0.3.0"
yaml = "0.3.0"`,
    },
  },
  {
    slug: "seam",
    name: "Seam",
    tagline: "Cross-platform desktop windowing shell",
    description:
      "Seam owns native window creation, OS event loops, input dispatch, and surface handles. Both Veyl desktop interfaces and direct Rhift renderers can host their frames inside a Seam window.",
    category: "desktop-ui",
    registryUrl: "https://pkg.agnilang.org/packages/seam",
    packageVersion: "0.3.0",
    whenToUse: [
      "Creating native Windows or Linux desktop windows and handling keyboard/pointer input.",
      "Hosting a direct Rhift GPU renderer without a full UIX layer.",
      "Providing the native host shell for desktop applications using Veyl.",
    ],
    keyCapabilities: [
      "Window lifecycle and OS event loop management",
      "Keyboard, pointer, and DPI/resize event handling",
      "Native surface handles for Rhift or Veyl integration",
    ],
    relatedPackages: ["veyl", "rhift"],
    relatedDocs: [
      { label: "Ch. 02 · Optional Veyl UIX projects", to: "/docs/02-toolchain#optional-veyl-uix-projects" },
      { label: "Ch. 17 · C Interop", to: "/docs/17-c-interop" },
      { label: "Ch. 25 · Native Interop", to: "/docs/25-native-interop" },
    ],
    keywords: ["desktop ui", "gui", "window", "events", "input", "surface", "shell"],
    snippet: {
      filename: "agni.toml",
      note: "Seam provides windowing and events; add rhift for direct rendering or veyl for typed UIX interfaces.",
      code: `[package]
name = "desktop-shell"
version = "0.1.0"

[dependencies]
seam = "0.3.0"`,
    },
  },
  {
    slug: "veyl",
    name: "Veyl",
    tagline: "External typed UIX interface package",
    description:
      "Veyl is an external Agni package for typed UIX interfaces, layouts, and model bindings. Ordinary Agni projects have no Veyl dependency; UIX compilation requires a separately installed matched native SDK.",
    category: "desktop-ui",
    registryUrl: "https://pkg.agnilang.org/packages/veyl",
    packageVersion: "0.3.0",
    externalNote:
      "External package: Veyl is distributed via pkg.agnilang.org and requires a separately installed native SDK (UIX SDK 2 matching your Agni compiler version and target OS). It is not assumed to be built into ordinary Agni projects.",
    whenToUse: [
      "Building typed desktop user interfaces with checked model bindings and hot-reloadable bundles.",
      "Sharing portable UIX schemas between UI designers and Agni backend/state code.",
      "When you are willing to install and pin the matching native Veyl SDK.",
    ],
    keyCapabilities: [
      "External package source from pkg.agnilang.org",
      "Opt-in UIX project configuration with matched native SDK",
      "Works with Seam for windowing and Rhift underneath for rendering",
    ],
    relatedPackages: ["seam", "rhift"],
    relatedDocs: [
      { label: "Ch. 02 · Optional Veyl UIX projects", to: "/docs/02-toolchain#optional-veyl-uix-projects" },
      { label: "Ch. 17 · C Interop", to: "/docs/17-c-interop" },
    ],
    keywords: ["desktop ui", "gui", "ui", "uix", "interface", "declarative", "external"],
    snippet: {
      filename: "agni.toml",
      note: "Point AGNI_VEYL_SDK at a matching native SDK installation (UIX SDK 2) before building a Veyl UIX project.",
      code: `[dependencies]
veyl = "0.3.0"

[veyl]
project = "ui/veyl.json"`,
    },
  },
  {
    slug: "rhift",
    name: "Rhift",
    tagline: "Direct GPU 2D/3D rendering",
    description:
      "Rhift exposes direct rendering pipelines, shaders, buffers, and frame presentation without forcing a retained UI tree. Pair it with Seam when you want a native window and event loop.",
    category: "graphics",
    registryUrl: "https://pkg.agnilang.org/packages/rhift",
    packageVersion: "0.3.0",
    whenToUse: [
      "Writing custom 2D/3D renderers, visualizers, editors, or game loops.",
      "Controlling shaders, GPU buffers, and frame pacing directly.",
      "Rendering custom viewports alongside native window events from Seam.",
    ],
    keyCapabilities: [
      "Direct GPU resource and pipeline control",
      "Explicit frame lifecycle and native surface rendering",
      "Composes directly with Seam window surfaces",
    ],
    relatedPackages: ["seam", "veyl"],
    relatedDocs: [
      { label: "Ch. 14 · Unsafe & Raw Memory", to: "/docs/14-unsafe-raw-memory" },
      { label: "Ch. 24 · SIMD", to: "/docs/24-simd" },
      { label: "Ch. 25 · Native Interop", to: "/docs/25-native-interop" },
    ],
    keywords: ["graphics", "rendering", "gpu", "shader", "2d", "3d"],
    snippet: {
      filename: "agni.toml",
      note: "Check the Rhift package guides on pkg.agnilang.org for current native SDK/driver prerequisites.",
      code: `[package]
name = "viewport"
version = "0.1.0"

[dependencies]
rhift = "0.3.0"
seam = "0.3.0"`,
    },
  },
];

export const ECOSYSTEM_GUIDE_BY_SLUG: Record<string, EcosystemGuide> = Object.fromEntries(
  ECOSYSTEM_GUIDES.map((g) => [g.slug, g]),
);
