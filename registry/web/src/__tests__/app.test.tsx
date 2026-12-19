import { QueryClient, QueryClientProvider } from "@tanstack/react-query";
import { render, screen, waitFor, within } from "@testing-library/react";
import userEvent from "@testing-library/user-event";
import type { ReactNode } from "react";
import { MemoryRouter } from "react-router-dom";
import { beforeEach, describe, expect, it, vi } from "vitest";
import { AppRoutes } from "../App.tsx";
import type { ApiTokenSummary } from "../api/types.ts";
import { setCsrfToken } from "../api/client.ts";
import { ThemeToggle } from "../components/ui/ThemeToggle.tsx";
import { ThemeProvider } from "../context/ThemeContext.tsx";
import { ToastProvider } from "../context/ToastContext.tsx";
import { readmeUrl } from "../lib/readme.ts";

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
      expect(screen.getByText("No release is available for new projects.")).toBeInTheDocument();
    } else {
      expect(screen.getByRole("button", { name: "Copy agni add knot@0.4.0-rc.1" })).toBeInTheDocument();
      expect(screen.getByText("Prerelease")).toBeInTheDocument();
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
});
