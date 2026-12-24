import { useEffect, useMemo, useState } from "react";
import { useLocation, useNavigate } from "react-router-dom";
import { usePackageSource, usePackageSourceFile } from "../../api/hooks.ts";
import type { PackageVersion, SourceFileEntry } from "../../api/types.ts";
import { formatBytes, formatDate } from "../../lib/format.ts";
import { Badge } from "../ui/Badge.tsx";
import { Card } from "../ui/Card.tsx";
import { CheckIcon, CopyIcon, ExternalLinkIcon } from "../ui/Icons.tsx";

interface SourceBrowserProps {
  packageName: string;
  version: PackageVersion | undefined;
  sourceTag?: string | null;
  safeSourceUrl: string | null;
  copiedDigest: string | null;
  onCopyDigest: (value: string, label: string) => Promise<void>;
}

function pickDefaultFile(files: SourceFileEntry[]): string {
  const byExact = (target: string) => files.find((f) => f.path === target && !f.is_binary);
  return (
    byExact("agni.toml")?.path ??
    byExact("src/lib.agni")?.path ??
    files.find((f) => !f.is_binary)?.path ??
    files[0]?.path ??
    ""
  );
}

function parseLineHash(hash: string): number | null {
  const match = /^#L(\d+)$/.exec(hash);
  if (!match) return null;
  const line = Number.parseInt(match[1] ?? "", 10);
  return Number.isFinite(line) && line >= 1 ? line : null;
}

function ArchiveMeta({
  version,
  sourceTag,
  safeSourceUrl,
  copiedDigest,
  onCopyDigest,
  overrideSha256,
}: {
  version: PackageVersion | undefined;
  sourceTag?: string | null;
  safeSourceUrl: string | null;
  copiedDigest: string | null;
  onCopyDigest: (value: string, label: string) => Promise<void>;
  overrideSha256?: string;
}) {
  const sha = overrideSha256 || version?.archive_sha256;
  return (
    <Card className="p-5 sm:p-6 space-y-4">
      <div className="flex flex-wrap items-center justify-between gap-2">
        <h3 className="font-display text-base font-bold text-text-primary">
          Archive Verification
        </h3>
        {sourceTag ? <Badge tone="brand">tag: {sourceTag}</Badge> : null}
      </div>

      {version ? (
        <dl className="space-y-2.5 text-sm border-t border-border-subtle pt-4">
          <div className="flex items-center justify-between gap-2">
            <dt className="text-text-muted">Version</dt>
            <dd className="font-mono text-xs text-text-primary">v{version.version}</dd>
          </div>
          <div className="flex items-center justify-between gap-2">
            <dt className="text-text-muted">Published</dt>
            <dd className="text-xs text-text-secondary">{formatDate(version.published_at)}</dd>
          </div>
          <div className="flex items-center justify-between gap-2">
            <dt className="text-text-muted">Archive Size</dt>
            <dd className="font-mono text-xs text-text-secondary">
              {formatBytes(version.size_bytes)}
            </dd>
          </div>
          {sha ? (
            <div className="flex flex-wrap items-center justify-between gap-2">
              <dt className="text-text-muted">SHA-256</dt>
              <dd className="min-w-0">
                <button
                  type="button"
                  onClick={() => void onCopyDigest(sha, "SHA-256")}
                  title={sha}
                  className="inline-flex max-w-full items-center gap-1.5 rounded border border-border-subtle bg-surface px-2 py-0.5 font-mono text-xs text-text-secondary hover:text-text-primary transition"
                >
                  <span className="truncate">
                    {sha.length > 20 ? `${sha.slice(0, 16)}…` : sha}
                  </span>
                  {copiedDigest === sha ? (
                    <CheckIcon className="h-3 w-3 shrink-0 text-emerald-500" />
                  ) : (
                    <CopyIcon className="h-3 w-3 shrink-0" />
                  )}
                </button>
              </dd>
            </div>
          ) : null}
          {version.tree_blake3 ? (
            <div className="flex flex-wrap items-center justify-between gap-2">
              <dt className="text-text-muted">BLAKE3</dt>
              <dd className="min-w-0">
                <button
                  type="button"
                  onClick={() => void onCopyDigest(version.tree_blake3, "BLAKE3")}
                  title={version.tree_blake3}
                  className="inline-flex max-w-full items-center gap-1.5 rounded border border-border-subtle bg-surface px-2 py-0.5 font-mono text-xs text-text-secondary hover:text-text-primary transition"
                >
                  <span className="truncate">
                    {version.tree_blake3.length > 20
                      ? `${version.tree_blake3.slice(0, 16)}…`
                      : version.tree_blake3}
                  </span>
                  {copiedDigest === version.tree_blake3 ? (
                    <CheckIcon className="h-3 w-3 shrink-0 text-emerald-500" />
                  ) : (
                    <CopyIcon className="h-3 w-3 shrink-0" />
                  )}
                </button>
              </dd>
            </div>
          ) : null}
        </dl>
      ) : null}

      {safeSourceUrl ? (
        <div className="border-t border-border-subtle pt-4">
          <a
            href={safeSourceUrl}
            target="_blank"
            rel="noreferrer noopener"
            className="inline-flex items-center gap-2 rounded-lg border border-border-subtle bg-surface px-4 py-2 text-xs font-medium text-text-primary hover:border-agni-orange/60 transition"
          >
            <span>View Source Repository</span>
            <ExternalLinkIcon className="h-3.5 w-3.5 text-text-muted" />
          </a>
        </div>
      ) : (
        <p className="text-xs text-text-muted">
          No validated HTTPS source repository link is declared for this release.
        </p>
      )}
    </Card>
  );
}

