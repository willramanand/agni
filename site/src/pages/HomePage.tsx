import { useEffect, useRef, useState } from "react";
import { Link } from "react-router-dom";
import { ECOSYSTEM_GUIDES } from "../data/ecosystem.ts";
import { CURRENT_RELEASE_VERSION } from "../data/releases.ts";
import { DOC_GROUPS, DOC_MANIFEST } from "../generated/manifest.ts";
import { highlightCode } from "../lib/highlight.tsx";

const CODE_TABS = [
  {
    id: "hello",
    label: "Hello World",
    file: "hello.agni",
    docSlug: "20-io",
    output: `hello\nx = 42, hex 002A`,
    command: "agni run hello.agni",
    code: `module demo::hello;

import std::io;

fn run() fails io::IoError {
    let x: i32 = 42;
    try io::println("hello");
    try io::println($"x = {x}, hex {x:X4}");
    return ok();
}

fn main(): i32 {
    match run() {
        ok() => {
            return 0;
        },
        err(_) => {
            return 1;
        },
    }
}`,
  },
  {
    id: "ownership",
    label: "Ownership",
    file: "buffer.agni",
    docSlug: "05-ownership",
    output: "",
    command: "agni check buffer.agni",
    code: `module demo::buffer;

import std::collection::ArrayList;

struct Buffer {
    data: ArrayList<u8>;
}

// Borrow read-only with \`&T\` — zero lifetime annotations
fn checksum(buf: &Buffer): u32 {
    var acc: u32 = 0;
    for (var i: usize = 0; i < buf.data.len(); i += 1) {
        acc = acc *% 31 +% buf.data[i] as u32;
    }
    return acc;
}

// Explicit \`from\` connects returned view to its source
fn head_slice(buf: &Buffer, n: usize): Slice<u8> from buf {
    return buf.data.as_slice()[0..n];
}`,
  },
  {
    id: "errors",
    label: "Checked Errors",
    file: "config.agni",
    docSlug: "09-errors",
    output: "",
    command: "agni check config.agni",
    code: `module demo::config;

import std::fs;
import std::string::StringView;

enum ConfigError {
    MissingFile,
    InvalidPort,
}

fn parse_port(s: StringView): u16 fails ConfigError {
    if (s.byte_len() == 0) {
        return err(ConfigError::InvalidPort);
    }
    return ok(8080);
}

fn load_port(path: StringView): u16 fails ConfigError {
    match (fs::read_to_string(path)) {
        ok(text) => {
            return parse_port(text.view());
        }
        err(_) => {
            return err(ConfigError::MissingFile);
        }
    }
}`,
  },
  {
    id: "async",
    label: "Async",
    file: "fetch.agni",
    docSlug: "26-async",
    output: "",
    command: "agni check fetch.agni",
    code: `module demo::fetch;

import std::task;
import std::task::timer;
import std::time::Duration;

enum FetchError { Timeout }

async fn fetch_step(ms: u64): u32 fails FetchError {
    if (ms == 0) {
        return err(FetchError::Timeout);
    }
    discard await timer::sleep(Duration::from_millis(ms));
    return ok(200);
}

async fn run_pipeline(): u32 fails FetchError {
    let status = try await fetch_step(5);
    return ok(status);
}`,
  },
  {
    id: "meta",
    label: "Interfaces & const for",
    file: "serial.agni",
    docSlug: "27-annotations",
    output: "",
    command: "agni check serial.agni",
    code: `module demo::serial;

import std::meta;

pub interface Checksum {
    fn checksum(): u32 {
        var acc: u32 = 0;
        const for <F: Checksum>(f in meta::fields<Self>()) {
            acc = acc +% f.get(self).checksum();
        }
        return acc;
    }
}

u32 impl Checksum;
pub fn u32.checksum(): u32 {
    return *self;
}

pub struct Header: Checksum {
    pub magic: u32;
    pub flags: u32;
}`,
  },
  {
    id: "interop",
    label: "C Interop",
    file: "ffi.agni",
    docSlug: "17-c-interop",
    output: "Hello from Agni",
    command: "agni run ffi.agni",
    code: `module demo::ffi;

@link::name("puts")
extern C fn c_puts(s: const c_char*): c_int;

export C fn demo_add(a: i32, b: i32): i32 {
    return a + b;
}

fn greet() {
    /// SAFETY(ffi): c"..." is a static NUL-terminated C string.
    unsafe {
        discard c_puts(c"Hello from Agni".ptr());
    }
}`,
  },
];

