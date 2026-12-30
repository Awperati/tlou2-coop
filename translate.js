#!/usr/bin/env node
/*
 * translate.js - translate the TLOU2 Co-op repository for multilingual contributors.
 *
 * Writes translated copies of the docs, text, code comments and config comments
 * under translations/<lang>/ (same relative layout as the repository), so the
 * originals are never changed. Code and docs are rebuilt from the same source
 * text with only the translatable pieces replaced; placeholders protect Markdown
 * syntax, URLs, code spans, line/newline prefixes and format specifiers so a
 * translation cannot break the structure.
 *
 * Usage: node translate.js --lang es
 * Help:  node translate.js --help
 * Tests: node translate.js --self-test   (offline, no API key needed)
 *
 * No dependencies beyond Node.js 20+ (uses global fetch). Providers:
 *   openai          OPENAI_API_KEY, optional OPENAI_BASE_URL / OPENAI_MODEL
 *   deepl           DEEPL_API_KEY, optional DEEPL_API_URL
 *   libretranslate  LIBRETRANSLATE_URL (default https://libretranslate.com),
 *                   optional LIBRETRANSLATE_API_KEY
 *   echo            offline test provider: appends " [<lang>]" to each segment
 */

'use strict';

const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');
const { execFileSync } = require('node:child_process');

const VERSION = '1.0.0';
const ROOT = __dirname;
const SELF = 'translate.js';
const DEFAULT_CACHE = '.translate-cache.json';
const DEFAULT_MAX_BYTES = 400000;
const DEFAULT_CHUNK_CHARS = 4000;
const DEFAULT_TIMEOUT_MS = 120000;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

class UserError extends Error {}
class BatchError extends Error {}

const hasLetters = (s) => /\p{L}/u.test(s);

function sha256(s) {
  return crypto.createHash('sha256').update(s).digest('hex');
}

function detectEol(src) {
  const crlf = (src.match(/\r\n/g) || []).length;
  const lf = (src.match(/\n/g) || []).length - crlf;
  return crlf > lf ? '\r\n' : '\n';
}

/** Lines with content (no EOL) and source offsets; end excludes the EOL. */
function splitLines(src) {
  const lines = [];
  let start = 0;
  while (start < src.length) {
    const nl = src.indexOf('\n', start);
    if (nl === -1) {
      lines.push({ content: src.slice(start), start, end: src.length });
      break;
    }
    let end = nl;
    if (end > start && src[end - 1] === '\r') end--;
    lines.push({ content: src.slice(start, end), start, end });
    start = nl + 1;
  }
  if (src.length === 0) lines.push({ content: '', start: 0, end: 0 });
  return lines;
}

function makeProtector(store) {
  return (value) => {
    store.push(value);
    return '⟦' + (store.length - 1) + '⟧';
  };
}

function placeholderCounts(s) {
  const counts = new Map();
  if (typeof s !== 'string') return counts;
  for (const m of s.matchAll(/⟦(\d+)⟧/g)) {
    const n = Number(m[1]);
    counts.set(n, (counts.get(n) || 0) + 1);
  }
  return counts;
}

/** Placeholder tokens at the very start / end, ignoring surrounding whitespace. */
function boundaryTokens(s) {
  const lead = [];
  const trail = [];
  let i = 0;
  for (;;) {
    while (i < s.length && /\s/.test(s[i])) i++;
    const m = s.slice(i).match(/^⟦(\d+)⟧/);
    if (!m) break;
    lead.push(Number(m[1]));
    i += m[0].length;
  }
  let j = s.length;
  for (;;) {
    while (j > 0 && /\s/.test(s[j - 1])) j--;
    const m = s.slice(0, j).match(/⟦(\d+)⟧$/);
    if (!m) break;
    trail.unshift(Number(m[1]));
    j -= m[0].length;
  }
  return { lead, trail };
}

function sameNumbers(a, b) {
  return a.length === b.length && a.every((v, i) => v === b[i]);
}

/**
 * True when the translation has exactly the same placeholders as the source
 * and keeps leading/trailing placeholders at the edges (so a Markdown heading
 * marker or a table's closing pipe cannot drift into the middle of a line).
 */
function placeholdersMatch(masked, translated) {
  if (typeof translated !== 'string') return false;
  const a = placeholderCounts(masked);
  const b = placeholderCounts(translated);
  if (a.size !== b.size) return false;
  for (const [k, v] of a) if (b.get(k) !== v) return false;
  const ma = boundaryTokens(masked);
  const mb = boundaryTokens(translated);
  if (!sameNumbers(ma.lead, mb.lead) || !sameNumbers(ma.trail, mb.trail)) return false;
  return true;
}

function restorePlaceholders(text, store) {
  return text.replace(/⟦(\d+)⟧/g, (m, n) => {
    const i = Number(n);
    return i < store.length ? store[i] : m;
  });
}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// ---------------------------------------------------------------------------
// Language names (used in the LLM prompt; the provider gets the raw code)
// ---------------------------------------------------------------------------

const LANGUAGE_NAMES = {
  en: 'English', es: 'Spanish', 'es-419': 'Latin American Spanish', pt: 'Portuguese',
  'pt-BR': 'Brazilian Portuguese', 'pt-PT': 'European Portuguese', fr: 'French',
  de: 'German', it: 'Italian', nl: 'Dutch', pl: 'Polish', ru: 'Russian',
  uk: 'Ukrainian', tr: 'Turkish', ar: 'Arabic', he: 'Hebrew', hi: 'Hindi',
  id: 'Indonesian', vi: 'Vietnamese', th: 'Thai', ja: 'Japanese', ko: 'Korean',
  zh: 'Simplified Chinese', 'zh-Hans': 'Simplified Chinese',
  'zh-Hant': 'Traditional Chinese', 'zh-CN': 'Simplified Chinese',
  'zh-TW': 'Traditional Chinese', sv: 'Swedish', da: 'Danish', nb: 'Norwegian',
  fi: 'Finnish', cs: 'Czech', el: 'Greek', hu: 'Hungarian', ro: 'Romanian',
  sk: 'Slovak', bg: 'Bulgarian', hr: 'Croatian', sr: 'Serbian', lt: 'Lithuanian',
  lv: 'Latvian', et: 'Estonian', ms: 'Malay', tl: 'Filipino', ca: 'Catalan',
};

function languageName(code) {
  return LANGUAGE_NAMES[code] || LANGUAGE_NAMES[String(code).toLowerCase()] || code;
}

const COMMON_LANGUAGES = [
  ['ar', 'Arabic'], ['cs', 'Czech'], ['de', 'German'], ['es', 'Spanish'],
  ['es-419', 'Latin American Spanish'], ['fi', 'Finnish'], ['fr', 'French'],
  ['hi', 'Hindi'], ['id', 'Indonesian'], ['it', 'Italian'], ['ja', 'Japanese'],
  ['ko', 'Korean'], ['nl', 'Dutch'], ['pl', 'Polish'], ['pt-BR', 'Brazilian Portuguese'],
  ['pt-PT', 'European Portuguese'], ['ru', 'Russian'], ['sv', 'Swedish'],
  ['th', 'Thai'], ['tr', 'Turkish'], ['uk', 'Ukrainian'], ['vi', 'Vietnamese'],
  ['zh-Hans', 'Simplified Chinese'], ['zh-Hant', 'Traditional Chinese'],
];

// ---------------------------------------------------------------------------
// File discovery and classification
// ---------------------------------------------------------------------------

const CLIKE_EXTS = new Set([
  '.c', '.h', '.cpp', '.hpp', '.cc', '.cxx', '.cs', '.rs', '.go', '.java',
  '.js', '.mjs', '.cjs', '.ts', '.tsx', '.jsx',
]);

const HASH_LANG_BY_EXT = {
  '.py': 'python', '.pyw': 'python',
  '.sh': 'shell', '.bash': 'shell', '.zsh': 'shell',
  '.ps1': 'powershell', '.psm1': 'powershell',
  '.yaml': 'yaml', '.yml': 'yaml',
  '.ini': 'ini', '.cfg': 'ini', '.conf': 'ini',
  '.toml': 'toml',
  '.cmake': 'cmake',
  '.mk': 'make',
  '.bat': 'batch', '.cmd': 'batch',
};

const HASH_GROUP = {
  python: 'code', shell: 'code', powershell: 'code', cmake: 'code', make: 'code',
  batch: 'code', yaml: 'config', ini: 'config', toml: 'config', dotenv: 'config',
  dockerfile: 'config',
};

const HASH_LABEL = {
  python: 'python', shell: 'shell', powershell: 'powershell', yaml: 'yaml',
  ini: 'ini', toml: 'toml', cmake: 'cmake', make: 'makefile', batch: 'batch',
  dotenv: 'dotenv', dockerfile: 'dockerfile',
};

const VALID_KINDS = new Set(['docs', 'text', 'code', 'config']);

/** Work out how to process a repository-relative path, or null to skip it. */
function classify(rel) {
  const base = path.posix.basename(rel);
  const ext = path.posix.extname(base).toLowerCase();

  if (base === 'CMakeLists.txt') return { kind: 'hash', lang: 'cmake', group: HASH_GROUP.cmake, label: 'cmake' };
  if (base === 'Dockerfile') return { kind: 'hash', lang: 'dockerfile', group: HASH_GROUP.dockerfile, label: 'dockerfile' };
  if (base === 'Makefile' || base === 'GNUmakefile') return { kind: 'hash', lang: 'make', group: HASH_GROUP.make, label: 'makefile' };
  if (/^\.env(?:\.|$)/.test(base) || /\.env\.example$/.test(base)) {
    return { kind: 'hash', lang: 'dotenv', group: HASH_GROUP.dotenv, label: 'dotenv' };
  }

  if (ext === '.md' || ext === '.markdown') return { kind: 'markdown', group: 'docs', label: 'markdown' };

  if (ext === '.txt') {
    // Plain .txt files are only treated as prose when they are docs by name or
    // location. Data dumps such as src/version/rules.txt must not be translated.
    const docName = /^(?:README|CHANGELOG|CHANGES|NEWS|NOTES|INSTALL|HISTORY|AUTHORS|CONTRIBUTING|SECURITY|TODO)\b/i.test(base);
    if (docName || rel.startsWith('docs/')) return { kind: 'markdown', group: 'text', label: 'txt' };
    return null;
  }

  if (CLIKE_EXTS.has(ext)) return { kind: 'clike', lang: 'clike', group: 'code', label: ext.slice(1) };

  if (HASH_LANG_BY_EXT[ext]) {
    const lang = HASH_LANG_BY_EXT[ext];
    return { kind: 'hash', lang, group: HASH_GROUP[lang], label: HASH_LABEL[lang] };
  }

  return null;
}

