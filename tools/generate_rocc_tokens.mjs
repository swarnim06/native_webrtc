#!/usr/bin/env node
import { loadRoccDotEnv, getRoccEnvConfig, provisionRoccRoom } from './rocc_env.mjs';

const loadedFiles = loadRoccDotEnv();
for (const f of loadedFiles) {
    console.log(`[Config] Loaded environment from: ${f}`);
}

const insecureTls =
    process.argv.includes('--insecure-tls') ||
    process.argv.includes('--insecure-upstream-tls') ||
    process.env.ALLOW_INSECURE_TLS === '1';

async function main() {
    try {
        console.log('==================================================================');
        console.log('  Philips ROCC Media Token Generator for Native C++ Testing');
        console.log('==================================================================');

        const cfg = getRoccEnvConfig();
        const result = await provisionRoccRoom({ insecureTls });

        console.log('\n==================================================================');
        console.log('  ROOM CONFIGURATION');
        console.log('==================================================================');
        console.log('Room ID (UUID):  ', result.roomId);
        console.log('Signaling Server:', result.signalingUrl);
        console.log('Origin Header:   ', result.origin || cfg.roccOrigin);
        console.log('Organization ID: ', result.orgId);

        console.log('\n==================================================================');
        console.log('  1. BROWSER TOKEN');
        console.log('==================================================================');
        console.log('User: ', result.browserUser);
        console.log('Token:\n' + result.browserToken);

        console.log('\n==================================================================');
        console.log('  2. NATIVE C++ CLIENT TOKEN');
        console.log('==================================================================');
        console.log('User: ', result.nativeUser);
        console.log('Token:\n' + result.nativeToken);

        console.log('\n==================================================================');
        console.log('  EXECUTION COMMANDS');
        console.log('==================================================================');
        console.log('macOS:');
        console.log(
            `./build/NativeWebRtcClient --token "${result.nativeToken}" --origin "${result.origin}" --synthetic --headless\n`
        );
        console.log('Windows (PowerShell):');
        console.log(
            `.\\build\\Release\\NativeWebRtcClient.exe --token "${result.nativeToken}" --origin "${result.origin}" --synthetic --headless`
        );
        console.log('==================================================================');
    } catch (err) {
        console.error('\n[Error]', err.message);
        process.exit(1);
    }
}

main();
