// Tasks requester built on the pinned TypeScript ext-tasks package
// (@modelcontextprotocol/ext-tasks 0.2.3, V2 = io.modelcontextprotocol/tasks on
// protocol revision 2026-07-28) and @modelcontextprotocol/client, run against
// the C++ tasks server fixture over Streamable HTTP.
//
// The package drives every task: createTaskSessionFromClient() with the
// rawDispatch and v2RequestFraming a 2026-07-28 Tasks server needs, callTool()
// and settle() (it polls tasks/get, answers inputRequests through
// onInputRequest and tasks/update, and cancels with tasks/cancel). This script
// supplies only the host side the package asks for: rawDispatch posts the
// framed request with a JSON-RPC id and the standard headers (Mcp-Method, and
// Mcp-Name for tools/call); it forwards the package's per-request headers
// unchanged and never sets Mcp-Name on tasks/* itself. A fetch wrapper records
// every HTTP exchange, so each case also checks the wire.
//
// Usage: node ts_tasks_client.mjs --url <endpoint> --case <case>
//
// Cases (the C++ fixture's tools are listed in cpp_conformance_tasks_server_fixture.cpp):
//   lifecycle          an immediate result, a task polled to completion, a tool
//                      error that completes with isError
//   input              in-task input over tasks/update (one key, two keys) and
//                      multi round-trip input before the task is created
//   cancel             tasks/cancel on a running task, then again (idempotent)
//   failed             a JSON-RPC error fails the task
//   mcp-name           Mcp-Name: <taskId> on tasks/get, tasks/update, tasks/cancel
//   mcp-name-mismatch  the server refuses a missing or wrong Mcp-Name (-32020)
//                      and the task is not touched
//   undeclared         a requester without the extension gets no task, -32021
//                      for a task-required tool and for tasks/get
//   unknown-task       tasks/get, tasks/update, tasks/cancel on an unknown id: -32602
//
// Exit status: 0 pass, 1 failure, 2 no result within the deadline.

import { isDeepStrictEqual } from 'node:util';

import { Client, ProtocolError, StreamableHTTPClientTransport } from '@modelcontextprotocol/client';
import {
  DispatchError,
  JsonRpcResponseError,
  TaskFailedError,
  createTaskSessionFromClient,
  resultFromTaskOutcome,
} from '@modelcontextprotocol/ext-tasks/client';

const MODERN = '2026-07-28';
const DEADLINE_MS = 90_000;
const TASKS_EXTENSION_ID = 'io.modelcontextprotocol/tasks';
const PROTOCOL_VERSION_META = 'io.modelcontextprotocol/protocolVersion';
const CLIENT_INFO_META = 'io.modelcontextprotocol/clientInfo';
const CLIENT_CAPABILITIES_META = 'io.modelcontextprotocol/clientCapabilities';
const CLIENT_INFO = { name: 'ts-ext-tasks-interop-client', version: '1.0.0' };
// Elicitation is declared because the fixture's input tools ask for form input.
const CLIENT_CAPABILITIES = { elicitation: {} };
const TASK_METHODS = ['tasks/get', 'tasks/update', 'tasks/cancel'];
const HEADER_MISMATCH = -32_020;
const MISSING_REQUIRED_CLIENT_CAPABILITY = -32_021;
const INVALID_PARAMS = -32_602;
const INTERNAL_ERROR = -32_603;
const HTTP_OK = 200;
const HTTP_BAD_REQUEST = 400;
// The fixture's ToolTaskOptions / ServerConfiguration values.
const EXPECTED_TTL_MS = 300_000;
const EXPECTED_POLL_INTERVAL_MS = 250;
const ENVELOPE_FIELDS = ['taskId', 'status', 'result', 'error', 'inputRequests'];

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

// ---------------------------------------------------------------- wire capture

