import { blake3 } from "@noble/hashes/blake3.js";
import { sha256 } from "@noble/hashes/sha2.js";
import { bytesToHex, utf8ToBytes } from "@noble/hashes/utils.js";

const NUL_BYTE = new Uint8Array([0]);
const TREE_HEADER = utf8ToBytes("agni-git-tree-1\n");

export function sha256Bytes(data: Uint8Array): Uint8Array {
  return sha256(data);
}

export function sha256Hex(data: Uint8Array): string {
  return bytesToHex(sha256(data));
}

export function sha256TextHex(text: string): string {
  return sha256Hex(utf8ToBytes(text));
}

export function randomBytes(len: number): Uint8Array {
  const out = new Uint8Array(len);
  crypto.getRandomValues(out);
  return out;
}

export function base64UrlNoPad(bytes: Uint8Array): string {
  let bin = "";
  for (let i = 0; i < bytes.byteLength; i++) {
    bin += String.fromCharCode(bytes[i]!);
  }
  return btoa(bin).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");
}

export function constantTimeEqual(a: Uint8Array, b: Uint8Array): boolean {
  const maxLen = Math.max(a.byteLength, b.byteLength);
  let diff = a.byteLength ^ b.byteLength;
  for (let i = 0; i < maxLen; i++) {
    const av = i < a.byteLength ? a[i]! : 0;
    const bv = i < b.byteLength ? b[i]! : 0;
    diff |= av ^ bv;
  }
  return diff === 0;
}

export function constantTimeEqualStr(a: string, b: string): boolean {
  return constantTimeEqual(utf8ToBytes(a), utf8ToBytes(b));
}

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

export interface TreeFileEntry {
  path: string;
  bytes: Uint8Array;
}

/**
 * Exact BLAKE3 tree checksum framing matching `src/package/git/Process.cpp` and `src/package/registry/TarArchive.cpp`:
 * `"agni-git-tree-1\n"`, then sorted by UTF-8 path: `name + "\0" + size + "\0" + bytes`.
 */
export function treeChecksumHex(entries: readonly TreeFileEntry[]): string {
  const prepared = entries
    .map((entry) => ({
      pathBytes: utf8ToBytes(entry.path),
      bytes: entry.bytes,
    }))
    .sort((a, b) => compareBytes(a.pathBytes, b.pathBytes));

  const hasher = blake3.create({});
  hasher.update(TREE_HEADER);
  for (const item of prepared) {
    hasher.update(item.pathBytes);
    hasher.update(NUL_BYTE);
    hasher.update(utf8ToBytes(String(item.bytes.byteLength)));
    hasher.update(NUL_BYTE);
    hasher.update(item.bytes);
  }
  return bytesToHex(hasher.digest());
}