export function SourceBrowser({
  packageName,
  version,
  sourceTag,
  safeSourceUrl,
  copiedDigest,
  onCopyDigest,
}: SourceBrowserProps) {
  const location = useLocation();
  const navigate = useNavigate();
  const versionStr = version?.version ?? "";

  const sourceListQuery = usePackageSource(packageName, versionStr, Boolean(versionStr));
  const files = useMemo(
    () => sourceListQuery.data?.files ?? [],
    [sourceListQuery.data?.files],
  );

  const [selectedPath, setSelectedPath] = useState("");
  const [highlightedLine, setHighlightedLine] = useState<number | null>(() =>
    parseLineHash(location.hash),
  );

  useEffect(() => {
    setHighlightedLine(parseLineHash(location.hash));
  }, [location.hash]);

  useEffect(() => {
    if (files.length === 0) {
      setSelectedPath("");
      return;
    }
    setSelectedPath((prev) => {
      if (prev && files.some((f) => f.path === prev)) {
        return prev;
      }
      return pickDefaultFile(files);
    });
  }, [files, versionStr]);

  const selectedEntry = files.find((f) => f.path === selectedPath);
  const shouldFetchFile = Boolean(selectedEntry && !selectedEntry.is_binary);
  const sourceFileQuery = usePackageSourceFile(
    packageName,
    versionStr,
    selectedPath,
    shouldFetchFile,
  );

  function handleSelectFile(path: string) {
    setSelectedPath(path);
    setHighlightedLine(null);
    if (location.hash) {
      navigate({ pathname: location.pathname, search: location.search }, { replace: true });
    }
  }

  function handleLineAnchorClick(lineNumber: number) {
    setHighlightedLine(lineNumber);
    navigate(
      { pathname: location.pathname, search: location.search, hash: `#L${lineNumber}` },
      { replace: true },
    );
  }

  if (!versionStr) {
    return (
      <Card className="p-6 text-sm text-text-secondary">
        No published release is available to browse source files.
      </Card>
    );
  }

  if (sourceListQuery.isLoading) {
    return (
      <div className="space-y-4">
        <Card className="p-6">
          <div className="h-48 animate-pulse rounded-lg bg-surface-muted" />
          <p className="sr-only">Loading package source archive...</p>
        </Card>
        <ArchiveMeta
          version={version}
          sourceTag={sourceTag}
          safeSourceUrl={safeSourceUrl}
          copiedDigest={copiedDigest}
          onCopyDigest={onCopyDigest}
        />
      </div>
    );
  }

  if (sourceListQuery.isError) {
    return (
      <div className="space-y-4">
        <Card className="p-5 sm:p-6 space-y-2">
          <h2 className="font-display text-lg font-bold text-text-primary">
            Source Browser Unavailable
          </h2>
          <p className="text-sm text-text-secondary">
            {sourceListQuery.error.status === 404
              ? `Archive source browsing is not available for ${packageName} v${versionStr}.`
              : `Could not load archive source files: ${sourceListQuery.error.message}`}
          </p>
        </Card>
        <ArchiveMeta
          version={version}
          sourceTag={sourceTag}
          safeSourceUrl={safeSourceUrl}
          copiedDigest={copiedDigest}
          onCopyDigest={onCopyDigest}
        />
      </div>
    );
  }

  const fileData = sourceFileQuery.data;
  const isBinary = Boolean(selectedEntry?.is_binary || fileData?.is_binary);
  const codeLines =
    !isBinary && typeof fileData?.content === "string" ? fileData.content.split(/\r?\n/) : [];

  return (
    <div className="space-y-4 min-w-0">
      <Card className="overflow-hidden min-w-0">
        <div className="flex flex-wrap items-center justify-between gap-2 border-b border-border-subtle bg-surface-muted/50 px-4 py-3">
          <div className="flex items-center gap-2 min-w-0">
            <h2 className="font-display text-sm font-bold text-text-primary">
              Published Archive Source
            </h2>
            <Badge tone="semver">v{versionStr}</Badge>
          </div>
          <span className="font-mono text-xs text-text-muted">
            {files.length} {files.length === 1 ? "file" : "files"}
          </span>
        </div>

        {files.length === 0 ? (
          <div className="p-6 text-sm text-text-secondary">
            No files were listed in this archive.
          </div>
        ) : (
          <div className="grid md:grid-cols-[220px_minmax(0,1fr)] min-w-0">
            {/* File Sidebar */}
            <nav
              aria-label="Archive source files"
              className="border-b md:border-b-0 md:border-r border-border-subtle bg-surface p-2 max-h-60 md:max-h-[34rem] overflow-y-auto"
            >
              <ul className="space-y-0.5">
                {files.map((entry) => {
                  const isActive = entry.path === selectedPath;
                  return (
                    <li key={entry.path}>
                      <button
                        type="button"
                        onClick={() => handleSelectFile(entry.path)}
                        aria-current={isActive ? "true" : undefined}
                        className={`w-full flex items-center justify-between gap-2 rounded-md px-2.5 py-1.5 text-left font-mono text-xs transition ${
                          isActive
                            ? "bg-agni-orange/15 text-text-primary font-semibold"
                            : "text-text-secondary hover:bg-surface-muted hover:text-text-primary"
                        }`}
                      >
                        <span className="truncate" title={entry.path}>
                          {entry.path}
                        </span>
                        {entry.is_binary ? (
                          <span className="shrink-0 text-[10px] uppercase text-text-muted">bin</span>
                        ) : null}
                      </button>
                    </li>
                  );
                })}
              </ul>
            </nav>

            {/* File Content Viewer */}
            <div className="min-w-0 flex flex-col bg-surface-elevated">
              <div className="flex flex-wrap items-center justify-between gap-2 border-b border-border-subtle px-4 py-2 text-xs">
                <span className="font-mono font-semibold text-text-primary truncate">
                  {selectedPath}
                </span>
                {selectedEntry ? (
                  <span className="font-mono text-text-muted shrink-0">
                    {formatBytes(selectedEntry.size_bytes)}
                  </span>
                ) : null}
              </div>

              {isBinary ? (
                <div className="p-8 text-center space-y-2">
                  <Badge tone="neutral">Binary file</Badge>
                  <p className="text-sm text-text-secondary">
                    Binary content is not displayed in the browser source viewer.
                  </p>
                  {selectedEntry ? (
                    <p className="text-xs font-mono text-text-muted">
                      {selectedEntry.path} ({formatBytes(selectedEntry.size_bytes)})
                    </p>
                  ) : null}
                </div>
              ) : sourceFileQuery.isLoading ? (
                <div className="p-6 text-sm text-text-secondary">Loading file contents...</div>
              ) : sourceFileQuery.isError ? (
                <div className="p-6 text-sm text-red-600 dark:text-red-400">
                  Failed to load <code className="font-mono">{selectedPath}</code>:{" "}
                  {sourceFileQuery.error.message}
                </div>
              ) : (
                <div className="min-w-0">
                  {fileData?.truncated ? (
                    <div
                      role="status"
                      className="border-b border-amber-500/40 bg-amber-500/10 px-4 py-2 text-xs text-amber-900 dark:text-amber-200"
                    >
                      This file is truncated in the web viewer due to its size. Download or verify
                      the archive locally for full contents.
                    </div>
                  ) : null}
                  {fileData?.content === null ? (
                    <div className="p-6 text-sm text-text-secondary">
                      File content is unavailable for preview.
                    </div>
                  ) : (
                    <div className="overflow-x-auto max-h-[32rem] overflow-y-auto">
                      <table className="w-full border-collapse font-mono text-xs leading-5">
                        <tbody>
                          {codeLines.map((lineText, idx) => {
                            const lineNum = idx + 1;
                            const isHighlighted = highlightedLine === lineNum;
                            return (
                              <tr
                                key={lineNum}
                                id={`L${lineNum}`}
                                className={
                                  isHighlighted ? "bg-amber-500/20" : "hover:bg-surface-muted/40"
                                }
                              >
                                <td className="select-none border-r border-border-subtle/70 px-3 py-0 text-right align-top text-text-muted w-12">
                                  <a
                                    href={`#L${lineNum}`}
                                    aria-label={`Line ${lineNum}`}
                                    onClick={(event) => {
                                      event.preventDefault();
                                      handleLineAnchorClick(lineNum);
                                    }}
                                    className="hover:text-agni-orange transition"
                                  >
                                    {lineNum}
                                  </a>
                                </td>
                                <td className="whitespace-pre px-4 py-0 text-text-primary">
                                  {lineText.length > 0 ? lineText : " "}
                                </td>
                              </tr>
                            );
                          })}
                        </tbody>
                      </table>
                    </div>
                  )}
                </div>
              )}
            </div>
          </div>
        )}
      </Card>

      <ArchiveMeta
        version={version}
        sourceTag={sourceTag}
        safeSourceUrl={safeSourceUrl}
        copiedDigest={copiedDigest}
        onCopyDigest={onCopyDigest}
        overrideSha256={sourceListQuery.data?.archive_sha256}
      />
    </div>
  );
}
