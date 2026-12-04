// Skills client built on the pinned TypeScript MCP SDK
// (@modelcontextprotocol/client and its ext/skills SkillsClient) for the L4
// interop lane, run against the C++ Skills server fixture over Streamable
// HTTP. Every file is read through SkillsClient.read, which verifies the
// manifest size and digest and, for SKILL.md, the frontmatter. The script also
// records the raw JSON-RPC results the server sent (through a fetch wrapper)
// to check their shape per protocol revision.
//
// Usage: node ts_skills_client.mjs --url <endpoint> --protocol <2026-07-28|2025-11-25>
//          --skills-dir <dir> --case <verify|no-directory-read|tampered>
//
// Cases:
//   verify             list, get, read and verify every file, compare them with
//                      the local fixture, read the skill's directories.
//   no-directory-read  the server does not advertise directoryRead: the client
//                      refuses a directory read without sending it, and the
//                      server answers a raw resources/directory/read with -32601.
//   tampered           the server serves references/GUIDE.md with bytes that do
//                      not match the manifest digest: the client refuses it.
//
// Exit status: 0 pass, 1 failure.

import { createHash } from 'node:crypto';
import { readdir, readFile } from 'node:fs/promises';
import path from 'node:path';
import { isDeepStrictEqual } from 'node:util';

import { Client, SdkError, SdkErrorCode, StreamableHTTPClientTransport } from '@modelcontextprotocol/client';
import { SkillsClient, SkillVerificationError } from '@modelcontextprotocol/client/ext/skills';

const MODERN = '2026-07-28';
const LEGACY = '2025-11-25';
const DEADLINE_MS = 60_000;
const SKILL_NAME = 'interop-skill';
const SKILL_ROOT = `skill://${SKILL_NAME}`;
const SKILL_URI = `${SKILL_ROOT}/SKILL.md`;
const TAMPERED_FILE = 'references/GUIDE.md';
const EXPECTED_TTL_MS = 60_000;
const EXPECTED_CACHE_SCOPE = 'public';
const MODERN_ONLY_KEYS = ['resultType', 'ttlMs', 'cacheScope', '_meta'];
const METHOD_NOT_FOUND = -32_601;

function argument(argv, name) {
  const index = argv.indexOf(name);
  if (index === -1 || argv[index + 1] === undefined) {
    throw new Error(`missing required argument ${name}`);
  }
  return argv[index + 1];
}

function check(condition, message) {
  if (!condition) {
    throw new Error(message);
  }
}

function show(value) {
  return JSON.stringify(value);
}

// ---------------------------------------------------------------- local fixture

/** Every regular file below `dir`, keyed by its '/'-separated relative path. */
async function localFiles(dir, prefix = '') {
  const files = new Map();
  for (const entry of await readdir(dir, { withFileTypes: true })) {
    const relative = prefix === '' ? entry.name : `${prefix}/${entry.name}`;
    if (entry.isDirectory()) {
      for (const [key, bytes] of await localFiles(path.join(dir, entry.name), relative)) {
        files.set(key, bytes);
      }
    } else if (entry.isFile()) {
      files.set(relative, new Uint8Array(await readFile(path.join(dir, entry.name))));
    }
  }
  return files;
}

function sha256(bytes) {
  return `sha256:${createHash('sha256').update(bytes).digest('hex')}`;
}

/** The percent-decoded path of a skill file URI below the skill root. */
function relativePathOf(uri) {
  check(uri.startsWith(`${SKILL_ROOT}/`), `${uri} is not below ${SKILL_ROOT}`);
  return uri
    .slice(SKILL_ROOT.length + 1)
    .split('/')
    .map((segment) => decodeURIComponent(segment))
    .join('/');
}

// ---------------------------------------------------------------- wire capture

/** Raw JSON-RPC exchanges of this client: { method, id, result?, error? } in send order. */
const wire = [];
const pendingCaptures = [];

