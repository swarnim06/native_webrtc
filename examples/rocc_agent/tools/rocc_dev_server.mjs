#!/usr/bin/env node
import { spawn } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import path from 'node:path';
import tls from 'node:tls';
import {
    ROOT_DIR,
    decodeJwtPayload,
    getRoccEnvConfig,
    loadRoccDotEnv,
    provisionRoccRoom,
    signHs256Jwt
} from './rocc_env.mjs';

const LOADED_ENV_FILES = loadRoccDotEnv();
const WEB_INDEX_PATH = path.join(ROOT_DIR, 'web', 'index.html');

function parseCliArgs() {
    const args = process.argv.slice(2);
    const envCfg = getRoccEnvConfig();
    const opts = {
        port: Number(process.env.PORT || 8480),
        host: process.env.HOST || '127.0.0.1',
        stun: process.env.STUN_URL || 'stun:stun.l.google.com:19302',
        turnUrl: process.env.TURN_URL || '',
        turnUser: process.env.TURN_USER || '',
        turnPass: process.env.TURN_PASS || '',
        roccOrigin: envCfg.roccOrigin,
        insecureUpstreamTls: envCfg.allowInsecureTls
    };
    for (let i = 0; i < args.length; i++) {
        const a = args[i];
        if (a === '--port' && args[i + 1]) opts.port = Number(args[++i]);
        else if (a === '--host' && args[i + 1]) opts.host = args[++i];
        else if (a === '--stun' && args[i + 1]) opts.stun = args[++i];
        else if (a === '--turn' && args[i + 1]) opts.turnUrl = args[++i];
        else if (a === '--turn-user' && args[i + 1]) opts.turnUser = args[++i];
        else if (a === '--turn-pass' && args[i + 1]) opts.turnPass = args[++i];
        else if ((a === '--origin' || a === '--rocc-origin') && args[i + 1]) opts.roccOrigin = args[++i];
        else if (a === '--insecure-upstream-tls') opts.insecureUpstreamTls = true;
    }
    return opts;
}

const OPTS = parseCliArgs();
const LOCAL_JWT_SECRET = crypto.randomBytes(32);

function findNativeBinary() {
    const repoRoot = path.resolve(ROOT_DIR, '..', '..');
    const candidates = process.platform === 'win32'
        ? [
              path.join(ROOT_DIR, 'build', 'Release', 'NativeWebRtcClient.exe'),
              path.join(ROOT_DIR, 'build', 'Debug', 'NativeWebRtcClient.exe'),
              path.join(ROOT_DIR, 'build', 'NativeWebRtcClient.exe'),
              path.join(repoRoot, 'build', 'windows-x64-release', 'examples', 'rocc_agent', 'Release', 'NativeWebRtcClient.exe')
          ]
        : [
              path.join(ROOT_DIR, 'build', 'NativeWebRtcClient'),
              path.join(repoRoot, 'build', 'macos-release', 'examples', 'rocc_agent', 'NativeWebRtcClient'),
              path.join(repoRoot, 'build', 'linux-x64-release', 'examples', 'rocc_agent', 'NativeWebRtcClient')
          ];
    for (const p of candidates) {
        if (fs.existsSync(p)) return p;
    }
    return candidates[0];
}

const MAX_NATIVE_LOGS = 400;
const nativeState = {
    child: null,
    running: false,
    pid: null,
    exitCode: null,
    signal: null,
    startedAt: null,
    command: '',
    sdkVersion: '',
    audioEnabled: false,
    encoderImpl: '',
    isHardwareEncoder: null,
    logs: [],
    sseClients: new Set(),
    partialStdout: '',
    partialStderr: ''
};

function getNativeStatusSummary() {
    const binPath = findNativeBinary();
    return {
        running: nativeState.running,
        pid: nativeState.pid,
        exitCode: nativeState.exitCode,
        signal: nativeState.signal,
        startedAt: nativeState.startedAt,
        command: nativeState.command,
        sdkVersion: nativeState.sdkVersion,
        audioEnabled: nativeState.audioEnabled,
        encoderImpl: nativeState.encoderImpl,
        isHardwareEncoder: nativeState.isHardwareEncoder,
        binaryPath: path.relative(ROOT_DIR, binPath),
        binaryExists: fs.existsSync(binPath)
    };
}

function broadcastSse(eventName, payload) {
    const msg = `event: ${eventName}\ndata: ${JSON.stringify(payload)}\n\n`;
    for (const clientRes of nativeState.sseClients) {
        if (!clientRes.writableEnded) {
            clientRes.write(msg);
        }
    }
}

function appendNativeLog(stream, text) {
    const entry = {
        ts: new Date().toISOString(),
        stream,
        line: text
    };
    nativeState.logs.push(entry);
    if (nativeState.logs.length > MAX_NATIVE_LOGS) {
        nativeState.logs.splice(0, nativeState.logs.length - MAX_NATIVE_LOGS);
    }
    broadcastSse('log', entry);
}

