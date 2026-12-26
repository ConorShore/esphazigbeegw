// SPDX-License-Identifier: AGPL-3.0-or-later
// Create <dataDir>/configuration.yaml and zoh_config.json from the template, with random network
// identity. Existing files are kept. usage: node init-config.mjs <dataDir>
// env: RCP_PORT (serial path or tcp://host:port), MQTT_SERVER
import {randomBytes, randomInt} from "node:crypto";
import {chmodSync, existsSync, mkdirSync, readFileSync, writeFileSync} from "node:fs";
import {join, resolve} from "node:path";

const dataDir = resolve(process.argv[2] ?? join(import.meta.dirname, "..", "z2m-data"));
mkdirSync(dataDir, {recursive: true, mode: 0o700});

const configPath = join(dataDir, "configuration.yaml");
const bytes = (n) => `[${[...randomBytes(n)].join(", ")}]`;
const replace = (text, pattern, value) => {
    if (!pattern.test(text)) throw new Error(`${configPath}: no line matching ${pattern}`);
    return text.replace(pattern, (_m, prefix) => prefix + value);
};

let config;
if (existsSync(configPath)) {
    config = readFileSync(configPath, "utf8");
} else {
    config = readFileSync(join(import.meta.dirname, "configuration.example.yaml"), "utf8");
    config = replace(config, /^(\s*network_key:\s*)GENERATE/m, bytes(16));
    config = replace(config, /^(\s*pan_id:\s*)GENERATE/m, String(randomInt(1, 0xfffe)));
    config = replace(config, /^(\s*ext_pan_id:\s*)GENERATE/m, bytes(8));
    console.error(`Created ${configPath} with a new network key and PAN ID.`);
}
// Only rewrite these when asked to through the environment.
if (process.env.RCP_PORT) config = replace(config, /^(\s+port:\s*)(?:['"]?(?:\/|tcp:|COM).*)$/m, process.env.RCP_PORT);
if (process.env.MQTT_SERVER) config = replace(config, /^(\s+server:\s*).*$/m, process.env.MQTT_SERVER);
writeFileSync(configPath, config, {mode: 0o600});
chmodSync(configPath, 0o600);

// Every zoh install shares one default EUI64, so give this one its own (locally administered).
const zohPath = join(dataDir, "zoh_config.json");
if (!existsSync(zohPath)) {
    const eui = randomBytes(8);
    eui[0] = (eui[0] | 0x02) & 0xfe;
    writeFileSync(zohPath, `${JSON.stringify({eui64: `0x${eui.toString("hex")}`, tiSerialSkipBootloader: false}, null, 4)}\n`, {mode: 0o600});
}
