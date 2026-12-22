import { blake3 } from "@noble/hashes/blake3.js";
import { bytesToHex, utf8ToBytes } from "@noble/hashes/utils.js";
import type { TreeFileEntry } from "./blake3.js";
import { HttpError } from "./types.js";
import { normalizeAndValidateArchivePath } from "./validate.js";

export const MAX_COMPRESSED_BYTES = 10 * 1024 * 1024;
export const MAX_UNPACKED_BYTES = 64 * 1024 * 1024;
export const MAX_ENTRIES = 4096;
export const MAX_FILE_BYTES = 16 * 1024 * 1024;
export const MAX_PAX_BYTES = 8 * 1024;
export const MAX_MANIFEST_BYTES = 256 * 1024;
export const MAX_README_BYTES = 256 * 1024;

const GZIP_ENQUEUE_CHUNK_BYTES = 64 * 1024;
const PASS1_RETAIN_BUDGET_BYTES = 8 * 1024 * 1024;
const BATCH_RETAIN_BUDGET_BYTES = 12 * 1024 * 1024;
const NUL_BYTE = new Uint8Array([0]);
const TREE_HEADER = utf8ToBytes("agni-git-tree-1\n");

function compareBytes(a: Uint8Array, b: Uint8Array): number {
  const minLen = Math.min(a.byteLength, b.byteLength);
  for (let i = 0; i < minLen; i++) {
    const da = a[i]!;
    const db = b[i]!;
    if (da !== db) {
      return da < db ? -1 : 1;
    }
  }
  if (a.byteLength === b.byteLength) {
    return 0;
  }
  return a.byteLength < b.byteLength ? -1 : 1;
}

function createBoundedGzipStream(compressed: Uint8Array): ReadableStream<Uint8Array> {
  let offset = 0;
  const source = new ReadableStream<Uint8Array>({
    pull(controller) {
      if (offset >= compressed.byteLength) {
        controller.close();
        return;
      }
      const end = Math.min(offset + GZIP_ENQUEUE_CHUNK_BYTES, compressed.byteLength);
      controller.enqueue(compressed.subarray(offset, end));
      offset = end;
    },
  });
  return source.pipeThrough(
    new DecompressionStream("gzip") as unknown as TransformStream<Uint8Array, Uint8Array>,
  );
}

export async function gunzipBounded(compressed: Uint8Array): Promise<Uint8Array> {
  if (compressed.byteLength === 0 || compressed.byteLength > MAX_COMPRESSED_BYTES) {
    throw new HttpError(
      413,
      "payload_too_large",
      `Archive must be 1..${MAX_COMPRESSED_BYTES} compressed bytes`,
    );
  }
  const sourceStream = new ReadableStream<Uint8Array>({
    start(controller) {
      controller.enqueue(compressed);
      controller.close();
    },
  });
  const decompressedStream = sourceStream.pipeThrough(
    new DecompressionStream("gzip") as unknown as TransformStream<Uint8Array, Uint8Array>,
  );
  const reader = decompressedStream.getReader();
  const chunks: Uint8Array[] = [];
  let total = 0;
  try {
    while (true) {
      const { done, value } = await reader.read();
      if (done) {
        break;
      }
      if (!value) {
        continue;
      }
      total += value.byteLength;
      if (total > MAX_UNPACKED_BYTES) {
        await reader.cancel();
        throw new HttpError(
          413,
          "archive_too_large",
          `Uncompressed archive exceeds ${MAX_UNPACKED_BYTES} byte limit`,
        );
      }
      chunks.push(value);
    }
  } catch (err) {
    if (err instanceof HttpError) {
      throw err;
    }
    throw new HttpError(400, "invalid_archive", "Corrupt gzip stream in archive upload");
  }
  const out = new Uint8Array(total);
  let off = 0;
  for (const ch of chunks) {
    out.set(ch, off);
    off += ch.byteLength;
  }
  return out;
}

function isZeroBlock(block: Uint8Array, offset: number): boolean {
  for (let i = 0; i < 512; i++) {
    if (block[offset + i] !== 0) {
      return false;
    }
  }
  return true;
}

