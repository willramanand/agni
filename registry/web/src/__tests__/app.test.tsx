import { QueryClient, QueryClientProvider } from "@tanstack/react-query";
import { render, screen, waitFor, within } from "@testing-library/react";
import userEvent from "@testing-library/user-event";
import type { ReactNode } from "react";
import { MemoryRouter } from "react-router-dom";
import { beforeEach, describe, expect, it, vi } from "vitest";
import { AppRoutes } from "../App.tsx";
import type { ApiTokenSummary } from "../api/types.ts";
import {
  getPackageDetail,
  getPackageVersion,
  getPackageVersionSourceFile,
  setCsrfToken,
} from "../api/client.ts";
import { ThemeToggle } from "../components/ui/ThemeToggle.tsx";
import { ThemeProvider } from "../context/ThemeContext.tsx";
import { ToastProvider } from "../context/ToastContext.tsx";
import { readmeUrl } from "../lib/readme.ts";
import { isIndexablePackageTab, isPackageTab, PACKAGE_TABS } from "../lib/tabs.ts";

interface MockRequestRecord {
  url: string;
  method: string;
  headers: Record<string, string>;
  body: string;
}

function makeJsonResponse(data: unknown, status = 200): Response {
  return new Response(JSON.stringify(data), {
    status,
    headers: { "content-type": "application/json" },
  });
}

function renderApp(initialPath: string) {
  const client = new QueryClient({
    defaultOptions: {
      queries: { retry: false },
      mutations: { retry: false },
    },
  });

  function Wrapper({ children }: { children: ReactNode }) {
    return (
      <ThemeProvider>
        <ToastProvider>
          <QueryClientProvider client={client}>
            <MemoryRouter initialEntries={[initialPath]}>{children}</MemoryRouter>
          </QueryClientProvider>
        </ToastProvider>
      </ThemeProvider>
    );
  }

  return render(<AppRoutes />, { wrapper: Wrapper });
}