/**
 * Every JSON-RPC request sent over HTTP, in send order:
 * { origin: 'sdk' | 'ext-tasks' | 'probe', method, id, params, headers, packageHeaders?, status, message }.
 * `headers` are the request headers on the wire (lower-case names); `packageHeaders`
 * are the per-request headers ext-tasks handed to rawDispatch.
 */
const wire = [];
const pendingCaptures = [];
/** Request ids rawDispatch issued, with the headers ext-tasks supplied for them. */
const dispatched = new Map();
let nextRawId = 0;

function headerRecord(headers) {
  const record = {};
  for (const [name, value] of new Headers(headers ?? {}).entries()) {
    record[name.toLowerCase()] = value;
  }
  return record;
}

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
  if (type.includes('application/json') && text !== '') {
    const parsed = JSON.parse(text);
    return Array.isArray(parsed) ? parsed : [parsed];
  }
  if (type.includes('text/event-stream')) {
    return parseSse(text);
  }
  return [];
}

/** The response to request `id` among `messages`; an error with id null when the server could not echo it. */
function replyTo(messages, id) {
  return messages.find((message) => message?.id === id) ?? messages.find((message) => message?.id === null && 'error' in message);
}

function capturingFetch(base) {
  return async (input, init = {}) => {
    const response = await base(input, init);
    let sent;
    try {
      sent = typeof init.body === 'string' ? JSON.parse(init.body) : undefined;
    } catch {
      sent = undefined;
    }
    if (typeof sent?.method === 'string' && sent.id !== undefined) {
      const raw = dispatched.get(sent.id);
      const exchange = {
        origin: raw === undefined ? (String(sent.id).startsWith('probe-') ? 'probe' : 'sdk') : 'ext-tasks',
        method: sent.method,
        id: sent.id,
        params: sent.params,
        headers: headerRecord(init.headers),
        ...(raw === undefined ? {} : { packageHeaders: raw.packageHeaders }),
        status: response.status,
      };
      wire.push(exchange);
      pendingCaptures.push(
        responseMessages(response.clone()).then((messages) => {
          exchange.message = replyTo(messages, sent.id);
        }),
      );
    }
    return response;
  };
}

const wireFetch = capturingFetch(globalThis.fetch);

async function exchanges(predicate = () => true) {
  await Promise.all(pendingCaptures);
  return wire.filter(predicate);
}

async function exchangesOf(method, origin = 'ext-tasks') {
  return exchanges((exchange) => exchange.method === method && exchange.origin === origin);
}

// ---------------------------------------------------------------- host side of ext-tasks

function frame(params, capabilities) {
  return {
    ...params,
    _meta: {
      [PROTOCOL_VERSION_META]: MODERN,
      [CLIENT_INFO_META]: CLIENT_INFO,
      [CLIENT_CAPABILITIES_META]: capabilities,
    },
  };
}

/** Standard request headers of a 2026-07-28 POST (SEP-2243), as an SDK transport sends them. */
function standardHeaders(method) {
  return {
    'content-type': 'application/json',
    accept: 'application/json, text/event-stream',
    'mcp-protocol-version': MODERN,
    'mcp-method': method,
  };
}

async function post(url, message, headers, signal) {
  const response = await wireFetch(url, { method: 'POST', headers, body: JSON.stringify(message), signal });
  return { status: response.status, reply: replyTo(await responseMessages(response), message.id) };
}

/**
 * rawDispatch for createTaskSessionFromClient: the host owns request ids and
 * response matching. `request` is the package's framed { method, params }.
 */
function rawDispatcher(url) {
  return async (request, options = {}) => {
    nextRawId += 1;
    const id = `ext-tasks-${nextRawId}`;
    const packageHeaders = headerRecord(options.context?.headers);
    dispatched.set(id, { packageHeaders });
    const headers = standardHeaders(request.method);
    if (request.method === 'tools/call' && typeof request.params?.name === 'string') {
      headers['mcp-name'] = request.params.name;
    }
    Object.assign(headers, packageHeaders);
    const { status, reply } = await post(url, { jsonrpc: '2.0', id, ...request }, headers, options.signal);
    if (reply === undefined) {
      throw new DispatchError(`no JSON-RPC response to ${request.method} (HTTP ${status})`);
    }
    if ('error' in reply) {
      return { kind: 'error', error: reply.error };
    }
    return { kind: 'result', result: reply.result };
  };
}