const PILLARS = [
  {
    title: "Explicit Ownership, Readable Borrowing",
    body: "Move semantics, scoped borrows, and explicit `from` clauses give you deterministic memory safety without lifetime annotation soup or a garbage collector.",
    link: "/docs/05-ownership",
    linkLabel: "Read Ownership & Borrowing →",
  },
  {
    title: "Checked Errors & Numeric Safety",
    body: "Typed `fails` / `try` error propagation, exhaustive `match` on enums and optionals, and checked integer arithmetic catch bugs at compile time.",
    link: "/docs/09-errors",
    linkLabel: "Read Errors & Safety →",
  },
  {
    title: "Native LLVM Codegen & C Interop",
    body: "Compiles directly to native executables and libraries via LLVM with SIMD vectors, zero-cost generics, inline C interop, and predictable layout.",
    link: "/docs/12-targets",
    linkLabel: "Read Targets & Interop →",
  },
  {
    title: "One Command for Files and Projects",
    body: "Run agni run hello.agni for a single file or agni run for a package. Open agni ui to pick project actions with keyboard or mouse.",
    link: "/docs/02-toolchain#terminal-menu",
    linkLabel: "Explore the terminal menu →",
  },
];

export function HomePage({ onOpenSearch }: { onOpenSearch: () => void }) {
  const [activeTab, setActiveTab] = useState(CODE_TABS[0]!);
  const [installOs, setInstallOs] = useState<"windows" | "unix">("windows");
  const userSelectedOs = useRef(false);
  const [copiedCli, setCopiedCli] = useState(false);

  useEffect(() => {
    if (userSelectedOs.current || typeof navigator === "undefined") return;
    const ua = (navigator.userAgent || "").toLowerCase();
    if (ua.includes("linux") || ua.includes("x11")) {
      setInstallOs("unix");
    }
  }, []);

  const installCmd =
    installOs === "windows"
      ? "irm https://agnilang.org/install.ps1 | iex"
      : "curl -fsSL https://agnilang.org/install.sh | sh";

  function selectInstallOs(os: "windows" | "unix") {
    userSelectedOs.current = true;
    setInstallOs(os);
  }

  async function copyCli() {
    try {
      await navigator.clipboard.writeText(installCmd);
      setCopiedCli(true);
      window.setTimeout(() => setCopiedCli(false), 1600);
    } catch {
      // ignore
    }
  }

  return (
    <main id="main-content">
      {/* Hero */}
      <section className="hero-grid border-b border-border-subtle">
        <div className="mx-auto max-w-7xl px-4 py-14 sm:px-6 sm:py-20">
          <div className="grid gap-10 lg:grid-cols-12 lg:items-center">
            <div className="lg:col-span-6 space-y-5">
              <div className="flex flex-wrap items-center gap-2.5">
                <div className="inline-flex items-center gap-2 rounded-full border border-border-subtle bg-surface-elevated px-3 py-1 text-xs font-mono text-text-secondary">
                  <img src="/agni-flame.svg" alt="" aria-hidden="true" width={16} height={16} className="h-4 w-4" />
                  <span>Agni · .agni · Native LLVM</span>
                </div>
                <Link
                  to="/releases"
                  className="inline-flex items-center gap-1.5 rounded-full border border-agni-orange/40 bg-agni-orange/10 px-3 py-1 text-xs font-mono font-semibold text-agni-orange hover:bg-agni-orange/20 transition"
                >
                  <span>Current: v{CURRENT_RELEASE_VERSION}</span>
                  <span aria-hidden="true">→</span>
                </Link>
              </div>

              <div className="space-y-2">
                <h1 className="font-display text-4xl sm:text-5xl lg:text-[52px] font-bold tracking-tight leading-[1.08] text-text-primary">
                  The Agni Programming Language
                </h1>
                <p className="font-display text-2xl sm:text-3xl font-bold tracking-tight leading-snug text-text-primary">
                  Systems programming,{" "}
                  <span className="agni-gradient-text">forged for clarity.</span>
                </p>
              </div>

              <p className="max-w-xl text-base sm:text-lg leading-relaxed text-text-secondary">
                Agni is a systems programming language that compiles to native code with LLVM. The
                compiler checks ownership, borrowing and error handling. You can call C libraries
                directly from Agni, and find packages on the{" "}
                <a
                  href="https://pkg.agnilang.org"
                  target="_blank"
                  rel="noreferrer"
                  className="font-medium text-agni-orange hover:underline"
                >
                  pkg.agnilang.org
                </a>{" "}
                package registry.
              </p>

              {/* Quick Install Bar */}
              <div className="max-w-xl space-y-2">
                <div className="overflow-hidden rounded-xl border border-border-subtle bg-surface-elevated">
                  <div className="flex items-center justify-between border-b border-border-subtle px-3 py-1.5 text-[11px]">
                    <div className="flex items-center gap-1">
                      <button
                        type="button"
                        onClick={() => selectInstallOs("windows")}
                        className={`rounded-md px-2 py-0.5 font-mono transition ${
                          installOs === "windows"
                            ? "bg-agni-orange/15 font-semibold text-agni-orange"
                            : "text-text-muted hover:text-text-primary"
                        }`}
                      >
                        PowerShell
                      </button>
                      <button
                        type="button"
                        onClick={() => selectInstallOs("unix")}
                        className={`rounded-md px-2 py-0.5 font-mono transition ${
                          installOs === "unix"
                            ? "bg-agni-orange/15 font-semibold text-agni-orange"
                            : "text-text-muted hover:text-text-primary"
                        }`}
                      >
                        Linux x64
                      </button>
                    </div>
                    <Link
                      to="/install"
                      className="font-mono text-[11px] text-text-muted hover:text-agni-orange transition"
                    >
                      All install options →
                    </Link>
                  </div>
                  <div className="flex items-center justify-between gap-3 px-4 py-2.5 font-mono text-xs sm:text-sm">
                    <div className="flex items-center gap-2.5 min-w-0 overflow-x-auto">
                      <span className="select-none font-bold text-agni-orange">
                        {installOs === "windows" ? ">" : "$"}
                      </span>
                      <code className="whitespace-nowrap text-text-primary">{installCmd}</code>
                    </div>
                    <button
                      type="button"
                      onClick={() => void copyCli()}
                      className="shrink-0 rounded-lg border border-border-subtle bg-surface px-2.5 py-1 text-xs font-sans font-medium text-text-secondary hover:border-agni-orange hover:text-text-primary transition"
                    >
                      {copiedCli ? "Copied" : "Copy"}
                    </button>
                  </div>
                </div>
                <details className="rounded-lg border border-border-subtle/80 bg-surface-elevated/60 px-3 py-1.5 text-xs text-text-secondary">
                  <summary className="cursor-pointer font-mono text-[11px] text-text-muted hover:text-text-primary">
                    Commands for both platforms (Windows &amp; Linux x64)
                  </summary>
                  <div className="mt-2 space-y-1.5 pb-1 font-mono text-[11px]">
                    <div className="flex flex-wrap items-center gap-2">
                      <span className="text-text-muted">Windows PowerShell:</span>
                      <code className="text-text-primary">irm https://agnilang.org/install.ps1 | iex</code>
                    </div>
                    <div className="flex flex-wrap items-center gap-2">
                      <span className="text-text-muted">Linux x64:</span>
                      <code className="text-text-primary">curl -fsSL https://agnilang.org/install.sh | sh</code>
                    </div>
                  </div>
                </details>
              </div>

              <div className="flex flex-wrap items-center gap-3 pt-1">
                <Link to="/install" className="agni-btn-chamfer px-6 py-3 text-sm">
                  Install Agni
                </Link>
                <Link
                  to="/tour"
                  className="inline-flex items-center gap-2 rounded-xl border border-border-subtle bg-surface-elevated px-5 py-3 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
                >
                  Take the language tour
                </Link>
                <Link
                  to="/examples/basics-hello"
                  className="inline-flex items-center gap-2 rounded-xl border border-border-subtle bg-surface px-4 py-3 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
                >
                  See Hello World
                </Link>
                <button
                  type="button"
                  onClick={onOpenSearch}
                  className="inline-flex items-center gap-2 rounded-xl border border-border-subtle bg-surface px-4 py-3 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
                >
                  Search docs &amp; pkgs
                </button>
              </div>
            </div>

            {/* Interactive Code Showcase with stdout */}
            <div className="lg:col-span-6 min-w-0">
              <div className="agni-gradient-border overflow-hidden rounded-2xl shadow-brand">
                <div className="flex items-center gap-1 overflow-x-auto border-b border-neutral-700 bg-neutral-800 px-3 pt-2.5">
                  {CODE_TABS.map((tab) => {
                    const isActive = tab.id === activeTab.id;
                    return (
                      <button
                        key={tab.id}
                        type="button"
                        onClick={() => setActiveTab(tab)}
                        className={`shrink-0 rounded-t-lg px-3 py-2 text-xs font-medium transition ${
                          isActive
                            ? "bg-neutral-900 text-agni-orange border-t border-x border-neutral-700"
                            : "text-neutral-400 hover:text-neutral-100"
                        }`}
                      >
                        {tab.label}
                      </button>
                    );
                  })}
                </div>

                <div className="bg-neutral-900">
                  <div className="flex items-center justify-between border-b border-neutral-800 px-4 py-2 text-xs font-mono text-neutral-400">
                    <span>{activeTab.file}</span>
                    <Link
                      to={`/docs/${activeTab.docSlug}`}
                      className="text-agni-orange hover:underline"
                    >
                      Read chapter →
                    </Link>
                  </div>
                  <pre className="overflow-x-auto p-4 sm:p-5 font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
                    <code>{highlightCode(activeTab.code, "agni")}</code>
                  </pre>
                  <div className="border-t border-neutral-800 bg-neutral-950/90 px-4 py-3 font-mono text-xs">
                    <div className="text-neutral-400">
                      <span className="text-agni-orange select-none">$ </span>
                      <span>{activeTab.command}</span>
                    </div>
                    {activeTab.output ? (
                      <pre className="mt-1.5 whitespace-pre-wrap text-emerald-300">
                        {activeTab.output}
                      </pre>
                    ) : (
                      <div className="mt-1.5 text-neutral-400">check passed (exit code 0)</div>
                    )}
                  </div>
                </div>
              </div>
            </div>
          </div>
        </div>
      </section>

      {/* Three-Way Documentation Entry */}
      <section className="border-b border-border-subtle bg-surface">
        <div className="mx-auto max-w-7xl px-4 py-10 sm:px-6">
          <div className="grid gap-4 md:grid-cols-3">
            <Link
              to="/tour"
              className="group rounded-2xl border border-agni-orange/40 bg-agni-orange/5 p-5 transition hover:-translate-y-0.5 hover:border-agni-orange"
            >
              <div className="font-mono text-[11px] font-semibold uppercase tracking-wider text-agni-orange">
                Start Here · 12 Lessons
              </div>
              <h2 className="mt-1.5 font-display text-lg font-bold text-text-primary group-hover:text-agni-orange transition">
                Language Tour →
              </h2>
              <p className="mt-1.5 text-sm leading-relaxed text-text-secondary">
                Step-by-step beginner guide introducing values, errors, ownership, borrowing, and
                concurrency with runnable code.
              </p>
            </Link>
            <Link
              to="/examples"
              className="group rounded-2xl border border-border-subtle bg-surface-elevated p-5 transition hover:-translate-y-0.5 hover:border-agni-orange/60"
            >
              <div className="font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
                Quick Recipes · 31 Samples
              </div>
              <h2 className="mt-1.5 font-display text-lg font-bold text-text-primary group-hover:text-agni-orange transition">
                Feature Examples →
              </h2>
              <p className="mt-1.5 text-sm leading-relaxed text-text-secondary">
                Concise, single-topic programs sourced straight from <code className="font-mono text-xs">examples/</code> across basics, data, errors, memory, abstractions, and systems.
              </p>
            </Link>
            <Link
              to="/docs"
              className="group rounded-2xl border border-border-subtle bg-surface-elevated p-5 transition hover:-translate-y-0.5 hover:border-agni-orange/60"
            >
              <div className="font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
                Deep Reference · 29 Chapters
              </div>
              <h2 className="mt-1.5 font-display text-lg font-bold text-text-primary group-hover:text-agni-orange transition">
                Technical Manual →
              </h2>
              <p className="mt-1.5 text-sm leading-relaxed text-text-secondary">
                Exact semantics, compiler pipeline, unsafe memory, SIMD, targets, and C interop
                for experienced systems engineers.
              </p>
            </Link>
          </div>
        </div>
      </section>

      {/* What can I build? — placed BEFORE the chapter directory */}
      <section className="border-b border-border-subtle bg-surface-elevated/40">
        <div className="mx-auto max-w-7xl px-4 py-14 sm:px-6">
          <div className="mb-8 flex flex-col gap-3 sm:flex-row sm:items-end sm:justify-between">
            <div>
              <div className="font-mono text-xs uppercase tracking-widest text-agni-orange">
                Ecosystem &amp; Frameworks
              </div>
              <h2 className="mt-1 font-display text-2xl sm:text-3xl font-bold tracking-tight text-text-primary">
                What can I build?
              </h2>
              <p className="mt-1.5 max-w-2xl text-sm text-text-secondary">
                Official Agni packages cover web APIs, SQL databases, CLIs, desktop windowing,
                typed UIX interfaces, and direct GPU rendering.
              </p>
            </div>
            <Link
              to="/ecosystem"
              className="text-sm font-semibold text-agni-orange hover:text-agni-crimson transition shrink-0"
            >
              Browse all 25 official packages →
            </Link>
          </div>

          <div className="grid gap-4 sm:grid-cols-2 lg:grid-cols-3">
            {ECOSYSTEM_GUIDES.map((guide) => (
              <div
                key={guide.slug}
                className="flex flex-col justify-between rounded-2xl border border-border-subtle bg-surface-elevated p-5 transition hover:-translate-y-0.5 hover:border-agni-orange/60"
              >
                <div>
                  <div className="flex items-center justify-between gap-2">
                    <h3 className="font-display text-lg font-bold text-text-primary">
                      {guide.name}
                    </h3>
                    <span className="rounded bg-surface-muted px-2 py-0.5 font-mono text-[11px] text-text-secondary">
                      {guide.category}
                    </span>
                  </div>
                  <p className="mt-0.5 font-mono text-xs text-agni-orange">{guide.tagline}</p>
                  <p className="mt-2.5 text-sm leading-relaxed text-text-secondary">
                    {guide.description}
                  </p>
                </div>
                <div className="mt-4 flex flex-wrap items-center justify-between gap-2 border-t border-border-subtle pt-3 text-xs">
                  <Link
                    to={`/ecosystem/${guide.slug}`}
                    className="font-semibold text-agni-orange hover:underline"
                  >
                    Read guide →
                  </Link>
                  <a
                    href={guide.registryUrl}
                    target="_blank"
                    rel="noreferrer"
                    className="font-mono text-text-muted hover:text-text-primary transition"
                  >
                    pkg.agnilang.org ↗
                  </a>
                </div>
              </div>
            ))}
          </div>

          <div className="mt-6 rounded-xl border border-border-subtle bg-surface px-4 py-3 text-xs leading-relaxed text-text-secondary">
            <strong className="text-text-primary">Native SDK prerequisites:</strong>{" "}
            Linking native executables requires LLVM 23 with MSVC Build Tools / Windows SDK on
            Windows x64, or Clang 23 / LLD 23 / libc dev headers on Linux x64.{" "}
            <Link
              to="/docs/02-toolchain#optional-veyl-uix-projects"
              className="font-medium text-agni-orange hover:underline"
            >
              Veyl UIX projects
            </Link>{" "}
            are optional external packages requiring a separately installed matched native SDK.{" "}
            <Link to="/support" className="font-medium text-agni-orange hover:underline">
              View support matrix →
            </Link>
          </div>
        </div>
      </section>

      {/* Core Pillars */}
      <section className="mx-auto max-w-7xl px-4 py-14 sm:px-6">
        <div className="mb-8 flex flex-col gap-3 sm:flex-row sm:items-end sm:justify-between">
          <div className="max-w-2xl">
            <h2 className="font-display text-2xl sm:text-3xl font-bold tracking-tight text-text-primary">
              Built for engineers coming from C, C++, Rust, Go, and Zig
            </h2>
            <p className="mt-2 text-sm sm:text-base text-text-secondary">
              Predictable layout, explicit resource lifetimes, and readable diagnostics across
              small tools and larger native systems.
            </p>
          </div>
          <Link
            to="/why"
            className="text-sm font-semibold text-agni-orange hover:underline shrink-0"
          >
            Compare tradeoffs →
          </Link>
        </div>

        <div className="grid gap-5 sm:grid-cols-2 lg:grid-cols-4">
          {PILLARS.map((pillar) => (
            <div
              key={pillar.title}
              className="flex flex-col justify-between rounded-2xl border border-border-subtle bg-surface-elevated p-5 transition hover:-translate-y-0.5 hover:border-agni-orange/60"
            >
              <div>
                <h3 className="font-display text-base font-bold text-text-primary">
                  {pillar.title}
                </h3>
                <p className="mt-2 text-sm leading-relaxed text-text-secondary">{pillar.body}</p>
              </div>
              <Link
                to={pillar.link}
                className="mt-5 inline-flex text-xs font-semibold text-agni-orange hover:text-agni-crimson transition"
              >
                {pillar.linkLabel}
              </Link>
            </div>
          ))}
        </div>
      </section>

      {/* Complete Manual Book Overview */}
      <section className="border-y border-border-subtle bg-surface-elevated/40">
        <div className="mx-auto max-w-7xl px-4 py-14 sm:px-6">
          <div className="mb-10 flex flex-col gap-3 sm:flex-row sm:items-end sm:justify-between">
            <div>
              <div className="font-mono text-xs uppercase tracking-widest text-agni-orange">
                The Agni Technical Manual
              </div>
              <h2 className="mt-1 font-display text-2xl sm:text-3xl font-bold tracking-tight text-text-primary">
                29 in-depth reference chapters + Standard Library Index
              </h2>
            </div>
            <div className="flex flex-wrap items-center gap-4">
              <Link
                to="/tour"
                className="text-sm font-semibold text-text-secondary hover:text-agni-orange transition"
              >
                New? Start Language Tour →
              </Link>
              <Link
                to="/std"
                className="text-sm font-semibold text-text-secondary hover:text-agni-orange transition"
              >
                Explore /std Reference →
              </Link>
              <Link
                to="/docs/01-tour"
                className="text-sm font-semibold text-agni-orange hover:text-agni-crimson transition"
              >
                Open Chapter 01 →
              </Link>
            </div>
          </div>

          <div className="grid gap-6 md:grid-cols-2 lg:grid-cols-3">
            {DOC_GROUPS.map((group) => {
              const items = DOC_MANIFEST.filter((d) => d.group === group.id);
              return (
                <div
                  key={group.id}
                  className="rounded-2xl border border-border-subtle bg-surface-elevated p-5"
                >
                  <h3 className="font-display text-sm font-bold uppercase tracking-wider text-agni-orange">
                    {group.title}
                  </h3>
                  <ul className="mt-3.5 space-y-2">
                    {items.map((doc) => (
                      <li key={doc.slug}>
                        <Link
                          to={`/docs/${doc.slug}`}
                          className="group flex items-baseline gap-2.5 rounded-lg px-2 py-1.5 text-sm transition hover:bg-surface-muted"
                        >
                          <span className="shrink-0 font-mono text-xs text-text-muted group-hover:text-agni-orange">
                            {doc.num === "std" ? "STD" : doc.num}
                          </span>
                          <span className="text-text-primary group-hover:text-agni-orange transition">
                            {doc.title}
                          </span>
                        </Link>
                      </li>
                    ))}
                  </ul>
                </div>
              );
            })}
          </div>
        </div>
      </section>

      {/* Package Registry Callout */}
      <section className="mx-auto max-w-7xl px-4 py-14 sm:px-6">
        <div className="agni-gradient-border rounded-2xl p-6 sm:p-10">
          <div className="flex flex-col gap-6 sm:flex-row sm:items-center sm:justify-between">
            <div className="flex items-start gap-4 sm:items-center">
              <img
                src="/agni-registry-light.svg"
                alt=""
                aria-hidden="true"
                width={56}
                height={56}
                className="block dark:hidden h-14 w-14 shrink-0 object-contain"
              />
              <img
                src="/agni-registry-dark.svg"
                alt=""
                aria-hidden="true"
                width={56}
                height={56}
                className="hidden dark:block h-14 w-14 shrink-0 object-contain"
              />
              <div>
                <h2 className="font-display text-xl sm:text-2xl font-bold text-text-primary">
                  Official Package Registry — pkg.agnilang.org
                </h2>
                <p className="mt-1 max-w-xl text-sm text-text-secondary">
                  Use Rhift for rendering, Veyl for typed interfaces, or Weft for HTTP.
                  Find the current dependency declaration on each package page.
                </p>
                <p className="mt-3 text-sm text-text-secondary">
                  <Link className="underline hover:text-agni-orange" to="/docs/02-toolchain#optional-veyl-uix-projects">
                    Set up a Veyl UIX project
                  </Link>
                  {" · "}
                  <Link className="underline hover:text-agni-orange" to="/releases">
                    Release notes (v{CURRENT_RELEASE_VERSION})
                  </Link>
                </p>
              </div>
            </div>

            <a
              href="https://pkg.agnilang.org"
              target="_blank"
              rel="noreferrer"
              className="agni-btn-chamfer shrink-0 px-6 py-3 text-sm"
            >
              Explore pkg.agnilang.org ↗
            </a>
          </div>
        </div>
      </section>
    </main>
  );
}