function parseSse(text) {
  const messages = [];
  for (const event of text.split(/\r?\n\r?\n/)) {
    const data = event
      .split(/\r?\n/)
      .filter((line) => line.startsWith('data:'))
      .map((line) => line.slice(5).replace(/^ /, ''))
      .join('\n');
    if (data !== '') {
      messages.push(JSON.parse(data));
    }
  }
  return messages;
}

async function responseMessages(response) {
  const type = response.headers.get('content-type') ?? '';
  const text = await response.text();
  if (type.includes('application/json')) {
    const parsed = JSON.parse(text);
    return Array.isArray(parsed) ? parsed : [parsed];
  }
  if (type.includes('text/event-stream')) {
    return parseSse(text);
  }
  return [];
}

function capturingFetch(base) {
  return async (input, init) => {
    const response = await base(input, init);
    let sent;
    try {
      sent = typeof init?.body === 'string' ? JSON.parse(init.body) : undefined;
    } catch {
      sent = undefined;
    }
    const requests = (Array.isArray(sent) ? sent : sent === undefined ? [] : [sent])
      .filter((message) => typeof message?.method === 'string' && message.id !== undefined)
      .map((message) => ({ method: message.method, id: message.id }));
    if (requests.length > 0) {
      wire.push(...requests);
      pendingCaptures.push(
        responseMessages(response.clone()).then((messages) => {
          for (const message of messages) {
            const exchange = requests.find((request) => request.id === message?.id);
            if (exchange !== undefined) {
              if ('result' in message) exchange.result = message.result;
              if ('error' in message) exchange.error = message.error;
            }
          }
        }),
      );
    }
    return response;
  };
}

async function exchanges(method) {
  await Promise.all(pendingCaptures);
  return wire.filter((exchange) => exchange.method === method);
}

/** Each captured result of `method` has the shape of the negotiated revision. */
async function checkResultShape(method, modern, bareKeys) {
  const results = (await exchanges(method)).filter((exchange) => exchange.result !== undefined).map((exchange) => exchange.result);
  check(results.length > 0, `no ${method} result was captured on the wire`);
  for (const result of results) {
    if (modern) {
      check(result.resultType === 'complete', `${method}: 2026-07-28 result without resultType "complete": ${show(Object.keys(result))}`);
      check(
        result.ttlMs === EXPECTED_TTL_MS && result.cacheScope === EXPECTED_CACHE_SCOPE,
        `${method}: ttlMs/cacheScope ${show([result.ttlMs, result.cacheScope])}`,
      );
    } else {
      const unexpected = Object.keys(result).filter((key) => !bareKeys.includes(key));
      check(unexpected.length === 0, `${method}: legacy result carries ${show(unexpected)} (bare shape allows ${show(bareKeys)})`);
      check(MODERN_ONLY_KEYS.every((key) => !(key in result)), `${method}: legacy result carries 2026-07-28 fields`);
    }
  }
  return results.length;
}

// ---------------------------------------------------------------- cases

function checkCacheFields(label, value, modern) {
  if (modern) {
    check(
      value.ttlMs === EXPECTED_TTL_MS && value.cacheScope === EXPECTED_CACHE_SCOPE,
      `${label}: expected ttlMs ${EXPECTED_TTL_MS} and cacheScope ${EXPECTED_CACHE_SCOPE}, got ${show([value.ttlMs, value.cacheScope])}`,
    );
  } else {
    check(value.ttlMs === undefined && value.cacheScope === undefined, `${label}: legacy result carried ${show([value.ttlMs, value.cacheScope])}`);
  }
}

async function listedEntry(skills) {
  const listing = await skills.list();
  check(listing.invalid.length === 0, `skills/list had invalid entries: ${show(listing.invalid)}`);
  check(listing.skills.length === 1 && listing.skills[0].uri === SKILL_URI, `skills/list returned ${show(listing.skills.map((skill) => skill.uri))}`);
  return { listing, entry: listing.skills[0] };
}