function listRepoFiles(root) {
  try {
    const out = execFileSync('git', ['-C', root, 'ls-files', '-z', '--cached', '--others', '--exclude-standard'], {
      encoding: 'utf8',
      stdio: ['ignore', 'pipe', 'ignore'],
      maxBuffer: 32 * 1024 * 1024,
    });
    const files = out.split('\0').filter(Boolean).map((p) => p.replace(/\\/g, '/'));
    return [...new Set(files)];
  } catch {
    return walkFiles(root);
  }
}

function walkFiles(dir, prefix = '') {
  const out = [];
  const skipDirs = new Set(['.git', 'build', 'translations', 'third_party', 'node_modules', 're', 'share']);
  let entries;
  try {
    entries = fs.readdirSync(dir, { withFileTypes: true });
  } catch {
    return out;
  }
  for (const ent of entries) {
    const rel = prefix ? prefix + '/' + ent.name : ent.name;
    if (ent.isDirectory()) {
      if (skipDirs.has(ent.name)) continue;
      out.push(...walkFiles(path.join(dir, ent.name), rel));
    } else if (ent.isFile()) {
      out.push(rel);
    }
  }
  return out;
}

function isExcludedPath(rel, cfg) {
  if (rel === SELF) return true;
  if (rel === DEFAULT_CACHE || rel.endsWith('/' + DEFAULT_CACHE)) return true;
  if (rel.startsWith('.git/') || rel.startsWith('third_party/') || rel.startsWith('translations/')) return true;
  if (rel.startsWith('build/') || rel.startsWith('node_modules/') || rel.startsWith('re/')) return true;
  if (cfg.outRel && (rel === cfg.outRel || rel.startsWith(cfg.outRel + '/'))) return true;
  if (/^(?:LICENSE|COPYING|NOTICE)(?:\.|$)/i.test(path.posix.basename(rel))) return true;
  return false;
}

function selectFiles(cfg) {
  const selected = [];
  const skipped = [];
  for (const rel of listRepoFiles(cfg.root)) {
    if (isExcludedPath(rel, cfg)) continue;
    if (cfg.onlyRegex && !cfg.onlyRegex.test(rel)) continue;
    if (cfg.excludeRegexes.some((re) => re.test(rel))) continue;
    if (cfg.pathFilters.length && !cfg.pathFilters.some((p) => rel === p || rel.startsWith(p + '/'))) continue;
    const cls = classify(rel);
    if (!cls) continue;
    if (cfg.kinds && !cfg.kinds.has(cls.group)) continue;
    let stat;
    try {
      stat = fs.statSync(path.join(cfg.root, rel));
    } catch {
      continue;
    }
    if (!stat.isFile() || stat.size === 0) continue;
    if (stat.size > cfg.maxBytes) {
      skipped.push({ rel, reason: `larger than ${cfg.maxBytes} bytes (use --max-bytes to include)` });
      continue;
    }
    selected.push({ rel, cls, size: stat.size });
  }
  selected.sort((a, b) => a.rel.localeCompare(b.rel));
  return { selected, skipped };
}

// ---------------------------------------------------------------------------
// Markdown / plain-text extraction
// ---------------------------------------------------------------------------

