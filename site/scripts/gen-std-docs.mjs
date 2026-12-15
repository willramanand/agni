import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(__dirname, "..");
const repoRoot = path.resolve(siteRoot, "..");
const stdlibDir = path.join(repoRoot, "stdlib");
const outDir = path.join(siteRoot, "src", "generated");
const stdOutDir = path.join(outDir, "std");

fs.rmSync(stdOutDir, { recursive: true, force: true });
fs.mkdirSync(stdOutDir, { recursive: true });

function walkAgniFiles(dir) {
  const results = [];
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      results.push(...walkAgniFiles(full));
    } else if (entry.isFile() && entry.name.endsWith(".agni")) {
      results.push(full);
    }
  }
  return results;
}

function normalizeBranding(text) {
  // Normalize residual Crux/Clynx display mentions to Agni while preserving
  // literal C ABI symbols (crux_panic, crux_rt_*, crux_*) and variable `cx`.
  let out = text.replace(/\r\n/g, "\n");
  out = out.replace(/```crux\b/g, "```agni");
  out = out.replace(/```cx\b/g, "```agni");
  out = out.replace(/\bcrux\.toml\b/g, "agni.toml");
  out = out.replace(/\bcrux\.lock\b/g, "agni.lock");
  out = out.replace(/\bcrux-fmt\.toml\b/g, "agni-fmt.toml");
  out = out.replace(/\.crux\//g, ".agni/");
  out = out.replace(/\bfmt-cx\b/g, "fmt-agni");
  out = out.replace(/\bCRUX_/g, "AGNI_");
  out = out.replace(/\bcruxc\b/g, "agnic");
  out = out.replace(/\bCrux\b/g, "Agni");
  out = out.replace(/\bClynx\b/g, "Agni");
  out = out.replace(/\bclynx\b/g, "agni");
  out = out.replace(/\bcrux\b(?![_\w])/g, "agni");
  out = out.replace(/(\S)\.cx\b/g, "$1.agni");
  return out;
}

function formatDocComment(rawLines) {
  if (!rawLines.length) return "";
  const stripped = rawLines.map((l) => {
    const m = /^\s*\/\/\/ ?(.*)$/.exec(l);
    return m ? m[1] : l.trim();
  });
  let inFence = false;
  const formatted = [];
  for (const line of stripped) {
    if (/^\s*```/.test(line)) {
      inFence = !inFence;
      formatted.push(line);
      continue;
    }
    if (inFence) {
      formatted.push(line);
      continue;
    }
    let l = line.replace(/\{@link\s+([^}]+)\}/g, "`$1`");
    if (/^@param\s+(\S+)\s+(.+)$/.test(l)) {
      l = l.replace(/^@param\s+(\S+)\s+(.+)$/, "\n- **Param `$1`:** $2");
    } else if (/^@returns?\s+(.+)$/.test(l)) {
      l = l.replace(/^@returns?\s+(.+)$/, "\n- **Returns:** $1");
    } else if (/^@fails\s+(.+)$/.test(l)) {
      l = l.replace(/^@fails\s+(.+)$/, "\n- **Fails:** $1");
    } else if (/^@since\s+(.+)$/.test(l)) {
      l = l.replace(/^@since\s+(.+)$/, "\n- **Since:** `$1`");
    } else if (/^@see\s+(.+)$/.test(l)) {
      l = l.replace(/^@see\s+(.+)$/, "\n- **See:** `$1`");
    } else if (/^@example\s*$/.test(l)) {
      l = "\n**Example:**\n";
    } else if (/^@example\s+(.+)$/.test(l)) {
      l = l.replace(/^@example\s+(.+)$/, "\n**Example:** $1\n");
    }
    formatted.push(l);
  }
  return normalizeBranding(formatted.join("\n")).trim();
}

function summarizeDocs(md) {
  if (!md) return "";
  const lines = md.split("\n");
  const buf = [];
  let inFence = false;
  for (const line of lines) {
    if (/^\s*```/.test(line)) {
      inFence = !inFence;
      continue;
    }
    if (inFence) continue;
    const trimmed = line.trim();
    if (!trimmed) {
      if (buf.length > 0) break;
      continue;
    }
    if (trimmed.startsWith("- **") || trimmed.startsWith("**Example")) {
      if (buf.length > 0) break;
      continue;
    }
    buf.push(trimmed);
  }
  let text = buf
    .join(" ")
    .replace(/`([^`]+)`/g, "$1")
    .replace(/\[([^\]]+)\]\([^)]+\)/g, "$1")
    .replace(/\*\*([^*]+)\*\*/g, "$1")
    .replace(/\s+/g, " ")
    .trim();
  if (text.length > 180) text = text.slice(0, 177) + "...";
  return text;
}

function collectUntilBraceOrSemi(lines, startIdx) {
  const collected = [];
  let depthParen = 0;
  let depthAngle = 0;
  let inStr = false;
  let strChar = "";
  for (let i = startIdx; i < lines.length; i++) {
    const line = lines[i];
    collected.push(line);
    for (let j = 0; j < line.length; j++) {
      const ch = line[j];
      const prev = j > 0 ? line[j - 1] : "";
      if (inStr) {
        if (ch === strChar && prev !== "\\") inStr = false;
        continue;
      }
      if (ch === "/" && line[j + 1] === "/") break;
      if (ch === '"' || ch === "'") {
        inStr = true;
        strChar = ch;
        continue;
      }
      if (ch === "(") depthParen++;
      else if (ch === ")") depthParen = Math.max(0, depthParen - 1);
      else if (ch === "<") depthAngle++;
      else if (ch === ">") {
        if (prev !== "=" && prev !== "-") depthAngle = Math.max(0, depthAngle - 1);
      } else if ((ch === "{" || ch === ";") && depthParen === 0 && depthAngle === 0) {
        return { text: collected.join("\n"), endIdx: i, terminatedBy: ch };
      }
    }
  }
  return { text: collected.join("\n"), endIdx: lines.length - 1, terminatedBy: "" };
}

function collectBlockEnd(lines, startIdx) {
  let depth = 0;
  let sawOpen = false;
  let inStr = false;
  let strChar = "";
  for (let i = startIdx; i < lines.length; i++) {
    const line = lines[i];
    for (let j = 0; j < line.length; j++) {
      const ch = line[j];
      const prev = j > 0 ? line[j - 1] : "";
      if (inStr) {
        if (ch === strChar && prev !== "\\") inStr = false;
        continue;
      }
      if (ch === "/" && line[j + 1] === "/") break;
      if (ch === '"' || ch === "'") {
        inStr = true;
        strChar = ch;
        continue;
      }
      if (ch === "{") {
        depth++;
        sawOpen = true;
      } else if (ch === "}") {
        depth--;
        if (sawOpen && depth <= 0) return i;
      } else if (ch === ";" && !sawOpen) {
        return i;
      }
    }
  }
  return lines.length - 1;
}

function cleanSignatureHeader(rawText) {
  let s = rawText.replace(/\s+/g, " ").trim();
  if (s.endsWith("{")) s = s.slice(0, -1).trim();
  if (s.endsWith(";")) s = s.slice(0, -1).trim();
  return s;
}

function extractImplList(header) {
  const m = /\bimpl\s+(.+?)$/.exec(header);
  if (!m) return [];
  return m[1]
    .split(",")
    .map((s) => s.trim())
    .filter(Boolean);
}

function parseDeprecatedAnnotation(annotations) {
  for (const ann of annotations) {
    const m = /^@(?:lint::)?deprecated(?:\s*\(([\s\S]*)\))?\s*$/.exec(ann.trim());
    if (!m) continue;
    const rawArgs = (m[1] || "").trim();
    if (!rawArgs) {
      return {};
    }
    const info = {};
    const sinceMatch = /\bsince\s*=\s*"((?:[^"\\]|\\.)*)"/.exec(rawArgs);
    if (sinceMatch) {
      info.since = sinceMatch[1].replace(/\\"/g, '"').replace(/\\\\/g, "\\");
    }
    const noteMatch = /\b(?:note|reason|message)\s*=\s*"((?:[^"\\]|\\.)*)"/.exec(rawArgs);
    if (noteMatch) {
      info.note = noteMatch[1].replace(/\\"/g, '"').replace(/\\\\/g, "\\");
    } else if (!sinceMatch) {
      const posMatch = /^"((?:[^"\\]|\\.)*)"$/.exec(rawArgs);
      if (posMatch) {
        info.note = posMatch[1].replace(/\\"/g, '"').replace(/\\\\/g, "\\");
      } else {
        info.note = rawArgs;
      }
    }
    return info;
  }
  return undefined;
}

function extractBadges(sig, target, deprecated) {
  const badges = [];
  if (deprecated) badges.push("deprecated");
  if (/\bunsafe\b/.test(sig)) badges.push("unsafe");
  if (/\basync\b/.test(sig)) badges.push("async");
  if (/\bconst\s+fn\b/.test(sig) || /^pub\s+const\b/.test(sig)) badges.push("const");
  if (/\bfails\b/.test(sig)) badges.push("fails");
  if (/\bextern\s+(?:"C"|C)\b/.test(sig)) badges.push("extern C");
  if (/\bgen\s+fn\b/.test(sig)) badges.push("gen");
  if (/\bref\s+(?:struct|enum)\b/.test(sig)) badges.push("ref");
  if (/\blinear\s+(?:ref\s+)?(?:struct|enum)\b/.test(sig)) badges.push("linear");
  if (/\bc\s+(?:struct|enum|union|opaque)\b/.test(sig)) badges.push("C ABI");
  if (/\bdistinct\b/.test(sig)) badges.push("distinct");
  if (target) badges.push(target);
  return [...new Set(badges)];
}

function parseStructOrEnumMembers(lines, openIdx, closeIdx, kind) {
  const members = [];
  let docBuf = [];
  let pendingAnnotations = [];
  let braceDepth = 0;
  for (let i = openIdx + 1; i < closeIdx; i++) {
    const raw = lines[i];
    const trimmed = raw.trim();
    if (braceDepth > 0) {
      for (const ch of trimmed) {
        if (ch === "{") braceDepth++;
        else if (ch === "}") braceDepth = Math.max(0, braceDepth - 1);
      }
      continue;
    }
    if (!trimmed) {
      docBuf = [];
      pendingAnnotations = [];
      continue;
    }
    if (trimmed.startsWith("///")) {
      docBuf.push(raw);
      continue;
    }
    if (trimmed.startsWith("//")) {
      continue;
    }
    if (trimmed.startsWith("@")) {
      pendingAnnotations.push(trimmed);
      continue;
    }
    const deprecated = parseDeprecatedAnnotation(pendingAnnotations);
    if (kind === "struct") {
      if (trimmed.startsWith("pub ")) {
        const clean = trimmed.replace(/;$/, "").trim();
        const nm = /^pub\s+([A-Za-z_][A-Za-z0-9_]*)\s*:/.exec(clean);
        members.push({
          name: nm ? nm[1] : clean.split(":")[0].replace(/^pub\s+/, "").trim(),
          signature: clean,
          docs: formatDocComment(docBuf),
          line: i + 1,
          ...(deprecated ? { deprecated } : {}),
        });
      }
      docBuf = [];
      pendingAnnotations = [];
    } else if (kind === "enum") {
      if (/^[A-Za-z_][A-Za-z0-9_]*/.test(trimmed) && !trimmed.startsWith("}")) {
        let sigText = trimmed;
        if (trimmed.includes("{") && !trimmed.includes("}")) {
          const endIdx = collectBlockEnd(lines, i);
          sigText = lines.slice(i, endIdx + 1).map((l) => l.trim()).join(" ");
          i = endIdx;
        }
        sigText = sigText.replace(/[,;]\s*$/, "").trim();
        const nm = /^([A-Za-z_][A-Za-z0-9_]*)/.exec(sigText);
        members.push({
          name: nm ? nm[1] : sigText,
          signature: sigText,
          docs: formatDocComment(docBuf),
          line: i + 1,
          ...(deprecated ? { deprecated } : {}),
        });
      }
      docBuf = [];
      pendingAnnotations = [];
    } else if (kind === "interface") {
      if (/^(?:unsafe\s+|async\s+|const\s+|gen\s+)*fn\s+/.test(trimmed) || /^type\s+/.test(trimmed)) {
        const sigRes = collectUntilBraceOrSemi(lines, i);
        const sig = cleanSignatureHeader(sigRes.text);
        const nm = /(?:fn|type)\s+([A-Za-z_][A-Za-z0-9_]*)/.exec(sig);
        members.push({
          name: nm ? nm[1] : "member",
          signature: sig,
          docs: formatDocComment(docBuf),
          line: i + 1,
          ...(deprecated ? { deprecated } : {}),
        });
        if (sigRes.terminatedBy === "{") {
          i = collectBlockEnd(lines, sigRes.endIdx);
        } else {
          i = sigRes.endIdx;
        }
      }
      docBuf = [];
      pendingAnnotations = [];
    }
  }
  return members;
}

function extractFnPath(lineAfterFn) {
  let depthAngle = 0;
  let i = 0;
  while (i < lineAfterFn.length) {
    const ch = lineAfterFn[i];
    if (ch === "<") depthAngle++;
    else if (ch === ">") depthAngle = Math.max(0, depthAngle - 1);
    else if (ch === "(" && depthAngle === 0) break;
    i++;
  }
  return lineAfterFn.slice(0, i).trim();
}

function splitMethodPath(rawName) {
  // Handles e.g. `ArrayList.new`, `ArrayList<T: ops::Clone>.clone`, `Vec3.Mul<f32>.mul`, `TarReader.extract_to_with<ref P: PathLike>`
  const parts = [];
  let cur = "";
  let depthAngle = 0;
  for (const ch of rawName) {
    if (ch === "<") depthAngle++;
    else if (ch === ">") depthAngle = Math.max(0, depthAngle - 1);
    if (ch === "." && depthAngle === 0) {
      parts.push(cur.trim());
      cur = "";
    } else {
      cur += ch;
    }
  }
  if (cur.trim()) parts.push(cur.trim());
  if (parts.length === 1) {
    return { owner: null, interfaceName: undefined, name: parts[0].replace(/<.*$/, "").trim() };
  }
  if (parts.length === 2) {
    return {
      owner: parts[0].replace(/<.*$/, "").trim(),
      interfaceName: undefined,
      name: parts[1].replace(/<.*$/, "").trim(),
    };
  }
  return {
    owner: parts[0].replace(/<.*$/, "").trim(),
    interfaceName: parts.slice(1, -1).join(".").trim(),
    name: parts[parts.length - 1].replace(/<.*$/, "").trim(),
  };
}

function parseAgniFile(filePath) {
  const relPath = path.relative(stdlibDir, filePath).replace(/\\/g, "/");
  const raw = fs.readFileSync(filePath, "utf8");
  const lines = raw.split(/\r?\n/);

  let modulePath = "std::" + relPath.replace(/^std\//, "").replace(/\.agni$/, "").replace(/\//g, "::");
  let moduleDocs = "";

  const structs = [];
  const enums = [];
  const interfaces = [];
  const functions = [];
  const constants = [];
  const types = [];
  const reexports = [];
  const methodsList = [];
  const standaloneImpls = [];

  let docBuf = [];
  let pendingAnnotations = [];

  for (let i = 0; i < lines.length; i++) {
    const line = lines[i];
    const trimmed = line.trim();

    if (!trimmed) {
      docBuf = [];
      pendingAnnotations = [];
      continue;
    }
    if (trimmed.startsWith("///")) {
      docBuf.push(line);
      continue;
    }
    if (trimmed.startsWith("//")) {
      continue;
    }
    if (trimmed.startsWith("@")) {
      pendingAnnotations.push(trimmed);
      continue;
    }

    const modMatch = /^module\s+([^;]+);/.exec(trimmed);
    if (modMatch) {
      modulePath = modMatch[1].trim();
      moduleDocs = formatDocComment(docBuf);
      docBuf = [];
      pendingAnnotations = [];
      continue;
    }

    const reexportMatch = /^pub\s+import\s+([A-Za-z0-9_:]+)(?:\s+as\s+([A-Za-z0-9_]+))?;/.exec(trimmed);
    if (reexportMatch) {
      const fullPath = reexportMatch[1];
      const parts = fullPath.split("::");
      const name = reexportMatch[2] || parts[parts.length - 1];
      const targetModule = parts.slice(0, -1).join("::");
      const targetSlug = targetModule.replace(/^std::/, "").replace(/::/g, "/");
      reexports.push({ name, targetModule, targetSlug, fullPath, line: i + 1 });
      docBuf = [];
      pendingAnnotations = [];
      continue;
    }

    const standaloneImpl = /^([A-Za-z_][A-Za-z0-9_]*)(?:<[^>]*>)?\s+impl\s+(.+?);/.exec(trimmed);
    if (standaloneImpl && !trimmed.startsWith("pub ")) {
      standaloneImpls.push({
        owner: standaloneImpl[1],
        ifaces: standaloneImpl[2].split(",").map((s) => s.trim()).filter(Boolean),
      });
      docBuf = [];
      pendingAnnotations = [];
      continue;
    }

    if (trimmed.startsWith("pub ")) {
      const startLine = i + 1;
      const targetAnnot = pendingAnnotations.find((a) => a.startsWith("@target::"));
      const targetLabel = targetAnnot ? targetAnnot.replace(/^@target::/, "") : undefined;
      const deprecated = parseDeprecatedAnnotation(pendingAnnotations);
      const docs = formatDocComment(docBuf);
      docBuf = [];
      pendingAnnotations = [];

      // Struct / union / opaque
      const structMatch = /^pub\s+(?:(?:linear|ref|reflect|c)\s+)*(?:struct|union|opaque)\s+([A-Za-z_][A-Za-z0-9_]*)/.exec(trimmed);
      if (structMatch) {
        const name = structMatch[1];
        const isOpaque = /\bopaque\b/.test(trimmed);
        const headerRes = collectUntilBraceOrSemi(lines, i);
        const sig = cleanSignatureHeader(headerRes.text);
        const impls = extractImplList(sig);
        let fields = [];
        if (!isOpaque && headerRes.terminatedBy === "{") {
          const closeIdx = collectBlockEnd(lines, headerRes.endIdx);
          fields = parseStructOrEnumMembers(lines, headerRes.endIdx, closeIdx, "struct");
          i = closeIdx;
        } else {
          i = headerRes.endIdx;
        }
        structs.push({
          id: `struct.${name}`,
          kind: "struct",
          name,
          signature: sig,
          docs,
          line: startLine,
          badges: extractBadges(sig, targetLabel, deprecated),
          target: targetLabel,
          ...(deprecated ? { deprecated } : {}),
          impls,
          fields,
          methods: [],
        });
        continue;
      }

      // Enum
      const enumMatch = /^pub\s+(?:(?:linear|ref|c)\s+)*enum\s+([A-Za-z_][A-Za-z0-9_]*)/.exec(trimmed);
      if (enumMatch) {
        const name = enumMatch[1];
        const headerRes = collectUntilBraceOrSemi(lines, i);
        const sig = cleanSignatureHeader(headerRes.text);
        const impls = extractImplList(sig);
        let variants = [];
        if (headerRes.terminatedBy === "{") {
          const closeIdx = collectBlockEnd(lines, headerRes.endIdx);
          variants = parseStructOrEnumMembers(lines, headerRes.endIdx, closeIdx, "enum");
          i = closeIdx;
        } else {
          i = headerRes.endIdx;
        }
        enums.push({
          id: `enum.${name}`,
          kind: "enum",
          name,
          signature: sig,
          docs,
          line: startLine,
          badges: extractBadges(sig, targetLabel, deprecated),
          target: targetLabel,
          ...(deprecated ? { deprecated } : {}),
          impls,
          variants,
          methods: [],
        });
        continue;
      }

      // Interface
      const ifaceMatch = /^pub\s+(?:unsafe\s+)?interface\s+([A-Za-z_][A-Za-z0-9_]*)/.exec(trimmed);
      if (ifaceMatch) {
        const name = ifaceMatch[1];
        const headerRes = collectUntilBraceOrSemi(lines, i);
        const sig = cleanSignatureHeader(headerRes.text);
        let members = [];
        if (headerRes.terminatedBy === "{") {
          const closeIdx = collectBlockEnd(lines, headerRes.endIdx);
          members = parseStructOrEnumMembers(lines, headerRes.endIdx, closeIdx, "interface");
          i = closeIdx;
        } else {
          i = headerRes.endIdx;
        }
        interfaces.push({
          id: `interface.${name}`,
          kind: "interface",
          name,
          signature: sig,
          docs,
          line: startLine,
          badges: extractBadges(sig, targetLabel, deprecated),
          target: targetLabel,
          ...(deprecated ? { deprecated } : {}),
          methods: members.map((m) => ({
            name: m.name,
            owner: name,
            signature: m.signature,
            docs: m.docs,
            line: m.line,
            badges: extractBadges(m.signature, undefined, m.deprecated),
            ...(m.deprecated ? { deprecated: m.deprecated } : {}),
          })),
        });
        continue;
      }

      // Function (free or dotted method)
      const fnPrefix = /^pub\s+(?:(?:async|const|unsafe|gen|extern\s+"[^"]*"|extern\s+C)\s+)*fn\s+(.+)$/.exec(trimmed);
      if (fnPrefix) {
        const headerRes = collectUntilBraceOrSemi(lines, i);
        const sig = cleanSignatureHeader(headerRes.text);
        if (headerRes.terminatedBy === "{") {
          i = collectBlockEnd(lines, headerRes.endIdx);
        } else {
          i = headerRes.endIdx;
        }
        const sigAfterFn = /\bfn\s+(.+)$/.exec(sig);
        const rawFnPath = extractFnPath(sigAfterFn ? sigAfterFn[1] : fnPrefix[1]);
        const split = splitMethodPath(rawFnPath);
        const badges = extractBadges(sig, targetLabel, deprecated);
        if (split.owner) {
          methodsList.push({
            name: split.name,
            owner: split.owner,
            interfaceName: split.interfaceName,
            signature: sig,
            docs,
            line: startLine,
            badges,
            target: targetLabel,
            ...(deprecated ? { deprecated } : {}),
          });
        } else {
          functions.push({
            id: `fn.${split.name}`,
            kind: "fn",
            name: split.name,
            signature: sig,
            docs,
            line: startLine,
            badges,
            target: targetLabel,
            ...(deprecated ? { deprecated } : {}),
          });
        }
        continue;
      }

      // Constant / Static
      const constMatch = /^pub\s+(?:const|static)\s+([A-Za-z_][A-Za-z0-9_]*)/.exec(trimmed);
      if (constMatch) {
        const name = constMatch[1];
        const headerRes = collectUntilBraceOrSemi(lines, i);
        const sig = cleanSignatureHeader(headerRes.text);
        i = headerRes.endIdx;
        constants.push({
          id: `const.${name}`,
          kind: "const",
          name,
          signature: sig,
          docs,
          line: startLine,
          badges: extractBadges(sig, targetLabel, deprecated),
          target: targetLabel,
          ...(deprecated ? { deprecated } : {}),
        });
        continue;
      }

      // Type alias or distinct type
      const typeMatch = /^pub\s+(?:type|distinct)\s+([A-Za-z_][A-Za-z0-9_]*)/.exec(trimmed);
      if (typeMatch) {
        const name = typeMatch[1];
        const headerRes = collectUntilBraceOrSemi(lines, i);
        const sig = cleanSignatureHeader(headerRes.text);
        i = headerRes.endIdx;
        types.push({
          id: `type.${name}`,
          kind: "type",
          name,
          signature: sig,
          docs,
          line: startLine,
          badges: extractBadges(sig, targetLabel, deprecated),
          target: targetLabel,
          ...(deprecated ? { deprecated } : {}),
          methods: [],
        });
        continue;
      }
    }

    // Skip non-pub top-level blocks cleanly so inner lines aren't parsed as top-level
    docBuf = [];
    pendingAnnotations = [];
    if (trimmed.includes("{")) {
      i = collectBlockEnd(lines, i);
    }
  }

  // Attach standalone impls and methods to matching owners in this module
  const ownerMap = new Map();
  for (const s of structs) ownerMap.set(s.name, s);
  for (const e of enums) ownerMap.set(e.name, e);
  for (const iface of interfaces) ownerMap.set(iface.name, iface);
  for (const t of types) ownerMap.set(t.name, t);

  for (const imp of standaloneImpls) {
    const owner = ownerMap.get(imp.owner);
    if (owner && owner.impls) {
      for (const iface of imp.ifaces) {
        if (!owner.impls.includes(iface)) owner.impls.push(iface);
      }
    }
  }

  const orphanMap = new Map();
  for (const m of methodsList) {
    const owner = ownerMap.get(m.owner);
    if (owner) {
      owner.methods = owner.methods || [];
      owner.methods.push(m);
    } else {
      if (!orphanMap.has(m.owner)) orphanMap.set(m.owner, []);
      orphanMap.get(m.owner).push(m);
    }
  }

  const extensionGroups = [...orphanMap.entries()].map(([owner, methods]) => ({
    owner,
    methods,
  }));

  const slug = modulePath.replace(/^std::/, "").replace(/::/g, "/");
  const fileKey = modulePath.replace(/::/g, "__");
  const summary = summarizeDocs(moduleDocs) || `Standard library module ${modulePath}`;

  return {
    fileKey,
    modulePath,
    slug,
    relPath,
    summary,
    docs: moduleDocs,
    lineCount: lines.length,
    structs,
    enums,
    interfaces,
    functions,
    constants,
    types,
    reexports,
    extensionGroups,
  };
}

const files = walkAgniFiles(stdlibDir).sort();
const modules = files.map(parseAgniFile).sort((a, b) => a.modulePath.localeCompare(b.modulePath));

// Deduplicate any overloaded fn/item ids within a single module
for (const mod of modules) {
  const seenIds = new Map();
  const dedupe = (items) => {
    for (const item of items) {
      const count = seenIds.get(item.id) || 0;
      seenIds.set(item.id, count + 1);
      if (count > 0) item.id = `${item.id}-${count + 1}`;
    }
  };
  dedupe(mod.structs);
  dedupe(mod.enums);
  dedupe(mod.interfaces);
  dedupe(mod.functions);
  dedupe(mod.constants);
  dedupe(mod.types);
}

const stdManifest = [];
const stdSymbols = [];

for (const mod of modules) {
  const methodCount =
    mod.structs.reduce((n, s) => n + (s.methods?.length || 0), 0) +
    mod.enums.reduce((n, e) => n + (e.methods?.length || 0), 0) +
    mod.types.reduce((n, t) => n + (t.methods?.length || 0), 0) +
    mod.extensionGroups.reduce((n, g) => n + g.methods.length, 0);

  stdManifest.push({
    fileKey: mod.fileKey,
    modulePath: mod.modulePath,
    slug: mod.slug,
    relPath: mod.relPath,
    summary: mod.summary,
    counts: {
      structs: mod.structs.length,
      enums: mod.enums.length,
      interfaces: mod.interfaces.length,
      functions: mod.functions.length,
      constants: mod.constants.length,
      types: mod.types.length,
      methods: methodCount,
      reexports: mod.reexports.length,
    },
  });

  const pushSym = (name, kind, itemId, signature, docs) => {
    const shortSig = signature.length > 160 ? signature.slice(0, 157) + "..." : signature;
    const sum = summarizeDocs(docs);
    stdSymbols.push({
      name,
      kind,
      modulePath: mod.modulePath,
      slug: mod.slug,
      itemId,
      signature: shortSig,
      summary: sum.length > 120 ? sum.slice(0, 117) + "..." : sum,
    });
  };

  for (const s of mod.structs) {
    pushSym(s.name, "struct", s.id, s.signature, s.docs);
    for (const m of s.methods || []) {
      pushSym(`${s.name}.${m.name}`, "method", `${s.id}.${m.name}`, m.signature, m.docs);
    }
  }
  for (const e of mod.enums) {
    pushSym(e.name, "enum", e.id, e.signature, e.docs);
    for (const m of e.methods || []) {
      pushSym(`${e.name}.${m.name}`, "method", `${e.id}.${m.name}`, m.signature, m.docs);
    }
  }
  for (const iface of mod.interfaces) {
    pushSym(iface.name, "interface", iface.id, iface.signature, iface.docs);
    for (const m of iface.methods || []) {
      pushSym(`${iface.name}.${m.name}`, "method", `${iface.id}.${m.name}`, m.signature, m.docs);
    }
  }
  for (const fn of mod.functions) {
    pushSym(fn.name, "fn", fn.id, fn.signature, fn.docs);
  }
  for (const c of mod.constants) {
    pushSym(c.name, "const", c.id, c.signature, c.docs);
  }
  for (const t of mod.types) {
    pushSym(t.name, "type", t.id, t.signature, t.docs);
    for (const m of t.methods || []) {
      pushSym(`${t.name}.${m.name}`, "method", `${t.id}.${m.name}`, m.signature, m.docs);
    }
  }
  for (const grp of mod.extensionGroups) {
    for (const m of grp.methods) {
      pushSym(`${grp.owner}.${m.name}`, "method", `ext.${grp.owner}.${m.name}`, m.signature, m.docs);
    }
  }

  fs.writeFileSync(
    path.join(stdOutDir, `${mod.fileKey}.json`),
    JSON.stringify(mod),
    "utf8",
  );
}

const manifestTs = `// Auto-generated by scripts/gen-std-docs.mjs — do not edit manually.
export type StdItemKind = "struct" | "enum" | "interface" | "fn" | "const" | "type";

export interface StdDeprecatedInfo {
  since?: string;
  note?: string;
}

export interface StdFieldOrVariant {
  name: string;
  signature: string;
  docs: string;
  line: number;
  deprecated?: StdDeprecatedInfo;
}

export interface StdMethod {
  name: string;
  owner: string;
  interfaceName?: string;
  signature: string;
  docs: string;
  line: number;
  badges: string[];
  target?: string;
  deprecated?: StdDeprecatedInfo;
}

export interface StdItem {
  id: string;
  kind: StdItemKind;
  name: string;
  signature: string;
  docs: string;
  line: number;
  badges: string[];
  target?: string;
  deprecated?: StdDeprecatedInfo;
  impls?: string[];
  fields?: StdFieldOrVariant[];
  variants?: StdFieldOrVariant[];
  methods?: StdMethod[];
}

export interface StdReexport {
  name: string;
  targetModule: string;
  targetSlug: string;
  fullPath: string;
  line: number;
}

export interface StdExtensionGroup {
  owner: string;
  methods: StdMethod[];
}

export interface StdModuleDoc {
  fileKey: string;
  modulePath: string;
  slug: string;
  relPath: string;
  summary: string;
  docs: string;
  lineCount: number;
  structs: StdItem[];
  enums: StdItem[];
  interfaces: StdItem[];
  functions: StdItem[];
  constants: StdItem[];
  types: StdItem[];
  reexports: StdReexport[];
  extensionGroups: StdExtensionGroup[];
}

export interface StdModuleMeta {
  fileKey: string;
  modulePath: string;
  slug: string;
  relPath: string;
  summary: string;
  counts: {
    structs: number;
    enums: number;
    interfaces: number;
    functions: number;
    constants: number;
    types: number;
    methods: number;
    reexports: number;
  };
}

export interface StdSymbolEntry {
  name: string;
  kind: StdItemKind | "method";
  modulePath: string;
  slug: string;
  itemId: string;
  signature: string;
  summary: string;
}

export const STD_MODULES: StdModuleMeta[] = ${JSON.stringify(stdManifest, null, 2)};

const STD_LOADERS: Record<string, () => Promise<{ default: unknown }>> = {
${modules.map((m) => `  ${JSON.stringify(m.slug)}: () => import("./std/${m.fileKey}.json"),`).join("\n")}
};

export function normalizeStdSlug(raw: string): string {
  return raw
    .trim()
    .replace(/^\\/+|\\/+$/g, "")
    .replace(/^std::/, "")
    .replace(/^std\\//, "")
    .replace(/::/g, "/");
}

export async function loadStdModule(rawSlug: string): Promise<StdModuleDoc | null> {
  const slug = normalizeStdSlug(rawSlug);
  const loader = STD_LOADERS[slug];
  if (!loader) return null;
  const mod = await loader();
  return mod.default as StdModuleDoc;
}

let cachedSymbols: StdSymbolEntry[] | null = null;
let symbolsPromise: Promise<StdSymbolEntry[]> | null = null;

export async function loadStdSymbols(): Promise<StdSymbolEntry[]> {
  if (cachedSymbols) return cachedSymbols;
  if (!symbolsPromise) {
    symbolsPromise = import("./std-search.json").then((mod) => {
      cachedSymbols = mod.default as StdSymbolEntry[];
      return cachedSymbols;
    });
  }
  return symbolsPromise;
}
`;

fs.writeFileSync(path.join(outDir, "std-search.json"), JSON.stringify(stdSymbols), "utf8");
fs.writeFileSync(path.join(outDir, "std-manifest.ts"), manifestTs, "utf8");
console.log(`Generated ${modules.length} stdlib modules and ${stdSymbols.length} symbols into ${stdOutDir}`);
