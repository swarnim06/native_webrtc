#!/usr/bin/env node
import http from 'node:http';
import crypto from 'node:crypto';
import fs from 'node:fs';
import net from 'node:net';
import path from 'node:path';
import tls from 'node:tls';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const ROOT_DIR = path.resolve(__dirname, '..');
const WEB_INDEX_PATH = path.join(ROOT_DIR, 'web', 'index.html');

function parseCliArgs() {
    const args = process.argv.slice(2);
    const opts = {
        port: Number(process.env.PORT || 8480),
        host: process.env.HOST || '0.0.0.0',
        stun: process.env.STUN_URL || 'stun:stun.l.google.com:19302',
        turnUrl: process.env.TURN_URL || '',
        turnUser: process.env.TURN_USER || '',
        turnPass: process.env.TURN_PASS || '',
        insecureUpstreamTls: process.env.ALLOW_INSECURE_TLS === '1'
    };
    for (let i = 0; i < args.length; i++) {
        const a = args[i];
        if (a === '--port' && args[i + 1]) opts.port = Number(args[++i]);
        else if (a === '--host' && args[i + 1]) opts.host = args[++i];
        else if (a === '--stun' && args[i + 1]) opts.stun = args[++i];
        else if (a === '--turn' && args[i + 1]) opts.turnUrl = args[++i];
        else if (a === '--turn-user' && args[i + 1]) opts.turnUser = args[++i];
        else if (a === '--turn-pass' && args[i + 1]) opts.turnPass = args[++i];
        else if (a === '--insecure-upstream-tls') opts.insecureUpstreamTls = true;
    }
    return opts;
}

const OPTS = parseCliArgs();
const LOCAL_JWT_SECRET = crypto.randomBytes(32);

function toBase64Url(input) {
    return Buffer.from(input)
        .toString('base64')
        .replace(/=/g, '')
        .replace(/\+/g, '-')
        .replace(/\//g, '_');
}

function decodeJwtPayload(token) {
    const parts = String(token || '').split('.');
    if (parts.length !== 3) return null;
    try {
        const padded = parts[1].replace(/-/g, '+').replace(/_/g, '/');
        const jsonStr = Buffer.from(padded, 'base64').toString('utf8');
        return JSON.parse(jsonStr);
    } catch {
        return null;
    }
}

function signTestJwt(payloadObj) {
    const header = toBase64Url(JSON.stringify({ alg: 'HS256', typ: 'JWT' }));
    const payload = toBase64Url(JSON.stringify(payloadObj));
    const sig = crypto
        .createHmac('sha256', LOCAL_JWT_SECRET)
        .update(`${header}.${payload}`)
        .digest('base64')
        .replace(/=/g, '')
        .replace(/\+/g, '-')
        .replace(/\//g, '_');
    return `${header}.${payload}.${sig}`;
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
        this.buffer = Buffer.concat([this.buffer, chunk]);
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
                len = Number(bigLen);
                offset += 8;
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
                }
            } else if (opcode === 0x0 && this.fragmentedOpcode !== null) {
                this.fragmentChunks.push(payload);
                if (fin) {
                    const combined = Buffer.concat(this.fragmentChunks).toString('utf8');
                    this.fragmentedOpcode = null;
                    this.fragmentChunks = [];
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

const server = http.createServer((req, res) => {
    const reqUrl = new URL(req.url, `http://${req.headers.host || 'localhost'}`);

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
        res.writeHead(200, { 'Content-Type': 'application/json' });
        res.end(JSON.stringify({ status: 'ok', rooms: roomSummary }));
        return;
    }

    if (req.method === 'POST' && reqUrl.pathname === '/api/rooms') {
        let body = '';
        req.on('data', (c) => { body += c; });
        req.on('end', () => {
            let parsed = {};
            try { parsed = body ? JSON.parse(body) : {}; } catch {}

            const roomId = parsed.roomId || crypto.randomUUID();
            const browserName = parsed.browserName || 'browser_operator';
            const nativeName = parsed.nativeName || 'native_windows_client';
            const hostHeader = req.headers.host || `127.0.0.1:${OPTS.port}`;
            const signalingUrl = `ws://${hostHeader}/philips/rocc/mediaService/signaling`;
            const exp = Math.floor(Date.now() / 1000) + 4 * 3600;

            const browserUserId = crypto.randomUUID();
            const nativeUserId = crypto.randomUUID();

            const browserToken = signTestJwt({
                sub: roomId,
                aud: [browserUserId],
                orgId: 'local-test-org',
                roomUniqueName: roomId,
                userUniqueName: browserName,
                signalingUrl,
                exp
            });

            const nativeToken = signTestJwt({
                sub: roomId,
                aud: [nativeUserId],
                orgId: 'local-test-org',
                roomUniqueName: roomId,
                userUniqueName: nativeName,
                signalingUrl,
                exp
            });

            getOrCreateRoom(roomId);
            console.log(`[API] Minted local ROCC roomId=${roomId} signalingUrl=${signalingUrl}`);

            res.writeHead(200, { 'Content-Type': 'application/json' });
            res.end(JSON.stringify({
                roomId,
                signalingUrl,
                browserUserId,
                browserName,
                browserToken,
                nativeUserId,
                nativeName,
                nativeToken
            }));
        });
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

    const onConnect = () => {
        const lines = [
            `GET ${upstreamPath} HTTP/1.1`,
            `Host: ${targetUrl.host}`,
            'Upgrade: websocket',
            'Connection: Upgrade',
            `Sec-WebSocket-Key: ${upstreamKey}`,
            'Sec-WebSocket-Version: 13',
            `User-Agent: ${req.headers['user-agent'] || 'ROCC-Native-Proxy/1.0'}`
        ];
        if (originHeader) {
            lines.push(`Origin: ${originHeader}`);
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
    const reqUrl = new URL(req.url, `http://${req.headers.host || 'localhost'}`);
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

server.listen(OPTS.port, OPTS.host, () => {
    console.log('==================================================================');
    console.log('  ROCC Native WebRTC Local Signaling & Companion Web Server');
    console.log('==================================================================');
    console.log(`  Web App URL:    http://localhost:${OPTS.port}/`);
    console.log(`  WS Signaling:   ws://localhost:${OPTS.port}/philips/rocc/mediaService/signaling`);
    console.log(`  STUN Server:    ${OPTS.stun}`);
    if (OPTS.turnUrl) console.log(`  TURN Server:    ${OPTS.turnUrl}`);
    console.log('==================================================================');
});