describe("Agni Registry SPA", () => {
  const requests: MockRequestRecord[] = [];
  const writeTextMock = vi.fn().mockResolvedValue(undefined);

  beforeEach(() => {
    requests.length = 0;
    writeTextMock.mockClear();
    setCsrfToken(null);
    document.cookie = "agni_csrf=; Max-Age=0; path=/";
    window.localStorage.clear();
    document.documentElement.classList.remove("dark");

    Object.defineProperty(navigator, "clipboard", {
      configurable: true,
      value: { writeText: writeTextMock },
    });
  });

  it("toggles light/dark theme and persists choice to localStorage", async () => {
    const user = userEvent.setup();
    render(
      <ThemeProvider>
        <ThemeToggle />
      </ThemeProvider>,
    );

    expect(document.documentElement.classList.contains("dark")).toBe(false);
    const btn = screen.getByRole("button", { name: /switch to dark mode/i });
    await user.click(btn);

    expect(document.documentElement.classList.contains("dark")).toBe(true);
    expect(window.localStorage.getItem("agni_theme")).toBe("dark");

    const lightBtn = screen.getByRole("button", { name: /switch to light mode/i });
    await user.click(lightBtn);
    expect(document.documentElement.classList.contains("dark")).toBe(false);
    expect(window.localStorage.getItem("agni_theme")).toBe("light");
  });

  it("renders HomePage with recent packages, stats, and copyable CLI bar", async () => {
    const user = userEvent.setup();
    const copySpy = vi.spyOn(navigator.clipboard, "writeText").mockResolvedValue(undefined);
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input, init) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      requests.push({
        url,
        method: init?.method ?? "GET",
        headers: Object.fromEntries(new Headers(init?.headers).entries()),
        body: typeof init?.body === "string" ? init.body : "",
      });

      if (url.endsWith("/api/v1/me")) {
        return makeJsonResponse({ error: "unauthorized", message: "No session" }, 401);
      }
      if (url.includes("/api/v1/packages")) {
        return makeJsonResponse({
          packages: [
            {
              name: "knot",
              description: "Zero-copy cryptographic utilities for Agni",
              license: "MIT",
              repository: "https://github.com/agni/knot",
              homepage: "",
              updated_at: "2026-12-10T10:00:00.000Z",
              latest_version: "0.2.0",
              version_count: 2,
              yanked_count: 0,
            },
          ],
          limit: 6,
          offset: 0,
          total: 1,
          packages_total: 1,
          versions_total: 2,
        });
      }
      return makeJsonResponse({ error: "not_found" }, 404);
    });

    renderApp("/");

    expect(await screen.findByText("knot")).toBeInTheDocument();
    expect(screen.getByText("v0.2.0")).toBeInTheDocument();
    expect(screen.getByText(/Zero-copy cryptographic utilities/i)).toBeInTheDocument();

    expect(screen.getByRole("link", { name: "Install Agni" })).toHaveAttribute("href", "https://agnilang.org/install");
    expect(screen.getByRole("link", { name: "Agni CLI guide" })).toHaveAttribute("href", "https://agnilang.org/docs/02-toolchain");
    expect(screen.getByRole("link", { name: "Read the knot examples" })).toHaveAttribute("href", "/packages/knot");
    expect(screen.getByRole("button", { name: "Copy agni build --locked" })).toBeInTheDocument();
    const copyBtn = screen.getByRole("button", { name: "Copy agni add knot" });
    await user.click(copyBtn);
    expect(copySpy).toHaveBeenCalledWith("agni add knot");
  });

  it.each([false, true])("keeps README provenance separate from installs (all yanked %s)", async (allYanked) => {
    const published = (version: string, yanked: boolean, day: number) => ({
      version, yanked, published_at: `2026-12-${day}T00:00:00.000Z`,
    });
    const repo = "https://github.com/willramanand/agni-packages";
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      if (!String(input).endsWith("/api/v1/packages/knot")) return makeJsonResponse({}, 401);
      return makeJsonResponse({
        package: {
          name: "knot", official: true, repository: repo,
          readme_md: [
            "[Get started](#quick-start)", "## Quick `start`", "## Quick start",
            "[Guide](./docs/guide.md#setup)", "![Diagram](img/diagram.png)",
            "[Source](https://example.org/path)", "[Unresolved](../../../missing.md)",
            "[Bad link](//invalid.example.org)",
          ].join("\n\n"),
        },
        owners: [],
        versions: [published("0.4.0-rc.1", allYanked, 14), published("0.3.1", true, 15)],
      });
    });
    renderApp("/packages/knot");
    expect(await screen.findByText("README from v0.3.1 (yanked).")).toBeInTheDocument();
    expect(screen.getByRole("link", { name: "Get started" })).toHaveAttribute("href", "#readme-quick-start");
    const headings = screen.getAllByRole("heading", { name: "Quick start" });
    expect(headings.map((h) => h.id)).toEqual(["readme-quick-start", "readme-quick-start-1"]);
    expect(screen.getByRole("link", { name: "Guide" })).toHaveAttribute(
      "href", `${repo}/blob/packages-v0.3.1/packages/knot/docs/guide.md#setup`,
    );
    expect(screen.getByAltText("Diagram")).toHaveAttribute(
      "src", "https://raw.githubusercontent.com/willramanand/agni-packages/packages-v0.3.1/packages/knot/img/diagram.png",
    );
    expect(screen.getByRole("link", { name: "Source" })).toHaveAttribute("href", "https://example.org/path");
    expect(screen.queryByRole("link", { name: /Unresolved|Bad link/ })).not.toBeInTheDocument();
    if (allYanked) {
      expect(screen.queryByRole("button", { name: /Copy agni add/ })).not.toBeInTheDocument();
      expect(screen.getAllByText("No release is available for new projects.").length).toBeGreaterThan(0);
    } else {
      expect(screen.queryByRole("button", { name: "Copy agni add knot@0.4.0-rc.1" })).not.toBeInTheDocument();
      expect(screen.getByText("Prerelease")).toBeInTheDocument();
      const confirmCheckbox = screen.getByRole("checkbox", { name: /understand.*0\.4\.0-rc\.1.*prerelease/i });
      await userEvent.setup().click(confirmCheckbox);
      expect(await screen.findByRole("button", { name: "Copy agni add knot@0.4.0-rc.1" })).toBeInTheDocument();
    }
  });

  it("keeps README paths inside a known source repository", () => {
    const repository = "https://github.com/willramanand/agni-packages";
    const pkg = { name: "rhift_vulkan", repository, official: true };
    expect(readmeUrl("../../README.md", pkg, "0.3.0")).toBe(
      `${repository}/blob/packages-v0.3.0/packages/rhift/README.md`,
    );
    expect(readmeUrl("src/", pkg, "0.4.0")).toBe(
      `${repository}/tree/packages-v0.4.0/packages/rhift/bindings/vulkan/src/`,
    );
    expect(readmeUrl("intro.md", { ...pkg, official: false }, "0.3.0")).toBeUndefined();
    expect(readmeUrl("./intro.md", { name: "demo", repository: "https://github.com/example/demo.git" }))
      .toBe("https://github.com/example/demo/blob/HEAD/intro.md");
    expect(readmeUrl("./intro.md", { name: "demo", repository: "" })).toBeUndefined();
  });

  it("renders PackageDetailPage with SemVer order and owner yank + add-owner controls", async () => {
    const user = userEvent.setup();
    let yanked020 = false;
    const ownersList = ["alice"];

    vi.spyOn(globalThis, "fetch").mockImplementation(async (input, init) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      const method = (init?.method ?? "GET").toUpperCase();
      const bodyStr = typeof init?.body === "string" ? init.body : "";
      requests.push({
        url,
        method,
        headers: Object.fromEntries(new Headers(init?.headers).entries()),
        body: bodyStr,
      });

      if (url.endsWith("/api/v1/me")) {
        return makeJsonResponse({
          github_login: "alice",
          display_name: "Alice",
          created_at: "2026-12-01T00:00:00.000Z",
          csrf_token: "csrf-alice-123",
        });
      }
      if (url.endsWith("/api/v1/packages/knot")) {
        return makeJsonResponse({
          package: {
            name: "knot",
            canonical_name: "knot",
            description: "Deterministic crypto kit",
            repository: "https://github.com/agni/knot",
            license: "MIT",
            homepage: "https://agnilang.org",
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-10T00:00:00.000Z",
          },
          owners: [...ownersList],
          versions: [
            {
              version: "0.1.0",
              archive_sha256: "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
              tree_blake3: "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
              size_bytes: 2048,
              yanked: false,
              yanked_reason: "",
              published_at: "2026-12-01T00:00:00.000Z",
            },
            {
              version: "0.2.0",
              archive_sha256: "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
              tree_blake3: "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd",
              size_bytes: 4096,
              yanked: yanked020,
              yanked_reason: yanked020 ? "buggy release" : "",
              published_at: "2026-12-10T00:00:00.000Z",
            },
          ],
        });
      }
      if (url.endsWith("/api/v1/packages/knot/0.2.0/yank") && method === "POST") {
        yanked020 = true;
        return makeJsonResponse({ name: "knot", version: "0.2.0", yanked: true, reason: "buggy release" });
      }
      if (url.endsWith("/api/v1/packages/knot/owners") && method === "POST") {
        ownersList.push("bob");
        return makeJsonResponse({ name: "knot", added: "bob" }, 201);
      }
      return makeJsonResponse({ error: "not_found" }, 404);
    });

    renderApp("/packages/knot");

    expect(await screen.findByRole("heading", { name: "knot" })).toBeInTheDocument();
    const rows = screen.getAllByRole("row");
    // Row 0 is header, Row 1 should be 0.2.0 (newest semver first)
    expect(rows[1]).toHaveTextContent("0.2.0");
    expect(rows[2]).toHaveTextContent("0.1.0");

    const yankButtons = screen.getAllByRole("button", { name: "Yank" });
    await user.click(yankButtons[0]!);

    const dialog = await screen.findByRole("dialog");
    const reasonInput = within(dialog).getByLabelText(/Reason/i);
    await user.type(reasonInput, "buggy release");
    await user.click(within(dialog).getByRole("button", { name: "Confirm Yank" }));

    await waitFor(() => {
      const yankCall = requests.find((r) => r.url.endsWith("/api/v1/packages/knot/0.2.0/yank"));
      expect(yankCall).toBeDefined();
      expect(yankCall?.headers["x-csrf-token"]).toBe("csrf-alice-123");
      expect(JSON.parse(yankCall!.body)).toEqual({ reason: "buggy release" });
    });

    const ownerInput = screen.getByLabelText("GitHub handle to add as owner");
    await user.type(ownerInput, "bob");
    await user.click(screen.getByRole("button", { name: "Add" }));

    await waitFor(() => {
      expect(screen.getByRole("button", { name: "Remove owner bob" })).toBeInTheDocument();
    });
  });

  it("supports DashboardPage package yank, token minting with one-time display, and token revocation", async () => {
    const user = userEvent.setup();
    const tokenRows: ApiTokenSummary[] = [
      {
        id: 10,
        name: "existing-ci",
        token_prefix: "agni_abc123",
        scopes: "publish,yank",
        expires_at: "2027-01-01T00:00:00.000Z",
        last_used_at: null,
        revoked_at: null,
        created_at: "2026-12-01T00:00:00.000Z",
      },
    ];
    let yanked010 = false;

    vi.spyOn(globalThis, "fetch").mockImplementation(async (input, init) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      const method = (init?.method ?? "GET").toUpperCase();
      const bodyStr = typeof init?.body === "string" ? init.body : "";
      requests.push({
        url,
        method,
        headers: Object.fromEntries(new Headers(init?.headers).entries()),
        body: bodyStr,
      });

      if (url.endsWith("/api/v1/me")) {
        return makeJsonResponse({
          github_login: "alice",
          display_name: "Alice",
          created_at: "2026-12-01T00:00:00.000Z",
          csrf_token: "csrf-dash-999",
        });
      }
      if (url.endsWith("/api/v1/me/packages")) {
        return makeJsonResponse({
          packages: [
            {
              name: "knot",
              description: "Crypto kit",
              license: "MIT",
              repository: "",
              homepage: "",
              updated_at: "2026-12-10T00:00:00.000Z",
              latest_version: "0.1.0",
              version_count: 1,
              yanked_count: yanked010 ? 1 : 0,
            },
          ],
        });
      }
      if (url.endsWith("/api/v1/packages/knot")) {
        return makeJsonResponse({
          package: {
            name: "knot",
            canonical_name: "knot",
            description: "Crypto kit",
            repository: "",
            license: "MIT",
            homepage: "",
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-10T00:00:00.000Z",
          },
          owners: ["alice"],
          versions: [
            {
              version: "0.1.0",
              archive_sha256: "a".repeat(64),
              tree_blake3: "b".repeat(64),
              size_bytes: 1024,
              yanked: yanked010,
              yanked_reason: "",
              published_at: "2026-12-01T00:00:00.000Z",
            },
          ],
        });
      }
      if (url.endsWith("/api/v1/packages/knot/0.1.0/yank") && method === "POST") {
        yanked010 = true;
        return makeJsonResponse({ name: "knot", version: "0.1.0", yanked: true, reason: "broken" });
      }
      if (url.endsWith("/api/v1/tokens") && method === "GET") {
        return makeJsonResponse({ tokens: [...tokenRows] });
      }
      if (url.endsWith("/api/v1/tokens") && method === "POST") {
        tokenRows.unshift({
          id: 11,
          name: "release-bot",
          token_prefix: "agni_new999",
          scopes: "publish,yank",
          expires_at: "2027-03-01T00:00:00.000Z",
          last_used_at: null,
          revoked_at: null,
          created_at: "2026-12-13T00:00:00.000Z",
        });
        return makeJsonResponse(
          {
            id: 11,
            name: "release-bot",
            token: "agni_new999_full_secret_value",
            token_prefix: "agni_new999",
            scopes: ["publish", "yank"],
            expires_at: "2027-03-01T00:00:00.000Z",
          },
          201,
        );
      }
      if (url.endsWith("/api/v1/tokens/10") && method === "DELETE") {
        tokenRows[1] = { ...tokenRows[1]!, revoked_at: "2026-12-13T01:00:00.000Z" };
        return makeJsonResponse({ revoked: true, id: 10 });
      }
      return makeJsonResponse({ error: "not_found" }, 404);
    });

    renderApp("/dashboard");

    // 1. Owned package quick yank modal
    expect(await screen.findByText("knot")).toBeInTheDocument();
    await user.click(screen.getByRole("button", { name: "Manage" }));
    const pkgDialog = await screen.findByRole("dialog");
    await user.click(within(pkgDialog).getByRole("button", { name: "Yank" }));
    const confirmYankBtn = await screen.findByRole("button", { name: "Confirm Yank" });
    await user.click(confirmYankBtn);
    await waitFor(() => {
      expect(requests.some((r) => r.url.endsWith("/api/v1/packages/knot/0.1.0/yank"))).toBe(true);
    });
    await user.click(screen.getByRole("button", { name: "Close modal" }));

    await user.click(screen.getByRole("tab", { name: "Publish Setup" }));
    for (const command of ["login", "login --device", "publish --dry-run", "publish", "yank --help"]) {
      expect(screen.getByRole("button", { name: `Copy agni ${command}` })).toBeInTheDocument();
    }

    // 2. API Tokens tab: mint + one-time copy + revoke
    await user.click(screen.getByRole("tab", { name: /API Tokens/i }));
    expect(await screen.findByText("existing-ci")).toBeInTheDocument();

    await user.click(screen.getByRole("button", { name: "New Token" }));
    const mintDialog = await screen.findByRole("dialog");
    await user.type(within(mintDialog).getByLabelText("Token Name"), "release-bot");
    await user.click(within(mintDialog).getByRole("button", { name: "Create Token" }));

    expect(await screen.findByText("agni_new999_full_secret_value")).toBeInTheDocument();
    await user.click(screen.getByRole("button", { name: "Done" }));

    // Revoke existing token
    const existingRow = screen.getByText("existing-ci").closest("tr")!;
    await user.click(within(existingRow).getByRole("button", { name: "Revoke" }));
    await user.click(await screen.findByRole("button", { name: "Confirm Revoke" }));

    await waitFor(() => {
      const delCall = requests.find((r) => r.url.endsWith("/api/v1/tokens/10") && r.method === "DELETE");
      expect(delCall).toBeDefined();
      expect(delCall?.headers["x-csrf-token"]).toBe("csrf-dash-999");
    });
  });

  it("syncs directory search and filters with URL params, resets page to 1, and hides unavailable downloads", async () => {
    const user = userEvent.setup();
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      requests.push({ url, method: "GET", headers: {}, body: "" });

      if (url.endsWith("/api/v1/me")) {
        return makeJsonResponse({ error: "unauthorized" }, 401);
      }
      if (url.includes("/api/v1/packages")) {
        return makeJsonResponse({
          packages: [
            {
              name: "agni_web",
              description: "HTTP toolkit for Agni",
              license: "MIT",
              repository: "https://github.com/agni/web",
              homepage: "",
              updated_at: "2026-12-12T00:00:00.000Z",
              downloads: 0,
              downloads_status: "unavailable",
              official: true,
              recommended_stable: "1.2.0",
              version_count: 3,
            },
            {
              name: "agni_next",
              description: "Preview framework",
              license: "Apache-2.0",
              repository: "https://github.com/agni/next",
              homepage: "",
              updated_at: "2026-12-11T00:00:00.000Z",
              downloads: 0,
              downloads_status: "unavailable",
              official: false,
              latest_preview: "0.1.0-beta.1",
              version_count: 1,
            },
          ],
          limit: 24,
          offset: 0,
          total: 50,
          packages_total: 50,
          versions_total: 80,
          downloads_status: "unavailable",
        });
      }
      return makeJsonResponse({ error: "not_found" }, 404);
    });

    renderApp("/packages?page=2");

    expect(await screen.findByText("agni_web")).toBeInTheDocument();
    // Honest downloads: hide sort button and zero download badges when unavailable
    expect(screen.queryByRole("button", { name: "Most Downloaded" })).not.toBeInTheDocument();
    expect(screen.queryByText("0 dl")).not.toBeInTheDocument();
    // Recommended stable & preview badges shown on cards
    expect(screen.getByText("v1.2.0")).toBeInTheDocument();
    expect(screen.getByText("v0.1.0-beta.1")).toBeInTheDocument();
    expect(screen.getByText("Preview")).toBeInTheDocument();

    // Initial request respected page=2 (offset=24)
    expect(requests.some((r) => r.url.includes("offset=24"))).toBe(true);

    // Selecting a category resets offset to 0
    await user.click(screen.getByRole("button", { name: "web" }));
    await waitFor(() => {
      expect(requests.some((r) => r.url.includes("category=web") && r.url.includes("offset=0"))).toBe(true);
    });

    // Toggling official filter keeps page at 1 (offset=0)
    await user.click(screen.getByRole("button", { name: "Official only" }));
    await waitFor(() => {
      expect(requests.some((r) => r.url.includes("official=true") && r.url.includes("category=web") && r.url.includes("offset=0"))).toBe(true);
    });

    // Debounced live search updates query param and resets offset to 0
    const searchInput = screen.getByRole("searchbox", { name: "Filter package directory" });
    await user.type(searchInput, "http");
    await waitFor(() => {
      expect(requests.some((r) => r.url.includes("q=http") && r.url.includes("offset=0"))).toBe(true);
    });
  });

  it("shows Most Downloaded sort and download badges when downloads_status is available", async () => {
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      if (url.includes("/api/v1/packages")) {
        return makeJsonResponse({
          packages: [
            {
              name: "knot",
              description: "Crypto kit",
              license: "MIT",
              repository: "",
              homepage: "",
              updated_at: "2026-12-12T00:00:00.000Z",
              downloads: 42,
              recommended_stable: "1.0.0",
              version_count: 1,
            },
          ],
          limit: 24,
          offset: 0,
          total: 1,
          packages_total: 1,
          versions_total: 1,
          downloads_status: "available",
        });
      }
      return makeJsonResponse({}, 404);
    });

    renderApp("/packages");
    expect(await screen.findByText("knot")).toBeInTheDocument();
    expect(screen.getByRole("button", { name: "Most Downloaded" })).toBeInTheDocument();
    expect(screen.getByText("42 dl")).toBeInTheDocument();
  });

  it("renders exact version route with tabs, keyboard navigation, version switching, and HTTPS-only links", async () => {
    const user = userEvent.setup();
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      requests.push({ url, method: "GET", headers: {}, body: "" });
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);

      const basePkg = {
        name: "knot",
        canonical_name: "knot",
        description: "Deterministic crypto kit",
        repository: "javascript:alert(1)",
        license: "MIT",
        homepage: "https://agnilang.org/knot",
        created_at: "2026-12-01T00:00:00.000Z",
        updated_at: "2026-12-10T00:00:00.000Z",
      };
      const versions = [
        {
          version: "0.2.0",
          archive_sha256: "a".repeat(64),
          tree_blake3: "b".repeat(64),
          size_bytes: 4096,
          yanked: false,
          yanked_reason: "",
          published_at: "2026-12-10T00:00:00.000Z",
        },
        {
          version: "0.1.0",
          archive_sha256: "c".repeat(64),
          tree_blake3: "d".repeat(64),
          size_bytes: 2048,
          yanked: false,
          yanked_reason: "",
          published_at: "2026-12-01T00:00:00.000Z",
        },
      ];

      if (url.endsWith("/api/v1/packages/knot/versions/0.2.0")) {
        return makeJsonResponse({
          package: basePkg,
          version: versions[0],
          versions,
          owners: ["alice"],
          recommended_stable: "0.2.0",
          readme_md: "# Knot 0.2.0",
          docs: { state: "failed", error: "doc build error" },
          features: { default: ["sha256"], sha256: [], blake3: ["simd"], simd: [] },
          dependencies: [
            {
              name: "bytes_alias",
              package_name: "bytes",
              req: "^1.0",
              features: ["alloc"],
              default_features: false,
              registry: "default",
              in_registry: true,
            },
          ],
          dependents: [],
        });
      }
      if (url.endsWith("/api/v1/packages/knot/versions/0.1.0")) {
        return makeJsonResponse({
          package: basePkg,
          version: versions[1],
          versions,
          owners: ["alice"],
          recommended_stable: "0.2.0",
          readme_md: "# Knot 0.1.0",
          dependencies: [
            {
              name: "core",
              package_name: "core",
              req: "^0.5",
              features: [],
              default_features: true,
              in_registry: true,
            },
          ],
          dependents: [],
        });
      }
      if (url.endsWith("/api/v1/packages/knot")) {
        return makeJsonResponse({
          package: basePkg,
          owners: ["alice"],
          versions,
          recommended_stable: "0.2.0",
        });
      }
      return makeJsonResponse({}, 404);
    });

    renderApp("/packages/knot/0.2.0/overview");

    expect(await screen.findByText("Knot 0.2.0")).toBeInTheDocument();
    expect(screen.getByText(/0\.x release/i)).toBeInTheDocument();
    // Unsafe javascript: repository link must NOT be rendered
    expect(screen.queryByRole("link", { name: /Repository/i })).not.toBeInTheDocument();
    // Safe HTTPS homepage link IS rendered
    expect(screen.getAllByRole("link", { name: /Homepage/i })[0]).toHaveAttribute(
      "href",
      "https://agnilang.org/knot",
    );
    // Both SHA-256 and BLAKE3 digests are rendered
    expect(screen.getByText("SHA-256")).toBeInTheDocument();
    expect(screen.getByText("BLAKE3")).toBeInTheDocument();

    // Keyboard arrow navigation switches Overview -> Docs
    const overviewTab = screen.getByRole("tab", { name: "Overview" });
    overviewTab.focus();
    await user.keyboard("{ArrowRight}");
    expect(await screen.findByText("Documentation build failed for this release.")).toBeInTheDocument();
    expect(screen.getByText("doc build error")).toBeInTheDocument();

    // Move to Dependencies tab via click
    await user.click(screen.getByRole("tab", { name: /Dependencies/i }));
    expect(await screen.findByText("bytes")).toBeInTheDocument();
    expect(screen.getByText("alias: bytes_alias")).toBeInTheDocument();

    // Switch version using selector — preserves Dependencies tab
    await user.selectOptions(screen.getByLabelText("Select version"), "0.1.0");
    await waitFor(() => {
      expect(requests.some((r) => r.url.endsWith("/api/v1/packages/knot/versions/0.1.0"))).toBe(true);
    });
    expect(await screen.findByText("core")).toBeInTheDocument();
    expect(screen.getByRole("tab", { name: /Dependencies/i })).toHaveAttribute("aria-selected", "true");
  });

  it("shows yanked, deprecation, and advisory banners above install area and disables copy for yanked version", async () => {
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      if (url.endsWith("/api/v1/packages/legacy/versions/0.1.0")) {
        return makeJsonResponse({
          package: {
            name: "legacy",
            canonical_name: "legacy",
            description: "Old crate",
            repository: "",
            license: "MIT",
            homepage: "",
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-05T00:00:00.000Z",
          },
          version: {
            version: "0.1.0",
            archive_sha256: "e".repeat(64),
            tree_blake3: "f".repeat(64),
            size_bytes: 512,
            yanked: true,
            yanked_reason: "Memory safety flaw",
            published_at: "2026-12-01T00:00:00.000Z",
          },
          owners: [],
          recommended_stable: "0.2.0",
          deprecation: {
            reason: "Replaced by modern",
            replacement_package: "modern",
            migration_url: "https://agnilang.org/migrate",
          },
          advisories: [
            {
              id: "AGNI-SA-2026-0001",
              severity: "high",
              summary: "Bounds check bypass",
              affected_range: "<0.2.0",
              fixed_version: "0.2.0",
            },
          ],
          versions: [
            {
              version: "0.2.0",
              archive_sha256: "1".repeat(64),
              tree_blake3: "2".repeat(64),
              size_bytes: 512,
              yanked: false,
              yanked_reason: "",
              published_at: "2026-12-05T00:00:00.000Z",
            },
            {
              version: "0.1.0",
              archive_sha256: "e".repeat(64),
              tree_blake3: "f".repeat(64),
              size_bytes: 512,
              yanked: true,
              yanked_reason: "Memory safety flaw",
              published_at: "2026-12-01T00:00:00.000Z",
            },
          ],
        });
      }
      return makeJsonResponse({}, 404);
    });

    renderApp("/packages/legacy/0.1.0");

    const yankedBanner = await screen.findByText(/Version v0\.1\.0 has been yanked/i);
    const yankedAlert = yankedBanner.closest('[role="alert"]') as HTMLElement;
    expect(within(yankedAlert).getByText(/Memory safety flaw/i)).toBeInTheDocument();
    const deprecatedBanner = screen.getByText(/This package is deprecated/i);
    expect(screen.getByRole("link", { name: "modern" })).toHaveAttribute("href", "/packages/modern");
    expect(screen.getByRole("link", { name: "Migration guide" })).toHaveAttribute(
      "href",
      "https://agnilang.org/migrate",
    );
    expect(screen.getByText("AGNI-SA-2026-0001")).toBeInTheDocument();
    expect(screen.getByText("high")).toBeInTheDocument();
    expect(screen.queryByRole("button", { name: /Copy agni add/i })).not.toBeInTheDocument();

    const disabledNotice = screen.getByText(/Install command disabled for yanked version v0\.1\.0/i);
    // Banners must appear before the install notice in DOM order
    expect(yankedBanner.compareDocumentPosition(disabledNotice) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
    expect(deprecatedBanner.compareDocumentPosition(disabledNotice) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
  });

  it("does not silently switch versions on 404 and renders recovery links", async () => {
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      if (url.endsWith("/api/v1/packages/knot/versions/9.9.9")) {
        return makeJsonResponse({ error: "not_found", message: "Version missing" }, 404);
      }
      if (url.endsWith("/api/v1/packages/knot")) {
        return makeJsonResponse({
          package: {
            name: "knot",
            canonical_name: "knot",
            description: "Crypto kit",
            repository: "",
            license: "MIT",
            homepage: "",
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-10T00:00:00.000Z",
          },
          owners: [],
          versions: [
            {
              version: "1.0.0",
              archive_sha256: "a".repeat(64),
              tree_blake3: "b".repeat(64),
              size_bytes: 100,
              yanked: false,
              yanked_reason: "",
              published_at: "2026-12-10T00:00:00.000Z",
            },
          ],
        });
      }
      return makeJsonResponse({}, 404);
    });

    renderApp("/packages/knot/9.9.9");
    expect(await screen.findByRole("heading", { name: "Package version not found" })).toBeInTheDocument();
    expect(screen.getByRole("link", { name: "View Latest Release" })).toHaveAttribute("href", "/packages/knot");
    expect(screen.getByRole("link", { name: "Browse Directory" })).toHaveAttribute("href", "/packages");
    expect(screen.getByRole("link", { name: "Home" })).toHaveAttribute("href", "/");
    expect(screen.queryByRole("button", { name: /Copy agni add/i })).not.toBeInTheDocument();

    // Also verify NotFoundPage recovery links
    renderApp("/some/missing/route");
    expect(await screen.findByRole("heading", { name: "This page moved out of scope" })).toBeInTheDocument();
    expect(screen.getByRole("link", { name: "Browse Packages" })).toHaveAttribute("href", "/packages");
    expect(screen.getByRole("link", { name: "Search Packages" })).toHaveAttribute("href", "/packages?q=");
  });

  it("preserves concurrent category filter when debounced search fires", async () => {
    const user = userEvent.setup();
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      requests.push({ url, method: "GET", headers: {}, body: "" });
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      if (url.includes("/api/v1/packages")) {
        return makeJsonResponse({
          packages: [],
          limit: 24,
          offset: 0,
          total: 0,
          packages_total: 0,
          versions_total: 0,
          downloads_status: "unavailable",
        });
      }
      return makeJsonResponse({}, 404);
    });

    renderApp("/packages?page=2");
    const searchInput = await screen.findByRole("searchbox", { name: "Filter package directory" });
    await user.type(searchInput, "tls");
    // Immediately click category filter before debounce timer fires
    await user.click(screen.getByRole("button", { name: "security" }));

    await waitFor(() => {
      expect(
        requests.some(
          (r) =>
            r.url.includes("q=tls") &&
            r.url.includes("category=security") &&
            r.url.includes("offset=0"),
        ),
      ).toBe(true);
    });
  });

  it("does not show All versions yanked on pinned yanked route while detailQuery is loading", async () => {
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      if (url.endsWith("/api/v1/packages/knot/versions/0.1.0")) {
        return makeJsonResponse({
          package: {
            name: "knot",
            canonical_name: "knot",
            description: "Crypto kit",
            repository: "",
            license: "MIT",
            homepage: "",
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-10T00:00:00.000Z",
          },
          version: {
            version: "0.1.0",
            archive_sha256: "a".repeat(64),
            tree_blake3: "b".repeat(64),
            size_bytes: 128,
            yanked: true,
            yanked_reason: "Superseded",
            published_at: "2026-12-01T00:00:00.000Z",
          },
          owners: [],
        });
      }
      if (url.endsWith("/api/v1/packages/knot")) {
        return new Promise<Response>(() => {
          // Keep detail query pending to simulate in-flight load
        });
      }
      return makeJsonResponse({}, 404);
    });

    renderApp("/packages/knot/0.1.0");
    expect(await screen.findByText(/Version v0\.1\.0 has been yanked/i)).toBeInTheDocument();
    expect(screen.queryByText(/All versions of this package are yanked/i)).not.toBeInTheDocument();
    expect(screen.queryByText("All Versions Yanked")).not.toBeInTheDocument();
    expect(screen.queryByRole("button", { name: /Copy agni add/i })).not.toBeInTheDocument();
  });

  it("renders SourceBrowser tab with file list, line-numbered code, line anchors, binary placeholder, and truncation notice", async () => {
    const user = userEvent.setup();
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      requests.push({ url, method: "GET", headers: {}, body: "" });
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      if (url.endsWith("/api/v1/packages/knot/versions/0.2.0")) {
        return makeJsonResponse({
          package: {
            name: "knot",
            canonical_name: "knot",
            description: "Crypto kit",
            repository: "https://github.com/agni/knot",
            license: "MIT",
            homepage: "",
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-10T00:00:00.000Z",
          },
          version: {
            version: "0.2.0",
            archive_sha256: "a".repeat(64),
            tree_blake3: "b".repeat(64),
            size_bytes: 2048,
            yanked: false,
            yanked_reason: "",
            published_at: "2026-12-10T00:00:00.000Z",
          },
          owners: ["alice"],
        });
      }
      if (url.endsWith("/api/v1/packages/knot/versions/0.2.0/source")) {
        return makeJsonResponse({
          package_name: "knot",
          version: "0.2.0",
          archive_sha256: "a".repeat(64),
          files: [
            { path: "src/lib.agni", size_bytes: 256, is_binary: false },
            { path: "agni.toml", size_bytes: 120, is_binary: false },
            { path: "assets/logo.png", size_bytes: 4096, is_binary: true },
          ],
        });
      }
      if (url.endsWith("/api/v1/packages/knot/versions/0.2.0/source/agni.toml")) {
        return makeJsonResponse({
          path: "agni.toml",
          size_bytes: 120,
          is_binary: false,
          content: '[package]\nname = "knot"\nversion = "0.2.0"',
        });
      }
      if (url.endsWith("/api/v1/packages/knot/versions/0.2.0/source/src/lib.agni")) {
        return makeJsonResponse({
          path: "src/lib.agni",
          size_bytes: 256,
          is_binary: false,
          truncated: true,
          content: "fn hello() {\n  // <script>alert(1)</script>\n}",
        });
      }
      return makeJsonResponse({ error: "not_found" }, 404);
    });

    renderApp("/packages/knot/0.2.0/source");

    // Defaults to agni.toml with line numbers
    expect(await screen.findByText('[package]')).toBeInTheDocument();
    expect(screen.getByText('name = "knot"')).toBeInTheDocument();
    expect(screen.getByRole("link", { name: "Line 2" })).toHaveAttribute("href", "#L2");

    // Click line anchor highlights row
    await user.click(screen.getByRole("link", { name: "Line 2" }));
    expect(document.getElementById("L2")?.className).toContain("bg-amber-500/20");

    // Switch to src/lib.agni: shows truncation notice and renders HTML safely as text
    await user.click(screen.getByRole("button", { name: "src/lib.agni" }));
    expect(await screen.findByText(/truncated in the web viewer/i)).toBeInTheDocument();
    expect(screen.getByText("// <script>alert(1)</script>")).toBeInTheDocument();

    // Switch to binary file: shows binary placeholder without fetching file content
    await user.click(screen.getByRole("button", { name: /assets\/logo\.png/i }));
    expect(await screen.findByText("Binary file")).toBeInTheDocument();
    expect(screen.getByText(/Binary content is not displayed/i)).toBeInTheDocument();
    expect(requests.some((r) => r.url.includes("assets/logo.png"))).toBe(false);
  });

  it("shows graceful fallback when SourceBrowser archive source is unavailable (404)", async () => {
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      if (url.endsWith("/api/v1/packages/knot/versions/0.1.0")) {
        return makeJsonResponse({
          package: {
            name: "knot",
            canonical_name: "knot",
            description: "Crypto kit",
            repository: "https://github.com/agni/knot",
            license: "MIT",
            homepage: "",
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-10T00:00:00.000Z",
          },
          version: {
            version: "0.1.0",
            archive_sha256: "c".repeat(64),
            tree_blake3: "d".repeat(64),
            size_bytes: 1024,
            yanked: false,
            yanked_reason: "",
            published_at: "2026-12-01T00:00:00.000Z",
          },
          owners: [],
        });
      }
      return makeJsonResponse({ error: "not_found", message: "Archive missing" }, 404);
    });

    renderApp("/packages/knot/0.1.0/source");

    expect(await screen.findByRole("heading", { name: "Source Browser Unavailable" })).toBeInTheDocument();
    expect(screen.getByText(/Archive source browsing is not available for knot v0\.1\.0/i)).toBeInTheDocument();
    expect(screen.getByText("Archive Verification")).toBeInTheDocument();
  });

  it("renders /docs/publishing with API contract table and publisher guide", async () => {
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      return makeJsonResponse({}, 404);
    });

    renderApp("/docs/publishing");

    expect(await screen.findByRole("heading", { name: /Publishing & Registry API Docs/i })).toBeInTheDocument();
    expect(screen.getByText("/api/v1/packages/:name/versions/:version/source")).toBeInTheDocument();
    expect(screen.getByText("/api/v1/packages/:name/deprecation")).toBeInTheDocument();
    expect(screen.getByText("/api/v1/packages/:name/audit")).toBeInTheDocument();
    expect(screen.getByRole("heading", { name: /Deprecation vs Yank vs Deletion/i })).toBeInTheDocument();
    expect(screen.getByRole("heading", { name: /Automated Docs States/i })).toBeInTheDocument();
    expect(screen.getByRole("heading", { name: /Advisory Reporting/i })).toBeInTheDocument();
    expect(screen.getByRole("heading", { name: /Name Reservation & Dispute Policy/i })).toBeInTheDocument();
    expect(screen.getByRole("heading", { name: /Rate Limits/i })).toBeInTheDocument();
    expect(screen.getByRole("heading", { name: /Error Body Format/i })).toBeInTheDocument();
  });

  it("renders Dashboard organizations, deprecation modal validation, audit history, and owner invite/transfer controls", async () => {
    const user = userEvent.setup();
    const orgs = [{ slug: "agni-core", display_name: "Agni Core", role: "owner" }];

    vi.spyOn(globalThis, "fetch").mockImplementation(async (input, init) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      const method = (init?.method ?? "GET").toUpperCase();
      const bodyStr = typeof init?.body === "string" ? init.body : "";
      requests.push({
        url,
        method,
        headers: Object.fromEntries(new Headers(init?.headers).entries()),
        body: bodyStr,
      });

      if (url.endsWith("/api/v1/me")) {
        return makeJsonResponse({
          github_login: "alice",
          display_name: "Alice",
          created_at: "2026-12-01T00:00:00.000Z",
          csrf_token: "csrf-e1-123",
        });
      }
      if (url.endsWith("/api/v1/me/packages")) {
        return makeJsonResponse({
          packages: [
            {
              name: "knot",
              description: "Crypto kit",
              license: "MIT",
              repository: "",
              homepage: "",
              updated_at: "2026-12-10T00:00:00.000Z",
              latest_version: "0.2.0",
              version_count: 1,
              yanked_count: 0,
            },
          ],
        });
      }
      if (url.endsWith("/api/v1/orgs") && method === "GET") {
        return makeJsonResponse({ orgs: [...orgs] });
      }
      if (url.endsWith("/api/v1/orgs") && method === "POST") {
        const parsed = JSON.parse(bodyStr) as { slug: string; display_name: string };
        const created = { slug: parsed.slug, display_name: parsed.display_name, role: "owner" };
        orgs.push(created);
        return makeJsonResponse({ org: created }, 201);
      }
      if (url.endsWith("/api/v1/packages/knot/audit")) {
        return makeJsonResponse({
          package_name: "knot",
          events: [
            {
              id: 1,
              action: "pkg.publish",
              actor_login: "alice",
              summary: "Published version 0.2.0",
              created_at: "2026-12-10T00:00:00.000Z",
            },
          ],
        });
      }
      if (url.endsWith("/api/v1/packages/knot/deprecation") && method === "PUT") {
        return makeJsonResponse({
          name: "knot",
          deprecated: true,
          reason: "Use knot_v2",
          replacement_package: "knot_v2",
          migration_url: "https://agnilang.org/migrate",
        });
      }
      if (url.endsWith("/api/v1/packages/knot")) {
        return makeJsonResponse({
          package: {
            name: "knot",
            canonical_name: "knot",
            description: "Crypto kit",
            repository: "",
            license: "MIT",
            homepage: "",
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-10T00:00:00.000Z",
          },
          owners: ["alice"],
          versions: [
            {
              version: "0.2.0",
              archive_sha256: "a".repeat(64),
              tree_blake3: "b".repeat(64),
              size_bytes: 1024,
              yanked: false,
              yanked_reason: "",
              published_at: "2026-12-10T00:00:00.000Z",
            },
          ],
        });
      }
      if (url.endsWith("/api/v1/packages/knot/invitations") && method === "GET") {
        return makeJsonResponse({
          invitations: [
            {
              id: 7,
              invitee_github_login: "charlie",
              accepted_at: null,
              revoked_at: null,
              created_at: "2026-12-11T00:00:00.000Z",
            },
          ],
        });
      }
      if (url.endsWith("/api/v1/packages/knot/invitations") && method === "POST") {
        return makeJsonResponse(
          { id: 8, invitee_github_login: "dave", accepted_at: null, revoked_at: null },
          201,
        );
      }
      if (url.endsWith("/api/v1/packages/knot/transfer") && method === "POST") {
        return makeJsonResponse({ name: "knot", transferred_to: "bob", transferred: true });
      }
      return makeJsonResponse({}, 404);
    });

    renderApp("/dashboard");

    // Organizations list + create form
    expect(await screen.findByText("Agni Core")).toBeInTheDocument();
    await user.type(screen.getByLabelText("Slug"), "acme-labs");
    await user.type(screen.getByLabelText("Display Name"), "Acme Labs");
    await user.click(screen.getByRole("button", { name: "Create Org" }));
    await waitFor(() => {
      expect(requests.some((r) => r.url.endsWith("/api/v1/orgs") && r.method === "POST")).toBe(true);
    });

    // Audit history expandable panel
    await user.click(screen.getByRole("button", { name: "View Audit History" }));
    expect(await screen.findByText("pkg.publish")).toBeInTheDocument();
    expect(screen.getByText("Published version 0.2.0")).toBeInTheDocument();

    // Deprecation modal validates https:// migration URL then submits
    await user.click(screen.getByRole("button", { name: "Deprecate" }));
    const depDialog = await screen.findByRole("dialog");
    await user.type(within(depDialog).getByLabelText("Reason"), "Use knot_v2");
    await user.type(within(depDialog).getByLabelText(/Replacement Package/i), "knot_v2");
    const urlInput = within(depDialog).getByLabelText(/Migration Guide URL/i);
    await user.type(urlInput, "http://insecure.example");
    await user.click(within(depDialog).getByRole("button", { name: "Save Deprecation" }));
    expect(await within(depDialog).findByText(/must be a valid https:\/\//i)).toBeInTheDocument();
    await user.clear(urlInput);
    await user.type(urlInput, "https://agnilang.org/migrate");
    await user.click(within(depDialog).getByRole("button", { name: "Save Deprecation" }));
    await waitFor(() => {
      const depCall = requests.find((r) => r.url.endsWith("/api/v1/packages/knot/deprecation") && r.method === "PUT");
      expect(depCall).toBeDefined();
      expect(JSON.parse(depCall!.body)).toEqual({
        reason: "Use knot_v2",
        replacement_package: "knot_v2",
        migration_url: "https://agnilang.org/migrate",
      });
    });

    // OwnersPanel inside Manage modal: pending invitations, invite, transfer with confirmation
    await user.click(screen.getByRole("button", { name: "Manage" }));
    const manageDialog = await screen.findByRole("dialog");
    expect(await within(manageDialog).findByText("@charlie")).toBeInTheDocument();
    expect(within(manageDialog).getAllByText(/Last-owner protection/i).length).toBeGreaterThan(0);

    await user.type(within(manageDialog).getByLabelText("GitHub login to invite as owner"), "dave");
    await user.click(within(manageDialog).getByRole("button", { name: "Invite" }));
    await waitFor(() => {
      expect(requests.some((r) => r.url.endsWith("/api/v1/packages/knot/invitations") && r.method === "POST")).toBe(true);
    });

    await user.type(within(manageDialog).getByLabelText("GitHub login to transfer ownership to"), "bob");
    await user.click(within(manageDialog).getByRole("button", { name: "Transfer" }));
    const confirmTransferBtn = await screen.findByRole("button", { name: "Confirm Transfer" });
    await user.click(confirmTransferBtn);
    await waitFor(() => {
      const transferCall = requests.find((r) => r.url.endsWith("/api/v1/packages/knot/transfer") && r.method === "POST");
      expect(transferCall).toBeDefined();
      expect(JSON.parse(transferCall!.body)).toEqual({ to_github_login: "bob" });
    });
  });

  it("rejects traversal and backslash segments in getPackageVersionSourceFile", () => {
    expect(() => getPackageVersionSourceFile("knot", "0.2.0", "../secret")).toThrow("Invalid source file path");
    expect(() => getPackageVersionSourceFile("knot", "0.2.0", "src/./lib.agni")).toThrow("Invalid source file path");
    expect(() => getPackageVersionSourceFile("knot", "0.2.0", "src\\lib.agni")).toThrow("Invalid source file path");
  });

  it("renders all 7 tabs with exact flat backend getPackageVersion payload and normalized docs/advisories", async () => {
    const user = userEvent.setup();
    const sha0101 = "1".repeat(64);
    const blake0101 = "2".repeat(64);
    const sha0100 = "3".repeat(64);
    const blake0100 = "4".repeat(64);

    const flatVersion0101 = {
      name: "weft",
      version: "0.10.1",
      recommended_stable: "0.10.1",
      latest_preview: null,
      all_yanked: false,
      yanked: false,
      yanked_reason: "",
      deprecation: null,
      description: "Async runtime and task scheduler",
      license: "MIT",
      repository: "https://github.com/willramanand/agni-packages",
      homepage: "https://agnilang.org/weft",
      readme_md: "# Weft Runtime\n\nFast structured concurrency.",
      official: true,
      owners: ["agni-official"],
      published_at: "2026-12-24T09:56:12.63Z",
      archive_sha256: sha0101,
      tree_blake3: blake0101,
      size_bytes: 581531,
      downloads_status: "unavailable",
      compatibility: { agni_edition: "2026", min_compiler: "0.10.0" },
      features: {
        default: ["rt"],
        rt: [],
        io: ["rt"],
      },
      dependencies: [
        {
          name: "agni_core",
          package_name: "agni_core",
          req: "^0.10.0",
          features: ["alloc"],
          default_features: true,
          in_registry: true,
        },
      ],
      dependents: [
        {
          name: "weft_http",
          latest_version: "0.2.0",
          req: "^0.10.1",
          description: "HTTP server built on weft",
        },
      ],
      docs: {
        package_name: "weft",
        version: "0.10.1",
        state: "ready",
        compiler_version: "0.10.1",
        generator_version: "1.0.0",
        index_url: "https://docs.agnilang.org/weft/0.10.1/index.html",
        summary: "API docs generated for weft 0.10.1.",
        updated_at: "2026-12-24T10:00:00.000Z",
      },
      advisories: [
        {
          id: "AGNI-SA-2026-0099",
          package_name: "weft",
          affected_versions: "<0.10.1",
          patched_versions: "0.10.1",
          severity: "medium",
          title: "Scheduler fairness issue",
          summary: "Tasks could starve under burst load",
          reference_url: "https://agnilang.org/advisories/0099",
          state: "published",
          published_at: "2026-12-20T00:00:00.000Z",
          withdrawn_at: null,
          updated_at: "2026-12-20T00:00:00.000Z",
        },
      ],
      versions: [
        {
          version: "0.10.1",
          archive_sha256: sha0101,
          tree_blake3: blake0101,
          size_bytes: 581531,
          yanked: false,
          yanked_reason: "",
          downloads: 17,
          published_at: "2026-12-24T09:56:12.63Z",
        },
        {
          version: "0.10.0",
          archive_sha256: sha0100,
          tree_blake3: blake0100,
          size_bytes: 500000,
          yanked: false,
          yanked_reason: "",
          downloads: 9,
          published_at: "2026-12-20T09:56:12.63Z",
        },
      ],
    };

    const flatVersion0100 = {
      ...flatVersion0101,
      version: "0.10.0",
      published_at: "2026-12-20T09:56:12.63Z",
      archive_sha256: sha0100,
      tree_blake3: blake0100,
      size_bytes: 500000,
      readme_md: "# Weft 0.10.0",
      features: {},
      dependencies: [],
      dependents: [],
      docs: {
        package_name: "weft",
        version: "0.10.0",
        state: "not_built",
        compiler_version: "",
        generator_version: "",
        index_url: null,
        summary: "",
        updated_at: null,
      },
      advisories: [],
    };

    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      if (url.endsWith("/api/v1/packages/weft/versions/0.10.1")) {
        return makeJsonResponse(flatVersion0101);
      }
      if (url.endsWith("/api/v1/packages/weft/versions/0.10.0")) {
        return makeJsonResponse(flatVersion0100);
      }
      if (url.endsWith("/api/v1/packages/weft/versions/0.10.1/source")) {
        return makeJsonResponse({
          package_name: "weft",
          version: "0.10.1",
          archive_sha256: sha0101,
          files: [
            { path: "agni.toml", size_bytes: 84, is_binary: false },
            { path: "src/lib.agni", size_bytes: 42, is_binary: false },
          ],
        });
      }
      if (url.endsWith("/api/v1/packages/weft/versions/0.10.1/source/agni.toml")) {
        return makeJsonResponse({
          path: "agni.toml",
          size_bytes: 84,
          is_binary: false,
          truncated: false,
          content: '[package]\nname = "weft"\nversion = "0.10.1"',
        });
      }
      if (url.endsWith("/api/v1/packages/weft")) {
        return makeJsonResponse({
          selected_version: "0.10.1",
          recommended_stable: "0.10.1",
          latest_preview: null,
          all_yanked: false,
          downloads_status: "unavailable",
          deprecation: null,
          features: flatVersion0101.features,
          docs: flatVersion0101.docs,
          advisories: flatVersion0101.advisories,
          package: {
            name: "weft",
            canonical_name: "weft",
            description: flatVersion0101.description,
            repository: flatVersion0101.repository,
            license: flatVersion0101.license,
            homepage: flatVersion0101.homepage,
            readme_md: flatVersion0101.readme_md,
            downloads: 26,
            official: true,
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-24T09:56:12.63Z",
          },
          owners: flatVersion0101.owners,
          dependencies: flatVersion0101.dependencies,
          dependents: flatVersion0101.dependents,
          versions: flatVersion0101.versions,
        });
      }
      return makeJsonResponse({}, 404);
    });

    // Direct API normalizer assertions
    const normalizedVer = await getPackageVersion("weft", "0.10.1");
    expect(normalizedVer.package.name).toBe("weft");
    expect(normalizedVer.version.version).toBe("0.10.1");
    expect(normalizedVer.version.downloads).toBe(17);
    expect(normalizedVer.compatibility).toEqual({ agni_edition: "2026", min_compiler: "0.10.0" });
    expect(normalizedVer.version.compatibility).toEqual({ agni_edition: "2026", min_compiler: "0.10.0" });
    expect(normalizedVer.docs?.url).toBe("https://docs.agnilang.org/weft/0.10.1/index.html");
    expect(normalizedVer.docs?.message).toBe("API docs generated for weft 0.10.1.");
    expect(normalizedVer.docs?.built_at).toBe("2026-12-24T10:00:00.000Z");

    const normalizedDetail = await getPackageDetail("weft");
    expect(normalizedDetail.docs?.url).toBe("https://docs.agnilang.org/weft/0.10.1/index.html");
    expect(normalizedDetail.docs?.message).toBe("API docs generated for weft 0.10.1.");
    expect(normalizedDetail.docs?.built_at).toBe("2026-12-24T10:00:00.000Z");

    // Start at unpinned /packages/weft and click every single tab
    renderApp("/packages/weft");

    // 1. Overview
    expect(await screen.findByRole("heading", { name: "Weft Runtime" })).toBeInTheDocument();
    expect(screen.getByText("Fast structured concurrency.")).toBeInTheDocument();
    const advHeading = screen.getByText("AGNI-SA-2026-0099");
    const advAlert = advHeading.closest('[role="alert"]') as HTMLElement;
    expect(within(advAlert).getByText("<0.10.1")).toBeInTheDocument();
    expect(within(advAlert).getByText("v0.10.1")).toBeInTheDocument();
    expect(within(advAlert).getByRole("link", { name: /Advisory details/i })).toHaveAttribute(
      "href",
      "https://agnilang.org/advisories/0099",
    );
    expect(screen.getByText("@agni-official")).toBeInTheDocument();

    // 2. Docs (switches to pinned /packages/weft/0.10.1/docs -> flat backend response!)
    await user.click(screen.getByRole("tab", { name: "Docs" }));
    expect(await screen.findByRole("heading", { name: "API Documentation" })).toBeInTheDocument();
    expect(screen.getByText("API docs generated for weft 0.10.1.")).toBeInTheDocument();
    expect(screen.getByText(/Built Dec 24, 2026/i)).toBeInTheDocument();
    expect(screen.getByRole("link", { name: /Open API Documentation/i })).toHaveAttribute(
      "href",
      "https://docs.agnilang.org/weft/0.10.1/index.html",
    );

    // 3. Features
    await user.click(screen.getByRole("tab", { name: /Features/i }));
    expect(await screen.findByText("Default set")).toBeInTheDocument();
    expect(screen.getByText("io")).toBeInTheDocument();

    // 4. Dependencies
    await user.click(screen.getByRole("tab", { name: /Dependencies/i }));
    expect(await screen.findByRole("link", { name: "agni_core" })).toBeInTheDocument();
    expect(screen.getByText("^0.10.0")).toBeInTheDocument();
    expect(screen.getByText("alloc")).toBeInTheDocument();

    // 5. Dependents
    await user.click(screen.getByRole("tab", { name: /Dependents/i }));
    expect(await screen.findByRole("link", { name: "weft_http" })).toBeInTheDocument();
    expect(screen.getByText("HTTP server built on weft")).toBeInTheDocument();

    // 6. Versions
    await user.click(screen.getByRole("tab", { name: /Versions/i }));
    expect(await screen.findByRole("link", { name: "0.10.1" })).toBeInTheDocument();
    expect(screen.getByRole("link", { name: "0.10.0" })).toBeInTheDocument();
    expect(screen.getByText("Recommended")).toBeInTheDocument();

    // 7. Source
    await user.click(screen.getByRole("tab", { name: "Source" }));
    expect(await screen.findByText("Published Archive Source")).toBeInTheDocument();
    expect(await screen.findByText('name = "weft"')).toBeInTheDocument();
    expect(screen.getByText("Archive Verification")).toBeInTheDocument();

    // Empty-state switch on pinned version 0.10.0 stays non-blank on Features/Dependents/Docs
    await user.click(screen.getByRole("tab", { name: /Features/i }));
    await user.selectOptions(screen.getByLabelText("Select version"), "0.10.0");
    expect(await screen.findByText("No optional features declared for this release.")).toBeInTheDocument();
    await user.click(screen.getByRole("tab", { name: /Dependents/i }));
    expect(await screen.findByText(/No other packages in this registry depend on/i)).toBeInTheDocument();
    await user.click(screen.getByRole("tab", { name: "Docs" }));
    expect(await screen.findByText("Generated documentation has not been built for this release.")).toBeInTheDocument();
  });

  it("renders Unknown package tab NotFound state for invalid tabs without falling back to overview", async () => {
    expect(PACKAGE_TABS).toEqual([
      "overview",
      "docs",
      "features",
      "dependencies",
      "dependents",
      "versions",
      "source",
    ]);
    expect(isIndexablePackageTab("overview")).toBe(true);
    expect(isIndexablePackageTab("source")).toBe(false);
    for (const badTab of ["bogus-tab", "security", "toString", "__proto__"]) {
      expect(isPackageTab(badTab)).toBe(false);
    }

    const fetchSpy = vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      return makeJsonResponse({}, 404);
    });

    for (const badTab of ["bogus-tab", "security", "toString"]) {
      const { unmount } = renderApp(`/packages/weft/0.10.1/${badTab}`);
      expect(await screen.findByRole("heading", { name: "Unknown package tab" })).toBeInTheDocument();
      expect(screen.getByRole("link", { name: "Open Overview" })).toHaveAttribute(
        "href",
        "/packages/weft/0.10.1/overview",
      );
      expect(screen.queryByRole("tab", { name: "Overview" })).not.toBeInTheDocument();
      unmount();
    }
    expect(
      fetchSpy.mock.calls.some(([input]) => String(input).includes("/api/v1/packages/")),
    ).toBe(false);
  });

  it("marks non-official package external links rel='ugc noopener noreferrer' and official rel='noopener noreferrer'", async () => {
    vi.spyOn(globalThis, "fetch").mockImplementation(async (input) => {
      const url = typeof input === "string" ? input : input instanceof Request ? input.url : String(input);
      if (url.endsWith("/api/v1/me")) return makeJsonResponse({}, 401);
      if (url.endsWith("/api/v1/packages/community_pkg")) {
        return makeJsonResponse({
          package: {
            name: "community_pkg",
            canonical_name: "community_pkg",
            description: "Community library",
            repository: "https://example.org/community_pkg",
            homepage: "https://example.org/docs",
            license: "MIT",
            official: false,
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-10T00:00:00.000Z",
          },
          owners: ["alice"],
          versions: [
            {
              version: "1.0.0",
              archive_sha256: "a".repeat(64),
              tree_blake3: "b".repeat(64),
              size_bytes: 100,
              yanked: false,
              yanked_reason: "",
              published_at: "2026-12-10T00:00:00.000Z",
            },
          ],
        });
      }
      if (url.endsWith("/api/v1/packages/official_pkg")) {
        return makeJsonResponse({
          package: {
            name: "official_pkg",
            canonical_name: "official_pkg",
            description: "Official library",
            repository: "https://github.com/willramanand/agni-packages",
            homepage: "https://agnilang.org/",
            license: "MIT",
            official: true,
            created_at: "2026-12-01T00:00:00.000Z",
            updated_at: "2026-12-10T00:00:00.000Z",
          },
          owners: ["agni-official"],
          versions: [
            {
              version: "1.0.0",
              archive_sha256: "a".repeat(64),
              tree_blake3: "b".repeat(64),
              size_bytes: 100,
              yanked: false,
              yanked_reason: "",
              published_at: "2026-12-10T00:00:00.000Z",
            },
          ],
        });
      }
      return makeJsonResponse({}, 404);
    });

    const first = renderApp("/packages/community_pkg");
    const commRepo = await screen.findByRole("link", { name: "Source Repository" });
    expect(commRepo).toHaveAttribute("rel", "ugc noopener noreferrer");
    first.unmount();

    renderApp("/packages/official_pkg");
    const offRepo = await screen.findByRole("link", { name: "Source Repository" });
    expect(offRepo).toHaveAttribute("rel", "noopener noreferrer");
  });
});
