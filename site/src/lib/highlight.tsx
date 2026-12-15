import type { ReactNode } from "react";

type TokenKind =
  | "plain"
  | "comment"
  | "string"
  | "number"
  | "keyword"
  | "type"
  | "annotation"
  | "function"
  | "key"
  | "section"
  | "operator";

const TOKEN_CLASSES: Record<TokenKind, string> = {
  plain: "text-[#F5F5F5]",
  comment: "text-[#737373] italic",
  string: "text-[#FDE047]",
  number: "text-[#FDBA74]",
  keyword: "text-[#F87171] font-medium",
  type: "text-[#FB923C]",
  annotation: "text-[#FACC15]",
  function: "text-[#FED7AA]",
  key: "text-[#FB923C]",
  section: "text-[#F87171] font-semibold",
  operator: "text-[#A3A3A3]",
};

interface Token {
  kind: TokenKind;
  text: string;
}

const AGNI_KEYWORDS = new Set([
  "module",
  "import",
  "export",
  "pub",
  "fn",
  "struct",
  "enum",
  "interface",
  "impl",
  "type",
  "distinct",
  "const",
  "static",
  "let",
  "var",
  "mut",
  "own",
  "ref",
  "linear",
  "reflect",
  "move",
  "new",
  "if",
  "else",
  "match",
  "while",
  "for",
  "in",
  "break",
  "continue",
  "return",
  "defer",
  "drop",
  "fails",
  "try",
  "from",
  "async",
  "await",
  "gen",
  "yield",
  "as",
  "unsafe",
  "extern",
  "export",
  "params",
  "c",
  "test",
  "where",
  "discard",
  "true",
  "false",
  "null",
  "self",
]);

const AGNI_TYPES = new Set([
  "bool",
  "char",
  "void",
  "never",
  "i8",
  "i16",
  "i32",
  "i64",
  "i128",
  "isize",
  "u8",
  "u16",
  "u32",
  "u64",
  "u128",
  "usize",
  "f32",
  "f64",
  "c_int",
  "c_uint",
  "c_long",
  "c_ulong",
  "c_char",
  "c_void",
  "Self",
  "String",
  "StringView",
  "ArrayList",
  "HashMap",
  "Option",
  "Result",
  "Duration",
  "Context",
  "Uuid",
  "Decimal",
]);

function tokenizeAgni(code: string): Token[] {
  const tokens: Token[] = [];
  let i = 0;
  const n = code.length;

  const push = (kind: TokenKind, text: string) => {
    if (!text) return;
    const prev = tokens[tokens.length - 1];
    if (prev && prev.kind === kind) {
      prev.text += text;
    } else {
      tokens.push({ kind, text });
    }
  };

  while (i < n) {
    const ch = code[i]!;
    const next = i + 1 < n ? code[i + 1] : "";

    // Line comments (// or ///)
    if (ch === "/" && next === "/") {
      const end = code.indexOf("\n", i);
      const slice = end === -1 ? code.slice(i) : code.slice(i, end);
      push("comment", slice);
      i += slice.length;
      continue;
    }

    // Block comments (/* ... */)
    if (ch === "/" && next === "*") {
      const end = code.indexOf("*/", i + 2);
      const slice = end === -1 ? code.slice(i) : code.slice(i, end + 2);
      push("comment", slice);
      i += slice.length;
      continue;
    }

    // Double-quoted strings & byte/raw prefix strings (b"...", r"...")
    if (ch === '"' || ((ch === "b" || ch === "r") && next === '"')) {
      let j = ch === '"' ? i + 1 : i + 2;
      while (j < n) {
        if (code[j] === "\\" && ch !== "r" && j + 1 < n) {
          j += 2;
          continue;
        }
        if (code[j] === '"') {
          j += 1;
          break;
        }
        j += 1;
      }
      push("string", code.slice(i, j));
      i = j;
      continue;
    }

    // Char / byte char literals ('a', b'0', '\n')
    if (ch === "'" || (ch === "b" && next === "'")) {
      let j = ch === "'" ? i + 1 : i + 2;
      while (j < n && code[j] !== "\n") {
        if (code[j] === "\\" && j + 1 < n) {
          j += 2;
          continue;
        }
        if (code[j] === "'") {
          j += 1;
          break;
        }
        j += 1;
      }
      push("string", code.slice(i, j));
      i = j;
      continue;
    }

    // Annotations (@validate::Required, @serial::Rename, @import_c)
    if (ch === "@") {
      let j = i + 1;
      while (j < n && /[A-Za-z0-9_:]/.test(code[j]!)) {
        j += 1;
      }
      push("annotation", code.slice(i, j));
      i = j;
      continue;
    }

    // Numbers (hex, bin, oct, dec, float)
    if (/[0-9]/.test(ch)) {
      let j = i + 1;
      while (j < n && /[0-9a-fA-FxXoObB_.]/.test(code[j]!)) {
        if (code[j] === "." && j + 1 < n && code[j + 1] === ".") break;
        j += 1;
      }
      push("number", code.slice(i, j));
      i = j;
      continue;
    }

    // Identifiers, keywords, types, function calls
    if (/[A-Za-z_]/.test(ch)) {
      let j = i + 1;
      while (j < n && /[A-Za-z0-9_]/.test(code[j]!)) {
        j += 1;
      }
      const word = code.slice(i, j);
      if (AGNI_KEYWORDS.has(word)) {
        push("keyword", word);
      } else if (AGNI_TYPES.has(word) || (/^[A-Z][A-Za-z0-9_]*$/.test(word) && !/^[A-Z0-9_]+$/.test(word))) {
        push("type", word);
      } else if (j < n && code[j] === "(") {
        push("function", word);
      } else {
        push("plain", word);
      }
      i = j;
      continue;
    }

    // Operators / punctuation
    if (/[+\-*/%=!&|<>?:;.,()[\]{}]/.test(ch)) {
      push("operator", ch);
      i += 1;
      continue;
    }

    push("plain", ch);
    i += 1;
  }

  return tokens;
}

