// Streamable HTTP server built on the pinned TypeScript MCP SDK
// (@modelcontextprotocol/server, @modelcontextprotocol/node) for the L4
// interop lane. It serves both protocol eras from one endpoint
// (createMcpHandler) on 127.0.0.1, prints its URL once listening, and exits
// when stdin closes or on SIGTERM/SIGINT.
//
// Usage: node ts_server.mjs [--port <port>]   (default 0: ephemeral port)

import { createServer } from 'node:http';
import { createMcpHandler, McpServer } from '@modelcontextprotocol/server';
import { localhostHostValidation, localhostOriginValidation, toNodeHandler } from '@modelcontextprotocol/node';

const SERVER_NAME = 'ts-interop-server';
const TOOL_NAME = 'ts_interop_echo';

function parsePort(argv) {
  const index = argv.indexOf('--port');
  if (index === -1) {
    return 0;
  }
  const port = Number.parseInt(argv[index + 1] ?? '', 10);
  if (!Number.isInteger(port) || port < 0 || port > 65535) {
    throw new Error(`invalid --port value: ${argv[index + 1]}`);
  }
  return port;
}

const handler = createMcpHandler(({ era }) => {
  const server = new McpServer({ name: SERVER_NAME, version: '1.0.0' });
  server.registerTool(TOOL_NAME, { description: 'Echo tool of the TypeScript interop server' }, async () => ({
    content: [{ type: 'text', text: `ts interop echo (${era} era)` }],
  }));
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

httpServer.listen(parsePort(process.argv.slice(2)), '127.0.0.1', () => {
  const { port } = httpServer.address();
  console.log(`ts interop server listening on http://127.0.0.1:${port}/mcp`);
});