function decodeUtf8Fatal(bytes: Uint8Array, context: string): string {
  try {
    return new TextDecoder("utf-8", { fatal: true }).decode(bytes);
  } catch {
    throw new HttpError(400, "invalid_archive", `Invalid UTF-8 sequence in ${context}`);
  }
}

function readAsciiField(block: Uint8Array, start: number, len: number): string {
  let end = start;
  const max = start + len;
  while (end < max && block[end] !== 0) {
    end++;
  }
  return decodeUtf8Fatal(block.subarray(start, end), "tar header");
}

function parseOctal(block: Uint8Array, start: number, len: number): number {
  let s = "";
  for (let i = 0; i < len; i++) {
    const b = block[start + i]!;
    if (b === 0) break;
    s += String.fromCharCode(b);
  }
  const trimmed = s.trim();
  if (trimmed.length === 0) {
    return 0;
  }
  if (!/^[0-7]+$/.test(trimmed)) {
    throw new HttpError(400, "invalid_archive", "Invalid octal field in tar header");
  }
  const n = Number.parseInt(trimmed, 8);
  if (!Number.isSafeInteger(n) || n < 0) {
    throw new HttpError(400, "invalid_archive", "Invalid numeric size in tar header");
  }
  return n;
}

function verifyTarChecksum(block: Uint8Array, offset: number): void {
  const stored = parseOctal(block, offset + 148, 8);
  let sum = 0;
  for (let i = 0; i < 512; i++) {
    sum += i >= 148 && i < 156 ? 0x20 : block[offset + i]!;
  }
  if (sum !== stored) {
    throw new HttpError(400, "invalid_archive", "Invalid tar header checksum");
  }
}

function parsePaxRecords(data: Uint8Array): { path?: string; size?: number } {
  const out: { path?: string; size?: number } = {};
  let pos = 0;
  while (pos < data.byteLength) {
    let sp = -1;
    for (let i = pos; i < data.byteLength; i++) {
      if (data[i] === 0x20) {
        sp = i;
        break;
      }
    }
    if (sp === -1 || sp === pos) {
      throw new HttpError(400, "invalid_archive", "Malformed PAX record length");
    }
    let recLen = 0;
    for (let i = pos; i < sp; i++) {
      const digit = data[i]! - 0x30;
      if (digit < 0 || digit > 9) {
        throw new HttpError(400, "invalid_archive", "Malformed PAX record length");
      }
      recLen = recLen * 10 + digit;
      if (!Number.isSafeInteger(recLen)) {
        throw new HttpError(400, "invalid_archive", "Invalid PAX extended header length");
      }
    }
    if (!Number.isInteger(recLen) || recLen < 4 || pos + recLen > data.byteLength) {
      throw new HttpError(400, "invalid_archive", "Invalid PAX extended header length");
    }
    if (sp + 1 >= pos + recLen - 1 || data[pos + recLen - 1] !== 0x0a) {
      throw new HttpError(400, "invalid_archive", "PAX record missing trailing newline");
    }
    const body = decodeUtf8Fatal(data.subarray(sp + 1, pos + recLen - 1), "PAX extended header");
    const eq = body.indexOf("=");
    if (eq > 0) {
      const k = body.slice(0, eq);
      const v = body.slice(eq + 1);
      if (k === "path") {
        out.path = v;
      } else if (k === "size") {
        if (!/^\d+$/.test(v)) {
          throw new HttpError(400, "invalid_archive", "Invalid PAX size override");
        }
        const parsed = Number(v);
        if (!Number.isSafeInteger(parsed) || parsed < 0) {
          throw new HttpError(400, "invalid_archive", "Invalid PAX size override");
        }
        out.size = parsed;
      }
    }
    pos += recLen;
  }
  return out;
}