function feedNativeOutput(stream, chunk) {
    const key = stream === 'stderr' ? 'partialStderr' : 'partialStdout';
    const combined = nativeState[key] + chunk.toString('utf8');
    const lines = combined.split(/\r?\n/);
    nativeState[key] = lines.pop() || '';
    for (const line of lines) {
        if (line.length > 0) {
            const sdkMatch = line.match(/\[WebRTC\]\s+SDK\s+(v[^\s]+(?:\s+\([^)]+\))?)\s+initialized/);
            if (sdkMatch) {
                nativeState.sdkVersion = sdkMatch[1];
                broadcastSse('status', getNativeStatusSummary());
            }
            const statsMatch = line.match(/\[Stats:[^\]]+\].*?\bimpl=(.+?)(?:\s+hw=([01]))?\s*$/);
            if (statsMatch) {
                const nextImpl = statsMatch[1] === '?' ? '' : statsMatch[1];
                const nextHw = statsMatch[2] === '1' ? true : (statsMatch[2] === '0' ? false : null);
                if (nextImpl !== nativeState.encoderImpl || nextHw !== nativeState.isHardwareEncoder) {
                    nativeState.encoderImpl = nextImpl;
                    nativeState.isHardwareEncoder = nextHw;
                    broadcastSse('status', getNativeStatusSummary());
                }
            }
            appendNativeLog(stream, line);
        }
    }
}

function flushNativePartialOutput() {
    if (nativeState.partialStdout) {
        appendNativeLog('stdout', nativeState.partialStdout);
        nativeState.partialStdout = '';
    }
    if (nativeState.partialStderr) {
        appendNativeLog('stderr', nativeState.partialStderr);
        nativeState.partialStderr = '';
    }
}

function stopNativeAgent() {
    return new Promise((resolve) => {
        const child = nativeState.child;
        if (!child || !nativeState.running) {
            resolve(getNativeStatusSummary());
            return;
        }
        let settled = false;
        const finish = () => {
            if (settled) return;
            settled = true;
            resolve(getNativeStatusSummary());
        };
        const timer = setTimeout(() => {
            try {
                if (nativeState.running) child.kill('SIGKILL');
            } catch {}
            finish();
        }, 2500);
        child.once('exit', () => {
            clearTimeout(timer);
            finish();
        });
        appendNativeLog('system', `Stopping NativeWebRtcClient (PID ${nativeState.pid})...`);
        try {
            child.kill('SIGTERM');
        } catch {
            clearTimeout(timer);
            finish();
        }
    });
}

function buildNativeArgs(params = {}) {
    const args = [];
    if (params.token) args.push('--token', String(params.token));
    if (params.roomId) args.push('--room', String(params.roomId));

    const sigUrl = String(params.signalingUrl || '').trim();
    if (sigUrl.startsWith('ws://')) {
        try {
            const u = new URL(sigUrl);
            args.push('--no-tls', '--host', u.hostname, '--port', u.port || '80', '--path', u.pathname || '/');
        } catch {}
    } else if (sigUrl.startsWith('wss://')) {
        try {
            const u = new URL(sigUrl);
            args.push('--host', u.hostname, '--port', u.port || '443', '--path', u.pathname || '/');
        } catch {}
    }

    if (params.origin) args.push('--origin', String(params.origin));

    const source = ['device', 'screen'].includes(params.source) ? params.source : 'synthetic';
    if (source === 'synthetic') {
        args.push('--synthetic');
    } else if (source === 'screen') {
        const displayIdx = Number.isInteger(Number(params.displayIndex)) ? Number(params.displayIndex) : 0;
        args.push('--screen', '--display', String(displayIdx));
    } else {
        const idx = Number.isInteger(Number(params.deviceIndex)) ? Number(params.deviceIndex) : 0;
        args.push('--device', String(idx));
    }

    const width = Number(params.width) || 1920;
    const height = Number(params.height) || 1080;
    const fps = Number(params.fps) || 30;
    const rawCodec = String(params.codec || 'H264').toUpperCase();
    const normalizedCodec = rawCodec === 'HEVC' ? 'H265' : rawCodec;
    const codec = ['H264', 'H265', 'VP9', 'VP8', 'AV1'].includes(normalizedCodec) ? normalizedCodec : 'H264';
    args.push('--width', String(width), '--height', String(height), '--fps', String(fps), '--codec', codec);

    if (params.headless !== false) args.push('--headless');
    if (params.audioMode === 'mic') {
        args.push('--mic', String(params.micDevice || 'default'));
    } else if (params.audio === true || params.audioMode === 'tone') {
        args.push('--audio');
    }
    if (params.speakerDevice) {
        args.push('--speaker', String(params.speakerDevice));
    }
    if (params.forceRelay === true) args.push('--force-relay');
    if (params.insecureTls === true) args.push('--insecure-tls');
    return args;
}