/** Input requests the package routed to the application, with their context. */
const inputLog = [];

/** Answers the fixture's elicitation requests by the field they ask for. */
async function answerInput(request, context) {
  inputLog.push({ kind: request.kind, scope: context.scope, delivery: context.delivery, taskId: context.taskId, inputId: context.inputId, params: request.params });
  check(request.kind === 'elicitation', `unexpected input request kind ${request.kind}`);
  const fields = Object.keys(request.params?.requestedSchema?.properties ?? {});
  const content = {};
  for (const field of fields) {
    content[field] = field === 'confirm' ? true : 'Ada';
  }
  return { action: 'accept', content };
}

const backgroundErrors = [];

async function connect(url) {
  const client = new Client(CLIENT_INFO, { capabilities: CLIENT_CAPABILITIES, versionNegotiation: { mode: { pin: MODERN } } });
  await client.connect(new StreamableHTTPClientTransport(url, { fetch: wireFetch }));
  check(client.getProtocolEra() === 'modern', `negotiated era ${client.getProtocolEra()}, expected modern`);
  check(client.getNegotiatedProtocolVersion() === MODERN, `negotiated ${client.getNegotiatedProtocolVersion()}, expected ${MODERN}`);
  return client;
}

async function openSession(url) {
  const client = await connect(url);
  check(
    isDeepStrictEqual(client.getServerCapabilities()?.extensions?.[TASKS_EXTENSION_ID], {}),
    `server/discover did not advertise ${TASKS_EXTENSION_ID}: ${show(client.getServerCapabilities())}`,
  );
  const session = createTaskSessionFromClient(client, {
    endpointId: 'cpp-tasks-fixture',
    rawDispatch: rawDispatcher(url),
    v2RequestFraming: { protocolVersion: MODERN, clientInfo: CLIENT_INFO, clientCapabilities: CLIENT_CAPABILITIES },
    onInputRequest: answerInput,
    onError: (error) => backgroundErrors.push(error),
  });
  const { capabilities } = session;
  check(capabilities.execution && capabilities.cancellation && capabilities.inputResponses, `V2 task capabilities not negotiated: ${show(capabilities)}`);
  return { client, session };
}

// ---------------------------------------------------------------- checks

function firstText(result) {
  return result?.content?.[0]?.text;
}

/** The raw CreateTaskResult of the tools/call that created `taskId`. */
async function createTaskResultOf(taskId) {
  const calls = await exchangesOf('tools/call');
  const created = calls.find((exchange) => exchange.message?.result?.taskId === taskId);
  check(created !== undefined, `no tools/call response created task ${taskId}`);
  return created.message.result;
}

function checkCreateTaskResult(created) {
  check(created.resultType === 'task', `CreateTaskResult.resultType ${show(created.resultType)}`);
  check(!('task' in created) && !('result' in created) && !('inputRequests' in created), `CreateTaskResult is not flat: ${show(created)}`);
  check(created.status === 'working', `CreateTaskResult.status ${show(created.status)}`);
  check(created.ttlMs === EXPECTED_TTL_MS, `CreateTaskResult.ttlMs ${show(created.ttlMs)}, expected ${EXPECTED_TTL_MS}`);
  check(created.pollIntervalMs === EXPECTED_POLL_INTERVAL_MS, `CreateTaskResult.pollIntervalMs ${show(created.pollIntervalMs)}, expected ${EXPECTED_POLL_INTERVAL_MS}`);
  check(typeof created.createdAt === 'string' && typeof created.lastUpdatedAt === 'string', `CreateTaskResult timestamps: ${show(created)}`);
}

