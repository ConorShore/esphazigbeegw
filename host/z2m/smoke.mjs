#!/usr/bin/env node
// SPDX-License-Identifier: AGPL-3.0-or-later
// Hardware-free smoke test. Runs (1) Zigbee2MQTT + zoh through start-up and shutdown and
// (2) zoh-sniff.mjs, against fake-rcp.mjs, with a private MQTT broker on a random port.
// usage: node smoke.mjs [--rcp tcp://host:port] [--keep]
//   --rcp   use an external RCP (e.g. tests/host/rcp_sim) instead of the fake one
//   --keep  keep the temporary data folder (host/z2m-data/smoke-*)
import {spawn} from "node:child_process";
import {mkdirSync, mkdtempSync, readFileSync, rmSync} from "node:fs";
import {createServer} from "node:net";
import {join} from "node:path";
import {parseArgs} from "node:util";
import {Aedes} from "aedes";
import {startFakeRcp} from "./fake-rcp.mjs";

const {values: opt} = parseArgs({options: {rcp: {type: "string"}, keep: {type: "boolean", default: false}}});
const here = import.meta.dirname;
const dataRoot = join(here, "..", "z2m-data");
mkdirSync(dataRoot, {recursive: true, mode: 0o700});
const data = mkdtempSync(join(dataRoot, "smoke-"));
const rcpLog = [];
const fake = opt.rcp ? undefined : await startFakeRcp({log: (m) => rcpLog.push(m)});
const rcp = opt.rcp ?? `tcp://127.0.0.1:${fake.address().port}`;

const broker = await Aedes.createBroker();
let bridgeState = "";
broker.on("publish", (p) => {
    if (p.topic === "zigbee2mqtt/bridge/state") bridgeState ||= p.payload.toString();
});
const mqtt = createServer(broker.handle);
await new Promise((r) => mqtt.listen(0, "127.0.0.1", r));

const results = [];
const check = (name, ok) => {
    results.push(ok);
    console.log(`${ok ? "PASS" : "FAIL"}  ${name}`);
};

function run(args, env, onLine, timeoutMs) {
    const child = spawn(process.execPath, args, {cwd: here, env: {...process.env, ...env}});
    let out = "";
    const add = (chunk) => {
        out += chunk;
        onLine?.(out, child);
    };
    child.stdout.on("data", add);
    child.stderr.on("data", add);
    const timer = setTimeout(() => child.kill("SIGKILL"), timeoutMs);
    return new Promise((resolve) => child.on("close", (code) => (clearTimeout(timer), resolve({code, out}))));
}

try {
    console.log(`RCP: ${rcp}${opt.rcp ? " (external)" : " (fake)"}`);
    const env = {RCP_PORT: rcp, MQTT_SERVER: `mqtt://127.0.0.1:${mqtt.address().port}`};
    await run(["init-config.mjs", data], env, undefined, 10000);
    // Frontend off so the test does not take port 8080.
    const {writeFileSync} = await import("node:fs");
    const cfg = join(data, "configuration.yaml");
    writeFileSync(cfg, readFileSync(cfg, "utf8").replace(/^(frontend:\n\s+enabled:\s*)true/m, "$1false"));

    let interrupted = false;
    const z2m = await run(
        [join("node_modules", "zigbee2mqtt", "index.js")],
        {ZIGBEE2MQTT_DATA: data, Z2M_ONBOARD_NO_SERVER: "1", GIT_DIR: "/dev/null", Z2M_WATCHDOG: undefined},
        (out, child) => {
            if (!interrupted && out.includes("Zigbee2MQTT started!")) {
                interrupted = true;
                setTimeout(() => child.kill("SIGINT"), 2000);
            }
        },
        60000,
    );
    console.log(z2m.out.trimEnd());
    check("zoh driver started (version queries + reset)", z2m.out.includes("Driver started"));
    check("network formed", z2m.out.includes("Network started"));
    check("Zigbee2MQTT started", z2m.out.includes("Zigbee2MQTT started!"));
    check("bridge state published over MQTT", bridgeState.includes("online"));
    check("clean shutdown", z2m.code === 0);

    const pcap = join(data, "sniff.pcap");
    // The fake emits frames; an external RCP may be silent, so there only the start-up is checked.
    const limit = opt.rcp ? ["-t", "3"] : ["-n", "3"];
    const sniff = await run(["zoh-sniff.mjs", rcp, "25", "-w", pcap, ...limit], {}, undefined, 30000);
    console.log(sniff.out.trimEnd());
    check("sniffer ran and stopped cleanly", sniff.code === 0 && sniff.out.includes("listening on channel 25"));
    if (!opt.rcp) {
        check("sniffer got 3 frames with good FCS", sniff.out.includes("3 frame(s), 0 with bad FCS"));
        check("pcap linktype is 802.15.4 TAP", readFileSync(pcap).readUInt32LE(20) === 283);
        console.log(`\nRequests seen by the fake RCP:\n  ${rcpLog.join("\n  ")}`);
    }
} finally {
    fake?.close();
    mqtt.close();
    broker.close();
    if (opt.keep) console.log(`data kept in ${data}`);
    else rmSync(data, {recursive: true, force: true});
}
const failed = results.filter((r) => !r).length;
console.log(`\n${results.length - failed}/${results.length} checks passed`);
process.exit(failed ? 1 : 0);
