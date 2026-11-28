#!/usr/bin/env node
import { spawn } from 'node:child_process';
import crypto from 'node:crypto';
import net from 'node:net';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const ROOT = path.resolve(__dirname, '..');
const PORT = 18480;

function sleep(ms) {
    return new Promise((r) => setTimeout(r, ms));
}

function encodeWsTextFrame(text) {
    const payload = Buffer.from(text, 'utf8');
    const mask = crypto.randomBytes(4);
    const len = payload.length;
    let header;
    if (len < 126) {
        header = Buffer.alloc(6);
        header[0] = 0x81;
        header[1] = 0x80 | len;
        mask.copy(header, 2);
    } else {
        header = Buffer.alloc(8);
        header[0] = 0x81;
        header[1] = 0x80 | 126;
        header.writeUInt16BE(len, 2);
        mask.copy(header, 4);
    }
    const masked = Buffer.from(payload);
    for (let i = 0; i < masked.length; i++) masked[i] ^= mask[i % 4];
    return Buffer.concat([header, masked]);
}

function connectRawWs(host, port, reqPath) {
    return new Promise((resolve, reject) => {
        const sock = net.createConnection({ host, port }, () => {
            const key = crypto.randomBytes(16).toString('base64');
            sock.write([
                `GET ${reqPath} HTTP/1.1`,
                `Host: ${host}:${port}`,
                'Upgrade: websocket',
                'Connection: Upgrade',
                `Sec-WebSocket-Key: ${key}`,
                'Sec-WebSocket-Version: 13'
            ].join('\r\n') + '\r\n\r\n');
        });

        let buf = Buffer.alloc(0);
        let upgraded = false;
        const listeners = [];

        sock.on('error', reject);
        sock.on('data', (chunk) => {
            buf = Buffer.concat([buf, chunk]);
            if (!upgraded) {
                const idx = buf.indexOf('\r\n\r\n');
                if (idx === -1) return;
                upgraded = true;
                buf = buf.subarray(idx + 4);
                if (buf.length >= 2 && buf[0] === 0x0d && buf[1] === 0x0a) {
                    reject(new Error('Trailing CRLF corrupting WebSocket stream after 101 headers'));
                    return;
                }
                resolve({
                    send: (obj) => sock.write(encodeWsTextFrame(JSON.stringify(obj))),
                    onMsg: (fn) => listeners.push(fn),
                    close: () => sock.destroy()
                });
            }
            while (buf.length >= 2) {
                const opcode = buf[0] & 0x0f;
                let len = buf[1] & 0x7f;
                let off = 2;
                if (len === 126) {
                    if (buf.length < 4) return;
                    len = buf.readUInt16BE(2);
                    off = 4;
                } else if (len === 127) {
                    if (buf.length < 10) return;
                    len = Number(buf.readBigUInt64BE(2));
                    off = 10;
                }
                if (buf.length < off + len) return;
                const payload = buf.subarray(off, off + len);
                buf = buf.subarray(off + len);
                if (opcode === 0x1) {
                    const parsed = JSON.parse(payload.toString('utf8'));
                    listeners.forEach((fn) => fn(parsed));
                }
            }
        });
    });
}

