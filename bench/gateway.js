// k6 load for the gateway benchmark: one script for every cell, configured by the environment.
//
// ERA       modern: revision 2026-07-28; every request stands alone and carries its _meta and
//                   the Mcp-Method and Mcp-Name headers.
//           legacy: revision 2025-11-25; each virtual user initializes one session and sends its
//                   requests in it.
// WORKLOAD  call: tools/call of TOOL with ARGS; the text must be EXPECT_TEXT, or EXPECT_BYTES long.
//           list: walks every page of tools/list; the pages must hold EXPECT_TOOLS tools. One
//                 operation is one whole walk.
//           sessions: each iteration opens one legacy session and leaves it open.
// EXECUTOR  vus: constant-vus, VUS users for DURATION.
//           rate: constant-arrival-rate, RATE iterations a second for DURATION.
//           iterations: shared-iterations, ITERATIONS spread over VUS users.
//
// Only verified tools/call and tools/list answers count as operations. Any failed check or
// request aborts the run, so a run that ends with exit status 0 had no errors.
import {check} from 'k6';
import http from 'k6/http';
import {Counter, Trend} from 'k6/metrics';

const SERVER_URL = __ENV.SERVER_URL;
const ERA = __ENV.ERA || 'modern';
const WORKLOAD = __ENV.WORKLOAD || 'call';
const EXECUTOR = __ENV.EXECUTOR || 'vus';
const VUS = Number.parseInt(__ENV.VUS || '50', 10);
const DURATION = __ENV.DURATION || '30s';
const RATE = Number.parseInt(__ENV.RATE || '100', 10);
const ITERATIONS = Number.parseInt(__ENV.ITERATIONS || '1', 10);
const TOOL = __ENV.TOOL || 'echo';
const ARGS = JSON.parse(__ENV.ARGS || '{}');
const EXPECT_TEXT = __ENV.EXPECT_TEXT;
const EXPECT_BYTES = Number.parseInt(__ENV.EXPECT_BYTES || '-1', 10);
const EXPECT_TOOLS = Number.parseInt(__ENV.EXPECT_TOOLS || '-1', 10);
const SUMMARY = __ENV.SUMMARY || '/out/summary.json';

const MODERN = '2026-07-28';
const LEGACY = '2025-11-25';
const CLIENT_INFO = {name: 'mcp-junction-bench', version: '1.0.0'};

function scenario() {
    if (EXECUTOR === 'rate') {
        return {
            executor: 'constant-arrival-rate',
            rate: RATE,
            timeUnit: '1s',
            duration: DURATION,
            // As many clients as a capacity run, so no cell sees more requests at once.
            preAllocatedVUs: VUS,
            maxVUs: VUS,
            gracefulStop: '10s',
        };
    }
    if (EXECUTOR === 'iterations') {
        return {
            executor: 'shared-iterations',
            vus: VUS,
            iterations: ITERATIONS,
            maxDuration: DURATION,
            gracefulStop: '10s',
        };
    }
    return {executor: 'constant-vus', vus: VUS, duration: DURATION, gracefulStop: '0s'};
}

export const options = {
    scenarios: {load: scenario()},
    thresholds: {
        checks: [{threshold: 'rate==1', abortOnFail: true}],
        http_req_failed: [{threshold: 'rate==0', abortOnFail: true}],
    },
    summaryTrendStats: ['avg', 'min', 'med', 'max', 'p(90)', 'p(95)', 'p(99)', 'count'],
};

const operations = new Counter('benchmark_operations');
const opDuration = new Trend('op_duration', true);
const sessionsOpened = new Counter('sessions_opened');

const BASE_HEADERS = {
    Accept: 'application/json, text/event-stream',
    'Content-Type': 'application/json',
};

let nextId = 0;
let sessionId = null;

function header(response, name) {
    const wanted = name.toLowerCase();
    for (const [key, value] of Object.entries(response.headers || {})) {
        if (key.toLowerCase() === wanted) return value;
    }
    return '';
}

// The answer with the given id, from a JSON body or from the events of an SSE stream.
function parse(response, id) {
    if (!response.body) return null;
    const mediaType = header(response, 'Content-Type').split(';')[0].trim();
    if (mediaType === 'application/json') {
        try {
            return JSON.parse(response.body);
        } catch (_) {
            return null;
        }
    }
    if (mediaType === 'text/event-stream') {
        for (const event of response.body.replace(/\r\n/g, '\n').split('\n\n')) {
            const data = event.split('\n')
                             .filter((line) => line.startsWith('data:'))
                             .map((line) => line.slice(5).trimStart())
                             .join('\n');
            if (!data) continue;
            try {
                const message = JSON.parse(data);
                if (message.id === id) return message;
            } catch (_) {
                return null;
            }
        }
    }
    return null;
}