function sendNativeControl(command) {
    if (!nativeState.running || !nativeState.child || !nativeState.child.stdin || nativeState.child.stdin.destroyed) {
        const err = new Error('NativeWebRtcClient is not running.');
        err.statusCode = 409;
        throw err;
    }
    const clean = String(command || '').trim();
    const allowed = /^(video:(on|off)|audio:(on|off|tone)|source:(synthetic|device|screen)|bitrate:\d+|mic:[^\r\n]+|speaker:[^\r\n]+)$/;
    if (!allowed.test(clean)) {
        const err = new Error(`Unsupported control command: ${clean}`);
        err.statusCode = 400;
        throw err;
    }
    nativeState.child.stdin.write(`${clean}\n`);
    appendNativeLog('system', `[Control -> Native] ${clean}`);
    return getNativeStatusSummary();
}

async function startNativeAgent(params = {}) {
    const binPath = findNativeBinary();
    if (!fs.existsSync(binPath)) {
        const err = new Error(`Native binary not found at ${path.relative(ROOT_DIR, binPath)}. Build the project first.`);
        err.statusCode = 404;
        throw err;
    }

    if (nativeState.running) {
        if (params.restart) {
            await stopNativeAgent();
        } else {
            const err = new Error(`NativeWebRtcClient is already running (PID ${nativeState.pid}). Stop it first or pass restart=true.`);
            err.statusCode = 409;
            throw err;
        }
    }

    const args = buildNativeArgs(params);
    const displayArgs = args.map((a, idx) =>
        idx > 0 && args[idx - 1] === '--token' ? `${a.slice(0, 12)}...${a.slice(-8)}` : a
    );
    nativeState.logs = [];
    nativeState.partialStdout = '';
    nativeState.partialStderr = '';
    nativeState.exitCode = null;
    nativeState.signal = null;
    nativeState.sdkVersion = '';
    nativeState.encoderImpl = '';
    nativeState.isHardwareEncoder = null;
    nativeState.audioEnabled = params.audio === true || params.audioMode === 'tone' || params.audioMode === 'mic';
    nativeState.startedAt = new Date().toISOString();
    nativeState.command = `${path.relative(ROOT_DIR, binPath)} ${displayArgs.join(' ')}`;

    const child = spawn(binPath, args, {
        cwd: ROOT_DIR,
        stdio: ['pipe', 'pipe', 'pipe']
    });
    nativeState.child = child;
    nativeState.running = true;
    nativeState.pid = child.pid || null;

    appendNativeLog('system', `Launched PID ${nativeState.pid}: ${nativeState.command}`);
    broadcastSse('status', getNativeStatusSummary());

    child.stdout.on('data', (chunk) => feedNativeOutput('stdout', chunk));
    child.stderr.on('data', (chunk) => feedNativeOutput('stderr', chunk));
    child.on('error', (err) => {
        appendNativeLog('stderr', `Process error: ${err.message}`);
    });
    child.on('exit', (code, signal) => {
        flushNativePartialOutput();
        nativeState.running = false;
        nativeState.exitCode = code;
        nativeState.signal = signal;
        if (nativeState.child === child) {
            nativeState.child = null;
        }
        appendNativeLog('system', `Process exited (code=${code}, signal=${signal || 'none'})`);
        broadcastSse('status', getNativeStatusSummary());
    });

    return getNativeStatusSummary();
}

function buildIceServers() {
    const servers = [];
    if (OPTS.stun) {
        servers.push({ urls: [OPTS.stun] });
    }
    if (OPTS.turnUrl) {
        const entry = { urls: [OPTS.turnUrl] };
        if (OPTS.turnUser) entry.username = OPTS.turnUser;
        if (OPTS.turnPass) entry.credential = OPTS.turnPass;
        servers.push(entry);
    }
    return servers;
}

// Minimal zero-dependency RFC 6455 WebSocket wrapper over node:net Socket
class WebSocketConnection {
    constructor(socket, onMessage, onClose) {
        this.socket = socket;
        this.onMessage = onMessage;
        this.onClose = onClose;
        this.buffer = Buffer.alloc(0);
        this.closed = false;
        this.fragmentedOpcode = null;
        this.fragmentChunks = [];

        socket.on('data', (chunk) => this.handleData(chunk));
        socket.on('error', () => this.cleanup(1006, 'Socket error'));
        socket.on('close', () => this.cleanup(1000, 'Socket closed'));
    }

