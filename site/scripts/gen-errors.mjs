import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(__dirname, "..");
const repoRoot = path.resolve(siteRoot, "..");
const incPath = path.join(repoRoot, "src", "diagnostic_index.inc");
const manualDir = path.join(repoRoot, "docs", "manual");
const outPath = path.join(siteRoot, "src", "generated", "errors.ts");

function normalizeBranding(text) {
  let out = text.replace(/\r\n/g, "\n");
  out = out.replace(/```crux\b/g, "```agni");
  out = out.replace(/```cx\b/g, "```agni");
  out = out.replace(/\bcrux\.toml\b/g, "agni.toml");
  out = out.replace(/\bcrux\.lock\b/g, "agni.lock");
  out = out.replace(/\bcrux-fmt\.toml\b/g, "agni-fmt.toml");
  out = out.replace(/\.crux\//g, ".agni/");
  out = out.replace(/\bCRUX_/g, "AGNI_");
  out = out.replace(/\bcruxc\b/g, "agnic");
  out = out.replace(/\bCrux\b/g, "Agni");
  out = out.replace(/\bClynx\b/g, "Agni");
  out = out.replace(/\bclynx\b/g, "agni");
  out = out.replace(/\bcrux\b(?![_\w])/g, "agni");
  out = out.replace(/(\S)\.cx\b/g, "$1.agni");
  out = out.replace(/\]\(([0-9]{2}-[a-z0-9-]+)\.md(#[^)]+)?\)/g, "](/docs/$1$2)");
  return out;
}

// Map two-digit chapter number -> { num, slug, title }
const chapterMap = new Map();
for (const file of fs.readdirSync(manualDir).filter((f) => /^[0-9]{2}-.*\.md$/.test(f)).sort()) {
  const slug = file.replace(/\.md$/, "");
  const num = slug.slice(0, 2);
  const raw = normalizeBranding(fs.readFileSync(path.join(manualDir, file), "utf8"));
  const h1 = /^#\s+(.+)$/m.exec(raw);
  const title = h1 ? h1[1].replace(/`([^`]+)`/g, "$1").trim() : slug;
  chapterMap.set(num, { num, slug, title });
}

const ERROR_FAMILIES = [
  { id: "lexical-syntax", label: "E00xx · Lexical, Syntax & CLI", description: "Source encoding, lexing, parser syntax errors, and CLI/formatter configuration." },
  { id: "types-names-modules", label: "E01xx · Types, Names & Modules", description: "Name resolution, type checking, module visibility, @target predicates, and generic constraints." },
  { id: "ownership-borrowing", label: "E02xx · Ownership, Borrowing & Linearity", description: "Moves, live loan conflicts, `from` borrow sources, linear cleanup, and pinned generator frames." },
  { id: "errors-patterns", label: "E03xx · Errors & Pattern Matching", description: "Unhandled `fails` results, `try`, `wraps` chains, and exhaustive `match` checks." },
  { id: "interfaces-calls", label: "E04xx · Interfaces & Call Bounds", description: "Interface conformances, associated types, operator bounds, and `Fn`/`FnMut`/`FnOnce` bounds." },
  { id: "constants", label: "E05xx · Constants", description: "Compile-time constant overflow and out-of-range constant indexing." },
  { id: "c-interop", label: "E06xx · C Interop & FFI", description: "`extern C`, `export C`, C structs/unions/enums, opaque types, and panic-free export checks." },
  { id: "doc-checks", label: "E07xx / W07xx · Doc Checks", description: "Missing `///` doc comments, `@param`/`@fails`/`@returns` tags, and broken doc links." },
  { id: "annotations-unsafe", label: "E08xx · Annotations, Unsafe, Atomics & Embeds", description: "User annotations, `const for`, `unsafe`, layout/bitfields, SIMD, atomics, `Share`/`Transfer`, and `@build::embed`." },
  { id: "control-async", label: "E09xx · Control Flow, Routes & Async", description: "Loop labels, unsupported expression routes, and `async fn` / `await` constraints." },
  { id: "lints", label: "W09xx · Compiler Lints", description: "Opt-in lint diagnostics (`--lint` / editor) for unused code, lossy casts, and safety comments." },
  { id: "formatter", label: "F00xx · Formatter", description: "Source formatter verification diagnostics." },
  { id: "runtime-panics", label: "P00xx · Runtime Panics", description: "Checked arithmetic traps, bounds checks, OOM, stack overflow, and `--unsafe-checks` violations." },
  { id: "toolchain", label: "E90xx · Compiler & Linker", description: "File/tool failures, object emission, linking errors, and internal compiler diagnostics." },
];

function classifyFamily(code) {
  if (code.startsWith("E00")) return "lexical-syntax";
  if (code.startsWith("E01")) return "types-names-modules";
  if (code.startsWith("E02")) return "ownership-borrowing";
  if (code.startsWith("E03")) return "errors-patterns";
  if (code.startsWith("E04")) return "interfaces-calls";
  if (code.startsWith("E05")) return "constants";
  if (code.startsWith("E06")) return "c-interop";
  if (code.startsWith("E07") || code.startsWith("W07")) return "doc-checks";
  if (code.startsWith("E08")) return "annotations-unsafe";
  if (code.startsWith("E09")) return "control-async";
  if (code.startsWith("W09")) return "lints";
  if (code.startsWith("F00")) return "formatter";
  if (code.startsWith("P00")) return "runtime-panics";
  return "toolchain";
}

function classifySeverity(code) {
  if (code.startsWith("W")) return "warning";
  if (code.startsWith("P")) return "panic";
  if (code.startsWith("F")) return "formatter";
  return "error";
}

function unescapeCString(raw) {
  return raw
    .replace(/\\"/g, '"')
    .replace(/\\\\/g, "\\")
    .replace(/\\n/g, "\n")
    .replace(/\\t/g, "\t");
}

const src = fs.readFileSync(incPath, "utf8");
const errors = [];
const lineRe = /^DIAGNOSTIC\(\s*([A-Z]\d{4})\s*,\s*"((?:[^"\\]|\\.)*)"\s*,\s*"([^"]*)"\s*\)/gm;

for (const m of src.matchAll(lineRe)) {
  const code = m[1];
  const explanation = normalizeBranding(unescapeCString(m[2]));
  const rawChapters = m[3]
    .split(",")
    .map((s) => s.trim())
    .filter(Boolean);

  const chapters = rawChapters
    .map((c) => {
      const padded = c.padStart(2, "0");
      return chapterMap.get(padded) || null;
    })
    .filter(Boolean);

  errors.push({
    code,
    family: classifyFamily(code),
    severity: classifySeverity(code),
    explanation,
    chapters,
  });
}

const outTs = `// Auto-generated by scripts/gen-errors.mjs — do not edit manually.
export type DiagnosticSeverity = "error" | "warning" | "panic" | "formatter";

export interface ErrorChapterRef {
  num: string;
  slug: string;
  title: string;
}

export interface DiagnosticFamily {
  id: string;
  label: string;
  description: string;
}

export interface DiagnosticEntry {
  code: string;
  family: string;
  severity: DiagnosticSeverity;
  explanation: string;
  chapters: ErrorChapterRef[];
}

export const ERROR_FAMILIES: DiagnosticFamily[] = ${JSON.stringify(ERROR_FAMILIES, null, 2)};

export const DIAGNOSTIC_ERRORS: DiagnosticEntry[] = ${JSON.stringify(errors, null, 2)};

export const ERROR_BY_CODE: Record<string, DiagnosticEntry> = Object.fromEntries(
  DIAGNOSTIC_ERRORS.map((e) => [e.code, e]),
);
`;

fs.mkdirSync(path.dirname(outPath), { recursive: true });
fs.writeFileSync(outPath, outTs, "utf8");
console.log(`Generated ${errors.length} diagnostics across ${ERROR_FAMILIES.length} families into ${outPath}`);
