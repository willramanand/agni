export type PlaygroundAction = "check" | "run" | "format";

export type PlaygroundJobState =
  | "queued"
  | "running"
  | "completed"
  | "cancelled"
  | "timeout"
  | "unavailable";

export interface PlaygroundJobRequest {
  action: PlaygroundAction;
  compilerId: string;
  sampleId?: string;
  source: string;
}

export interface PlaygroundDiagnostic {
  code?: string;
  message: string;
  line: number;
  column: number;
}

export interface PlaygroundJobStatus {
  jobId: string;
  state: PlaygroundJobState;
  stdout: string;
  stderr: string;
  exitCode: number | null;
  truncated: boolean;
  diagnostics: PlaygroundDiagnostic[];
  compilerId: string;
  isLiveExecution: boolean;
}

export interface PlaygroundClientOptions {
  runnerEnabled?: boolean;
  runnerUrl?: string;
  signal?: AbortSignal;
  fetchImpl?: typeof fetch;
}

export const MAX_PLAYGROUND_SOURCE_BYTES = 64 * 1024; // 64 KiB

export class PlaygroundError extends Error {
  readonly code: "invalid_request" | "source_too_large" | "runner_error";

  constructor(
    code: "invalid_request" | "source_too_large" | "runner_error",
    message: string,
  ) {
    super(message);
    this.name = "PlaygroundError";
    this.code = code;
  }
}

const VALID_ACTIONS = new Set<PlaygroundAction>(["check", "run", "format"]);
const VALID_STATES = new Set<PlaygroundJobState>([
  "queued",
  "running",
  "completed",
  "cancelled",
  "timeout",
  "unavailable",
]);

const textEncoder = new TextEncoder();

export function measureSourceBytes(source: string): number {
  return textEncoder.encode(source).byteLength;
}

function makeJobId(prefix: string): string {
  const random =
    typeof crypto !== "undefined" && typeof crypto.randomUUID === "function"
      ? crypto.randomUUID()
      : `${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 10)}`;
  return `${prefix}-${random}`;
}

function makeCancelledStatus(compilerId: string, jobId?: string): PlaygroundJobStatus {
  return {
    jobId: jobId ?? makeJobId("cancelled"),
    state: "cancelled",
    stdout: "",
    stderr: "Job cancelled before completion.",
    exitCode: null,
    truncated: false,
    diagnostics: [],
    compilerId,
    isLiveExecution: false,
  };
}

function validateRequest(req: PlaygroundJobRequest): void {
  if (!req || typeof req !== "object") {
    throw new PlaygroundError("invalid_request", "Playground request must be an object.");
  }
  if (!VALID_ACTIONS.has(req.action)) {
    throw new PlaygroundError("invalid_request", `Unsupported playground action: ${String(req.action)}`);
  }
  if (typeof req.compilerId !== "string" || !req.compilerId.trim()) {
    throw new PlaygroundError("invalid_request", "compilerId is required.");
  }
  if (typeof req.source !== "string") {
    throw new PlaygroundError("invalid_request", "source must be a string.");
  }
  const bytes = measureSourceBytes(req.source);
  if (bytes > MAX_PLAYGROUND_SOURCE_BYTES) {
    throw new PlaygroundError(
      "source_too_large",
      `Source exceeds the ${MAX_PLAYGROUND_SOURCE_BYTES} byte (64 KiB) playground limit (${bytes} bytes).`,
    );
  }
}