function tokenizeTomlOrYaml(code: string, isToml: boolean): Token[] {
  const tokens: Token[] = [];
  const lines = code.split("\n");

  const push = (kind: TokenKind, text: string) => {
    if (!text) return;
    tokens.push({ kind, text });
  };

  for (let li = 0; li < lines.length; li++) {
    const line = lines[li]!;
    if (li > 0) push("plain", "\n");

    const trimmed = line.trimStart();
    const indentLen = line.length - trimmed.length;
    if (indentLen > 0) push("plain", line.slice(0, indentLen));

    if (trimmed.startsWith("#")) {
      push("comment", trimmed);
      continue;
    }

    // TOML [section] or [[array-of-tables]]
    if (isToml && trimmed.startsWith("[")) {
      const commentAt = trimmed.indexOf("#");
      if (commentAt !== -1) {
        push("section", trimmed.slice(0, commentAt));
        push("comment", trimmed.slice(commentAt));
      } else {
        push("section", trimmed);
      }
      continue;
    }

    // Key = value (TOML) or key: value (YAML)
    const sepRe = isToml
      ? /^([A-Za-z0-9_.-]+|"[^"]+"|'[^']+')(\s*=\s*)(.*)$/
      : /^(- )?([A-Za-z0-9_.-]+|"[^"]+"|'[^']+')(\s*:\s*)(.*)$/;
    const match = sepRe.exec(trimmed);
    let rest = trimmed;
    if (match) {
      if (isToml) {
        push("key", match[1]!);
        push("operator", match[2]!);
        rest = match[3]!;
      } else {
        if (match[1]) push("operator", match[1]);
        push("key", match[2]!);
        push("operator", match[3]!);
        rest = match[4]!;
      }
    }

    // Value tokenizer (strings, inline comments, booleans, numbers, braces/keys)
    let j = 0;
    while (j < rest.length) {
      const ch = rest[j]!;
      if (ch === "#") {
        push("comment", rest.slice(j));
        break;
      }
      if (ch === '"' || ch === "'") {
        const quote = ch;
        let k = j + 1;
        while (k < rest.length) {
          if (quote === '"' && rest[k] === "\\" && k + 1 < rest.length) {
            k += 2;
            continue;
          }
          if (rest[k] === quote) {
            k += 1;
            break;
          }
          k += 1;
        }
        push("string", rest.slice(j, k));
        j = k;
        continue;
      }
      if (/[0-9]/.test(ch)) {
        let k = j + 1;
        while (k < rest.length && /[0-9a-fA-FxXoObB_.:+-]/.test(rest[k]!)) {
          k += 1;
        }
        push("number", rest.slice(j, k));
        j = k;
        continue;
      }
      if (/[A-Za-z_]/.test(ch)) {
        let k = j + 1;
        while (k < rest.length && /[A-Za-z0-9_-]/.test(rest[k]!)) {
          k += 1;
        }
        const word = rest.slice(j, k);
        if (word === "true" || word === "false" || word === "null" || word === "~") {
          push("keyword", word);
        } else if (isToml && rest.slice(k).trimStart().startsWith("=")) {
          push("key", word);
        } else {
          push("plain", word);
        }
        j = k;
        continue;
      }
      if (/[{}[\],=:]/.test(ch)) {
        push("operator", ch);
        j += 1;
        continue;
      }
      push("plain", ch);
      j += 1;
    }
  }

  return tokens;
}

