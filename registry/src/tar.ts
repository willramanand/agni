import type { TreeFileEntry } from "./blake3.js";
import { HttpError } from "./types.js";
import { normalizeAndValidateArchivePath } from "./validate.js";

export const MAX_COMPRESSED_BYTES = 10 * 1024 * 1024;
export const MAX_UNPACKED_BYTES = 64 * 1024 * 1024;
export const MAX_ENTRIES = 4096;
export const MAX_FILE_BYTES = 16 * 1024 * 1024;
export const MAX_PAX_BYTES = 8 * 1024;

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

  while (offset + 512 <= tarBytes.byteLength) {
    if (isZeroBlock(tarBytes, offset)) {
      if (paxNext !== null) {
        throw new HttpError(400, "invalid_archive", "Dangling PAX extended header at archive EOF");
      }
      for (let z = offset + 512; z < tarBytes.byteLength; z++) {
        if (tarBytes[z] !== 0) {
          throw new HttpError(400, "invalid_archive", "Unexpected trailing non-zero bytes after tar EOF");
        }
      }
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

  return files;
}