/** Raw tasks/get results the package received for `taskId`, in order. */
async function polledStates(taskId) {
  const gets = await exchangesOf('tasks/get');
  return gets.filter((exchange) => exchange.params?.taskId === taskId && exchange.message?.result !== undefined).map((exchange) => exchange.message.result);
}

/**
 * Every tasks/* request ext-tasks sent carried Mcp-Name: <params.taskId>, supplied by the package,
 * and (unless `served` is false) the server answered it with HTTP 200.
 */
async function checkTaskRouting(required = [], { served = true } = {}) {
  const sent = await exchanges((exchange) => exchange.origin === 'ext-tasks' && TASK_METHODS.includes(exchange.method));
  for (const method of required) {
    check(sent.some((exchange) => exchange.method === method), `ext-tasks sent no ${method}`);
  }
  for (const exchange of sent) {
    const taskId = exchange.params?.taskId;
    check(typeof taskId === 'string', `${exchange.method} without params.taskId`);
    check(exchange.headers['mcp-name'] === taskId, `${exchange.method} carried Mcp-Name ${show(exchange.headers['mcp-name'])}, expected ${show(taskId)}`);
    check(exchange.packageHeaders?.['mcp-name'] === taskId, `${exchange.method}: Mcp-Name was not supplied by ext-tasks (${show(exchange.packageHeaders)})`);
    check(exchange.headers['mcp-method'] === exchange.method, `${exchange.method} carried Mcp-Method ${show(exchange.headers['mcp-method'])}`);
    check(
      isDeepStrictEqual(exchange.params?._meta?.[CLIENT_CAPABILITIES_META]?.extensions?.[TASKS_EXTENSION_ID], {}),
      `${exchange.method} did not declare ${TASKS_EXTENSION_ID} in _meta`,
    );
    check(!served || exchange.status === HTTP_OK, `${exchange.method} got HTTP ${exchange.status}: ${show(exchange.message)}`);
  }
  const counts = {};
  for (const exchange of sent) {
    counts[exchange.method] = (counts[exchange.method] ?? 0) + 1;
  }
  return counts;
}

function checkCompleteAck(label, result) {
  check(result?.resultType === 'complete', `${label} ack resultType ${show(result?.resultType)}`);
  const offenders = ENVELOPE_FIELDS.filter((field) => field in result);
  check(offenders.length === 0, `${label} ack carries task fields ${offenders.join(', ')}`);
}

async function runTask(session, name, args) {
  const execution = await session.callTool(name, args);
  check(execution.kind === 'task', `${name} returned ${execution.kind}, expected a task`);
  const { outcome } = await execution.settle();
  return { execution, outcome, taskId: execution.handle.taskId };
}

// ---------------------------------------------------------------- cases