// A tools/list page read without building its objects, which would cost k6 more CPU than the
// gateways spend serving it. A JSON string cannot hold an unescaped quote, so these patterns match
// keys only; every tool has one inputSchema. The correctness gate parses the pages in full.
const TOOLS_KEY = /"tools"\s*:\s*\[/;
const TOOL_KEY = /"inputSchema"\s*:/g;
const CURSOR_KEY = /"nextCursor"\s*:\s*"((?:[^"\\]|\\.)*)"/;

function readPage(response) {
    const body = response.body;
    if (!body || !TOOLS_KEY.test(body)) return null;
    const found = CURSOR_KEY.exec(body);
    return {count: (body.match(TOOL_KEY) || []).length,
            cursor: found ? JSON.parse(`"${found[1]}"`) : null};
}

function openSession() {
    const id = ++nextId;
    const body = JSON.stringify({
        jsonrpc: '2.0',
        id,
        method: 'initialize',
        params: {protocolVersion: LEGACY, capabilities: {}, clientInfo: CLIENT_INFO},
    });
    const response = http.post(SERVER_URL, body, {headers: BASE_HEADERS, responseType: 'text',
                                                  tags: {op: 'initialize'}});
    const message = parse(response, id);
    const session = header(response, 'Mcp-Session-Id');
    const ok = check(message, {
        'initialize result': (m) => m !== null && m.result !== undefined &&
            m.result.protocolVersion === LEGACY && session !== '',
    });
    if (!ok) return null;
    const headers = Object.assign({}, BASE_HEADERS, {'Mcp-Session-Id': session,
                                                     'MCP-Protocol-Version': LEGACY});
    const initialized = http.post(
        SERVER_URL, JSON.stringify({jsonrpc: '2.0', method: 'notifications/initialized'}),
        {headers, tags: {op: 'initialize'}});
    if (!check(initialized, {'initialized accepted': (r) => r.status >= 200 && r.status < 300})) {
        return null;
    }
    sessionsOpened.add(1);
    return session;
}

function post(method, params, name, read = parse) {
    const id = ++nextId;
    let headers;
    let body;
    if (ERA === 'modern') {
        headers = Object.assign({}, BASE_HEADERS, {'MCP-Protocol-Version': MODERN, 'Mcp-Method': method});
        if (name) headers['Mcp-Name'] = name;
        const meta = {
            'io.modelcontextprotocol/protocolVersion': MODERN,
            'io.modelcontextprotocol/clientCapabilities': {},
            'io.modelcontextprotocol/clientInfo': CLIENT_INFO,
        };
        body = {jsonrpc: '2.0', id, method, params: Object.assign({}, params, {_meta: meta})};
    } else {
        if (sessionId === null) sessionId = openSession();
        if (sessionId === null) return null;
        headers = Object.assign({}, BASE_HEADERS, {'Mcp-Session-Id': sessionId,
                                                   'MCP-Protocol-Version': LEGACY});
        body = {jsonrpc: '2.0', id, method, params};
    }
    const response = http.post(SERVER_URL, JSON.stringify(body),
                               {headers, responseType: 'text', tags: {op: method}});
    return {response, message: read(response, id)};
}

function callOnce() {
    const answer = post('tools/call', {name: TOOL, arguments: ARGS}, TOOL);
    if (answer === null) return;
    const ok = check(answer.message, {
        'tools/call result': (m) => m !== null && m.result !== undefined &&
            Array.isArray(m.result.content) && m.result.content.length === 1 &&
            m.result.isError !== true && typeof m.result.content[0].text === 'string' &&
            (EXPECT_TEXT === undefined || m.result.content[0].text === EXPECT_TEXT) &&
            (EXPECT_BYTES < 0 || m.result.content[0].text.length === EXPECT_BYTES),
    });
    if (ok) {
        operations.add(1);
        opDuration.add(answer.response.timings.duration);
    }
}

// One operation is the whole catalog, however many pages the gateway serves it in; its duration
// is the sum of the page requests.
function listAll() {
    let cursor = null;
    let count = 0;
    let duration = 0;
    do {
        const answer = post('tools/list', cursor === null ? {} : {cursor}, null, readPage);
        if (answer === null) return;
        if (!check(answer.message, {'tools/list page': (page) => page !== null})) return;
        duration += answer.response.timings.duration;
        count += answer.message.count;
        cursor = answer.message.cursor || null;
    } while (cursor !== null);
    if (check(count, {'tools/list count': (c) => EXPECT_TOOLS < 0 || c === EXPECT_TOOLS})) {
        operations.add(1);
        opDuration.add(duration);
    }
}

export default function () {
    if (WORKLOAD === 'sessions') {
        openSession();
    } else if (WORKLOAD === 'list') {
        listAll();
    } else {
        callOnce();
    }
}

export function handleSummary(data) {
    return {[SUMMARY]: JSON.stringify(data)};
}