export function parseAndValidateTar(tarBytes: Uint8Array): TreeFileEntry[] {
  if (tarBytes.byteLength === 0 || tarBytes.byteLength % 512 !== 0) {
    throw new HttpError(400, "invalid_archive", "Tar archive length must be a non-empty 512B multiple");
  }
  const files: TreeFileEntry[] = [];
  const seenCasePaths = new Set<string>();
  let offset = 0;
  let entryCount = 0;
  let totalUnpackedFilesBytes = 0;
  let paxNext: { path?: string; size?: number } | null = null;
  let eofZeroBlocks = 0;

  while (offset + 512 <= tarBytes.byteLength) {
    if (isZeroBlock(tarBytes, offset)) {
      if (paxNext !== null) {
        throw new HttpError(400, "invalid_archive", "Dangling PAX extended header at archive EOF");
      }
      eofZeroBlocks = 1;
      for (let z = offset + 512; z < tarBytes.byteLength; z += 512) {
        if (!isZeroBlock(tarBytes, z)) {
          throw new HttpError(400, "invalid_archive", "Unexpected trailing non-zero bytes after tar EOF");
        }
        eofZeroBlocks++;
      }
      offset = tarBytes.byteLength;
      break;
    }
    verifyTarChecksum(tarBytes, offset);

    const typeByte = tarBytes[offset + 156]!;
    const typeChar = typeByte === 0 ? "0" : String.fromCharCode(typeByte);
    const headerSize = parseOctal(tarBytes, offset + 124, 12);
    const headerName = readAsciiField(tarBytes, offset, 100);
    const headerPrefix = readAsciiField(tarBytes, offset + 345, 155);
    const rawCombined = headerPrefix.length > 0 ? `${headerPrefix}/${headerName}` : headerName;

    offset += 512;

    if (typeChar === "x") {
      entryCount++;
      if (entryCount > MAX_ENTRIES) {
        throw new HttpError(400, "invalid_archive", `Archive exceeds maximum ${MAX_ENTRIES} entries`);
      }
      if (headerSize > MAX_PAX_BYTES || offset + headerSize > tarBytes.byteLength) {
        throw new HttpError(400, "invalid_archive", "PAX extended header exceeds 8 KiB bound or EOF");
      }
      paxNext = parsePaxRecords(tarBytes.subarray(offset, offset + headerSize));
      offset += Math.ceil(headerSize / 512) * 512;
      continue;
    }

    if (typeChar !== "0" && typeChar !== "5") {
      throw new HttpError(
        400,
        "invalid_archive",
        `Unsupported tar entry type '${typeChar}' (symlinks, hardlinks, PAX global headers, and device nodes are forbidden)`,
      );
    }

    entryCount++;
    if (entryCount > MAX_ENTRIES) {
      throw new HttpError(400, "invalid_archive", `Archive exceeds maximum ${MAX_ENTRIES} entries`);
    }

    const effectiveSize = paxNext?.size !== undefined ? paxNext.size : headerSize;
    const effectiveRawPath = paxNext?.path !== undefined ? paxNext.path : rawCombined;
    paxNext = null;

    if (typeChar === "5" && effectiveSize !== 0) {
      throw new HttpError(400, "invalid_archive", "Tar directory entry must have size 0");
    }
    if (effectiveSize > MAX_FILE_BYTES) {
      throw new HttpError(413, "archive_too_large", `Tar file exceeds ${MAX_FILE_BYTES} byte limit`);
    }
    totalUnpackedFilesBytes += effectiveSize;
    if (totalUnpackedFilesBytes > MAX_UNPACKED_BYTES) {
      throw new HttpError(413, "archive_too_large", "Tar file payload total exceeds 64 MiB limit");
    }
    const paddedSize = Math.ceil(effectiveSize / 512) * 512;
    if (offset + paddedSize > tarBytes.byteLength) {
      throw new HttpError(400, "invalid_archive", "Truncated tar entry payload");
    }

    const cleanPath = normalizeAndValidateArchivePath(effectiveRawPath, typeChar === "5");
    const lowerPath = cleanPath.toLowerCase();
    if (seenCasePaths.has(lowerPath)) {
      throw new HttpError(
        400,
        "invalid_archive",
        `Duplicate or case-colliding path '${cleanPath}' in archive`,
      );
    }
    seenCasePaths.add(lowerPath);

    if (typeChar === "0") {
      const payload = tarBytes.slice(offset, offset + effectiveSize);
      files.push({ path: cleanPath, bytes: payload });
    }
    offset += paddedSize;
  }

  if (paxNext !== null) {
    throw new HttpError(400, "invalid_archive", "Dangling PAX extended header at archive EOF");
  }
  if (eofZeroBlocks < 2 || offset !== tarBytes.byteLength) {
    throw new HttpError(400, "invalid_archive", "Truncated tar archive: missing EOF zero blocks");
  }

  return files;
}

