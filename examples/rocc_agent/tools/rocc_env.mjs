import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import https from 'node:https';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
export const ROOT_DIR = path.resolve(__dirname, '..');

const FALLBACK_PLAYWRIGHT_ENV =
    '/Users/swarnim/Datasource/github/philips-internals/rocc-media-client-sdk/playwright-test/tests/.env';

function parseEnvFile(filePath) {
    if (!fs.existsSync(filePath)) return false;
    const content = fs.readFileSync(filePath, 'utf8');
    for (const rawLine of content.split(/\r?\n/)) {
        const line = rawLine.trim();
        if (!line || line.startsWith('#')) continue;
        const eqIdx = line.indexOf('=');
        if (eqIdx <= 0) continue;
        const key = line.slice(0, eqIdx).trim();
        let val = line.slice(eqIdx + 1).trim();
        if (
            (val.startsWith('"') && val.endsWith('"')) ||
            (val.startsWith("'") && val.endsWith("'"))
        ) {
            val = val.slice(1, -1);
        }
        if (!(key in process.env) || process.env[key] === '') {
            process.env[key] = val;
        }
    }
    return true;
}

export function loadRoccDotEnv() {
    const loadedFrom = [];
    const localEnv = path.join(ROOT_DIR, '.env');
    const repoRootEnv = path.resolve(ROOT_DIR, '..', '..', '.env');
    if (parseEnvFile(localEnv)) loadedFrom.push(localEnv);
    if (parseEnvFile(repoRootEnv)) loadedFrom.push(repoRootEnv);
    if (parseEnvFile(FALLBACK_PLAYWRIGHT_ENV)) loadedFrom.push(FALLBACK_PLAYWRIGHT_ENV);
    return loadedFrom;
}

export function getRoccEnvConfig() {
    const mediaServiceUrl =
        process.env.MEDIA_SERVICE_URL || 'https://rocc-media-service-dev.rnd-radcc-pci.hsp.philips.com';
    const hsdpIamUrl =
        process.env.HSDP_IAM_URL || 'https://iam-client-test.us-east.philips-healthsuite.com';
    const roccOrigin =
        process.env.ROCC_ORIGIN || 'https://ipl.rnd-radcc-pci.hsp.philips.com';
    const serviceAuthIssuer = process.env.SERVICE_AUTH_ISSUER || '';
    const serviceAuthPrivateKey = process.env.SERVICE_AUTH_PRIVATE_KEY || '';
    const allowInsecureTls = process.env.ALLOW_INSECURE_TLS === '1';

    return {
        mediaServiceUrl,
        hsdpIamUrl,
        roccOrigin,
        serviceAuthIssuer,
        serviceAuthPrivateKey,
        allowInsecureTls,
        hasCredentials: Boolean(serviceAuthIssuer && serviceAuthPrivateKey)
    };
}