    handleData(chunk) {
        const kMaxWsFrameBytes = 16 * 1024 * 1024;
        if (this.buffer.length + chunk.length > kMaxWsFrameBytes) {
            this.close(1009, 'Frame buffer limit exceeded');
            return;
        }
        this.buffer = this.buffer.length === 0 ? chunk : Buffer.concat([this.buffer, chunk]);
        while (this.buffer.length >= 2) {
            const b0 = this.buffer[0];
            const b1 = this.buffer[1];
            const fin = (b0 & 0x80) !== 0;
            const opcode = b0 & 0x0f;
            const masked = (b1 & 0x80) !== 0;
            let len = b1 & 0x7f;
            let offset = 2;

            if (len === 126) {
                if (this.buffer.length < offset + 2) return;
                len = this.buffer.readUInt16BE(offset);
                offset += 2;
            } else if (len === 127) {
                if (this.buffer.length < offset + 8) return;
                const bigLen = this.buffer.readBigUInt64BE(offset);
                if (bigLen > BigInt(kMaxWsFrameBytes)) {
                    this.close(1009, 'Frame too large');
                    return;
                }
                len = Number(bigLen);
                offset += 8;
            }
            if (len > kMaxWsFrameBytes) {
                this.close(1009, 'Frame too large');
                return;
            }

            if (masked) {
                if (this.buffer.length < offset + 4) return;
            }
            if (this.buffer.length < offset + (masked ? 4 : 0) + len) return;

            let maskKey = null;
            if (masked) {
                maskKey = this.buffer.subarray(offset, offset + 4);
                offset += 4;
            }

            const payload = Buffer.from(this.buffer.subarray(offset, offset + len));
            this.buffer = this.buffer.subarray(offset + len);

            if (masked && maskKey) {
                for (let i = 0; i < payload.length; i++) {
                    payload[i] ^= maskKey[i % 4];
                }
            }

            if (opcode === 0x8) {
                let code = 1000;
                let reason = '';
                if (payload.length >= 2) {
                    code = payload.readUInt16BE(0);
                    reason = payload.subarray(2).toString('utf8');
                }
                this.close(code, reason);
                return;
            }
            if (opcode === 0x9) {
                this.sendFrame(0xA, payload); // Pong
                continue;
            }
            if (opcode === 0xA) {
                continue; // Ignore pong
            }

            if (opcode === 0x1 || opcode === 0x2) {
                if (fin) {
                    if (this.onMessage) this.onMessage(payload.toString('utf8'));
                } else {
                    this.fragmentedOpcode = opcode;
                    this.fragmentChunks = [payload];
                    this.fragmentBytes = payload.length;
                }
            } else if (opcode === 0x0 && this.fragmentedOpcode !== null) {
                this.fragmentBytes = (this.fragmentBytes || 0) + payload.length;
                if (this.fragmentBytes > kMaxWsFrameBytes) {
                    this.fragmentedOpcode = null;
                    this.fragmentChunks = [];
                    this.fragmentBytes = 0;
                    this.close(1009, 'Fragmented message too large');
                    return;
                }
                this.fragmentChunks.push(payload);
                if (fin) {
                    const combined = Buffer.concat(this.fragmentChunks).toString('utf8');
                    this.fragmentedOpcode = null;
                    this.fragmentChunks = [];
                    this.fragmentBytes = 0;
                    if (this.onMessage) this.onMessage(combined);
                }
            }
        }
    }

    sendText(text) {
        if (this.closed) return;
        this.sendFrame(0x1, Buffer.from(String(text), 'utf8'));
    }

    sendFrame(opcode, payload) {
        if (this.closed || this.socket.destroyed) return;
        const len = payload.length;
        let header;
        if (len < 126) {
            header = Buffer.alloc(2);
            header[0] = 0x80 | opcode;
            header[1] = len;
        } else if (len < 65536) {
            header = Buffer.alloc(4);
            header[0] = 0x80 | opcode;
            header[1] = 126;
            header.writeUInt16BE(len, 2);
        } else {
            header = Buffer.alloc(10);
            header[0] = 0x80 | opcode;
            header[1] = 127;
            header.writeBigUInt64BE(BigInt(len), 2);
        }
        try {
            this.socket.write(Buffer.concat([header, payload]));
        } catch {
            this.cleanup(1006, 'Write failed');
        }
    }

    close(code = 1000, reason = '') {
        if (this.closed) return;
        const reasonBuf = Buffer.from(reason, 'utf8');
        const payload = Buffer.alloc(2 + reasonBuf.length);
        payload.writeUInt16BE(code, 0);
        reasonBuf.copy(payload, 2);
        this.sendFrame(0x8, payload);
        this.cleanup(code, reason);
        try {
            this.socket.end();
        } catch {}
    }

    cleanup(code, reason) {
        if (this.closed) return;
        this.closed = true;
        if (this.onClose) this.onClose(code, reason);
    }
}

// Room state: roomId -> Map<userId, { id, uniqueName, sessionId, ws }>
const rooms = new Map();

function getOrCreateRoom(roomId) {
    if (!rooms.has(roomId)) {
        rooms.set(roomId, new Map());
    }
    return rooms.get(roomId);
}

function sendJson(res, status, data) {
    res.writeHead(status, { 'Content-Type': 'application/json' });
    res.end(JSON.stringify(data));
}