export interface StreamedTarResult {
  filePaths: Set<string>;
  entryCount: number;
  regularFileCount: number;
  totalFileBytes: number;
  manifestBytes: Uint8Array | null;
  readmeBytes: Uint8Array | null;
  treeBlake3: string;
}

interface StreamTarCallbacks {
  onFileStart(fileIdx: number, cleanPath: string, size: number): boolean | void;
  onFileChunk(fileIdx: number, chunk: Uint8Array): void;
  onFileEnd(fileIdx: number): boolean | void;
}

async function consumeTarGzStream(
  compressed: Uint8Array,
  callbacks: StreamTarCallbacks,
): Promise<{ entryCount: number; regularFileCount: number; totalFileBytes: number; abortedEarly: boolean }> {
  const decompressed = createBoundedGzipStream(compressed);
  const reader = decompressed.getReader();

  const headerBuf = new Uint8Array(512);
  let headerFill = 0;
  let state: "header" | "pax_data" | "file_data" | "skip_pad" = "header";
  let paxBuf: Uint8Array | null = null;
  let paxPos = 0;
  let paxNext: { path?: string; size?: number } | null = null;
  let currentFileIdx = -1;
  let dataRemaining = 0;
  let padRemaining = 0;

  let totalDecompressed = 0;
  let totalFileBytes = 0;
  let entryCount = 0;
  let regularFileCount = 0;
  let eofSeen = false;
  let eofZeroBlocks = 0;
  let abortedEarly = false;
  const seenCasePaths = new Set<string>();

  try {
    readLoop: while (true) {
      const { done, value } = await reader.read();
      if (done) {
        break;
      }
      if (!value || value.byteLength === 0) {
        continue;
      }
      totalDecompressed += value.byteLength;
      if (totalDecompressed > MAX_UNPACKED_BYTES) {
        await reader.cancel().catch(() => {});
        throw new HttpError(
          413,
          "archive_too_large",
          `Uncompressed archive exceeds ${MAX_UNPACKED_BYTES} byte limit`,
        );
      }

      let pos = 0;
      const len = value.byteLength;
      while (pos < len) {
        if (state === "header") {
          const need = 512 - headerFill;
          const take = Math.min(need, len - pos);
          headerBuf.set(value.subarray(pos, pos + take), headerFill);
          headerFill += take;
          pos += take;
          if (headerFill < 512) {
            continue;
          }
          headerFill = 0;

          if (eofSeen) {
            if (!isZeroBlock(headerBuf, 0)) {
              await reader.cancel().catch(() => {});
              throw new HttpError(400, "invalid_archive", "Unexpected trailing non-zero bytes after tar EOF");
            }
            eofZeroBlocks++;
            continue;
          }
          if (isZeroBlock(headerBuf, 0)) {
            if (paxNext !== null) {
              await reader.cancel().catch(() => {});
              throw new HttpError(400, "invalid_archive", "Dangling PAX extended header at archive EOF");
            }
            eofSeen = true;
            eofZeroBlocks = 1;
            continue;
          }

          verifyTarChecksum(headerBuf, 0);
          const typeByte = headerBuf[156]!;
          const typeChar = typeByte === 0 ? "0" : String.fromCharCode(typeByte);
          const headerSize = parseOctal(headerBuf, 124, 12);
          const headerName = readAsciiField(headerBuf, 0, 100);
          const headerPrefix = readAsciiField(headerBuf, 345, 155);
          const rawCombined = headerPrefix.length > 0 ? `${headerPrefix}/${headerName}` : headerName;

          if (typeChar === "x") {
            entryCount++;
            if (entryCount > MAX_ENTRIES) {
              await reader.cancel().catch(() => {});
              throw new HttpError(400, "invalid_archive", `Archive exceeds maximum ${MAX_ENTRIES} entries`);
            }
            if (headerSize > MAX_PAX_BYTES) {
              await reader.cancel().catch(() => {});
              throw new HttpError(400, "invalid_archive", "PAX extended header exceeds 8 KiB bound or EOF");
            }
            padRemaining = (512 - (headerSize % 512)) % 512;
            if (headerSize === 0) {
              paxNext = {};
              state = padRemaining > 0 ? "skip_pad" : "header";
            } else {
              paxBuf = new Uint8Array(headerSize);
              paxPos = 0;
              state = "pax_data";
            }
            continue;
          }

          if (typeChar !== "0" && typeChar !== "5") {
            await reader.cancel().catch(() => {});
            throw new HttpError(
              400,
              "invalid_archive",
              `Unsupported tar entry type '${typeChar}' (symlinks, hardlinks, PAX global headers, and device nodes are forbidden)`,
            );
          }

          entryCount++;
          if (entryCount > MAX_ENTRIES) {
            await reader.cancel().catch(() => {});
            throw new HttpError(400, "invalid_archive", `Archive exceeds maximum ${MAX_ENTRIES} entries`);
          }

          const effectiveSize = paxNext?.size !== undefined ? paxNext.size : headerSize;
          const effectiveRawPath = paxNext?.path !== undefined ? paxNext.path : rawCombined;
          paxNext = null;

          if (typeChar === "5" && effectiveSize !== 0) {
            await reader.cancel().catch(() => {});
            throw new HttpError(400, "invalid_archive", "Tar directory entry must have size 0");
          }
          if (effectiveSize > MAX_FILE_BYTES) {
            await reader.cancel().catch(() => {});
            throw new HttpError(413, "archive_too_large", `Tar file exceeds ${MAX_FILE_BYTES} byte limit`);
          }
          totalFileBytes += effectiveSize;
          if (totalFileBytes > MAX_UNPACKED_BYTES) {
            await reader.cancel().catch(() => {});
            throw new HttpError(413, "archive_too_large", "Tar file payload total exceeds 64 MiB limit");
          }

          const cleanPath = normalizeAndValidateArchivePath(effectiveRawPath, typeChar === "5");
          const lowerPath = cleanPath.toLowerCase();
          if (seenCasePaths.has(lowerPath)) {
            await reader.cancel().catch(() => {});
            throw new HttpError(
              400,
              "invalid_archive",
              `Duplicate or case-colliding path '${cleanPath}' in archive`,
            );
          }
          seenCasePaths.add(lowerPath);

          if (typeChar === "0") {
            currentFileIdx = regularFileCount++;
            dataRemaining = effectiveSize;
            padRemaining = (512 - (effectiveSize % 512)) % 512;
            const stop = callbacks.onFileStart(currentFileIdx, cleanPath, effectiveSize);
            if (effectiveSize === 0) {
              const stopEnd = callbacks.onFileEnd(currentFileIdx);
              if (stop || stopEnd) {
                abortedEarly = true;
                await reader.cancel().catch(() => {});
                break readLoop;
              }
              state = padRemaining > 0 ? "skip_pad" : "header";
            } else {
              if (stop) {
                abortedEarly = true;
                await reader.cancel().catch(() => {});
                break readLoop;
              }
              state = "file_data";
            }
          }
        } else if (state === "pax_data") {
          const buf = paxBuf!;
          const take = Math.min(buf.byteLength - paxPos, len - pos);
          buf.set(value.subarray(pos, pos + take), paxPos);
          paxPos += take;
          pos += take;
          if (paxPos === buf.byteLength) {
            paxNext = parsePaxRecords(buf);
            paxBuf = null;
            paxPos = 0;
            state = padRemaining > 0 ? "skip_pad" : "header";
          }
        } else if (state === "file_data") {
          const take = Math.min(dataRemaining, len - pos);
          callbacks.onFileChunk(currentFileIdx, value.subarray(pos, pos + take));
          dataRemaining -= take;
          pos += take;
          if (dataRemaining === 0) {
            const stop = callbacks.onFileEnd(currentFileIdx);
            if (stop) {
              abortedEarly = true;
              await reader.cancel().catch(() => {});
              break readLoop;
            }
            state = padRemaining > 0 ? "skip_pad" : "header";
          }
        } else {
          const take = Math.min(padRemaining, len - pos);
          padRemaining -= take;
          pos += take;
          if (padRemaining === 0) {
            state = "header";
          }
        }
      }
    }
  } catch (err) {
    await reader.cancel().catch(() => {});
    if (err instanceof HttpError) {
      throw err;
    }
    throw new HttpError(400, "invalid_archive", "Corrupt gzip stream in archive upload");
  }

  if (!abortedEarly) {
    if (state !== "header" || headerFill !== 0) {
      throw new HttpError(400, "invalid_archive", "Truncated tar archive");
    }
    if (paxNext !== null) {
      throw new HttpError(400, "invalid_archive", "Dangling PAX extended header at archive EOF");
    }
    if (!eofSeen || eofZeroBlocks < 2) {
      throw new HttpError(400, "invalid_archive", "Truncated tar archive: missing EOF zero blocks");
    }
  }

  return { entryCount, regularFileCount, totalFileBytes, abortedEarly };
}