function toBase64Url(input) {
    return Buffer.from(input)
        .toString('base64')
        .replace(/=/g, '')
        .replace(/\+/g, '-')
        .replace(/\//g, '_');
}

export function decodeJwtPayload(token) {
    const parts = String(token || '').trim().split('.');
    if (parts.length !== 3) return null;
    try {
        const padded = parts[1].replace(/-/g, '+').replace(/_/g, '/');
        return JSON.parse(Buffer.from(padded, 'base64').toString('utf8'));
    } catch {
        return null;
    }
}

export function signRs256Jwt(payloadObj, rawPrivateKey) {
    let pem = String(rawPrivateKey || '').replace(/\\n/g, '\n').trim();
    if (!pem.includes('BEGIN ')) {
        pem = `-----BEGIN RSA PRIVATE KEY-----\n${pem}\n-----END RSA PRIVATE KEY-----`;
    }
    const header = toBase64Url(JSON.stringify({ alg: 'RS256', typ: 'JWT' }));
    const payload = toBase64Url(JSON.stringify(payloadObj));
    const signingInput = `${header}.${payload}`;
    const signer = crypto.createSign('RSA-SHA256');
    signer.update(signingInput);
    signer.end();
    const signature = toBase64Url(signer.sign(pem));
    return `${signingInput}.${signature}`;
}

export function signHs256Jwt(payloadObj, secret) {
    const header = toBase64Url(JSON.stringify({ alg: 'HS256', typ: 'JWT' }));
    const payload = toBase64Url(JSON.stringify(payloadObj));
    const sig = toBase64Url(
        crypto.createHmac('sha256', secret).update(`${header}.${payload}`).digest()
    );
    return `${header}.${payload}.${sig}`;
}

function httpRequest(urlStr, { method = 'GET', headers = {}, body = '', insecureTls = false } = {}) {
    return new Promise((resolve, reject) => {
        const url = new URL(urlStr);
        const mod = url.protocol === 'https:' ? https : http;
        const reqHeaders = { ...headers };
        if (body && !reqHeaders['Content-Length']) {
            reqHeaders['Content-Length'] = Buffer.byteLength(body, 'utf8');
        }
        const options = {
            method,
            hostname: url.hostname,
            port: url.port || (url.protocol === 'https:' ? 443 : 80),
            path: `${url.pathname}${url.search}`,
            headers: reqHeaders
        };
        if (url.protocol === 'https:') {
            options.rejectUnauthorized = !insecureTls;
        }
        const req = mod.request(options, (res) => {
            const chunks = [];
            res.on('data', (c) => chunks.push(c));
            res.on('end', () => {
                const text = Buffer.concat(chunks).toString('utf8');
                resolve({
                    ok: res.statusCode >= 200 && res.statusCode < 300,
                    status: res.statusCode || 0,
                    text
                });
            });
        });
        req.on('error', reject);
        if (body) req.write(body);
        req.end();
    });
}

export async function generateServiceToken(cfg, insecureTls = cfg.allowInsecureTls) {
    if (!cfg.serviceAuthIssuer || !cfg.serviceAuthPrivateKey) {
        throw new Error('Missing SERVICE_AUTH_ISSUER or SERVICE_AUTH_PRIVATE_KEY in .env');
    }
    const nowSec = Math.floor(Date.now() / 1000);
    const assertion = signRs256Jwt(
        {
            iss: cfg.serviceAuthIssuer,
            sub: cfg.serviceAuthIssuer,
            exp: nowSec + 30 * 60,
            aud: [`${cfg.hsdpIamUrl}/oauth2/access_token`]
        },
        cfg.serviceAuthPrivateKey
    );

    const formBody = `grant_type=urn:ietf:params:oauth:grant-type:jwt-bearer&assertion=${assertion}`;
    const res = await httpRequest(`${cfg.hsdpIamUrl}/authorize/oauth2/token`, {
        method: 'POST',
        headers: {
            'Content-Type': 'application/x-www-form-urlencoded',
            'api-version': '2'
        },
        body: formBody,
        insecureTls
    });

    if (!res.ok) {
        throw new Error(`HSDP IAM token failure (${res.status}): ${res.text}`);
    }
    const data = JSON.parse(res.text);
    return data.access_token;
}

export async function provisionRoccRoom({
    roomId = crypto.randomUUID(),
    browserUser = 'browser_operator',
    nativeUser = 'native_windows_client',
    mediaServiceUrl,
    hsdpIamUrl,
    roccOrigin,
    ttl = 3600,
    insecureTls
} = {}) {
    const baseCfg = getRoccEnvConfig();
    const cfg = {
        ...baseCfg,
        mediaServiceUrl: mediaServiceUrl || baseCfg.mediaServiceUrl,
        hsdpIamUrl: hsdpIamUrl || baseCfg.hsdpIamUrl,
        roccOrigin: roccOrigin ?? baseCfg.roccOrigin
    };
    const useInsecure = insecureTls !== undefined ? Boolean(insecureTls) : cfg.allowInsecureTls;

    const serviceToken = await generateServiceToken(cfg, useInsecure);

    const roomRes = await httpRequest(`${cfg.mediaServiceUrl}/philips/rocc/mediaService/Room`, {
        method: 'POST',
        headers: {
            'api-version': '1.0.0',
            'Authorization': serviceToken,
            'Content-Type': 'application/json'
        },
        body: JSON.stringify({
            uniqueName: roomId,
            configurations: { maxParticipants: 10 }
        }),
        insecureTls: useInsecure
    });

    if (!roomRes.ok) {
        throw new Error(`Create Room failed (${roomRes.status}): ${roomRes.text}`);
    }

    const mintUserToken = async (userUniqueName) => {
        const tokenRes = await httpRequest(`${cfg.mediaServiceUrl}/philips/rocc/mediaService/Token`, {
            method: 'POST',
            headers: {
                'api-version': '1.0.0',
                'Authorization': serviceToken,
                'Content-Type': 'application/json'
            },
            body: JSON.stringify({
                userUniqueName,
                roomUniqueName: roomId,
                ttl
            }),
            insecureTls: useInsecure
        });
        if (!tokenRes.ok) {
            throw new Error(`Generate Room Token failed for ${userUniqueName} (${tokenRes.status}): ${tokenRes.text}`);
        }
        return tokenRes.text.trim();
    };

    const [browserToken, nativeToken] = await Promise.all([
        mintUserToken(browserUser),
        mintUserToken(nativeUser)
    ]);

    const decoded = decodeJwtPayload(nativeToken) || {};
    const signalingUrl =
        decoded.signalingUrl || `${cfg.mediaServiceUrl.replace(/^http/, 'ws')}/philips/rocc/mediaService/signaling`;

    return {
        roomId,
        signalingUrl,
        origin: cfg.roccOrigin,
        orgId: decoded.orgId || '',
        browserUser,
        browserToken,
        nativeUser,
        nativeToken,
        mediaServiceUrl: cfg.mediaServiceUrl
    };
}
