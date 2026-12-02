// Client built on the pinned TypeScript MCP SDK (@modelcontextprotocol/client)
// for the L4 interop lane: connects over Streamable HTTP pinned to protocol
// revision 2026-07-28, lists tools, and fails unless the expected tool is
// advertised. The bearer token, when needed, comes from the
// MCP_INTEROP_BEARER_TOKEN environment variable (never from argv).
//
// Usage: node ts_client_list_tools.mjs --url <endpoint> --expect-tool <name>

import { Client, StreamableHTTPClientTransport } from '@modelcontextprotocol/client';

const PROTOCOL_VERSION = '2026-07-28';
const DEADLINE_MS = 60_000;

function argument(argv, name) {
  const index = argv.indexOf(name);
  if (index === -1 || argv[index + 1] === undefined) {
    throw new Error(`missing required argument ${name}`);
  }
  return argv[index + 1];
}

async function main() {
  const argv = process.argv.slice(2);
  const url = new URL(argument(argv, '--url'));
  const expectedTool = argument(argv, '--expect-tool');
  const token = process.env.MCP_INTEROP_BEARER_TOKEN;

  const client = new Client(
    { name: 'ts-interop-client', version: '1.0.0' },
    { versionNegotiation: { mode: { pin: PROTOCOL_VERSION } } },
  );
  const transport = new StreamableHTTPClientTransport(url, token ? { authProvider: { token: async () => token } } : {});
  await client.connect(transport);
  try {
    if (client.getProtocolEra() !== 'modern') {
      throw new Error(`expected the modern (2026-07-28) era, got ${client.getProtocolEra()}`);
    }
    const { tools } = await client.listTools();
    const names = tools.map((tool) => tool.name);
    if (!names.includes(expectedTool)) {
      throw new Error(`tools/list did not advertise ${expectedTool}; got ${JSON.stringify(names)}`);
    }
    console.log(
      JSON.stringify({ result: 'ok', era: client.getProtocolEra(), server: client.getServerVersion() ?? null, tools: names }),
    );
  } finally {
    await client.close();
  }
}

const deadline = setTimeout(() => {
  console.error(`ts_client_list_tools: no result within ${DEADLINE_MS} ms`);
  process.exit(2);
}, DEADLINE_MS);

main().then(
  () => {
    clearTimeout(deadline);
  },
  (error) => {
    console.error(`ts_client_list_tools failed: ${error instanceof Error ? error.stack : String(error)}`);
    process.exit(1);
  },
);