function readJsonBody(req) {
    const MAX_JSON_BODY_BYTES = 1024 * 1024;
    return new Promise((resolve, reject) => {
        let body = '';
        let totalBytes = 0;
        let aborted = false;
        req.on('data', (c) => {
            if (aborted) return;
            totalBytes += c.length;
            if (totalBytes > MAX_JSON_BODY_BYTES) {
                aborted = true;
                reject(new Error('Request body exceeds 1 MiB limit'));
                req.destroy();
                return;
            }
            body += c;
        });
        req.on('end', () => {
            if (aborted) return;
            if (!body) {
                resolve({});
                return;
            }
            try {
                resolve(JSON.parse(body));
            } catch (err) {
                reject(new Error(`Invalid JSON body: ${err.message}`));
            }
        });
        req.on('error', reject);
    });
}

const server = http.createServer(async (req, res) => {
    let reqUrl;
    try {
        reqUrl = new URL(req.url || '/', `http://${req.headers.host || 'localhost'}`);
    } catch {
        res.writeHead(400, { 'Content-Type': 'text/plain' });
        res.end('Bad Request');
        return;
    }

    res.setHeader('Access-Control-Allow-Origin', '*');
    res.setHeader('Access-Control-Allow-Methods', 'GET, POST, OPTIONS');
    res.setHeader('Access-Control-Allow-Headers', 'Content-Type');

    if (req.method === 'OPTIONS') {
        res.writeHead(204);
        res.end();
        return;
    }

    if (req.method === 'GET' && (reqUrl.pathname === '/' || reqUrl.pathname === '/index.html')) {
        fs.readFile(WEB_INDEX_PATH, 'utf8', (err, html) => {
            if (err) {
                res.writeHead(500, { 'Content-Type': 'text/plain' });
                res.end(`Failed to read web/index.html: ${err.message}`);
                return;
            }
            res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
            res.end(html);
        });
        return;
    }

    if (req.method === 'GET' && reqUrl.pathname === '/api/config') {
        const envCfg = getRoccEnvConfig();
        const binPath = findNativeBinary();
        sendJson(res, 200, {
            platform: process.platform === 'win32' ? 'win' : 'mac',
            binaryPath: path.relative(ROOT_DIR, binPath),
            binaryExists: fs.existsSync(binPath),
            defaultOrigin: OPTS.roccOrigin || envCfg.roccOrigin,
            mediaServiceUrl: envCfg.mediaServiceUrl,
            hsdpIamUrl: envCfg.hsdpIamUrl,
            roccConfigured: envCfg.hasCredentials,
            insecureUpstreamTls: OPTS.insecureUpstreamTls
        });
        return;
    }

    if (req.method === 'GET' && reqUrl.pathname === '/api/health') {
        const roomSummary = [];
        for (const [roomId, members] of rooms.entries()) {
            roomSummary.push({
                roomId,
                participants: Array.from(members.values()).map((m) => ({
                    id: m.id,
                    uniqueName: m.uniqueName
                }))
            });
        }
        sendJson(res, 200, { status: 'ok', rooms: roomSummary, native: getNativeStatusSummary() });
        return;
    }

    if (req.method === 'POST' && reqUrl.pathname === '/api/rooms') {
        try {
            const parsed = await readJsonBody(req);
            const roomId = parsed.roomId || crypto.randomUUID();
            const browserName = parsed.browserName || 'browser_operator';
            const nativeName = parsed.nativeName || 'native_windows_client';
            const hostHeader = req.headers.host || `127.0.0.1:${OPTS.port}`;
            const signalingUrl = `ws://${hostHeader}/philips/rocc/mediaService/signaling`;
            const exp = Math.floor(Date.now() / 1000) + 4 * 3600;

            const browserUserId = crypto.randomUUID();
            const nativeUserId = crypto.randomUUID();

            const browserToken = signHs256Jwt({
                sub: roomId,
                aud: [browserUserId],
                orgId: 'local-test-org',
                roomUniqueName: roomId,
                userUniqueName: browserName,
                signalingUrl,
                exp
            }, LOCAL_JWT_SECRET);

            const nativeToken = signHs256Jwt({
                sub: roomId,
                aud: [nativeUserId],
                orgId: 'local-test-org',
                roomUniqueName: roomId,
                userUniqueName: nativeName,
                signalingUrl,
                exp
            }, LOCAL_JWT_SECRET);

            getOrCreateRoom(roomId);
            console.log(`[API] Minted local ROCC roomId=${roomId} signalingUrl=${signalingUrl}`);

            sendJson(res, 200, {
                roomId,
                signalingUrl,
                browserUserId,
                browserName,
                browserToken,
                nativeUserId,
                nativeName,
                nativeToken
            });
        } catch (err) {
            sendJson(res, 400, { error: err.message });
        }
        return;
    }

    if (req.method === 'POST' && reqUrl.pathname === '/api/rocc/rooms') {
        try {
            const parsed = await readJsonBody(req);
            const result = await provisionRoccRoom({
                roomId: parsed.roomId || undefined,
                browserUser: parsed.browserName || 'browser_operator',
                nativeUser: parsed.nativeName || 'native_windows_client',
                roccOrigin: parsed.origin || OPTS.roccOrigin,
                mediaServiceUrl: parsed.mediaServiceUrl || undefined,
                insecureTls: parsed.insecureTls ?? OPTS.insecureUpstreamTls
            });
            console.log(`[API] Provisioned ROCC roomId=${result.roomId} signalingUrl=${result.signalingUrl}`);
            sendJson(res, 200, result);
        } catch (err) {
            console.error(`[API] Provision ROCC room failed: ${err.message}`);
            sendJson(res, 500, { error: err.message });
        }
        return;
    }

    if (req.method === 'GET' && reqUrl.pathname === '/api/native/status') {
        sendJson(res, 200, { ...getNativeStatusSummary(), logs: nativeState.logs });
        return;
    }

    if (req.method === 'GET' && reqUrl.pathname === '/api/native/audio-devices') {
        const binPath = findNativeBinary();
        if (!fs.existsSync(binPath)) {
            sendJson(res, 404, { error: 'NativeWebRtcClient binary not built', microphones: [], speakers: [] });
            return;
        }
        const proc = spawn(binPath, ['--list-audio-devices-json'], { cwd: ROOT_DIR, stdio: ['ignore', 'pipe', 'pipe'] });
        let out = '';
        let errOut = '';
        proc.stdout.on('data', (c) => { out += c.toString('utf8'); });
        proc.stderr.on('data', (c) => { errOut += c.toString('utf8'); });
        proc.on('close', (code) => {
            if (code !== 0) {
                sendJson(res, 500, { error: errOut || `Exited ${code}`, microphones: [], speakers: [] });
                return;
            }
            try {
                sendJson(res, 200, JSON.parse(out.trim()));
            } catch (err) {
                sendJson(res, 500, { error: err.message, microphones: [], speakers: [] });
            }
        });
        return;
    }

    if (req.method === 'GET' && reqUrl.pathname === '/api/native/logs') {
        res.writeHead(200, {
            'Content-Type': 'text/event-stream',
            'Cache-Control': 'no-cache',
            'Connection': 'keep-alive'
        });
        res.write(`event: status\ndata: ${JSON.stringify(getNativeStatusSummary())}\n\n`);
        for (const entry of nativeState.logs) {
            res.write(`event: log\ndata: ${JSON.stringify(entry)}\n\n`);
        }
        nativeState.sseClients.add(res);
        req.on('close', () => {
            nativeState.sseClients.delete(res);
        });
        return;
    }

    if (req.method === 'POST' && reqUrl.pathname === '/api/native/start') {
        try {
            const parsed = await readJsonBody(req);
            const status = await startNativeAgent(parsed);
            sendJson(res, 200, status);
        } catch (err) {
            sendJson(res, err.statusCode || 500, { error: err.message });
        }
        return;
    }

    if (req.method === 'POST' && reqUrl.pathname === '/api/native/stop') {
        const status = await stopNativeAgent();
        sendJson(res, 200, status);
        return;
    }

    if (req.method === 'POST' && reqUrl.pathname === '/api/native/control') {
        try {
            const parsed = await readJsonBody(req);
            const status = sendNativeControl(parsed.command);
            sendJson(res, 200, status);
        } catch (err) {
            sendJson(res, err.statusCode || 500, { error: err.message });
        }
        return;
    }

    res.writeHead(404, { 'Content-Type': 'text/plain' });
    res.end('Not found');
});

