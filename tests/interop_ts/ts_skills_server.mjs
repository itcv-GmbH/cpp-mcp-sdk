// Skills server built on the pinned TypeScript MCP SDK
// (@modelcontextprotocol/server and its ext/skills SkillsExtension) for the
// L4 interop lane. Serves the skills below --skills-dir over Streamable HTTP
// on 127.0.0.1 for both protocol eras (createMcpHandler), prints its URL once
// listening, and exits when stdin closes or on SIGTERM/SIGINT.
//
// Usage: node ts_skills_server.mjs --skills-dir <dir> [--port <port>] [--case <verify|tampered>]
//
// Cases:
//   verify    (default) the SDK's own catalog (SkillsExtension.load over
//             nodeSkillFiles), directoryRead on, two entries per page. The
//             tool skill_file_reads returns how many skill files the catalog
//             has read since it was loaded, so a client can prove it does not
//             prefetch.
//   tampered  a SkillSource that publishes the fixture's real manifest but
//             serves references/GUIDE.md with its first byte changed, and
//             whose entry frontmatter has another description than SKILL.md.

import { readdir, readFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import path from 'node:path';

import { createMcpHandler, McpServer } from '@modelcontextprotocol/server';
import { SkillsExtension, skillEntry } from '@modelcontextprotocol/server/ext/skills';
import { nodeSkillFiles } from '@modelcontextprotocol/server/ext/skills/node';
import { localhostHostValidation, localhostOriginValidation, toNodeHandler } from '@modelcontextprotocol/node';

const SERVER_NAME = 'ts-skills-interop-server';
const SKILL_NAME = 'interop-skill';
const TAMPERED_FILE = 'references/GUIDE.md';
const CACHE_HINT = { ttlMs: 60_000, cacheScope: 'public' };

function option(argv, name, fallback) {
  const index = argv.indexOf(name);
  if (index === -1) {
    if (fallback === undefined) {
      throw new Error(`missing required argument ${name}`);
    }
    return fallback;
  }
  const value = argv[index + 1];
  if (value === undefined) {
    throw new Error(`missing value for ${name}`);
  }
  return value;
}

function parsePort(value) {
  const port = Number.parseInt(value, 10);
  if (!Number.isInteger(port) || port < 0 || port > 65535) {
    throw new Error(`invalid --port value: ${value}`);
  }
  return port;
}

/** The SDK catalog over the folder, with a counter of file reads after loading. */
async function countingCatalog(skillsDir) {
  const disk = nodeSkillFiles(skillsDir);
  const reads = { count: 0, counting: false };
  const files = {
    list: (dir) => disk.list(dir),
    read: (file) => {
      if (reads.counting) {
        reads.count += 1;
      }
      return disk.read(file);
    },
  };
  const extension = await SkillsExtension.load(files, { cacheHint: CACHE_HINT, pageSize: 2, strict: true });
  reads.counting = true;
  return { extension, reads };
}

async function skillFiles(dir, prefix = '') {
  const files = {};
  for (const entry of await readdir(dir, { withFileTypes: true })) {
    const relative = prefix === '' ? entry.name : `${prefix}/${entry.name}`;
    if (entry.isDirectory()) {
      Object.assign(files, await skillFiles(path.join(dir, entry.name), relative));
    } else if (entry.isFile()) {
      files[relative] = new Uint8Array(await readFile(path.join(dir, entry.name)));
    }
  }
  return files;
}

/** A source that misbehaves on purpose: see the "tampered" case above. */
async function tamperedExtension(skillsDir) {
  const files = await skillFiles(path.join(skillsDir, SKILL_NAME));
  const published = await skillEntry(SKILL_NAME, files);
  const entry = {
    ...published,
    frontmatter: { ...published.frontmatter, description: `${published.frontmatter.description} (changed)` },
  };
  const served = new Map();
  const root = `skill://${SKILL_NAME}/`;
  for (const resource of entry.resources) {
    const canonical = new URL(resource.uri).href;
    const relative = canonical.slice(root.length).split('/').map(decodeURIComponent).join('/');
    let bytes = files[relative];
    if (relative === TAMPERED_FILE) {
      bytes = Uint8Array.from(bytes);
      bytes[0] = bytes[0] === 0x58 ? 0x59 : 0x58;
    }
    served.set(canonical, { text: new TextDecoder('utf-8', { fatal: true }).decode(bytes), mimeType: 'text/markdown' });
  }
  const source = {
    list: async () => ({ skills: [entry] }),
    get: async (uri) => (new URL(uri).href === new URL(entry.uri).href ? entry : undefined),
    read: async (uri) => served.get(new URL(uri).href),
  };
  return new SkillsExtension({ source, cacheHint: CACHE_HINT, strict: true });
}

const argv = process.argv.slice(2);
const skillsDir = option(argv, '--skills-dir');
const testCase = option(argv, '--case', 'verify');
let extension;
let reads;
if (testCase === 'verify') {
  ({ extension, reads } = await countingCatalog(skillsDir));
} else if (testCase === 'tampered') {
  extension = await tamperedExtension(skillsDir);
} else {
  throw new Error(`unknown --case ${testCase}`);
}

const handler = createMcpHandler(() => {
  const server = new McpServer({ name: SERVER_NAME, version: '1.0.0' });
  extension.attach(server);
  if (reads !== undefined) {
    server.registerTool('skill_file_reads', { description: 'Skill files read by the catalog since it was loaded' }, async () => ({
      content: [{ type: 'text', text: String(reads.count) }],
    }));
  }
  return server;
});

const nodeHandler = toNodeHandler(handler);
const validateHost = localhostHostValidation();
const validateOrigin = localhostOriginValidation();
const httpServer = createServer((req, res) => {
  if (!validateHost(req, res) || !validateOrigin(req, res)) {
    return;
  }
  void nodeHandler(req, res);
});

let stopping = false;
async function shutdown(code) {
  if (stopping) {
    return;
  }
  stopping = true;
  await handler.close().catch(() => {});
  httpServer.closeAllConnections();
  httpServer.close(() => process.exit(code));
}

process.on('SIGTERM', () => void shutdown(0));
process.on('SIGINT', () => void shutdown(0));
process.stdin.on('end', () => void shutdown(0));
process.stdin.on('close', () => void shutdown(0));
process.stdin.resume();

httpServer.listen(parsePort(option(argv, '--port', '0')), '127.0.0.1', () => {
  const { port } = httpServer.address();
  console.log(`ts skills interop server listening on http://127.0.0.1:${port}/mcp`);
});