async function lifecycleCase(url) {
  const { client, session } = await openSession(url);
  try {
    const greet = await session.callTool('greet', { name: 'interop' });
    check(greet.kind === 'immediate', `greet returned ${greet.kind}, expected an immediate result`);
    const greeting = resultFromTaskOutcome((await greet.settle()).outcome);
    check(firstText(greeting) === 'Hello, interop!', `greet result ${show(greeting)}`);

    const computed = await runTask(session, 'slow_compute', { seconds: 1, label: 'l4' });
    checkCreateTaskResult(await createTaskResultOf(computed.taskId));
    const result = resultFromTaskOutcome(computed.outcome);
    check(/^slow_compute l4 finished/.test(firstText(result) ?? ''), `slow_compute result ${show(result)}`);
    check(computed.outcome.task?.status === 'completed', `slow_compute terminal task ${show(computed.outcome.task)}`);
    const states = await polledStates(computed.taskId);
    check(states[0]?.status === 'working', `first tasks/get of slow_compute was ${show(states[0]?.status)}, expected working`);
    const last = states.at(-1);
    check(last?.status === 'completed' && last.resultType === 'complete' && firstText(last.result) === firstText(result), `last tasks/get ${show(last)}`);
    check(!('error' in last), 'a completed task carries error');
    const gets = (await exchangesOf('tasks/get')).filter((exchange) => exchange.params?.taskId === computed.taskId);
    check(gets.length >= 2, `slow_compute was polled ${gets.length} times`);

    const failing = await runTask(session, 'failing_job', {});
    const toolError = resultFromTaskOutcome(failing.outcome);
    check(toolError.isError === true, `failing_job result ${show(toolError)}, expected isError`);
    check(failing.outcome.task?.status === 'completed', `failing_job terminal task ${show(failing.outcome.task)}, expected completed`);

    const routing = await checkTaskRouting(['tasks/get']);
    return { greeting: firstText(greeting), slowCompute: firstText(result), polls: gets.length, failingJob: firstText(toolError), routing };
  } finally {
    await session.close();
    await client.close();
  }
}

async function inputCase(url) {
  const { client, session } = await openSession(url);
  try {
    const confirm = await runTask(session, 'confirm_delete', { filename: 'report.txt' });
    check(firstText(resultFromTaskOutcome(confirm.outcome)) === 'Deleted report.txt', `confirm_delete outcome ${show(confirm.outcome)}`);
    const parked = (await polledStates(confirm.taskId)).find((state) => state.status === 'input_required');
    check(parked !== undefined, 'confirm_delete was never input_required on tasks/get');
    check(isDeepStrictEqual(Object.keys(parked.inputRequests), ['confirm']) && parked.inputRequests.confirm.method === 'elicitation/create', `inputRequests ${show(parked.inputRequests)}`);

    const multi = await runTask(session, 'multi_input', {});
    check(firstText(resultFromTaskOutcome(multi.outcome)) === 'multi_input: Ada confirmed', `multi_input outcome ${show(multi.outcome)}`);
    const multiParked = (await polledStates(multi.taskId)).find((state) => state.status === 'input_required');
    check(multiParked !== undefined && Object.keys(multiParked.inputRequests).sort().join(',') === 'confirm,name', `multi_input inputRequests ${show(multiParked)}`);

    const updates = await exchangesOf('tasks/update');
    for (const [taskId, keys] of [
      [confirm.taskId, 'confirm'],
      [multi.taskId, 'confirm,name'],
    ]) {
      const sent = updates.filter((exchange) => exchange.params?.taskId === taskId);
      check(sent.length >= 1, `no tasks/update for ${taskId}`);
      check(sent.flatMap((exchange) => Object.keys(exchange.params.inputResponses)).sort().join(',') === keys, `tasks/update keys for ${taskId}: ${show(sent.map((exchange) => exchange.params))}`);
      for (const exchange of sent) {
        checkCompleteAck('tasks/update', exchange.message?.result);
      }
    }

    // Multi round-trip input on tools/call, then the task (MRTR before task creation).
    const composed = await runTask(session, 'test_tool_with_task', {});
    check(firstText(resultFromTaskOutcome(composed.outcome)) === 'Hello, Ada! The task is done.', `test_tool_with_task outcome ${show(composed.outcome)}`);
    const rounds = (await exchangesOf('tools/call')).filter((exchange) => exchange.params?.name === 'test_tool_with_task');
    check(rounds.length === 2, `test_tool_with_task took ${rounds.length} tools/call rounds, expected 2`);
    const first = rounds[0].message?.result;
    check(first?.resultType === 'input_required' && 'user_name' in (first.inputRequests ?? {}) && !('taskId' in first), `round 1 ${show(first)}`);
    check('user_name' in (rounds[1].params.inputResponses ?? {}), `round 2 params ${show(rounds[1].params)}`);
    checkCreateTaskResult(rounds[1].message?.result);

    const deliveries = inputLog.map((entry) => `${entry.scope}/${entry.delivery}`);
    check(deliveries.filter((delivery) => delivery === 'task/task-update').length === 3, `task input deliveries ${show(deliveries)}`);
    check(deliveries.filter((delivery) => delivery === 'request/request-retry').length === 1, `request input deliveries ${show(deliveries)}`);
    const routing = await checkTaskRouting(['tasks/get', 'tasks/update']);
    return { inputs: inputLog.map(({ scope, delivery, inputId }) => ({ scope, delivery, inputId })), routing };
  } finally {
    await session.close();
    await client.close();
  }
}