const MD_PREFIX_RE = /^((?: {0,3}>\s?)*[ \t]*)(#{1,6}[ \t]+|(?:[-*+]|\d{1,9}[.)])[ \t]+(?:\[[ xX]\][ \t]+)?)?/;

const isBlankLine = (s) => /^\s*$/.test(s);
const isFenceLine = (s) => /^ {0,3}(`{3,}|~{3,})/.test(s);
const isHeadingLine = (s) => /^ {0,3}#{1,6}(?:[ \t]|$)/.test(s);
const isListLine = (s) => /^[ \t]*(?:[-*+]|\d{1,9}[.)])[ \t]+/.test(s);
const isBlockquoteLine = (s) => /^ {0,3}>/.test(s);
const isHrLine = (s) => /^ {0,3}(?:(?:\*[ \t]*){3,}|(?:-[ \t]*){3,}|(?:_[ \t]*){3,})$/.test(s);
const isSetextLine = (s) => /^ {0,3}(?:=+|-+)[ \t]*$/.test(s);
const isTableSepLine = (s) => /^[ \t]*\|?[ \t]*:?-+:?[ \t]*(?:\|[ \t]*:?-+:?[ \t]*)+\|?[ \t]*$/.test(s);
const isTableRowLine = (s) => /^[ \t]*\|.*\|[ \t]*$/.test(s);
const isLinkRefLine = (s) => /^ {0,3}\[[^\]]+\]:[ \t]*\S+/.test(s);

function isMdBlockStart(s) {
  return (
    isFenceLine(s) || isHeadingLine(s) || isListLine(s) || isBlockquoteLine(s) ||
    isHrLine(s) || isSetextLine(s) || isTableSepLine(s) || isTableRowLine(s) ||
    /^ {0,3}<!--/.test(s) || isLinkRefLine(s)
  );
}

/** Mask Markdown inline syntax (and protected tokens) out of text. */
function maskInline(text, protect) {
  // A match can span a placeholder that is already in the text (for example a
  // multi-line inline code span that crosses a line prefix). Split those
  // existing placeholders out instead of storing one placeholder inside
  // another, so restoring translations always needs a single pass.
  const protectMatch = (m) => {
    const parts = m.split(/(⟦\d+⟧)/g);
    if (parts.length === 1) return protect(m);
    let out = '';
    for (const p of parts) {
      if (!p) continue;
      if (/^⟦\d+⟧$/.test(p)) out += p;
      else out += protect(p);
    }
    return out;
  };

  let out = text;
  // Inline code spans (may wrap across lines in the same block).
  out = out.replace(/(`+)([\s\S]*?)\1/g, protectMatch);
  // HTML comments.
  out = out.replace(/<!--[\s\S]*?-->/g, protectMatch);
  // Link / image destinations: keep the visible text, protect "](url)".
  out = out.replace(/\]\((?:[^()\n]|\([^()\n]*\))*\)/g, protectMatch);
  // Reference link labels, e.g. [text][ref], and footnote refs [^1].
  out = out.replace(/\]\[[^\]\n]+\]/g, protectMatch);
  out = out.replace(/\[\^[^\]\n]+\]/g, protectMatch);
  // Autolinks and HTML tags (also protects <placeholders> like <host-ip>).
  out = out.replace(/<https?:\/\/[^>\s]+>|<\/?[A-Za-z][A-Za-z0-9-]*(?:\s[^<>\n]*?)?\/?>/g, protectMatch);
  // Bare URLs.
  out = out.replace(/https?:\/\/[^\s<>)\]"'`]+/g, protectMatch);
  // HTML entities and backslash escapes.
  out = out.replace(/&(?:[A-Za-z][A-Za-z0-9]+|#\d+|#x[0-9A-Fa-f]+);/g, protectMatch);
  out = out.replace(/\\[\\`*{}\[\]()#+\-.!_>|~]/g, protectMatch);
  // Emphasis / strike markers and brackets / table pipes, one marker at a time.
  out = out.replace(/\*\*|~~|\*/g, protectMatch);
  out = out.replace(/\[|\]/g, protectMatch);
  out = out.replace(/\|/g, protectMatch);
  return out;
}

/**
 * Mask a Markdown block (one or more whole lines). Line prefixes such as
 * "# ", "- ", "> " and leading indentation become placeholders so translations
 * cannot lose them; literal placeholder characters are escaped first.
 */
function maskMarkdownBlock(contents) {
  const store = [];
  const protect = makeProtector(store);
  let joined = '';
  for (let k = 0; k < contents.length; k++) {
    const escaped = contents[k].replace(/⟦/g, () => protect('⟦'));
    const m = escaped.match(MD_PREFIX_RE);
    const prefix = m && m[0].length > 0 ? m[0] : '';
    const rest = prefix ? escaped.slice(prefix.length) : escaped;
    if (k > 0) joined += '\n';
    joined += (prefix ? protect(prefix) : '') + rest;
  }
  return { masked: maskInline(joined, protect), store };
}

function extractMarkdown(src) {
  const lines = splitLines(src);
  const edits = [];
  const n = lines.length;

  const addBlock = (first, last) => {
    const contents = [];
    for (let k = first; k <= last; k++) contents.push(lines[k].content);
    const { masked, store } = maskMarkdownBlock(contents);
    if (!hasLetters(masked)) return;
    edits.push({
      start: lines[first].start,
      end: lines[last].end,
      masked,
      store,
      type: 'markdown',
    });
  };

  let i = 0;
  while (i < n) {
    const line = lines[i].content;
    if (isBlankLine(line)) { i++; continue; }

    // YAML front matter at the very top of the file.
    if (i === 0 && /^---[ \t]*$/.test(line)) {
      let j = i + 1;
      while (j < n && !/^---[ \t]*$/.test(lines[j].content)) j++;
      if (j < n) { i = j + 1; continue; }
    }

    // Fenced code block.
    const fence = line.match(/^ {0,3}(`{3,}|~{3,})/);
    if (fence) {
      const ch = fence[1][0];
      const len = fence[1].length;
      let j = i + 1;
      while (j < n) {
        const m = lines[j].content.match(/^ {0,3}(`{3,}|~{3,})[ \t]*$/);
        if (m && m[1][0] === ch && m[1].length >= len) { j++; break; }
        j++;
      }
      i = j;
      continue;
    }

    // HTML comment block starting at line start.
    if (/^ {0,3}<!--/.test(line)) {
      const open = line.indexOf('<!--');
      if (line.indexOf('-->', open + 4) === -1) {
        let j = i + 1;
        while (j < n && !lines[j].content.includes('-->')) j++;
        i = Math.min(j + 1, n);
      } else {
        i++;
      }
      continue;
    }

    // Horizontal rule / setext underline / link reference definition / table separator.
    if (isHrLine(line) || isSetextLine(line) || isLinkRefLine(line) || isTableSepLine(line)) {
      i++;
      continue;
    }

    // Indented code block (only when it starts after a blank line or at the top;
    // indented list continuations are normal list/paragraph lines).
    if ((/^\t/.test(line) || /^ {4}/.test(line)) && (i === 0 || isBlankLine(lines[i - 1].content))) {
      let j = i + 1;
      while (j < n && (/^(?: {4}|\t)/.test(lines[j].content) || isBlankLine(lines[j].content))) j++;
      i = j;
      continue;
    }

    // Table rows are one segment each so every row keeps its own cells.
    if (isTableRowLine(line)) {
      addBlock(i, i);
      i++;
      continue;
    }

    // ATX heading: one line.
    if (isHeadingLine(line)) {
      addBlock(i, i);
      i++;
      continue;
    }

    // List item with its continuation lines (nested list items start their own segment).
    if (isListLine(line)) {
      let j = i + 1;
      while (j < n && !isBlankLine(lines[j].content) && !isMdBlockStart(lines[j].content)) j++;
      addBlock(i, j - 1);
      i = j;
      continue;
    }

    // Blockquote: consecutive lines beginning with ">".
    if (isBlockquoteLine(line)) {
      let j = i + 1;
      while (j < n && isBlockquoteLine(lines[j].content)) j++;
      addBlock(i, j - 1);
      i = j;
      continue;
    }

    // Paragraph: consecutive lines up to a blank line or the start of another block.
    let j = i + 1;
    while (j < n && !isBlankLine(lines[j].content) && !isMdBlockStart(lines[j].content)) j++;
    addBlock(i, j - 1);
    i = j;
  }

  return { edits };
}

// ---------------------------------------------------------------------------
// Code comments (C-like languages)
// ---------------------------------------------------------------------------

const C_STRING_EXTS = new Set(['.c', '.h', '.cpp', '.hpp', '.cc', '.cxx', '.cs', '.rs', '.go', '.java', '.js', '.mjs', '.cjs', '.ts', '.tsx', '.jsx']);
const STRING_LITERAL_EXTS = new Set(['.c', '.h', '.cpp', '.hpp', '.cc', '.cxx', '.cs', '.rs', '.go', '.java']);

function isDirectiveComment(text) {
  const t = text.trim();
  if (!t) return false;
  return /^(?:NOLINT\b|NOLINTNEXTLINE\b|NOLINTBEGIN\b|NOLINTEND\b|clang-format\b|clang-tidy\b|cppcheck\b|coverity\b|fallthrough\b|noqa\b|type:\s*ignore\b|pyright:|pragma\b|@ts-|eslint\b|prettier-ignore\b|shellcheck\b|fmt:|go:|-\*-.*coding:)/i.test(t);
}

function isRawStringPrefix(src, i) {
  // i points at 'R' of R"delim(...)delim".
  let j = i - 1;
  if (j >= 0 && /[0-9A-Za-z_]/.test(src[j])) {
    if (src[j] === '8' && src[j - 1] === 'u') j -= 2;
    else if (src[j] === 'L' || src[j] === 'u' || src[j] === 'U') j -= 1;
    else return false;
    if (j >= 0 && /[0-9A-Za-z_]/.test(src[j])) return false;
  }
  return true;
}

/** Heuristic: is this string literal natural-language text worth translating? */
function looksNaturalString(content) {
  if (!/\p{L}/u.test(content)) return false;
  if (!/\s/.test(content)) return false;
  if (/[\/\\=\[\]{}]/.test(content)) return false;
  if (/https?:\/\//i.test(content)) return false;
  if (/\.(?:dll|exe|md|ini|txt|json|py|sh|cpp|h|cmake|cmd|bat|ps1|log)\b/i.test(content)) return false;
  if (/^[\s'"`]*--/.test(content)) return false;
  const stripped = content
    .replace(/%[-+ #0']*\d*(?:\.\d+)?(?:hh|h|ll|l|j|z|t|L)?[diuoxXfFeEgGaAcspn%]/g, ' ')
    .replace(/\{\d*\}/g, ' ');
  const words = stripped.match(/\p{L}[\p{L}\p{N}'’-]*/gu) || [];
  if (words.length < 2) return false;
  if (!/\p{L}{2,}/u.test(stripped)) return false;
  return true;
}

function addBlockCommentEdit(edits, src, innerStart, inner) {
  // Trim trailing whitespace (including the newline before "*/") and keep it
  // outside the edit so it is restored byte for byte.
  const tail = inner.match(/\s*$/);
  const tailLen = tail ? tail[0].length : 0;
  const core = inner.slice(0, inner.length - tailLen);
  if (!core || !hasLetters(core)) return;
  if (isDirectiveComment(core)) return;

  const pieces = core.split(/(\r?\n)/);
  const store = [];
  const protect = makeProtector(store);
  let masked = '';
  let pendingEol = '';
  let lineIndex = 0;
  for (let p = 0; p < pieces.length; p++) {
    if (p % 2 === 1) { pendingEol = pieces[p]; continue; }
    const content = pieces[p];
    const m = content.match(/^[ \t]*\*?[ \t]*/);
    const prefix = m ? m[0] : '';
    const rest = content.slice(prefix.length);
    if (lineIndex === 0) {
      masked += (prefix ? protect(prefix) : '') + rest;
    } else {
      masked += protect(pendingEol + prefix) + rest;
    }
    lineIndex++;
  }
  if (!hasLetters(masked)) return;
  edits.push({
    start: innerStart,
    end: innerStart + core.length,
    masked,
    store,
    type: 'comment',
  });
}

function addStringEdit(edits, src, start, end) {
  const content = src.slice(start, end);
  if (!looksNaturalString(content)) return;
  const store = [];
  const protect = makeProtector(store);
  let masked = content.replace(/⟦/g, () => protect('⟦'));
  masked = masked.replace(/%[-+ #0']*\d*(?:\.\d+)?(?:hh|h|ll|l|j|z|t|L)?[diuoxXfFeEgGaAcspn%]/g, (m) => protect(m));
  masked = masked.replace(/\{\d*\}|\$\{[^}]*\}/g, (m) => protect(m));
  if (!hasLetters(masked)) return;
  edits.push({ start, end, masked, store, type: 'string' });
}

/**
 * Scan C-like source for //, /* *\/ comments (and, when opts.strings is set,
 * natural-language double-quoted string literals). Strings and char literals
 * are skipped so "//" inside them is never mistaken for a comment.
 */
function extractCLike(src, opts = {}) {
  const edits = [];
  const lineTokens = [];
  const n = src.length;
  let i = 0;

  while (i < n) {
    const c = src[i];

    // Line comment.
    if (c === '/' && src[i + 1] === '/') {
      const lineStart = src.lastIndexOf('\n', i - 1) + 1;
      const nl = src.indexOf('\n', i + 2);
      let lineEnd = nl === -1 ? n : nl;
      if (lineEnd > i && src[lineEnd - 1] === '\r') lineEnd--;
      const after = src.slice(i + 2, lineEnd);
      const ws = after.match(/^[ \t]*/)[0];
      const textStart = i + 2 + ws.length;
      const text = src.slice(textStart, lineEnd);
      const standalone = /^[ \t]*$/.test(src.slice(lineStart, i));
      lineTokens.push({
        lineStart, lineEnd, textStart, textEnd: lineEnd, text, standalone,
        directive: isDirectiveComment(text),
      });
      i = lineEnd;
      continue;
    }

    // Block comment.
    if (c === '/' && src[i + 1] === '*') {
      const close = src.indexOf('*/', i + 2);
      const innerEnd = close === -1 ? n : close;
      addBlockCommentEdit(edits, src, i + 2, src.slice(i + 2, innerEnd));
      i = close === -1 ? n : close + 2;
      continue;
    }

    // C++ raw string literal: R"delim(...)delim".
    if (c === 'R' && src[i + 1] === '"' && isRawStringPrefix(src, i)) {
      const paren = src.indexOf('(', i + 2);
      if (paren !== -1 && paren - (i + 2) <= 16) {
        const delim = src.slice(i + 2, paren);
        if (!/[\s\\()]/.test(delim)) {
          const closeSeq = ')' + delim + '"';
          const close = src.indexOf(closeSeq, paren + 1);
          if (close !== -1) {
            const ext = opts.ext || '';
            if (opts.strings && STRING_LITERAL_EXTS.has(ext)) addStringEdit(edits, src, paren + 1, close);
            i = close + closeSeq.length;
            continue;
          }
        }
      }
    }

    // String or character literal.
    if (c === '"' || c === "'" || c === '`') {
      const start = i;
      let j = i + 1;
      while (j < n) {
        if (src[j] === '\\') { j += 2; continue; }
        if (src[j] === c) break;
        if (src[j] === '\n' && c !== '`') break;
        j++;
      }
      if (j < n && src[j] === c) {
        if (opts.strings && c === '"') {
          const ext = opts.ext || '';
          if (STRING_LITERAL_EXTS.has(ext) || (!ext && !opts.noJsStrings)) addStringEdit(edits, src, start + 1, j);
        }
        i = j + 1;
      } else {
        i = start + 1;
      }
      continue;
    }

    i++;
  }

  // Group consecutive standalone // comment lines into one segment; each
  // following line's newline + prefix lives in a placeholder.
  for (let k = 0; k < lineTokens.length; k++) {
    const tok = lineTokens[k];
    if (tok.standalone && !tok.directive) {
      const group = [tok];
      while (k + 1 < lineTokens.length) {
        const next = lineTokens[k + 1];
        if (!next.standalone || next.directive) break;
        const gap = src.slice(group[group.length - 1].lineEnd, next.lineStart);
        if (!/^\r?\n$/.test(gap)) break;
        group.push(next);
        k++;
      }
      if (group.length === 1) {
        if (hasLetters(tok.text)) {
          edits.push({ start: tok.textStart, end: tok.textEnd, masked: tok.text, store: null, type: 'comment' });
        }
      } else {
        const store = [];
        const protect = makeProtector(store);
        let masked = group[0].text;
        for (let g = 1; g < group.length; g++) {
          const prev = group[g - 1];
          const cur = group[g];
          masked += protect(src.slice(prev.lineEnd, cur.textStart)) + cur.text;
        }
        if (hasLetters(masked)) {
          edits.push({
            start: group[0].textStart,
            end: group[group.length - 1].textEnd,
            masked,
            store,
            type: 'comment',
          });
        }
      }
    } else if (!tok.directive && hasLetters(tok.text)) {
      // Trailing comment on a code line (the prefix and newline stay outside the edit).
      edits.push({ start: tok.textStart, end: tok.textEnd, masked: tok.text, store: null, type: 'comment' });
    }
  }

  edits.sort((a, b) => a.start - b.start);
  return { edits };
}

// ---------------------------------------------------------------------------
// Hash / semicolon comments (Python, shell, INI, YAML, CMake, PowerShell, ...)
// ---------------------------------------------------------------------------

/** Find a line comment in a quoted line; returns { index, psBlock }. */
function scanHashLine(s, lang) {
  let quote = null;
  let i = 0;
  while (i < s.length) {
    const c = s[i];
    if (quote) {
      if (c === '\\' && !(lang === 'shell' && quote === "'")) { i += 2; continue; }
      if (c === quote) quote = null;
      i++;
      continue;
    }
    if (c === '"' || c === "'" || (lang === 'shell' && c === '`')) {
      quote = c;
      i++;
      continue;
    }
    if (c === '<' && s[i + 1] === '#' && lang === 'powershell') {
      return { index: i, psBlock: true };
    }
    if (c === '#') {
      if (lang === 'shell') {
        const prev = i === 0 ? '' : s[i - 1];
        if (i === 0 || /[\s;|&()]/.test(prev)) return { index: i, psBlock: false };
      } else {
        return { index: i, psBlock: false };
      }
    }
    i++;
  }
  return { index: -1, psBlock: false };
}

/** Python-aware scanner: returns the comment index and the triple-quote state. */
function scanPythonLine(s, inTriple) {
  let quote = null;
  let i = 0;
  while (i < s.length) {
    const c = s[i];
    if (inTriple) {
      if (c === '\\') { i += 2; continue; }
      if (s.startsWith(inTriple, i)) { inTriple = null; i += 3; continue; }
      i++;
      continue;
    }
    if (quote) {
      if (c === '\\') { i += 2; continue; }
      if (c === quote) quote = null;
      i++;
      continue;
    }
    if (c === '#') return { commentIndex: i, triple: null };
    if (c === '"' || c === "'") {
      const t = c.repeat(3);
      if (s.startsWith(t, i)) { inTriple = t; i += 3; continue; }
      quote = c;
      i++;
      continue;
    }
    i++;
  }
  return { commentIndex: -1, triple: inTriple };
}

const FULL_LINE_COMMENT = {
  ini: /^([ \t]*)([;#]+)([ \t]?)/,
  yaml: /^([ \t]*)(#+)([ \t]?)/,
  dockerfile: /^([ \t]*)(#+)([ \t]?)/,
  dotenv: /^([ \t]*)(#+)([ \t]?)/,
  batch: /^([ \t]*)(rem(?=[ \t]|$)|::)([ \t]?)/i,
};

function addLineCommentTokens(tokens, src, line, contentStart, markerStart, text) {
  const contentEnd = line.end;
  tokens.push({
    lineStart: line.start,
    lineEnd: line.end,
    contentStart: Math.min(contentStart, contentEnd),
    contentEnd,
    text,
    markerStart,
    // A trailing comment after code must never be grouped with the next line.
    standalone: /^[ \t]*$/.test(src.slice(line.start, markerStart)),
    directive: isDirectiveComment(text),
  });
}

function extractHashLike(src, lang) {
  const lines = splitLines(src);
  const edits = [];
  const tokens = [];

  // Full-line-only comment languages: INI, YAML, Dockerfile, dotenv, batch.
  const fullLineRe = FULL_LINE_COMMENT[lang];
  if (fullLineRe) {
    for (const line of lines) {
      const s = line.content;
      const m = s.match(fullLineRe);
      if (!m) continue;
      const markerStart = line.start + m[1].length;
      const contentStart = line.start + m[0].length;
      addLineCommentTokens(tokens, src, line, contentStart, markerStart, s.slice(m[0].length));
    }
  } else {
    let inTriple = null;
    let heredocEnd = null;
    let inPsBlock = false;

    for (let li = 0; li < lines.length; li++) {
      const line = lines[li];
      const s = line.content;

      if (heredocEnd !== null) {
        if (s.trim() === heredocEnd) heredocEnd = null;
        continue;
      }
      if (inPsBlock) {
        if (s.includes('#>')) inPsBlock = false;
        continue;
      }

      let commentIndex = -1;
      if (lang === 'python') {
        const res = scanPythonLine(s, inTriple);
        inTriple = res.triple;
        commentIndex = res.commentIndex;
      } else if (lang === 'make') {
        if (!/^\t/.test(s)) commentIndex = scanHashLine(s, lang).index;
      } else if (lang === 'powershell') {
        const res = scanHashLine(s, lang);
        if (res.psBlock) {
          if (s.indexOf('#>', res.index + 2) === -1) inPsBlock = true;
          continue;
        }
        commentIndex = res.index;
      } else {
        commentIndex = scanHashLine(s, lang).index;
      }

      // Shell here-document body: copy lines raw until the delimiter.
      if (lang === 'shell') {
        const heredoc = s.match(/(?<!<)<<(?!<)(-?)[ \t]*(['"]?)([A-Za-z_][A-Za-z0-9_]*)\2/g);
        if (heredoc && heredoc.length) {
          const last = heredoc[heredoc.length - 1].match(/([A-Za-z_][A-Za-z0-9_]*)$/);
          if (last) heredocEnd = last[1];
        }
        // Shebang line is not a translatable comment.
        if (li === 0 && s.startsWith('#!')) continue;
      }

      if (commentIndex === -1) continue;
      const afterMarker = s.slice(commentIndex + 1);
      const ws = afterMarker.match(/^[ \t]*/)[0];
      const contentStart = line.start + commentIndex + 1 + ws.length;
      const text = s.slice(commentIndex + 1 + ws.length);
      addLineCommentTokens(tokens, src, line, contentStart, line.start + commentIndex, text);
    }
  }

  // Group consecutive standalone full-line comments; newline + next prefix
  // become placeholders, like C-like comments. Trailing comments stay single.
  for (let k = 0; k < tokens.length; k++) {
    const tok = tokens[k];
    if (tok.directive) continue;
    const group = [tok];
    if (tok.standalone) {
      while (k + 1 < tokens.length) {
        const next = tokens[k + 1];
        if (!next.standalone || next.directive) break;
        const gap = src.slice(group[group.length - 1].lineEnd, next.lineStart);
        if (!/^\r?\n$/.test(gap)) break;
        group.push(next);
        k++;
      }
    }
    if (group.length === 1) {
      if (hasLetters(tok.text)) {
        edits.push({ start: tok.contentStart, end: tok.contentEnd, masked: tok.text, store: null, type: 'comment' });
      }
    } else {
      const store = [];
      const protect = makeProtector(store);
      let masked = group[0].text;
      for (let g = 1; g < group.length; g++) {
        const prev = group[g - 1];
        const cur = group[g];
        // From the end of the previous content to the start of the next content
        // covers the newline, indentation, comment marker and spacing.
        masked += protect(src.slice(prev.contentEnd, cur.contentStart)) + cur.text;
      }
      if (hasLetters(masked)) {
        edits.push({
          start: group[0].contentStart,
          end: group[group.length - 1].contentEnd,
          masked,
          store,
          type: 'comment',
        });
      }
    }
  }

  edits.sort((a, b) => a.start - b.start);
  return { edits };
}

// ---------------------------------------------------------------------------
// Providers
// ---------------------------------------------------------------------------

function parseLLMTranslations(content, expected) {
  let s = String(content == null ? '' : content).trim();
  s = s.replace(/^```(?:json)?\s*/i, '').replace(/\s*```$/, '');
  let parsed = null;
  try {
    parsed = JSON.parse(s);
  } catch {
    const start = s.indexOf('{');
    const end = s.lastIndexOf('}');
    if (start !== -1 && end > start) {
      try { parsed = JSON.parse(s.slice(start, end + 1)); } catch { parsed = null; }
    }
    if (parsed === null) {
      const aStart = s.indexOf('[');
      const aEnd = s.lastIndexOf(']');
      if (aStart !== -1 && aEnd > aStart) {
        try { parsed = JSON.parse(s.slice(aStart, aEnd + 1)); } catch { parsed = null; }
      }
    }
  }
  if (parsed && !Array.isArray(parsed) && typeof parsed === 'object') {
    if (Array.isArray(parsed.translations)) parsed = parsed.translations;
    else {
      const arr = Object.values(parsed).find(Array.isArray);
      if (arr) parsed = arr;
    }
  }
  if (!Array.isArray(parsed) || parsed.length !== expected || !parsed.every((x) => typeof x === 'string')) {
    throw new BatchError(`model returned ${Array.isArray(parsed) ? parsed.length : 'no'} translations for ${expected} segment(s)`);
  }
  return parsed;
}

function openAIInstructions(ctx, count, reminder) {
  const src = ctx.source === 'auto' ? 'the detected source language' : languageName(ctx.source);
  const tgt = languageName(ctx.target);
  return [
    'You are a professional technical translator localising the open-source project "TLOU2 Co-op" (a LAN co-op mod for The Last of Us Part II Remastered on PC) for contributors.',
    `Translate every segment from ${src} into ${tgt}.`,
    'Rules:',
    '- Translate all natural language in the segments: prose, headings, comments, documentation and UI text. Keep the meaning, tone and technical accuracy. Do not add explanations, notes, summaries or extra content.',
    '- Keep code, identifiers, file paths, commands, environment variable names, config keys, numbers, version strings and URLs unchanged unless they are ordinary prose.',
    '- Segments can contain placeholders like ⟦0⟧, ⟦1⟧. Copy every placeholder exactly as written, the same number of times. Never translate, renumber, drop, duplicate or reorder placeholders.',
    '- Keep Markdown formatting, list markers, table structure and meaningful line breaks.',
    reminder ? '- IMPORTANT: an earlier attempt at this text was malformed. Translate it carefully and keep every placeholder intact.' : null,
    `- Reply with a JSON object of the form {"translations": ["...", ...]} containing exactly ${count} string${count === 1 ? '' : 's'} in the same order as the input segments.`,
  ].filter(Boolean).join('\n');
}

async function requestJson(url, { headers = {}, body, timeoutMs }) {
  const maxRetries = 3;
  let lastErr = null;
  for (let attempt = 0; attempt <= maxRetries; attempt++) {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), timeoutMs);
    let res;
    let text;
    try {
      res = await fetch(url, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json', ...headers },
        body: JSON.stringify(body),
        signal: controller.signal,
      });
      text = await res.text();
    } catch (err) {
      clearTimeout(timer);
      const reason = err && err.name === 'AbortError' ? `timed out after ${timeoutMs} ms` : String(err && err.message ? err.message : err);
      lastErr = new Error(`Request to ${url} failed: ${reason}`);
      lastErr.retryable = true;
      if (attempt < maxRetries) { await sleep(1000 * 2 ** attempt); continue; }
      throw lastErr;
    }
    clearTimeout(timer);

    let data = null;
    try { data = text ? JSON.parse(text) : {}; } catch { data = null; }

    if (res.ok) {
      if (data === null) {
        lastErr = new Error(`Response from ${url} was not valid JSON`);
        lastErr.retryable = false;
        throw lastErr;
      }
      return data;
    }

    let msg = text || `HTTP ${res.status}`;
    if (data && typeof data === 'object') {
      const e = data.error && typeof data.error === 'object' ? data.error.message : data.error;
      msg = data.message || e || data.detail || msg;
      if (typeof msg !== 'string') msg = JSON.stringify(msg);
    }
    const err = new Error(`HTTP ${res.status} from ${url}: ${String(msg).slice(0, 600)}`);
    err.status = res.status;
    err.retryable = res.status === 429 || res.status >= 500;
    lastErr = err;
    if (attempt < maxRetries && err.retryable) {
      let delay = 1000 * 2 ** attempt;
      if (res.status === 429) {
        const ra = parseFloat(res.headers.get('retry-after'));
        if (Number.isFinite(ra) && ra > 0) delay = Math.min(ra * 1000, 30000);
      }
      await sleep(delay);
      continue;
    }
    throw err;
  }
  throw lastErr || new Error(`Request to ${url} failed`);
}

function makeOpenAI(cfg) {
  const apiKey = process.env.OPENAI_API_KEY;
  if (!apiKey) throw new UserError('OPENAI_API_KEY is not set.');
  const base = (cfg.endpoint || process.env.OPENAI_BASE_URL || 'https://api.openai.com/v1').replace(/\/+$/, '');
  const model = cfg.model || process.env.OPENAI_MODEL || 'gpt-4o-mini';
  const id = `openai:${model}`;

  async function translate(texts, ctx, options = {}) {
    const body = {
      model,
      temperature: 0,
      messages: [
        { role: 'system', content: openAIInstructions(ctx, texts.length, !!options.reminder) },
        { role: 'user', content: JSON.stringify({ segments: texts }) },
      ],
    };
    const post = (withFormat) => requestJson(`${base}/chat/completions`, {
      headers: { Authorization: `Bearer ${apiKey}` },
      body: withFormat ? { ...body, response_format: { type: 'json_object' } } : body,
      timeoutMs: cfg.timeoutMs,
    });
    let data;
    try {
      data = await post(true);
    } catch (err) {
      // Some OpenAI-compatible servers do not implement response_format.
      if (err.status === 400 && /response_format|json/i.test(err.message)) data = await post(false);
      else throw err;
    }
    const content = data && data.choices && data.choices[0] && data.choices[0].message && data.choices[0].message.content;
    if (typeof content !== 'string') throw new BatchError('OpenAI response had no message content');
    return parseLLMTranslations(content, texts.length);
  }

  return { id, name: 'openai', detail: `model ${model}, endpoint ${base}`, maxTexts: 40, translate };
}

function normalizeDeepLTarget(code) {
  const map = {
    zh: 'ZH-HANS', 'zh-hans': 'ZH-HANS', 'zh-cn': 'ZH-HANS', 'zh-sg': 'ZH-HANS',
    'zh-hant': 'ZH-HANT', 'zh-tw': 'ZH-HANT', 'zh-hk': 'ZH-HANT',
    en: 'EN-US', 'en-us': 'EN-US', 'en-gb': 'EN-GB',
    pt: 'PT-PT', 'pt-br': 'PT-BR', 'pt-pt': 'PT-PT',
    nb: 'NB', no: 'NB',
  };
  return map[String(code).toLowerCase()] || String(code).toUpperCase();
}

function normalizeDeepLSource(code) {
  const lower = String(code).toLowerCase();
  if (lower === 'zh-hans' || lower === 'zh-hant' || lower === 'zh-cn' || lower === 'zh-tw' || lower === 'zh') return 'ZH';
  return lower.split('-')[0].toUpperCase();
}

function makeDeepL(cfg) {
  const apiKey = process.env.DEEPL_API_KEY;
  if (!apiKey) throw new UserError('DEEPL_API_KEY is not set.');
  const base = (cfg.endpoint || process.env.DEEPL_API_URL || 'https://api-free.deepl.com/v2').replace(/\/+$/, '');
  const url = /\/translate$/.test(base) ? base : `${base}/translate`;
  const id = 'deepl';

  async function translate(texts, ctx) {
    const body = {
      text: texts,
      target_lang: normalizeDeepLTarget(ctx.target),
      preserve_formatting: true,
    };
    if (ctx.source && ctx.source !== 'auto') body.source_lang = normalizeDeepLSource(ctx.source);
    const data = await requestJson(url, {
      headers: { Authorization: `DeepL-Auth-Key ${apiKey}` },
      body,
      timeoutMs: cfg.timeoutMs,
    });
    if (!data || !Array.isArray(data.translations) || data.translations.length !== texts.length) {
      throw new BatchError('DeepL returned an unexpected response (translation count mismatch)');
    }
    return data.translations.map((t) => String(t && t.text != null ? t.text : ''));
  }

  return { id, name: 'deepl', detail: `endpoint ${base}`, maxTexts: 50, translate };
}

function normalizeLibre(code) {
  const lower = String(code).toLowerCase();
  if (lower === 'zh-hans' || lower === 'zh-hant' || lower === 'zh-cn' || lower === 'zh-tw') return 'zh';
  return lower.split(/[-_]/)[0];
}

function makeLibreTranslate(cfg) {
  const apiKey = process.env.LIBRETRANSLATE_API_KEY || '';
  const base = (cfg.endpoint || process.env.LIBRETRANSLATE_URL || 'https://libretranslate.com').replace(/\/+$/, '');
  const url = /\/translate$/.test(base) ? base : `${base}/translate`;
  const id = 'libretranslate';

  async function once(texts, ctx) {
    const body = {
      q: texts.length === 1 ? texts[0] : texts,
      source: ctx.source && ctx.source !== 'auto' ? normalizeLibre(ctx.source) : 'auto',
      target: normalizeLibre(ctx.target),
      format: 'text',
    };
    if (apiKey) body.api_key = apiKey;
    return requestJson(url, { body, timeoutMs: cfg.timeoutMs });
  }

  function unpack(data, expected) {
    const t = data && data.translatedText;
    if (Array.isArray(t) && t.length === expected && t.every((x) => typeof x === 'string')) return t;
    if (typeof t === 'string' && expected === 1) return [t];
    throw new BatchError('LibreTranslate returned an unexpected response');
  }

  async function translate(texts, ctx) {
    try {
      return unpack(await once(texts, ctx), texts.length);
    } catch (err) {
      // Older LibreTranslate builds only accept a single string for q.
      if (err && err.status === 400 && texts.length > 1) {
        const out = [];
        for (const t of texts) out.push(...unpack(await once([t], ctx), 1));
        return out;
      }
      throw err;
    }
  }

  return { id, name: 'libretranslate', detail: `endpoint ${base}`, maxTexts: 25, translate };
}

function makeEcho() {
  return {
    id: 'echo',
    name: 'echo',
    detail: 'offline test provider (appends " [<lang>]" to every segment)',
    maxTexts: 1000,
    async translate(texts, ctx) {
      const mark = ` [${ctx.target}]`;
      return texts.map((t) => {
        // Insert the marker before any trailing structural placeholders so
        // headings, lists and table rows keep their edge tokens in place.
        const m = t.match(/\s*(?:⟦\d+⟧\s*)+$/);
        return m ? t.slice(0, m.index) + mark + m[0] : t + mark;
      });
    },
  };
}

function buildProvider(cfg) {
  let name = cfg.provider;
  if (name === 'auto') {
    if (process.env.OPENAI_API_KEY) name = 'openai';
    else if (process.env.DEEPL_API_KEY) name = 'deepl';
    else if (process.env.LIBRETRANSLATE_URL) name = 'libretranslate';
    else {
      throw new UserError(
        'No translation provider configured. Set OPENAI_API_KEY or DEEPL_API_KEY, ' +
        'or pass --provider libretranslate with --endpoint/LIBRETRANSLATE_URL. ' +
        'For an offline test with no key, use --provider echo.'
      );
    }
  }
  switch (name) {
    case 'openai': return makeOpenAI(cfg);
    case 'deepl': return makeDeepL(cfg);
    case 'libretranslate': return makeLibreTranslate(cfg);
    case 'echo': return makeEcho();
    default: throw new UserError(`Unknown provider: ${name}`);
  }
}

// ---------------------------------------------------------------------------
// Cache and translation orchestration
// ---------------------------------------------------------------------------

function makeCache(file) {
  let entries = {};
  if (file) {
    try {
      const parsed = JSON.parse(fs.readFileSync(file, 'utf8'));
      if (parsed && typeof parsed.entries === 'object' && parsed.entries) entries = parsed.entries;
    } catch { /* no cache yet */ }
  }
  return {
    enabled: !!file,
    get(key) {
      return Object.prototype.hasOwnProperty.call(entries, key) ? entries[key] : undefined;
    },
    set(key, value) {
      entries[key] = value;
    },
    save() {
      if (!file) return;
      try {
        fs.mkdirSync(path.dirname(file), { recursive: true });
        const tmp = `${file}.tmp-${process.pid}`;
        fs.writeFileSync(tmp, JSON.stringify({ version: 1, entries }) + '\n', 'utf8');
        fs.renameSync(tmp, file);
      } catch { /* cache is best-effort */ }
    },
  };
}

function cacheKey(provider, ctx, text) {
  return sha256(JSON.stringify([provider.id, ctx.source, ctx.target, text]));
}

function chunkGroups(groups, maxTexts, maxChars) {
  const batches = [];
  let cur = [];
  let chars = 0;
  for (const g of groups) {
    const len = g.masked.length + 16;
    if (cur.length && (cur.length >= maxTexts || chars + len > maxChars)) {
      batches.push(cur);
      cur = [];
      chars = 0;
    }
    cur.push(g);
    chars += len;
    if (cur.length >= maxTexts) {
      batches.push(cur);
      cur = [];
      chars = 0;
    }
  }
  if (cur.length) batches.push(cur);
  return batches;
}

async function translateFragments(provider, masked, ctx) {
  const parts = masked.split(/(⟦\d+⟧)/g);
  const idxs = [];
  const texts = [];
  const originals = [];
  parts.forEach((p, i) => {
    if (!/^⟦\d+⟧$/.test(p) && hasLetters(p)) {
      idxs.push(i);
      texts.push(p);
      originals.push(p);
    }
  });
  if (!texts.length) return masked;

  let out;
  try {
    out = await provider.translate(texts, ctx, { reminder: true });
    if (!Array.isArray(out) || out.length !== texts.length) throw new BatchError('fragment count mismatch');
  } catch (err) {
    if (!(err instanceof BatchError)) throw err;
    out = [];
    for (const t of texts) {
      try {
        const r = await provider.translate([t], ctx, { reminder: true });
        if (!Array.isArray(r) || typeof r[0] !== 'string') throw new BatchError('bad fragment response');
        out.push(r[0]);
      } catch (e2) {
        if (e2 instanceof BatchError) throw new UserError('The translation provider returned malformed output while repairing a segment.');
        throw e2;
      }
    }
  }

  idxs.forEach((idx, k) => {
    let value = String(out[k] == null ? '' : out[k]).replace(/[⟦⟧]/g, '');
    if (!value.trim() && originals[k].trim()) value = originals[k];
    parts[idx] = value;
  });
  return parts.join('');
}

async function settleGroup(g, rawValue, triedIndividual, results, provider, ctx, cache, stats) {
  let raw = typeof rawValue === 'string' ? rawValue : null;
  let valid = raw !== null && placeholdersMatch(g.masked, raw);

  if (!valid && !triedIndividual) {
    let retried = null;
    try {
      const r = await provider.translate([g.masked], ctx, { reminder: true });
      if (Array.isArray(r) && typeof r[0] === 'string') retried = r[0];
    } catch (err) {
      if (!(err instanceof BatchError)) throw err;
    }
    if (retried !== null && placeholdersMatch(g.masked, retried)) {
      raw = retried;
      valid = true;
    }
  }

  if (valid) {
    cache.set(g.key, raw);
    stats.translated += g.items.length;
  } else {
    stats.fallbacks += g.items.length;
    raw = await translateFragments(provider, g.masked, ctx);
    if (!placeholdersMatch(g.masked, raw)) {
      throw new UserError('A translation lost structural placeholders and could not be repaired. Nothing was written for that file.');
    }
    // Fallback output is valid but lower quality than a whole-segment translation;
    // cache it so a rerun does not pay for the same repair again.
    cache.set(g.key, raw);
    stats.translated += g.items.length;
  }

  for (const item of g.items) {
    results[item.idx] = item.seg.store ? restorePlaceholders(raw, item.seg.store) : raw;
  }
}

/**
 * Translate an array of { masked, store } segments. Segments are deduplicated
 * and batched; translations that damage placeholders are retried alone and
 * finally repaired fragment by fragment.
 */
async function translateSegments(provider, segments, ctx, cache, stats) {
  const results = new Array(segments.length).fill(null);
  const groups = new Map();

  for (let idx = 0; idx < segments.length; idx++) {
    const seg = segments[idx];
    stats.segments++;
    const key = cacheKey(provider, ctx, seg.masked);
    const cached = cache.get(key);
    if (cached !== undefined && placeholdersMatch(seg.masked, cached)) {
      stats.cacheHits++;
      results[idx] = seg.store ? restorePlaceholders(cached, seg.store) : cached;
      continue;
    }
    let g = groups.get(seg.masked);
    if (!g) {
      g = { masked: seg.masked, key, items: [] };
      groups.set(seg.masked, g);
    }
    g.items.push({ idx, seg });
  }

  const unique = [...groups.values()];
  if (!unique.length) return results;

  const batches = chunkGroups(unique, provider.maxTexts, ctx.chunkChars);
  for (const batch of batches) {
    let rawList = null;
    try {
      rawList = await provider.translate(batch.map((g) => g.masked), ctx);
      if (!Array.isArray(rawList) || rawList.length !== batch.length) {
        throw new BatchError('provider returned the wrong number of translations');
      }
    } catch (err) {
      if (!(err instanceof BatchError)) throw err;

      // A batch-level format problem (bad JSON, count mismatch): retry each
      // segment on its own, then repair anything that is still invalid.
      for (const g of batch) {
        let one = null;
        try {
          const r = await provider.translate([g.masked], ctx, { reminder: true });
          if (Array.isArray(r)) one = r[0];
        } catch (e2) {
          if (!(e2 instanceof BatchError)) throw e2;
        }
        await settleGroup(g, one, true, results, provider, ctx, cache, stats);
      }
      cache.save();
      continue;
    }

    for (let bi = 0; bi < batch.length; bi++) {
      await settleGroup(batch[bi], rawList[bi], false, results, provider, ctx, cache, stats);
    }
    cache.save();
  }

  for (let i = 0; i < results.length; i++) {
    if (results[i] === null) throw new UserError('One or more segments could not be translated.');
  }
  return results;
}

// ---------------------------------------------------------------------------
// Translating a file
// ---------------------------------------------------------------------------

function extractForFile(src, file, cfg) {
  if (file.cls.kind === 'markdown') return extractMarkdown(src);
  if (file.cls.kind === 'clike') {
    const ext = path.posix.extname(file.rel).toLowerCase();
    return extractCLike(src, { strings: cfg.strings && STRING_LITERAL_EXTS.has(ext), ext });
  }
  return extractHashLike(src, file.cls.lang);
}

function applyEdits(src, edits, restored) {
  let out = '';
  let pos = 0;
  for (let k = 0; k < edits.length; k++) {
    const e = edits[k];
    if (e.start < pos || e.end < e.start || e.end > src.length) {
      throw new Error(`internal error: invalid edit range ${e.start}..${e.end} (cursor ${pos})`);
    }
    out += src.slice(pos, e.start) + restored[k];
    pos = e.end;
  }
  out += src.slice(pos);
  return out;
}

async function translateFile(file, cfg, provider, ctx, cache, stats) {
  const srcPath = path.join(cfg.root, file.rel);
  const outPath = path.join(cfg.outDir, file.rel);
  const srcStat = fs.statSync(srcPath);

  if (!cfg.force && cfg.cacheByMtime !== false) {
    try {
      const outStat = fs.statSync(outPath);
      if (outStat.mtimeMs >= srcStat.mtimeMs && outStat.size > 0) {
        stats.upToDate++;
        return { rel: file.rel, upToDate: true, segments: 0 };
      }
    } catch { /* no output yet */ }
  } else {
    // --force falls through; without force, existing files are always rewritten below.
  }

  const raw = fs.readFileSync(srcPath);
  if (raw.includes(0)) {
    stats.skippedBinary++;
    return { rel: file.rel, skipped: 'binary', segments: 0 };
  }
  const src = raw.toString('utf8');
  const eol = detectEol(src);
  const { edits } = extractForFile(src, file, cfg);

  let out = src;
  if (edits.length) {
    const segments = edits.map((e) => ({ masked: e.masked, store: e.store || null }));
    const restored = await translateSegments(provider, segments, ctx, cache, stats);
    out = applyEdits(src, edits, restored);
  }

  // Keep the source's line-ending convention (translations introduce LF).
  out = out.replace(/\r\n/g, '\n');
  if (eol === '\r\n') out = out.replace(/\n/g, '\r\n');

  fs.mkdirSync(path.dirname(outPath), { recursive: true });
  const tmp = `${outPath}.tmp-${process.pid}`;
  fs.writeFileSync(tmp, out, 'utf8');
  fs.renameSync(tmp, outPath);
  stats.files++;
  return { rel: file.rel, segments: edits.length, outPath };
}

async function runPool(items, limit, worker) {
  let next = 0;
  const size = Math.max(1, Math.min(limit, items.length));
  const runners = [];
  for (let k = 0; k < size; k++) {
    runners.push((async () => {
      for (;;) {
        const i = next++;
        if (i >= items.length) return;
        await worker(items[i], i);
      }
    })());
  }
  await Promise.all(runners);
}

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

function printHelp() {
  console.log(`translate.js ${VERSION} - translate the TLOU2 Co-op repository for multilingual contributors

Writes translated copies of docs, text, code comments and config comments under
translations/<lang>/ (same layout as the repository). Original files are never
changed. Markdown syntax, code, URLs, link targets, placeholders and line
prefixes are protected so translations cannot break the structure.

Usage:
  node translate.js --lang <code> [options] [paths...]

Options:
  -l, --lang <code>        Target language code, e.g. es, pt-BR, zh-Hans, ja, de
                           (see --languages for common codes)
  -s, --source <code>      Source language code (default: auto)
      --provider <name>    openai | deepl | libretranslate | echo (default: auto)
      --out <dir>          Output directory (default: translations/<lang>)
      --only <regex>       Only translate paths matching this regex
      --exclude <regex>    Skip paths matching this regex (repeatable)
      --kinds <list>       Comma list of docs,text,code,config (default: all)
      --strings            Also translate natural-language string literals in
                           C/C++/Rust/Go/Java/C#/JS/TS code (opt-in, heuristic;
                           review the result - config keys must not change)
      --list               List the files that would be translated, then exit
      --dry-run            Show provider and file plan without calling the API
      --force              Re-translate even when the output is newer than the source
      --jobs <n>           Files translated in parallel (default: 2)
      --chunk-chars <n>    Max characters per API request batch (default: ${DEFAULT_CHUNK_CHARS})
      --cache <file>       Translation cache (default: ${DEFAULT_CACHE} in the repo root)
      --no-cache           Disable the translation cache
      --endpoint <url>     Override the provider endpoint
      --model <name>       Model for the OpenAI provider (default: gpt-4o-mini)
      --timeout <ms>       Per-request timeout (default: ${DEFAULT_TIMEOUT_MS})
      --max-bytes <n>      Skip files larger than this (default: ${DEFAULT_MAX_BYTES})
      --languages          List common target language codes
      --self-test          Run the offline tests and exit
  -h, --help               Show this help
      --version            Show the version

Positional paths (files or folders relative to the repo root) restrict the run
to those paths, e.g. "node translate.js --lang es docs README.md".

Providers and environment variables:
  openai          OPENAI_API_KEY; optional OPENAI_BASE_URL, OPENAI_MODEL
                  (any OpenAI-compatible /chat/completions endpoint)
  deepl           DEEPL_API_KEY; optional DEEPL_API_URL (default: free API)
  libretranslate  LIBRETRANSLATE_URL (default: https://libretranslate.com),
                  optional LIBRETRANSLATE_API_KEY; self-host one for heavy use
  echo            offline test provider: appends " [<lang>]" to each segment

Auto provider order: openai, deepl, libretranslate (when LIBRETRANSLATE_URL is set).

What is translated:
  docs (.md)          everything except front matter, code blocks and HTML comments
  text (.txt)         README/CHANGELOG/etc. by name, or any .txt under docs/
  code                comments only by default; --strings adds safe-looking string
                      literals (requires at least two words, no paths or = [ ] { } \\)
  config (.ini, ...)  comments only; values are never touched

Skipped by default: third_party/, translations/, LICENSE/COPYING, data .txt/.json,
files over --max-bytes, and translate.js itself. To keep the cache out of git,
add "${DEFAULT_CACHE}" to .gitignore.

Examples:
  OPENAI_API_KEY=sk-... node translate.js --lang es
  DEEPL_API_KEY=... node translate.js --lang de --kinds docs,text
  node translate.js --lang ja --provider echo --out /tmp/tlou2-ja-test
  node translate.js --lang pt-BR --dry-run
  node translate.js --self-test`);
}

function printLanguages() {
  console.log('Common target language codes (any code the provider understands works):');
  for (const [code, name] of COMMON_LANGUAGES) console.log(`  ${code.padEnd(8)} ${name}`);
}

function parseIntOption(flag, value, min) {
  if (!/^\d+$/.test(value)) throw new UserError(`${flag} needs a whole number, got "${value}"`);
  const n = Number(value);
  if (n < min) throw new UserError(`${flag} must be at least ${min}`);
  return n;
}

function parseArgs(argv) {
  const cfg = {
    root: ROOT,
    lang: null,
    source: 'auto',
    provider: 'auto',
    out: null,
    outDir: null,
    outRel: null,
    onlyRegex: null,
    excludeRegexes: [],
    kinds: null,
    strings: false,
    list: false,
    dryRun: false,
    force: false,
    jobs: 2,
    chunkChars: DEFAULT_CHUNK_CHARS,
    cache: null,
    cacheByMtime: true,
    endpoint: null,
    model: null,
    timeoutMs: DEFAULT_TIMEOUT_MS,
    maxBytes: DEFAULT_MAX_BYTES,
    pathFilters: [],
    help: false,
    version: false,
    languages: false,
    selfTest: false,
  };

  const args = argv.slice();
  const need = (flag) => {
    if (!args.length) throw new UserError(`${flag} needs a value`);
    return args.shift();
  };

  while (args.length) {
    const arg = args.shift();
    switch (arg) {
      case '-h': case '--help': cfg.help = true; break;
      case '--version': cfg.version = true; break;
      case '--languages': cfg.languages = true; break;
      case '--self-test': cfg.selfTest = true; break;
      case '-l': case '--lang': cfg.lang = need(arg); break;
      case '-s': case '--source': cfg.source = need(arg); break;
      case '--provider': cfg.provider = need(arg); break;
      case '--out': cfg.out = need(arg); break;
      case '--only': {
        const value = need(arg);
        try { cfg.onlyRegex = new RegExp(value); } catch (e) { throw new UserError(`--only: invalid regex: ${e.message}`); }
        break;
      }
      case '--exclude': {
        const value = need(arg);
        try { cfg.excludeRegexes.push(new RegExp(value)); } catch (e) { throw new UserError(`--exclude: invalid regex: ${e.message}`); }
        break;
      }
      case '--kinds': {
        const parts = need(arg).split(',').map((s) => s.trim()).filter(Boolean);
        const bad = parts.filter((p) => !VALID_KINDS.has(p));
        if (bad.length) throw new UserError(`--kinds: unknown kind(s) ${bad.join(', ')} (use docs,text,code,config)`);
        cfg.kinds = new Set(parts);
        break;
      }
      case '--strings': cfg.strings = true; break;
      case '--list': cfg.list = true; break;
      case '--dry-run': cfg.dryRun = true; break;
      case '--force': cfg.force = true; break;
      case '--jobs': cfg.jobs = parseIntOption(arg, need(arg), 1); break;
      case '--chunk-chars': cfg.chunkChars = parseIntOption(arg, need(arg), 200); break;
      case '--cache': cfg.cache = need(arg); break;
      case '--no-cache': cfg.cache = ''; break;
      case '--endpoint': cfg.endpoint = need(arg); break;
      case '--model': cfg.model = need(arg); break;
      case '--timeout': cfg.timeoutMs = parseIntOption(arg, need(arg), 1000); break;
      case '--max-bytes': cfg.maxBytes = parseIntOption(arg, need(arg), 1); break;
      default:
        if (arg.startsWith('-')) throw new UserError(`Unknown option: ${arg} (see --help)`);
        cfg.pathFilters.push(arg);
    }
  }
  return cfg;
}

function resolveConfig(cfg) {
  if (cfg.help || cfg.version || cfg.languages || cfg.selfTest) return cfg;

  if (!cfg.lang) throw new UserError('Missing --lang <code>. Example: node translate.js --lang es (see --languages).');
  if (!/^[A-Za-z0-9][A-Za-z0-9_-]*$/.test(cfg.lang)) throw new UserError(`Invalid --lang "${cfg.lang}": use a language code such as es, pt-BR or zh-Hans.`);
  if (!/^[A-Za-z0-9][A-Za-z0-9_-]*$|^auto$/.test(cfg.source)) throw new UserError(`Invalid --source "${cfg.source}".`);
  if (!['auto', 'openai', 'deepl', 'libretranslate', 'echo'].includes(cfg.provider)) {
    throw new UserError(`Unknown --provider "${cfg.provider}" (use openai, deepl, libretranslate or echo).`);
  }

  cfg.outDir = cfg.out ? path.resolve(ROOT, cfg.out) : path.join(ROOT, 'translations', cfg.lang);
  const rel = path.relative(ROOT, cfg.outDir);
  cfg.outRel = rel && !rel.startsWith('..') && !path.isAbsolute(rel) ? rel.split(path.sep).join('/') : null;

  if (cfg.cache === null) cfg.cache = path.join(ROOT, DEFAULT_CACHE);
  else if (cfg.cache === '') cfg.cache = '';
  else cfg.cache = path.resolve(process.cwd(), cfg.cache);

  cfg.pathFilters = cfg.pathFilters.map((p) => {
    let relPath = p.replace(/\\/g, '/').replace(/^\.\//, '').replace(/\/+$/, '');
    if (path.isAbsolute(p)) {
      const r = path.relative(ROOT, p);
      if (!r.startsWith('..')) relPath = r.split(path.sep).join('/');
    }
    return relPath;
  }).filter(Boolean);

  return cfg;
}

function logLine(msg) {
  process.stdout.write(msg + '\n');
}

async function runCli(argv) {
  const cfg = resolveConfig(parseArgs(argv));
  if (cfg.help) { printHelp(); return 0; }
  if (cfg.version) { logLine(`translate.js ${VERSION}`); return 0; }
  if (cfg.languages) { printLanguages(); return 0; }
  if (cfg.selfTest) return runSelfTest();

  const { selected, skipped } = selectFiles(cfg);

  if (!selected.length) {
    throw new UserError(`No translatable files found${cfg.kinds ? ` for kinds ${[...cfg.kinds].join(',')}` : ''}. Check --only/--exclude/paths.`);
  }

  const outLabel = cfg.outRel ? cfg.outRel + '/' : cfg.outDir;
  for (const s of skipped) logLine(`note: skipping ${s.rel}: ${s.reason}`);

  if (cfg.list || cfg.dryRun) {
    const label = cfg.provider === 'auto'
      ? (process.env.OPENAI_API_KEY ? 'auto -> openai' : process.env.DEEPL_API_KEY ? 'auto -> deepl' : process.env.LIBRETRANSLATE_URL ? 'auto -> libretranslate' : 'auto (no provider configured)')
      : cfg.provider;
    logLine(`${cfg.dryRun ? 'Would translate' : 'Translatable files'}: ${selected.length} files -> ${outLabel} (provider: ${label})`);
    for (const f of selected) logLine(`  ${f.rel}  [${f.cls.group}/${f.cls.label}, ${f.size} bytes]`);
    return 0;
  }

  const provider = buildProvider(cfg);
  logLine(`Translating ${selected.length} files into ${cfg.lang}${cfg.source !== 'auto' ? ` (from ${cfg.source})` : ''}`);
  logLine(`Provider: ${provider.name} (${provider.detail})`);
  logLine(`Output:   ${outLabel}`);
  logLine(`Cache:    ${cfg.cache ? path.relative(process.cwd(), cfg.cache) || cfg.cache : 'disabled'}`);
  logLine('');

  const cache = makeCache(cfg.cache);
  const ctx = { target: cfg.lang, source: cfg.source, chunkChars: cfg.chunkChars };
  const stats = { files: 0, upToDate: 0, skippedBinary: 0, segments: 0, translated: 0, cacheHits: 0, fallbacks: 0 };
  let done = 0;
  let failed = 0;

  await runPool(selected, cfg.jobs, async (file) => {
    try {
      const res = await translateFile(file, cfg, provider, ctx, cache, stats);
      done++;
      if (res.upToDate) {
        logLine(`[${done}/${selected.length}] ${file.rel}: up to date (use --force to redo)`);
      } else if (res.skipped) {
        logLine(`[${done}/${selected.length}] ${file.rel}: skipped (${res.skipped})`);
      } else {
        logLine(`[${done}/${selected.length}] ${file.rel}: ${res.segments} segment${res.segments === 1 ? '' : 's'}`);
      }
    } catch (err) {
      failed++;
      done++;
      logLine(`[${done}/${selected.length}] ${file.rel}: FAILED - ${err.message}`);
    }
  });
  cache.save();

  logLine('');
  logLine(
    `Done: ${stats.files} file${stats.files === 1 ? '' : 's'} written, ${stats.upToDate} up to date` +
    (stats.skippedBinary ? `, ${stats.skippedBinary} skipped` : '') +
    `; ${stats.segments} segment${stats.segments === 1 ? '' : 's'} ` +
    `(${stats.cacheHits} from cache, ${stats.translated} translated` +
    (stats.fallbacks ? `, ${stats.fallbacks} repaired fragment by fragment` : '') + ')'
  );
  if (failed) {
    logLine(`${failed} file${failed === 1 ? '' : 's'} failed; fix the error above and rerun (finished files are skipped unless --force).`);
    return 1;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Offline self-test
// ---------------------------------------------------------------------------

async function runSelfTest() {
  let failures = 0;
  const check = (name, cond, extra) => {
    if (cond) console.log(`ok - ${name}`);
    else {
      failures++;
      console.error(`not ok - ${name}${extra ? ': ' + extra : ''}`);
    }
  };

  const memoryCache = () => {
    const m = new Map();
    return { get: (k) => (m.has(k) ? m.get(k) : undefined), set: (k, v) => m.set(k, v), save: () => {} };
  };
  const freshStats = () => ({ files: 0, upToDate: 0, skippedBinary: 0, segments: 0, translated: 0, cacheHits: 0, fallbacks: 0 });
  const echoProvider = makeEcho();
  const testCtx = { target: 'es', source: 'auto', chunkChars: 4000 };

  const runEcho = async (src, file, extra = {}) => {
    const cfg = { strings: false, ...extra };
    const { edits } = extractForFile(src, file, cfg);
    const restored = await translateSegments(echoProvider, edits.map((e) => ({ masked: e.masked, store: e.store || null })), testCtx, memoryCache(), freshStats());
    return { edits, out: applyEdits(src, edits, restored) };
  };

  // --- Markdown ---
  {
    const md = [
      '# TLOU2 Co-op',
      '',
      'LAN co-op for *The Last of Us Part II Remastered* (PC). See [docs/PLAYING.md](docs/PLAYING.md) and **hold T** or use `Back [H]`.',
      '',
      '- One item with `code` and a [link](https://example.com/a_(b)).',
      '- Second item',
      '  continued on the next line.',
      '',
      '| Setting | What it does |',
      '|---|---|',
      '| `HoldKey` | Teleport key |',
      '',
      '> Quoted line one',
      '> quoted line two',
      '',
      '[ref]: https://example.com "Title"',
      '',
      '```cpp',
      '// code comment stays untouched',
      'int x = 1; // stays in the fenced block',
      '```',
      '',
      '<details>',
      '<summary>More info</summary>',
      '',
      'A paragraph with <host-ip>:7788 and &amp; and a literal ⟦5⟧ placeholder.',
      '</details>',
      '',
    ].join('\n');
    const file = { rel: 'README.md', cls: classify('README.md') };
    const { edits, out } = await runEcho(md, file);
    const bare = out.split(' [es]').join('');
    check('markdown: extracts blocks', edits.length > 0, `edits=${edits.length}`);
    check('markdown: heading keeps "# " and is translated', out.startsWith('# TLOU2 Co-op [es]\n'));
    check('markdown: link target and emphasis markers survive', out.includes('[docs/PLAYING.md](docs/PLAYING.md)') && out.includes('**hold T**') && out.includes('`Back [H]`'));
    check('markdown: fenced code block untouched', out.includes('```cpp\n// code comment stays untouched\nint x = 1; // stays in the fenced block\n```'));
    check('markdown: tables keep pipes and separator', bare.includes('| Setting | What it does |') && bare.includes('| `HoldKey` |') && bare.includes('|---|---|'), bare);
    check('markdown: reference definition untouched', out.includes('[ref]: https://example.com "Title"'));
    check('markdown: blockquote prefixes survive', out.includes('> Quoted line one\n> quoted line two [es]'), out);
    check('markdown: list continuation indent survives', out.includes('  continued on the next line. [es]'));
    check('markdown: HTML tags and <host-ip> survive', bare.includes('<details>') && bare.includes('<summary>More info</summary>') && bare.includes('<host-ip>:7788'), bare);
    check('markdown: literal placeholder characters survive', out.includes('a literal ⟦5⟧ placeholder.'));
    check('markdown: echo marker is not inside a URL', !/https?:\/\/[^\s)"]*\[es\]/.test(out), out);
    check('markdown: every translated block carries exactly one echo marker', out.includes('More info [es]') && out.includes('What it does [es]') && out.includes('continued on the next line. [es]'), out);
  }

  // --- Markdown placeholder repair ---
  {
    const src = '# Heading\n\nSee [the guide](https://example.com/x) and **important** text.\n';
    const file = { rel: 'docs/x.md', cls: classify('docs/x.md') };
    const { edits } = extractForFile(src, file, { strings: false });
    const dropProvider = {
      id: 'drop-test',
      maxTexts: 10,
      async translate(texts) {
        // Simulates a provider that drops all structural placeholders.
        return texts.map((t) => t.replace(/⟦\d+⟧/g, '').toUpperCase());
      },
    };
    const stats = freshStats();
    const restored = await translateSegments(dropProvider, edits.map((e) => ({ masked: e.masked, store: e.store || null })), testCtx, memoryCache(), stats);
    const out = applyEdits(src, edits, restored);
    check('repair: damaged placeholders trigger fallback', stats.fallbacks > 0, `fallbacks=${stats.fallbacks}`);
    check('repair: heading marker still present', out.startsWith('# HEADING'), out);
    check('repair: link target still present', out.includes('https://example.com/x'), out);
    check('repair: emphasis markers still present', (out.match(/\*\*/g) || []).length === 2, out);
    check('repair: no placeholder characters leak into output', !/[⟦⟧]/.test(out), out);
  }

  // --- Markdown batching / JSON parsing helpers ---
  {
    check('placeholders: matching', placeholdersMatch('⟦0⟧Hola ⟦1⟧', '⟦0⟧Hola ⟦1⟧'));
    check('placeholders: missing is rejected', !placeholdersMatch('⟦0⟧Hola ⟦1⟧', 'Hola ⟦0⟧'));
    check('placeholders: duplicated is rejected', !placeholdersMatch('⟦0⟧Hola', '⟦0⟧Hola ⟦0⟧'));
    check('placeholders: renumbered is rejected', !placeholdersMatch('⟦0⟧Hola', '⟦9⟧Hola'));
    check('placeholders: text without placeholders matches', placeholdersMatch('Hello', 'Hola'));
    check('placeholders: moved leading placeholder is rejected', !placeholdersMatch('⟦0⟧Title', 'ES ⟦0⟧Title'));
    check('placeholders: moved trailing placeholder is rejected', !placeholdersMatch('| cell |⟦1⟧', '⟦1⟧ | celda |'));
    check('placeholders: edge tokens kept in place match', placeholdersMatch('⟦0⟧Title⟦1⟧', '⟦0⟧Título⟦1⟧'));
    check('parseLLM: plain object', JSON.stringify(parseLLMTranslations('{"translations":["a","b"]}', 2)) === '["a","b"]');
    check('parseLLM: fenced JSON', JSON.stringify(parseLLMTranslations('```json\n{"translations":["a"]}\n```', 1)) === '["a"]');
    check('parseLLM: array fallback', JSON.stringify(parseLLMTranslations('Here you go: ["a","b"]', 2)) === '["a","b"]');
    let threw = false;
    try { parseLLMTranslations('{"translations":["a"]}', 2); } catch (e) { threw = e instanceof BatchError; }
    check('parseLLM: wrong count throws BatchError', threw);
  }

  // --- C-like code ---
  {
    const code = [
      '#include "x.h"',
      '// Line one',
      '// Line two',
      'int f() { // trailing note',
      '  const char* s = "Hold T to teleport";',
      '  const char* p = "HostAddress";',
      '  const char* u = "https://example.com/a b";',
      '  /* block',
      '   * comment */',
      '  // NOLINT',
      '  return 0; // done',
      '}',
      '',
    ].join('\n');
    const file = { rel: 'src/a.cpp', cls: classify('src/a.cpp') };
    const { edits, out: outNoStrings } = await runEcho(code, file);
    check('c-like: comments extracted', edits.length >= 4, `edits=${edits.length}`);
    check('c-like: comments off keeps string literals', outNoStrings.includes('"Hold T to teleport"') && !outNoStrings.includes('Teleport'));
    check('c-like: grouped comments keep both // lines', outNoStrings.includes('// Line one\n// Line two [es]'), outNoStrings);
    check('c-like: trailing comment translated', outNoStrings.includes('// trailing note [es]'));
    check('c-like: block comment prefix survives', /\/\* block\n   \* comment[^]*?\*\//.test(outNoStrings), outNoStrings);
    check('c-like: NOLINT comment untouched', outNoStrings.includes('// NOLINT'));
    check('c-like: include untouched', outNoStrings.startsWith('#include "x.h"\n'));

    const { out: outStrings } = await runEcho(code, file, { strings: true });
    check('c-like --strings: natural UI string translated', outStrings.includes('"Hold T to teleport [es]"'), outStrings);
    check('c-like --strings: single-word config string skipped', outStrings.includes('"HostAddress"'));
    check('c-like --strings: URL string skipped', outStrings.includes('"https://example.com/a b"'));
    check('c-like --strings: quotes never damaged', outStrings.includes('const char* s = "Hold T to teleport [es]";'));
  }

  // --- Python / shell / INI / YAML ---
  {
    const py = [
      '"""Module docstring.',
      '# not a comment, still a docstring',
      '"""',
      'x = "# not a comment"  # real comment',
      '# standalone one',
      '# standalone two',
      'y = 1  # trailing',
      '# noqa',
      '',
    ].join('\n');
    const file = { rel: 'tools/a.py', cls: classify('tools/a.py') };
    const { out } = await runEcho(py, file);
    check('python: docstring untouched', out.includes('# not a comment, still a docstring') && out.includes('"""Module docstring.'));
    check('python: # inside string untouched', out.includes('x = "# not a comment"'));
    check('python: real trailing comment translated', out.includes('# real comment [es]'));
    check('python: grouped standalone comments', out.includes('# standalone one\n# standalone two [es]'), out);
    check('python: noqa untouched', out.includes('# noqa'));

    const sh = [
      '#!/usr/bin/env bash',
      '# shell comment',
      'echo "a # b" # trailing shell',
      'cat <<EOF',
      '# heredoc body stays as-is',
      'EOF',
      'echo done',
      '',
    ].join('\n');
    const shFile = { rel: 'tools/a.sh', cls: classify('tools/a.sh') };
    const { out: shOut } = await runEcho(sh, shFile);
    check('shell: shebang untouched', shOut.startsWith('#!/usr/bin/env bash\n'));
    check('shell: comments translated', shOut.includes('# shell comment [es]') && shOut.includes('# trailing shell [es]'));
    check('shell: # inside quotes and heredoc untouched', shOut.includes('echo "a # b"') && shOut.includes('cat <<EOF\n# heredoc body stays as-is\nEOF'));

    const ini = [
      '; ini comment',
      'Mode = host ; not a comment marker here',
      '# hash comment',
      'SessionName = TLOU2 Co-op',
      '[session]',
      '',
    ].join('\n');
    const iniFile = { rel: 'config/coop.ini', cls: classify('config/coop.ini') };
    const { out: iniOut } = await runEcho(ini, iniFile);
    check('ini: full-line comments translated', iniOut.includes('; ini comment') && iniOut.includes('# hash comment [es]'), iniOut);
    check('ini: values untouched', iniOut.includes('Mode = host ; not a comment marker here') && iniOut.includes('SessionName = TLOU2 Co-op'));

    const yml = [
      '# yaml comment',
      'services:',
      '  relay:',
      '    image: "relay:latest"',
      '    command: echo "# not a comment"',
      '',
    ].join('\n');
    const ymlFile = { rel: 'deploy/relay/compose.yaml', cls: classify('deploy/relay/compose.yaml') };
    const { out: ymlOut } = await runEcho(yml, ymlFile);
    check('yaml: full-line comment translated', ymlOut.includes('# yaml comment [es]'));
    check('yaml: command value untouched', ymlOut.includes('command: echo "# not a comment"'));
  }

  // --- Classification / discovery helpers ---
  {
    check('classify: README.md is docs', classify('README.md').group === 'docs');
    check('classify: data txt is skipped', classify('src/version/rules.txt') === null && classify('tools/game_version/resolver/reference-1.0.txt') === null);
    check('classify: README.txt is text', classify('tools/fp_launcher/README.txt').group === 'text');
    check('classify: CMakeLists is cmake', classify('CMakeLists.txt').lang === 'cmake');
    check('classify: JSON is skipped', classify('tools/game_version/data/rules.json') === null);
    check('classify: LICENSE is not classified', classify('LICENSE') === null);
    check('classify: Dockerfile is config', classify('deploy/relay/Dockerfile').lang === 'dockerfile');
    check('classify: .cmd is batch', classify('deploy.cmd').lang === 'batch');
    check('classify: .ps1 is powershell', classify('tools/live/auto.sh').lang === 'shell' && classify('tools/live/rec.ps1').lang === 'powershell');
    check('classify: SKILL.md is docs', classify('tools/game_version/.claude/skills/fill-table/SKILL.md').group === 'docs');
    const codeOnly = extractCLike('int x = 1; // keep\n', {}).edits;
    check('c-like: plain trailing comment edit span', codeOnly.length === 1 && codeOnly[0].masked === 'keep');
  }

  // --- Line-ending preservation / applyEdits ---
  {
    const src = '# Title\r\n\r\nText here.\r\n';
    const file = { rel: 'docs/x.md', cls: classify('docs/x.md') };
    const { edits } = extractForFile(src, file, { strings: false });
    const restored = await translateSegments(echoProvider, edits.map((e) => ({ masked: e.masked, store: e.store || null })), testCtx, memoryCache(), freshStats());
    let out = applyEdits(src, edits, restored).replace(/\r\n/g, '\n');
    if (detectEol(src) === '\r\n') out = out.replace(/\n/g, '\r\n');
    check('crlf: preserved', out === '# Title [es]\r\n\r\nText here. [es]\r\n', JSON.stringify(out));
  }

  if (failures) {
    console.error(`\n${failures} self-test${failures === 1 ? '' : 's'} failed.`);
    return 1;
  }
  console.log('\nAll self-tests passed.');
  return 0;
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

if (require.main === module) {
  runCli(process.argv.slice(2))
    .then((code) => { process.exitCode = code; })
    .catch((err) => {
      if (err instanceof UserError) process.stderr.write(`translate.js: ${err.message}\n`);
      else process.stderr.write(`translate.js: ${err && err.stack ? err.stack : err}\n`);
      process.exitCode = 1;
    });
}

module.exports = {
  classify, extractMarkdown, extractCLike, extractHashLike, applyEdits,
  placeholdersMatch, restorePlaceholders, parseLLMTranslations,
  normalizeDeepLTarget, normalizeLibre, runSelfTest,
};