function tokenizeJson(code: string): Token[] {
  const tokens: Token[] = [];
  let i = 0;
  const n = code.length;
  while (i < n) {
    const ch = code[i]!;
    if (ch === '"') {
      let j = i + 1;
      while (j < n) {
        if (code[j] === "\\" && j + 1 < n) {
          j += 2;
          continue;
        }
        if (code[j] === '"') {
          j += 1;
          break;
        }
        j += 1;
      }
      const str = code.slice(i, j);
      const after = code.slice(j).trimStart();
      tokens.push({ kind: after.startsWith(":") ? "key" : "string", text: str });
      i = j;
      continue;
    }
    if (/[0-9-]/.test(ch) && (ch !== "-" || (i + 1 < n && /[0-9]/.test(code[i + 1]!)))) {
      let j = i + 1;
      while (j < n && /[0-9eE.+-]/.test(code[j]!)) j += 1;
      tokens.push({ kind: "number", text: code.slice(i, j) });
      i = j;
      continue;
    }
    if (/[a-z]/.test(ch)) {
      let j = i + 1;
      while (j < n && /[a-z]/.test(code[j]!)) j += 1;
      const w = code.slice(i, j);
      tokens.push({ kind: w === "true" || w === "false" || w === "null" ? "keyword" : "plain", text: w });
      i = j;
      continue;
    }
    if (/[{}[\],:]/.test(ch)) {
      tokens.push({ kind: "operator", text: ch });
      i += 1;
      continue;
    }
    tokens.push({ kind: "plain", text: ch });
    i += 1;
  }
  return tokens;
}

function tokenizeShell(code: string): Token[] {
  const tokens: Token[] = [];
  const lines = code.split("\n");
  for (let li = 0; li < lines.length; li++) {
    if (li > 0) tokens.push({ kind: "plain", text: "\n" });
    const line = lines[li]!;
    const trimmed = line.trimStart();
    if (trimmed.startsWith("#")) {
      tokens.push({ kind: "comment", text: line });
      continue;
    }
    let i = 0;
    let firstWord = true;
    while (i < line.length) {
      const ch = line[i]!;
      if (ch === '"' || ch === "'") {
        let j = i + 1;
        while (j < line.length) {
          if (ch === '"' && line[j] === "\\" && j + 1 < line.length) {
            j += 2;
            continue;
          }
          if (line[j] === ch) {
            j += 1;
            break;
          }
          j += 1;
        }
        tokens.push({ kind: "string", text: line.slice(i, j) });
        i = j;
        firstWord = false;
        continue;
      }
      if (ch === "$" && i + 1 < line.length && /[A-Za-z0-9_{:]/.test(line[i + 1]!)) {
        let j = i + 1;
        while (j < line.length && /[A-Za-z0-9_{}:]/.test(line[j]!)) j += 1;
        tokens.push({ kind: "type", text: line.slice(i, j) });
        i = j;
        firstWord = false;
        continue;
      }
      if (ch === "-" && (i === 0 || /\s/.test(line[i - 1]!))) {
        let j = i + 1;
        while (j < line.length && /[A-Za-z0-9_-]/.test(line[j]!)) j += 1;
        tokens.push({ kind: "annotation", text: line.slice(i, j) });
        i = j;
        continue;
      }
      if (firstWord && /[A-Za-z0-9_.-]/.test(ch)) {
        let j = i + 1;
        while (j < line.length && /[A-Za-z0-9_.-]/.test(line[j]!)) j += 1;
        tokens.push({ kind: "keyword", text: line.slice(i, j) });
        i = j;
        firstWord = false;
        continue;
      }
      tokens.push({ kind: "plain", text: ch });
      i += 1;
    }
  }
  return tokens;
}

export function highlightCode(code: string, rawLanguage: string): ReactNode {
  const lang = rawLanguage.trim().toLowerCase();
  let tokens: Token[] | null = null;

  if (lang === "agni" || lang === "cx" || lang === "crux" || lang === "rust" || lang === "rs") {
    tokens = tokenizeAgni(code);
  } else if (lang === "toml" || lang === "ini") {
    tokens = tokenizeTomlOrYaml(code, true);
  } else if (lang === "yaml" || lang === "yml") {
    tokens = tokenizeTomlOrYaml(code, false);
  } else if (lang === "json" || lang === "jsonc") {
    tokens = tokenizeJson(code);
  } else if (lang === "bash" || lang === "sh" || lang === "shell" || lang === "zsh" || lang === "pwsh" || lang === "powershell" || lang === "text" && code.trimStart().startsWith("agni ")) {
    tokens = tokenizeShell(code);
  }

  if (!tokens) {
    return code;
  }

  return tokens.map((tok, idx) =>
    tok.kind === "plain" ? (
      tok.text
    ) : (
      <span key={idx} className={TOKEN_CLASSES[tok.kind]}>
        {tok.text}
      </span>
    ),
  );
}