async function cancelCase(url) {
  const { client, session } = await openSession(url);
  try {
    const execution = await session.callTool('slow_compute', { seconds: 60, label: 'cancel' });
    check(execution.kind === 'task', `slow_compute returned ${execution.kind}`);
    const { taskId } = execution.handle;
    await execution.cancel();
    const { outcome } = await execution.settle();
    check(outcome.status === 'cancelled', `outcome after cancel ${show(outcome)}`);

    const controller = session.task(taskId);
    const view = await controller.snapshot();
    check(view.status === 'cancelled', `server status after cancel ${show(view.status)}`);
    check(!('result' in view.raw) && !('error' in view.raw), `cancelled task carries a result or error: ${show(view.raw)}`);
    // Idempotent: cancelling the terminal task is acknowledged again.
    await controller.cancel();
    const cancels = (await exchangesOf('tasks/cancel')).filter((exchange) => exchange.params?.taskId === taskId);
    check(cancels.length === 2, `${cancels.length} tasks/cancel sent, expected 2`);
    for (const exchange of cancels) {
      checkCompleteAck('tasks/cancel', exchange.message?.result);
    }
    const after = await controller.snapshot();
    check(after.status === 'cancelled', `status after the second cancel ${show(after.status)}`);
    const routing = await checkTaskRouting(['tasks/get', 'tasks/cancel']);
    return { taskId, status: after.status, routing };
  } finally {
    await session.close();
    await client.close();
  }
}

async function failedCase(url) {
  const { client, session } = await openSession(url);
  try {
    const { outcome, taskId } = await runTask(session, 'protocol_error_job', {});
    check(outcome.status === 'failed', `protocol_error_job outcome ${show(outcome)}`);
    check(outcome.error instanceof TaskFailedError, `failure is ${outcome.error?.constructor?.name}`);
    check(outcome.error.code === INTERNAL_ERROR, `failure code ${show(outcome.error.code)}, expected ${INTERNAL_ERROR}`);
    check(/protocol_error_job: internal failure/.test(outcome.error.message), `failure message ${show(outcome.error.message)}`);
    const last = (await polledStates(taskId)).at(-1);
    check(last?.status === 'failed' && !('result' in last), `last tasks/get ${show(last)}`);
    check(last.error?.code === INTERNAL_ERROR && typeof last.error.message === 'string', `failed task error ${show(last.error)}`);
    check(last.statusMessage === 'protocol_error_job failed with a protocol error', `failed task statusMessage ${show(last.statusMessage)}`);
    const routing = await checkTaskRouting(['tasks/get']);
    return { code: outcome.error.code, message: outcome.error.message, routing };
  } finally {
    await session.close();
    await client.close();
  }
}

async function mcpNameCase(url) {
  const { client, session } = await openSession(url);
  try {
    const confirm = await runTask(session, 'confirm_delete', { filename: 'routing.txt' });
    check(confirm.outcome.status === 'completed', `confirm_delete outcome ${show(confirm.outcome)}`);
    const running = await session.callTool('slow_compute', { seconds: 60, label: 'routing' });
    check(running.kind === 'task', `slow_compute returned ${running.kind}`);
    await running.cancel();
    const routing = await checkTaskRouting(TASK_METHODS);
    const routed = await exchanges((exchange) => exchange.origin === 'ext-tasks' && TASK_METHODS.includes(exchange.method));
    return { routing, sample: routed.slice(0, 3).map((exchange) => ({ method: exchange.method, mcpName: exchange.headers['mcp-name'], taskId: exchange.params.taskId })) };
  } finally {
    await session.close();
    await client.close();
  }
}