function handleWsOriginProxy(req, clientSocket, reqUrl) {
    const targetParam = reqUrl.searchParams.get('target');
    const originHeader = reqUrl.searchParams.get('origin') || '';
    const clientKey = req.headers['sec-websocket-key'];
    if (!targetParam || !clientKey) {
        clientSocket.write('HTTP/1.1 400 Bad Request\r\n\r\n');
        clientSocket.destroy();
        return;
    }

    let targetUrl;
    try {
        targetUrl = new URL(targetParam);
    } catch {
        clientSocket.write('HTTP/1.1 400 Bad Request\r\n\r\n');
        clientSocket.destroy();
        return;
    }

    if (targetUrl.protocol !== 'wss:' && targetUrl.protocol !== 'ws:') {
        clientSocket.write('HTTP/1.1 400 Bad Request\r\n\r\n');
        clientSocket.destroy();
        return;
    }

    const isTls = targetUrl.protocol === 'wss:';
    const port = Number(targetUrl.port || (isTls ? 443 : 80));
    const upstreamPath = `${targetUrl.pathname || '/'}${targetUrl.search || ''}`;
    const upstreamKey = crypto.randomBytes(16).toString('base64');

    console.log(`[Proxy] Connecting -> ${targetUrl.href} (Origin='${originHeader}')`);

    const safeOrigin = originHeader.replace(/[\r\n]/g, '');
    const onConnect = () => {
        const lines = [
            `GET ${upstreamPath} HTTP/1.1`,
            `Host: ${targetUrl.host}`,
            'Upgrade: websocket',
            'Connection: Upgrade',
            `Sec-WebSocket-Key: ${upstreamKey}`,
            'Sec-WebSocket-Version: 13',
            `User-Agent: ${(req.headers['user-agent'] || 'ROCC-Native-Proxy/1.0').replace(/[\r\n]/g, '')}`
        ];
        if (safeOrigin) {
            lines.push(`Origin: ${safeOrigin}`);
        }
        upstream.write(lines.join('\r\n') + '\r\n\r\n');
    };

    const upstream = isTls
        ? tls.connect({
              host: targetUrl.hostname,
              port,
              servername: targetUrl.hostname,
              ALPNProtocols: ['http/1.1'],
              rejectUnauthorized: !OPTS.insecureUpstreamTls
          }, onConnect)
        : net.connect({ host: targetUrl.hostname, port }, onConnect);

    let handshakeBuf = Buffer.alloc(0);
    let handshakeDone = false;

    const failProxy = (msg) => {
        console.error(`[Proxy] Upstream failure: ${msg}`);
        if (!handshakeDone && !clientSocket.destroyed) {
            clientSocket.write('HTTP/1.1 502 Bad Gateway\r\n\r\n');
            clientSocket.destroy();
        }
        if (!upstream.destroyed) upstream.destroy();
    };

    const onUpstreamData = (chunk) => {
        if (handshakeDone) return;
        handshakeBuf = Buffer.concat([handshakeBuf, chunk]);
        const headerEnd = handshakeBuf.indexOf('\r\n\r\n');
        if (headerEnd === -1) return;

        const headerText = handshakeBuf.subarray(0, headerEnd).toString('utf8');
        const remainder = handshakeBuf.subarray(headerEnd + 4);
        const statusLine = headerText.split('\r\n')[0] || '';

        if (!statusLine.includes(' 101 ')) {
            failProxy(`Expected 101 Switching Protocols, got: ${statusLine}`);
            return;
        }

        handshakeDone = true;
        upstream.removeListener('data', onUpstreamData);

        const clientAccept = crypto
            .createHash('sha1')
            .update(`${clientKey}258EAFA5-E914-47DA-95CA-C5AB0DC85B11`)
            .digest('base64');

        clientSocket.write([
            'HTTP/1.1 101 Switching Protocols',
            'Upgrade: websocket',
            'Connection: Upgrade',
            `Sec-WebSocket-Accept: ${clientAccept}`
        ].join('\r\n') + '\r\n\r\n');

        if (remainder.length > 0) {
            clientSocket.write(remainder);
        }

        clientSocket.pipe(upstream);
        upstream.pipe(clientSocket);
        console.log(`[Proxy] Tunnel established -> ${targetUrl.hostname}`);
    };

    upstream.on('data', onUpstreamData);
    upstream.on('error', (err) => failProxy(err.message));
    upstream.on('close', () => {
        if (!clientSocket.destroyed) clientSocket.destroy();
    });
    clientSocket.on('error', () => {
        if (!upstream.destroyed) upstream.destroy();
    });
    clientSocket.on('close', () => {
        if (!upstream.destroyed) upstream.destroy();
    });
}

