import fs from 'fs';
import path from 'path';
import { createRequire } from 'module';

const playwrightModules = '/Users/swarnim/Datasource/github/philips-internals/rocc-media-client-sdk/playwright-test/node_modules';
const require = createRequire(path.join(playwrightModules, 'package.json'));

const jwt = require('jsonwebtoken');
const { v4: uuidv4 } = require('uuid');

// Locate .env from rocc-media-client-sdk/playwright-test/tests/.env
const defaultEnvPath = '/Users/swarnim/Datasource/github/philips-internals/rocc-media-client-sdk/playwright-test/tests/.env';
const envPath = fs.existsSync(defaultEnvPath) ? defaultEnvPath : path.resolve('.env');

if (fs.existsSync(envPath)) {
    const envContent = fs.readFileSync(envPath, 'utf8');
    envContent.split('\n').forEach(line => {
        const trimmed = line.trim();
        if (trimmed && !trimmed.startsWith('#') && trimmed.includes('=')) {
            const idx = trimmed.indexOf('=');
            const key = trimmed.slice(0, idx).trim();
            const val = trimmed.slice(idx + 1).trim();
            process.env[key] = val;
        }
    });
    console.log(`[Config] Loaded environment variables from: ${envPath}`);
} else {
    console.warn(`[Config] Warning: ${envPath} not found.`);
}

const MEDIA_SERVICE_URL = process.env.MEDIA_SERVICE_URL || 'https://rocc-media-service-dev.rnd-radcc-pci.hsp.philips.com';
const HSDP_IAM_URL = process.env.HSDP_IAM_URL || 'https://iam-client-test.us-east.philips-healthsuite.com';
const SERVICE_AUTH_ISSUER = process.env.SERVICE_AUTH_ISSUER;
const SERVICE_AUTH_PRIVATE_KEY = process.env.SERVICE_AUTH_PRIVATE_KEY;

async function generateServiceToken() {
    if (!SERVICE_AUTH_ISSUER || !SERVICE_AUTH_PRIVATE_KEY) {
        throw new Error("Missing SERVICE_AUTH_ISSUER or SERVICE_AUTH_PRIVATE_KEY in .env");
    }

    const PRIVATE_KEY_PREFIX = "-----BEGIN RSA PRIVATE KEY-----\n";
    const PRIVATE_KEY_SUFFIX = "\n-----END RSA PRIVATE KEY-----";
    const privateKeyPem = `${PRIVATE_KEY_PREFIX}${SERVICE_AUTH_PRIVATE_KEY.trim()}${PRIVATE_KEY_SUFFIX}`;
    
    const MINUTES_30 = 30 * 60 * 1000;
    const payload = {
        iss: SERVICE_AUTH_ISSUER,
        sub: SERVICE_AUTH_ISSUER,
        exp: Math.floor((Date.now() + MINUTES_30) / 1000),
        aud: [`${HSDP_IAM_URL}/oauth2/access_token`]
    };

    console.log("[IAM] Signing JWT assertion with RS256 for issuer:", SERVICE_AUTH_ISSUER);
    const assertion = jwt.sign(payload, privateKeyPem, { algorithm: "RS256" });

    const body = `grant_type=urn:ietf:params:oauth:grant-type:jwt-bearer&assertion=${assertion}`;
    const response = await fetch(`${HSDP_IAM_URL}/authorize/oauth2/token`, {
        method: "POST",
        headers: {
            "Content-Type": "application/x-www-form-urlencoded",
            "api-version": "2"
        },
        body: body
    });

    if (!response.ok) {
        const errText = await response.text();
        throw new Error(`HSDP IAM token failure (${response.status}): ${errText}`);
    }

    const data = await response.json();
    return data.access_token;
}