/** A tasks/* request built here (not by ext-tasks), with full framing; only `headers` vary. */
async function probe(url, method, params, { mcpName, declareTasks = true } = {}) {
  const capabilities = declareTasks ? { ...CLIENT_CAPABILITIES, extensions: { [TASKS_EXTENSION_ID]: {} } } : CLIENT_CAPABILITIES;
  const headers = standardHeaders(method);
  if (mcpName !== undefined) {
    headers['mcp-name'] = mcpName;
  }
  nextRawId += 1;
  return post(url, { jsonrpc: '2.0', id: `probe-${nextRawId}`, method, params: frame(params, capabilities) }, headers);
}

function checkRefused(label, { status, reply }, code, httpStatus) {
  check(reply?.error?.code === code, `${label}: expected JSON-RPC error ${code}, got HTTP ${status} ${show(reply)}`);
  if (httpStatus !== undefined) {
    check(status === httpStatus, `${label}: expected HTTP ${httpStatus}, got ${status}`);
  }
}

async function mcpNameMismatchCase(url) {
  const { client, session } = await openSession(url);
  try {
    const running = await session.callTool('slow_compute', { seconds: 60, label: 'mismatch' });
    check(running.kind === 'task', `slow_compute returned ${running.kind}`);
    const { taskId } = running.handle;

    checkRefused('tasks/cancel with a wrong Mcp-Name', await probe(url, 'tasks/cancel', { taskId }, { mcpName: 'not-this-task' }), HEADER_MISMATCH, HTTP_BAD_REQUEST);
    checkRefused('tasks/cancel without Mcp-Name', await probe(url, 'tasks/cancel', { taskId }), HEADER_MISMATCH, HTTP_BAD_REQUEST);
    checkRefused('tasks/get with a wrong Mcp-Name', await probe(url, 'tasks/get', { taskId }, { mcpName: 'not-this-task' }), HEADER_MISMATCH, HTTP_BAD_REQUEST);
    checkRefused('tasks/update without Mcp-Name', await probe(url, 'tasks/update', { taskId, inputResponses: {} }), HEADER_MISMATCH, HTTP_BAD_REQUEST);

    // The refused cancellations had no effect: the task is still running.
    const view = await session.task(taskId).snapshot();
    check(view.status === 'working', `task status after refused cancellations ${show(view.status)}, expected working`);
    // Control: the same probe with the right header is served.
    const accepted = await probe(url, 'tasks/get', { taskId }, { mcpName: taskId });
    check(accepted.status === HTTP_OK && accepted.reply?.result?.taskId === taskId, `tasks/get with the right Mcp-Name: HTTP ${accepted.status} ${show(accepted.reply)}`);
    await running.cancel();
    return { taskId, statusAfterRefusals: view.status };
  } finally {
    await session.close();
    await client.close();
  }
}