interface FileMeta {
  idx: number;
  pathBytes: Uint8Array;
  size: number;
}

/**
 * OOM-safe streaming gunzip + tar validation + exact `agni-git-tree-1` BLAKE3 tree hash.
 * - Retains only `agni.toml` (<= 256 KiB) and the root README file (<= 256 KiB) permanently.
 * - Fast path 1: sorted archives hash in a single pass with ~0 B file RAM.
 * - Fast path 2: small unsorted archives (<= 8 MiB) hash in a single pass.
 * - Fallback: large unsorted archives (8..64 MiB) re-stream in <= 12 MiB bounded batches
 *   (or zero-buffer singleton streaming for files > 12 MiB), keeping peak RAM < ~25 MiB.
 */
export async function streamParseValidateAndHashTarGz(
  compressed: Uint8Array,
): Promise<StreamedTarResult> {
  if (compressed.byteLength === 0 || compressed.byteLength > MAX_COMPRESSED_BYTES) {
    throw new HttpError(
      413,
      "payload_too_large",
      `Archive must be 1..${MAX_COMPRESSED_BYTES} compressed bytes`,
    );
  }

  const filePaths = new Set<string>();
  const fileMeta: FileMeta[] = [];
  const pass1Retained = new Map<number, Uint8Array>();
  const st = {
    manifestBytes: null as Uint8Array | null,
    manifestPos: 0,
    readmeBytes: null as Uint8Array | null,
    readmePos: 0,
    activeIsManifest: false,
    activeIsReadme: false,
    // Speculative sorted-order streaming BLAKE3 hasher.
    stillSorted: true,
    prevPathBytes: null as Uint8Array | null,
    specHasher: blake3.create({}) as ReturnType<typeof blake3.create> | null,
    // Small unsorted fast-path retention (dropped immediately if total > PASS1_RETAIN_BUDGET_BYTES).
    pass1RetainEnabled: true,
    pass1RetainedBytes: 0,
    activeRetainBuf: null as Uint8Array | null,
    activeRetainPos: 0,
  };
  st.specHasher!.update(TREE_HEADER);

  const pass1 = await consumeTarGzStream(compressed, {
    onFileStart(fileIdx, cleanPath, size) {
      filePaths.add(cleanPath);
      const pathBytes = utf8ToBytes(cleanPath);
      fileMeta.push({ idx: fileIdx, pathBytes, size });

      if (st.stillSorted) {
        if (st.prevPathBytes !== null && compareBytes(st.prevPathBytes, pathBytes) >= 0) {
          st.stillSorted = false;
          st.specHasher = null;
        } else {
          st.prevPathBytes = pathBytes;
          st.specHasher!.update(pathBytes);
          st.specHasher!.update(NUL_BYTE);
          st.specHasher!.update(utf8ToBytes(String(size)));
          st.specHasher!.update(NUL_BYTE);
        }
      }

      st.activeIsManifest = cleanPath === "agni.toml";
      if (st.activeIsManifest) {
        if (size > MAX_MANIFEST_BYTES) {
          throw new HttpError(400, "invalid_manifest", "agni.toml exceeds 256 KiB cap");
        }
        st.manifestBytes = new Uint8Array(size);
        st.manifestPos = 0;
      }

      st.activeIsReadme = cleanPath.toLowerCase() === "readme.md" && st.readmeBytes === null;
      if (st.activeIsReadme) {
        if (size <= MAX_README_BYTES) {
          st.readmeBytes = new Uint8Array(size);
          st.readmePos = 0;
        } else {
          st.activeIsReadme = false;
        }
      }

      st.activeRetainBuf = null;
      st.activeRetainPos = 0;
      if (!st.activeIsManifest && !st.activeIsReadme && st.pass1RetainEnabled) {
        if (st.pass1RetainedBytes + size <= PASS1_RETAIN_BUDGET_BYTES) {
          st.activeRetainBuf = new Uint8Array(size);
          st.pass1RetainedBytes += size;
          pass1Retained.set(fileIdx, st.activeRetainBuf);
        } else {
          st.pass1RetainEnabled = false;
          pass1Retained.clear();
          st.pass1RetainedBytes = 0;
        }
      }
    },
    onFileChunk(_fileIdx, chunk) {
      if (st.stillSorted && st.specHasher !== null) {
        st.specHasher.update(chunk);
      }
      if (st.activeIsManifest && st.manifestBytes !== null) {
        st.manifestBytes.set(chunk, st.manifestPos);
        st.manifestPos += chunk.byteLength;
      }
      if (st.activeIsReadme && st.readmeBytes !== null) {
        st.readmeBytes.set(chunk, st.readmePos);
        st.readmePos += chunk.byteLength;
      }
      if (st.activeRetainBuf !== null) {
        st.activeRetainBuf.set(chunk, st.activeRetainPos);
        st.activeRetainPos += chunk.byteLength;
      }
    },
    onFileEnd() {
      st.activeIsManifest = false;
      st.activeIsReadme = false;
      st.activeRetainBuf = null;
      st.activeRetainPos = 0;
    },
  });

  if (st.stillSorted && st.specHasher !== null) {
    pass1Retained.clear();
    return {
      filePaths,
      entryCount: pass1.entryCount,
      regularFileCount: pass1.regularFileCount,
      totalFileBytes: pass1.totalFileBytes,
      manifestBytes: st.manifestBytes,
      readmeBytes: st.readmeBytes,
      treeBlake3: bytesToHex(st.specHasher.digest()),
    };
  }

  const sortedMeta = [...fileMeta].sort((a, b) => compareBytes(a.pathBytes, b.pathBytes));
  const hasher = blake3.create({});
  hasher.update(TREE_HEADER);

  if (st.pass1RetainEnabled) {
    for (const meta of sortedMeta) {
      hasher.update(meta.pathBytes);
      hasher.update(NUL_BYTE);
      hasher.update(utf8ToBytes(String(meta.size)));
      hasher.update(NUL_BYTE);
      const pathStr = new TextDecoder().decode(meta.pathBytes);
      const data =
        pathStr === "agni.toml" && st.manifestBytes !== null
          ? st.manifestBytes
          : pass1Retained.get(meta.idx) ??
            (pathStr.toLowerCase() === "readme.md" &&
            st.readmeBytes !== null &&
            st.readmeBytes.byteLength === meta.size
              ? st.readmeBytes
              : new Uint8Array(0));
      hasher.update(data);
    }
    pass1Retained.clear();
    return {
      filePaths,
      entryCount: pass1.entryCount,
      regularFileCount: pass1.regularFileCount,
      totalFileBytes: pass1.totalFileBytes,
      manifestBytes: st.manifestBytes,
      readmeBytes: st.readmeBytes,
      treeBlake3: bytesToHex(hasher.digest()),
    };
  }

  // Fallback for large (> 8 MiB) unsorted archives: bounded-memory batched re-streaming.
  pass1Retained.clear();
  const manifestIdx = sortedMeta.find((m) => {
    const p = new TextDecoder().decode(m.pathBytes);
    return p === "agni.toml";
  })?.idx;
  const capturedReadme = st.readmeBytes;
  const readmeIdx =
    capturedReadme !== null
      ? sortedMeta.find((m) => {
          const p = new TextDecoder().decode(m.pathBytes);
          return p.toLowerCase() === "readme.md" && m.size === capturedReadme.byteLength;
        })?.idx
      : undefined;

  let cursor = 0;
  while (cursor < sortedMeta.length) {
    const first = sortedMeta[cursor]!;
    if (first.size > BATCH_RETAIN_BUDGET_BYTES) {
      // Single file > 12 MiB: stream straight into BLAKE3 with 0 bytes buffered.
      hasher.update(first.pathBytes);
      hasher.update(NUL_BYTE);
      hasher.update(utf8ToBytes(String(first.size)));
      hasher.update(NUL_BYTE);
      const targetIdx = first.idx;
      const single = { matching: false };
      await consumeTarGzStream(compressed, {
        onFileStart(fileIdx) {
          single.matching = fileIdx === targetIdx;
        },
        onFileChunk(_fileIdx, chunk) {
          if (single.matching) {
            hasher.update(chunk);
          }
        },
        onFileEnd(fileIdx) {
          if (fileIdx === targetIdx) {
            single.matching = false;
            return true;
          }
          return false;
        },
      });
      cursor++;
      continue;
    }

    const batchTargets = new Set<number>();
    const batchSlices: FileMeta[] = [];
    let batchBytes = 0;
    let end = cursor;
    while (end < sortedMeta.length) {
      const m = sortedMeta[end]!;
      const alreadyHeld = m.idx === manifestIdx || m.idx === readmeIdx;
      const cost = alreadyHeld ? 0 : m.size;
      if (end > cursor && batchBytes + cost > BATCH_RETAIN_BUDGET_BYTES) {
        break;
      }
      if (!alreadyHeld) {
        batchTargets.add(m.idx);
        batchBytes += cost;
      }
      batchSlices.push(m);
      end++;
    }

    const collected = new Map<number, Uint8Array>();
    if (batchTargets.size > 0) {
      const bState = {
        remainingTargets: batchTargets.size,
        activeBuf: null as Uint8Array | null,
        activePos: 0,
      };
      await consumeTarGzStream(compressed, {
        onFileStart(fileIdx, _cleanPath, size) {
          if (batchTargets.has(fileIdx)) {
            bState.activeBuf = new Uint8Array(size);
            bState.activePos = 0;
            collected.set(fileIdx, bState.activeBuf);
          } else {
            bState.activeBuf = null;
          }
        },
        onFileChunk(_fileIdx, chunk) {
          if (bState.activeBuf !== null) {
            bState.activeBuf.set(chunk, bState.activePos);
            bState.activePos += chunk.byteLength;
          }
        },
        onFileEnd(fileIdx) {
          if (batchTargets.has(fileIdx)) {
            bState.activeBuf = null;
            bState.remainingTargets--;
            if (bState.remainingTargets === 0) {
              return true;
            }
          }
          return false;
        },
      });
    }

    for (const m of batchSlices) {
      hasher.update(m.pathBytes);
      hasher.update(NUL_BYTE);
      hasher.update(utf8ToBytes(String(m.size)));
      hasher.update(NUL_BYTE);
      const data =
        m.idx === manifestIdx && st.manifestBytes !== null
          ? st.manifestBytes
          : m.idx === readmeIdx && st.readmeBytes !== null
            ? st.readmeBytes
            : collected.get(m.idx) ?? new Uint8Array(0);
      hasher.update(data);
    }
    collected.clear();
    cursor = end;
  }

  return {
    filePaths,
    entryCount: pass1.entryCount,
    regularFileCount: pass1.regularFileCount,
    totalFileBytes: pass1.totalFileBytes,
    manifestBytes: st.manifestBytes,
    readmeBytes: st.readmeBytes,
    treeBlake3: bytesToHex(hasher.digest()),
  };
}