async function createRoom(roomId, serviceToken) {
    console.log(`[MediaService] Creating Room: ${roomId}`);
    const response = await fetch(`${MEDIA_SERVICE_URL}/philips/rocc/mediaService/Room`, {
        method: "POST",
        headers: {
            "api-version": "1.0.0",
            "Authorization": serviceToken,
            "Content-Type": "application/json"
        },
        body: JSON.stringify({
            uniqueName: roomId,
            configurations: { maxParticipants: 10 }
        })
    });

    if (!response.ok) {
        const err = await response.text();
        throw new Error(`Create Room failed (${response.status}): ${err}`);
    }
    return response.json();
}

async function generateRoomTokenForUser(roomId, userId, serviceToken, ttl = 3600) {
    console.log(`[MediaService] Generating Token for User: ${userId} in Room: ${roomId}`);
    const response = await fetch(`${MEDIA_SERVICE_URL}/philips/rocc/mediaService/Token`, {
        method: "POST",
        headers: {
            "api-version": "1.0.0",
            "Authorization": serviceToken,
            "Content-Type": "application/json"
        },
        body: JSON.stringify({
            userUniqueName: userId,
            roomUniqueName: roomId,
            ttl
        })
    });

    if (!response.ok) {
        const err = await response.text();
        throw new Error(`Generate Room Token failed (${response.status}): ${err}`);
    }
    return response.text();
}

async function main() {
    try {
        console.log("==================================================================");
        console.log("  Philips ROCC Media Token Generator for Native C++ Testing");
        console.log("==================================================================");

        const serviceToken = await generateServiceToken();
        console.log("[IAM] Service Access Token obtained successfully.\n");

        const roomId = uuidv4();
        await createRoom(roomId, serviceToken);

        const browserUser = "browser_operator";
        const nativeUser = "native_windows_client";

        const browserToken = await generateRoomTokenForUser(roomId, browserUser, serviceToken);
        const nativeToken = await generateRoomTokenForUser(roomId, nativeUser, serviceToken);

        const decoded = jwt.decode(nativeToken);

        console.log("\n==================================================================");
        console.log("  ROOM CONFIGURATION");
        console.log("==================================================================");
        console.log("Room ID (UUID):  ", roomId);
        console.log("Signaling Server:", decoded?.signalingUrl || `${MEDIA_SERVICE_URL}/philips/rocc/mediaService/signaling`);
        console.log("Organization ID: ", decoded?.orgId);

        console.log("\n==================================================================");
        console.log("  1. BROWSER TOKEN (for rocc-media-client-sdk / test web app)");
        console.log("==================================================================");
        console.log("User: ", browserUser);
        console.log("Token:\n" + browserToken);

        console.log("\n==================================================================");
        console.log("  2. NATIVE C++ WINDOWS CLIENT TOKEN");
        console.log("==================================================================");
        console.log("User: ", nativeUser);
        console.log("Token:\n" + nativeToken);

        console.log("\n==================================================================");
        console.log("  EXECUTION INSTRUCTIONS FOR WINDOWS NATIVE CLIENT");
        console.log("==================================================================");
        
        let wsHost = "127.0.0.1";
        let wsPort = "443";
        let wsPath = "/philips/rocc/mediaService/signaling";

        if (decoded?.signalingUrl) {
            try {
                const parsed = new URL(decoded.signalingUrl);
                wsHost = parsed.hostname;
                wsPort = parsed.port || (parsed.protocol === "wss:" ? "443" : "80");
                wsPath = parsed.pathname;
            } catch (e) {}
        }

        console.log(`Run the following command:\n`);
        console.log(`./Release/NativeWebRtcClient.exe \\`);
        console.log(`    --host ${wsHost} \\`);
        console.log(`    --port ${wsPort} \\`);
        console.log(`    --path "${wsPath}" \\`);
        console.log(`    --room "${roomId}" \\`);
        console.log(`    --token "${nativeToken}" \\`);
        console.log(`    --user "${nativeUser}"\n`);
        console.log("==================================================================");

    } catch (err) {
        console.error("\n[Error]", err.message);
        process.exit(1);
    }
}

main();