async function verifyCase(skills, local, modern) {
  check(skills.directoryRead, 'the server did not advertise directoryRead');

  const { listing, entry } = await listedEntry(skills);
  checkCacheFields('skills/list', listing, modern);

  // The manifest lists exactly the fixture files with their sizes and the
  // SHA-256 digests this script computes itself.
  const listed = new Map(entry.resources.map((resource) => [relativePathOf(resource.uri), resource]));
  check(
    isDeepStrictEqual([...listed.keys()].toSorted(), [...local.keys()].toSorted()),
    `manifest lists ${show([...listed.keys()])}, fixture has ${show([...local.keys()])}`,
  );
  for (const [relative, resource] of listed) {
    const bytes = local.get(relative);
    check(resource.size === bytes.byteLength, `${relative}: manifest size ${resource.size}, file has ${bytes.byteLength} bytes`);
    check(resource.digest === sha256(bytes), `${relative}: manifest digest ${resource.digest}, file digest ${sha256(bytes)}`);
  }

  const got = await skills.get(SKILL_URI);
  check(isDeepStrictEqual(got.skill, entry), `skills/get returned another entry than skills/list: ${show(got.skill)}`);
  checkCacheFields('skills/get', got, modern);

  // Every file read by its path relative to the skill root and verified by
  // SkillsClient (size, digest; SKILL.md frontmatter against the entry).
  for (const relative of local.keys()) {
    const file = await skills.read(entry, relative);
    check(file.verified, `${relative} was not verified`);
    check(Buffer.from(file.bytes).equals(Buffer.from(local.get(relative))), `${relative}: bytes read differ from the fixture`);
    if (relative === 'SKILL.md') {
      check(file.mimeType === 'text/markdown', `SKILL.md served as ${file.mimeType}`);
      check(isDeepStrictEqual(file.frontmatter, entry.frontmatter), 'SKILL.md frontmatter differs from the entry');
    } else {
      check(file.frontmatter === undefined, `${relative} was treated as the manifest`);
    }
  }

  const root = await skills.readDirectory(SKILL_ROOT);
  checkCacheFields('resources/directory/read', root, modern);
  const children = new Map(root.resources.map((resource) => [relativePathOf(resource.uri), resource]));
  check(isDeepStrictEqual([...children.keys()].toSorted(), ['Q&A.md', 'SKILL.md', 'references']), `skill root lists ${show([...children.keys()])}`);
  check(children.get('references').mimeType === 'inode/directory', `references has MIME type ${children.get('references').mimeType}`);
  check(children.get('SKILL.md').mimeType === 'text/markdown', `SKILL.md has MIME type ${children.get('SKILL.md').mimeType}`);
  const references = await skills.readDirectory(`${SKILL_ROOT}/references`);
  check(
    isDeepStrictEqual(
      references.resources.map((resource) => relativePathOf(resource.uri)),
      ['references/GUIDE.md'],
    ),
    `references lists ${show(references.resources)}`,
  );

  // The skill root has three children and the server pages by two, so the
  // client walked a cursor.
  const directoryPages = await checkResultShape('resources/directory/read', modern, ['resources', 'nextCursor']);
  check(directoryPages === 3, `expected 3 resources/directory/read pages (2 for the root, 1 for references), got ${directoryPages}`);
  await checkResultShape('skills/list', modern, ['skills', 'nextCursor']);
  await checkResultShape('skills/get', modern, ['skill']);
  return { files: [...local.keys()], directoryPages };
}