server.on('upgrade', (req, socket) => {
    let reqUrl;
    try {
        reqUrl = new URL(req.url || '/', `http://${req.headers.host || 'localhost'}`);
    } catch {
        socket.write('HTTP/1.1 400 Bad Request\r\n\r\n');
        socket.destroy();
        return;
    }
    if (reqUrl.pathname === '/proxy') {
        handleWsOriginProxy(req, socket, reqUrl);
        return;
    }
    if (reqUrl.pathname !== '/philips/rocc/mediaService/signaling' && reqUrl.pathname !== '/webrtc') {
        socket.write('HTTP/1.1 404 Not Found\r\n\r\n');
        socket.destroy();
        return;
    }

    const key = req.headers['sec-websocket-key'];
    if (!key) {
        socket.write('HTTP/1.1 400 Bad Request\r\n\r\n');
        socket.destroy();
        return;
    }

    const accept = crypto
        .createHash('sha1')
        .update(`${key}258EAFA5-E914-47DA-95CA-C5AB0DC85B11`)
        .digest('base64');

    socket.write([
        'HTTP/1.1 101 Switching Protocols',
        'Upgrade: websocket',
        'Connection: Upgrade',
        `Sec-WebSocket-Accept: ${accept}`
    ].join('\r\n') + '\r\n\r\n');

    let peerState = null;

    const authTimer = setTimeout(() => {
        if (!peerState) {
            console.warn('[WS] Closing unauthenticated client after 5s timeout (4001)');
            ws.close(4001, 'Auth timeout');
        }
    }, 5000);

    const ws = new WebSocketConnection(
        socket,
        (raw) => {
            if (Buffer.byteLength(raw, 'utf8') > 32000) {
                console.warn(`[WS] Warning: received text frame >32000B (${raw.length}B)`);
            }
            let msg;
            try {
                msg = JSON.parse(raw);
            } catch {
                return;
            }

            if (msg.type === 'HEARTBEAT') {
                ws.sendText(JSON.stringify({ type: 'HEARTBEAT', version: 1 }));
                return;
            }

            if (msg.type === 'AUTH') {
                clearTimeout(authTimer);
                const payload = msg.payload || {};
                const claims = decodeJwtPayload(payload.token);
                if (!claims || !claims.sub || !claims.aud) {
                    ws.close(4000, 'Invalid token payload');
                    return;
                }

                const roomId = payload.roomId || claims.sub;
                const userId = Array.isArray(claims.aud) ? claims.aud[0] : String(claims.aud);
                const uniqueName = claims.userUniqueName || userId;
                const sessionId = payload.sessionId || crypto.randomUUID();
                const room = getOrCreateRoom(roomId);

                if (room.has(userId) && !payload.sessionId) {
                    ws.close(4003, 'Duplicate participant');
                    return;
                }

                const existingParticipants = [];
                for (const [pid, member] of room.entries()) {
                    if (pid !== userId) {
                        existingParticipants.push({ id: member.id, uniqueName: member.uniqueName });
                    }
                }

                peerState = { roomId, userId, uniqueName, sessionId, ws };
                room.set(userId, { id: userId, uniqueName, sessionId, ws });

                console.log(`[WS] AUTH ok roomId=${roomId} userId=${userId} (${uniqueName}) peers=${existingParticipants.length}`);
                ws.sendText(JSON.stringify({
                    type: 'AUTH',
                    version: 1,
                    payload: {
                        sessionId,
                        userId,
                        iceServers: buildIceServers(),
                        participants: existingParticipants
                    }
                }));
                return;
            }

            if (!peerState) {
                ws.close(4001, 'Not authenticated');
                return;
            }

            if (msg.type === 'SDP' || msg.type === 'ICE') {
                const payload = msg.payload || {};
                const receiverId = payload.receiverId;
                const room = rooms.get(peerState.roomId);
                if (!room || !receiverId) return;

                const target = room.get(receiverId);
                if (!target) {
                    console.warn(`[WS] Target ${receiverId} not found in room ${peerState.roomId}`);
                    return;
                }

                // Stamp verified sender identity matching rocc-media-service
                payload.sender = { id: peerState.userId, uniqueName: peerState.uniqueName };
                target.ws.sendText(JSON.stringify({
                    type: msg.type,
                    version: 1,
                    payload
                }));
            }
        },
        () => {
            clearTimeout(authTimer);
            if (!peerState) return;
            const room = rooms.get(peerState.roomId);
            if (!room) return;
            const current = room.get(peerState.userId);
            if (current && current.ws === ws) {
                room.delete(peerState.userId);
                console.log(`[WS] Participant disconnected: ${peerState.userId} from room ${peerState.roomId}`);
                const discMsg = JSON.stringify({
                    type: 'DISCONNECT',
                    version: 1,
                    payload: { participantId: peerState.userId }
                });
                for (const member of room.values()) {
                    member.ws.sendText(discMsg);
                }
                if (room.size === 0) {
                    rooms.delete(peerState.roomId);
                }
            }
        }
    );
});