function parseJobStatus(raw: unknown, fallbackCompilerId: string): PlaygroundJobStatus {
  if (!raw || typeof raw !== "object") {
    throw new PlaygroundError("runner_error", "Runner returned a malformed job status.");
  }
  const obj = raw as Record<string, unknown>;
  const state = typeof obj.state === "string" && VALID_STATES.has(obj.state as PlaygroundJobState)
    ? (obj.state as PlaygroundJobState)
    : "unavailable";
  const diagnostics: PlaygroundDiagnostic[] = Array.isArray(obj.diagnostics)
    ? obj.diagnostics
        .filter((d): d is Record<string, unknown> => Boolean(d) && typeof d === "object")
        .map((d) => ({
          code: typeof d.code === "string" ? d.code : undefined,
          message: typeof d.message === "string" ? d.message : "",
          line: typeof d.line === "number" && Number.isFinite(d.line) ? d.line : 1,
          column: typeof d.column === "number" && Number.isFinite(d.column) ? d.column : 1,
        }))
    : [];

  return {
    jobId: typeof obj.jobId === "string" ? obj.jobId : makeJobId("job"),
    state,
    stdout: typeof obj.stdout === "string" ? obj.stdout : "",
    stderr: typeof obj.stderr === "string" ? obj.stderr : "",
    exitCode: typeof obj.exitCode === "number" ? obj.exitCode : null,
    truncated: Boolean(obj.truncated),
    diagnostics,
    compilerId: typeof obj.compilerId === "string" ? obj.compilerId : fallbackCompilerId,
    isLiveExecution: Boolean(obj.isLiveExecution) && state !== "unavailable",
  };
}

export async function createPlaygroundJob(
  req: PlaygroundJobRequest,
  opts: PlaygroundClientOptions = {},
): Promise<PlaygroundJobStatus> {
  validateRequest(req);

  if (opts.signal?.aborted) {
    return makeCancelledStatus(req.compilerId);
  }

  const runnerEnabled = Boolean(opts.runnerEnabled);
  if (!runnerEnabled || !opts.runnerUrl) {
    return {
      jobId: makeJobId("unavailable"),
      state: "unavailable",
      stdout: "",
      stderr:
        `Remote ${req.action} execution is disabled in this site build pending F2 sandbox isolation readiness. ` +
        "No code was compiled or executed, and precomputed sample output is never shown as a live run. " +
        "Run the local CLI commands below with your installed Agni toolchain.",
      exitCode: null,
      truncated: false,
      diagnostics: [],
      compilerId: req.compilerId,
      isLiveExecution: false,
    };
  }

  const fetchImpl = opts.fetchImpl ?? fetch;
  try {
    const response = await fetchImpl(`${opts.runnerUrl.replace(/\/+$/, "")}/jobs`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(req),
      signal: opts.signal,
    });
    if (!response.ok) {
      return {
        jobId: makeJobId("unavailable"),
        state: "unavailable",
        stdout: "",
        stderr: `Remote runner rejected the ${req.action} request (HTTP ${response.status}).`,
        exitCode: null,
        truncated: false,
        diagnostics: [],
        compilerId: req.compilerId,
        isLiveExecution: false,
      };
    }
    const payload: unknown = await response.json();
    return parseJobStatus(payload, req.compilerId);
  } catch (err) {
    if (opts.signal?.aborted || (err instanceof DOMException && err.name === "AbortError")) {
      return makeCancelledStatus(req.compilerId);
    }
    throw new PlaygroundError(
      "runner_error",
      err instanceof Error ? err.message : "Failed to reach playground runner.",
    );
  }
}

export async function cancelPlaygroundJob(
  jobId: string,
  opts: PlaygroundClientOptions = {},
): Promise<PlaygroundJobStatus> {
  const compilerId = "unknown";
  if (!jobId || typeof jobId !== "string") {
    throw new PlaygroundError("invalid_request", "jobId is required.");
  }

  if (!opts.runnerEnabled || !opts.runnerUrl) {
    return makeCancelledStatus(compilerId, jobId);
  }

  const fetchImpl = opts.fetchImpl ?? fetch;
  try {
    const response = await fetchImpl(
      `${opts.runnerUrl.replace(/\/+$/, "")}/jobs/${encodeURIComponent(jobId)}/cancel`,
      {
        method: "POST",
        signal: opts.signal,
      },
    );
    if (!response.ok) {
      return makeCancelledStatus(compilerId, jobId);
    }
    const payload: unknown = await response.json();
    return parseJobStatus(payload, compilerId);
  } catch {
    return makeCancelledStatus(compilerId, jobId);
  }
}