async function undeclaredCase(url) {
  // A plain SDK client: no ext-tasks session, so no request declares the extension.
  const client = await connect(url);
  try {
    const plain = await client.callTool({ name: 'slow_compute', arguments: { seconds: 0, label: 'plain' } });
    check(/^slow_compute plain finished/.test(firstText(plain) ?? ''), `slow_compute without the extension: ${show(plain)}`);
    const call = (await exchanges((exchange) => exchange.method === 'tools/call' && exchange.params?.name === 'slow_compute')).at(-1);
    check(call?.origin === 'sdk', 'the plain slow_compute call was not sent by the SDK client');
    check(call.params?._meta?.[CLIENT_CAPABILITIES_META]?.extensions?.[TASKS_EXTENSION_ID] === undefined, `the plain client declared the extension: ${show(call.params?._meta)}`);
    const raw = call.message?.result;
    check(raw !== undefined && raw.resultType !== 'task' && !('taskId' in raw), `a request without the extension got a task: ${show(raw)}`);

    let refusal;
    try {
      await client.callTool({ name: 'failing_job', arguments: {} });
    } catch (error) {
      refusal = error;
    }
    check(refusal instanceof ProtocolError, `failing_job without the extension: ${refusal === undefined ? 'a result' : String(refusal)}`);
    check(refusal.code === MISSING_REQUIRED_CLIENT_CAPABILITY, `failing_job refusal code ${refusal.code}`);
    check(isDeepStrictEqual(refusal.data?.requiredCapabilities?.extensions?.[TASKS_EXTENSION_ID], {}), `failing_job refusal data ${show(refusal.data)}`);

    checkRefused('tasks/get without the extension', await probe(url, 'tasks/get', { taskId: 'any-task' }, { mcpName: 'any-task', declareTasks: false }), MISSING_REQUIRED_CLIENT_CAPABILITY);
    const created = await exchanges((exchange) => exchange.message?.result?.resultType === 'task');
    check(created.length === 0, `a task was created: ${show(created.map((exchange) => exchange.message.result))}`);
    return { plain: firstText(plain), refusal: { code: refusal.code, data: refusal.data } };
  } finally {
    await client.close();
  }
}

async function unknownTaskCase(url) {
  const { client, session } = await openSession(url);
  try {
    const controller = session.task('tasks-l4-unknown-task');
    const refusals = {};
    for (const [method, operation] of [
      ['tasks/get', () => controller.snapshot()],
      ['tasks/update', () => controller.update({ unknown: { action: 'cancel' } })],
      ['tasks/cancel', () => controller.cancel()],
    ]) {
      let failure;
      try {
        await operation();
      } catch (error) {
        failure = error;
      }
      check(failure instanceof JsonRpcResponseError, `${method} on an unknown task: ${failure === undefined ? 'accepted' : String(failure)}`);
      check(failure.code === INVALID_PARAMS, `${method} on an unknown task: code ${failure.code}, expected ${INVALID_PARAMS}`);
      refusals[method] = failure.code;
    }
    // The refusals carry the task id as Mcp-Name, so -32602 is about the id, not the header.
    await checkTaskRouting(TASK_METHODS, { served: false });
    return { refusals };
  } finally {
    await session.close();
    await client.close();
  }
}

// ---------------------------------------------------------------- main

const CASES = {
  lifecycle: lifecycleCase,
  input: inputCase,
  cancel: cancelCase,
  failed: failedCase,
  'mcp-name': mcpNameCase,
  'mcp-name-mismatch': mcpNameMismatchCase,
  undeclared: undeclaredCase,
  'unknown-task': unknownTaskCase,
};

async function main() {
  const argv = process.argv.slice(2);
  const url = new URL(argument(argv, '--url'));
  const testCase = argument(argv, '--case');
  const run = CASES[testCase];
  check(run !== undefined, `unknown --case ${testCase}`);
  const detail = await run(url);
  check(backgroundErrors.length === 0, `ext-tasks reported background errors: ${backgroundErrors.map((error) => error.stack ?? String(error)).join('\n')}`);
  console.log(JSON.stringify({ result: 'ok', case: testCase, ...detail }));
}

const deadline = setTimeout(() => {
  console.error(`ts_tasks_client: no result within ${DEADLINE_MS} ms`);
  process.exit(2);
}, DEADLINE_MS);

main().then(
  () => {
    clearTimeout(deadline);
  },
  (error) => {
    console.error(`ts_tasks_client failed: ${error instanceof Error ? error.stack : String(error)}`);
    process.exit(1);
  },
);