async function shutdownServer() {
    await stopNativeAgent();
    server.close(() => process.exit(0));
    setTimeout(() => process.exit(0), 1000).unref();
}
process.on('SIGINT', shutdownServer);
process.on('SIGTERM', shutdownServer);

server.listen(OPTS.port, OPTS.host, () => {
    const envCfg = getRoccEnvConfig();
    const binPath = findNativeBinary();
    console.log('==================================================================');
    console.log('  ROCC Native WebRTC Local Signaling & Companion Web Server');
    console.log('==================================================================');
    console.log(`  Web App URL:    http://localhost:${OPTS.port}/`);
    console.log(`  WS Signaling:   ws://localhost:${OPTS.port}/philips/rocc/mediaService/signaling`);
    console.log(`  ROCC Env:       ${envCfg.hasCredentials ? 'Configured' : 'Missing (.env credentials)'} | Origin=${OPTS.roccOrigin}`);
    console.log(`  Native Binary:  ${path.relative(ROOT_DIR, binPath)} (${fs.existsSync(binPath) ? 'found' : 'NOT built'})`);
    console.log(`  Env Loaded:     ${LOADED_ENV_FILES.length ? LOADED_ENV_FILES.join(', ') : 'none'}`);
    console.log(`  STUN Server:    ${OPTS.stun}`);
    if (OPTS.turnUrl) console.log(`  TURN Server:    ${OPTS.turnUrl}`);
    console.log('==================================================================');
});