async function main() {
    const server = spawn(process.execPath, [path.join(__dirname, 'rocc_dev_server.mjs'), '--port', String(PORT)], {
        stdio: ['ignore', 'pipe', 'pipe']
    });

    let nativeProc = null;
    let ws = null;

    try {
        await sleep(400);
        const pageRes = await fetch(`http://127.0.0.1:${PORT}/`);
        if (!pageRes.ok) throw new Error(`GET / failed: ${pageRes.status}`);
        const html = await pageRes.text();
        if (!html.includes('ROCC Native WebRTC')) throw new Error('Unexpected HTML body');

        const roomRes = await fetch(`http://127.0.0.1:${PORT}/api/rooms`, {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: '{}'
        });
        if (!roomRes.ok) throw new Error(`POST /api/rooms failed: ${roomRes.status}`);
        const room = await roomRes.json();
        console.log(`[Verify] Created room=${room.roomId}`);

        let serverLogs = '';
        server.stdout.on('data', (d) => { serverLogs += d.toString(); });
        server.stderr.on('data', (d) => { serverLogs += d.toString(); });

        // Connect simulated browser participant via /proxy with custom Origin header
        const proxyPath = `/proxy?target=${encodeURIComponent(`ws://127.0.0.1:${PORT}/philips/rocc/mediaService/signaling`)}&origin=${encodeURIComponent('https://ipl.rnd-radcc-pci.hsp.philips.com')}`;
        ws = await connectRawWs('127.0.0.1', PORT, proxyPath);
        let gotAuth = false;
        let gotNativeOffer = null;
        let gotNativeIce = 0;

        ws.onMsg((msg) => {
            if (msg.type === 'AUTH') gotAuth = true;
            if (msg.type === 'SDP' && msg.payload?.type === 'offer') gotNativeOffer = msg.payload;
            if (msg.type === 'ICE') gotNativeIce++;
        });

        ws.send({
            type: 'AUTH',
            version: 1,
            payload: { roomId: room.roomId, token: room.browserToken }
        });

        for (let i = 0; i < 20 && !gotAuth; i++) await sleep(50);
        if (!gotAuth) throw new Error(`Browser peer failed AUTH via /proxy.\nServer logs:\n${serverLogs}`);

        // Start native C++ client using the minted nativeToken + --origin + --header!
        const bin = path.join(ROOT, 'build', 'NativeWebRtcClient');
        nativeProc = spawn(bin, [
            '--token', room.nativeToken,
            '--room', room.roomId,
            '--origin', 'https://ipl.rnd-radcc-pci.hsp.philips.com',
            '--header', 'org_ctxt_header: {"Org-Id":"1c242772-0018-4d17-affb-04186bba9360"}',
            '--synthetic',
            '--width', '1280',
            '--height', '720',
            '--fps', '15',
            '--no-tls',
            '--headless',
            '--stats-interval', '1'
        ], { stdio: ['ignore', 'pipe', 'pipe'] });

        let nativeLogs = '';
        nativeProc.stdout.on('data', (d) => { nativeLogs += d.toString(); });
        nativeProc.stderr.on('data', (d) => { nativeLogs += d.toString(); });

        for (let i = 0; i < 80 && !gotNativeOffer; i++) await sleep(100);
        if (!gotNativeOffer) {
            throw new Error(`Timed out waiting for NativeWebRtcClient SDP offer.\nLogs:\n${nativeLogs}`);
        }
        // Give ICE gathering a brief moment
        for (let i = 0; i < 15 && gotNativeIce === 0; i++) await sleep(100);

        if (!Array.isArray(gotNativeOffer.tracks) || gotNativeOffer.tracks.length === 0) {
            throw new Error(`Expected non-empty tracks[] in SDP offer, got: ${JSON.stringify(gotNativeOffer.tracks)}\nSDP:\n${gotNativeOffer.sdp}\nLogs:\n${nativeLogs}`);
        }
        const videoTrack = gotNativeOffer.tracks[0];
        if (videoTrack.kind !== 'video' || !videoTrack.mid || videoTrack.name !== 'Display 1') {
            throw new Error(`Unexpected track metadata: ${JSON.stringify(videoTrack)}`);
        }

        console.log(`[PASS] NativeWebRtcClient sent SDP offer (${gotNativeOffer.sdp.length}B), track=${JSON.stringify(videoTrack)}, iceCandidates=${gotNativeIce}`);
    } finally {
        if (ws) ws.close();
        if (nativeProc) nativeProc.kill('SIGTERM');
        server.kill('SIGTERM');
    }
}

main().catch((err) => {
    console.error('[FAIL]', err);
    process.exit(1);
});