async function noDirectoryReadCase(client, skills) {
  check(!skills.directoryRead, 'the server advertised directoryRead');
  await listedEntry(skills);

  let refused;
  try {
    await skills.readDirectory(SKILL_ROOT);
  } catch (error) {
    refused = error;
  }
  check(
    refused instanceof SdkError && refused.code === SdkErrorCode.CapabilityNotSupported,
    `readDirectory was not refused as unsupported: ${refused}`,
  );
  check((await exchanges('resources/directory/read')).length === 0, 'SkillsClient sent resources/directory/read');

  // The server does not serve the method either.
  const passthrough = { '~standard': { version: 1, vendor: 'l4-interop', validate: (value) => ({ value }) } };
  let rawError;
  try {
    await client.request({ method: 'resources/directory/read', params: { uri: SKILL_ROOT } }, passthrough);
  } catch (error) {
    rawError = error;
  }
  const [raw] = await exchanges('resources/directory/read');
  check(raw?.result === undefined && raw?.error?.code === METHOD_NOT_FOUND, `raw resources/directory/read was answered with ${show(raw)}`);
  check(rawError !== undefined, 'raw resources/directory/read resolved');
  return { refusedCode: refused.code, serverErrorCode: raw.error.code };
}

async function tamperedCase(skills, local) {
  const { entry } = await listedEntry(skills);

  let refused;
  let returned;
  try {
    returned = await skills.read(entry, TAMPERED_FILE);
  } catch (error) {
    refused = error;
  }
  check(returned === undefined, `${TAMPERED_FILE} was returned to the caller`);
  check(refused instanceof SkillVerificationError && refused.reason === 'digest', `${TAMPERED_FILE} was not refused for its digest: ${refused}`);

  // The refusal is the client's: the server did answer, with other bytes of the same length.
  const reads = (await exchanges('resources/read')).filter((exchange) => exchange.result !== undefined);
  check(reads.length === 1, `expected one resources/read result, got ${reads.length}`);
  const [content] = reads[0].result.contents;
  const served = Buffer.from(content.text, 'utf8');
  const expected = Buffer.from(local.get(TAMPERED_FILE));
  check(served.length === expected.length && !served.equals(expected), 'the server did not serve altered bytes of the same length');
  return { reason: refused.reason };
}

// ---------------------------------------------------------------- main

async function main() {
  const argv = process.argv.slice(2);
  const url = new URL(argument(argv, '--url'));
  const protocol = argument(argv, '--protocol');
  const skillsDir = argument(argv, '--skills-dir');
  const testCase = argument(argv, '--case');
  check(protocol === MODERN || protocol === LEGACY, `unsupported --protocol ${protocol}`);
  const modern = protocol === MODERN;
  const local = await localFiles(path.join(skillsDir, SKILL_NAME));

  const client = new Client(
    { name: 'ts-skills-interop-client', version: '1.0.0' },
    modern ? { versionNegotiation: { mode: { pin: MODERN } } } : {},
  );
  const transport = new StreamableHTTPClientTransport(url, { fetch: capturingFetch(globalThis.fetch) });
  await client.connect(transport);
  try {
    check(client.getProtocolEra() === (modern ? 'modern' : 'legacy'), `negotiated era ${client.getProtocolEra()}`);
    check(client.getNegotiatedProtocolVersion() === protocol, `negotiated ${client.getNegotiatedProtocolVersion()}, expected ${protocol}`);

    const skills = new SkillsClient(client);
    check(skills.supported, 'the server did not advertise io.modelcontextprotocol/skills');

    let detail;
    if (testCase === 'verify') {
      detail = await verifyCase(skills, local, modern);
    } else if (testCase === 'no-directory-read') {
      detail = await noDirectoryReadCase(client, skills);
    } else if (testCase === 'tampered') {
      detail = await tamperedCase(skills, local);
    } else {
      throw new Error(`unknown --case ${testCase}`);
    }
    console.log(JSON.stringify({ result: 'ok', case: testCase, protocol: client.getNegotiatedProtocolVersion(), ...detail }));
  } finally {
    await client.close();
  }
}

const deadline = setTimeout(() => {
  console.error(`ts_skills_client: no result within ${DEADLINE_MS} ms`);
  process.exit(2);
}, DEADLINE_MS);

main().then(
  () => {
    clearTimeout(deadline);
  },
  (error) => {
    console.error(`ts_skills_client failed: ${error instanceof Error ? error.stack : String(error)}`);
    process.exit(1);
  },
);
