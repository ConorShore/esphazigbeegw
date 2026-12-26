// SPDX-License-Identifier: AGPL-3.0-or-later
// The real zigbee-on-host driver against rcp_sim: start, form a network, let a simulated device
// associate, send overlapping frames, stop, sniff.
// usage: node zoh_driver.mjs RCP_SIM ZOH_PACKAGE_DIR   (e.g. host/z2m/node_modules/zigbee-on-host)
import {spawn} from "node:child_process";
import {mkdtempSync, readFileSync, rmSync, writeFileSync} from "node:fs";
import {connect} from "node:net";
import {tmpdir} from "node:os";
import {join, resolve} from "node:path";
import {pathToFileURL} from "node:url";

const [, , simPath, zohDir] = process.argv;
const load = (f) => import(pathToFileURL(resolve(zohDir, "dist", f)).href);
const {OTRCPDriver} = await load("drivers/ot-rcp-driver.js");
const {setLogger} = await load("utils/logger.js");
const version = JSON.parse(readFileSync(resolve(zohDir, "package.json"))).version;

const problems = [];
const verbose = process.env.VERBOSE;
const text = (m) => (typeof m === "function" ? m() : m);
setLogger({
    debug: (m, ns) => verbose && console.log(ns, text(m)),
    info: (m, ns) => console.log(ns, text(m)),
    warning: (m, ns) => console.log("WARNING", ns, text(m)),
    error: (m, ns) => problems.push(text(m)),
});
let failures = 0;
const check = (name, ok) => {
    console.log(`${ok ? "PASS" : "FAIL"}  ${name}`);
    if (!ok) failures++;
};
const wait = (ms) => new Promise((r) => setTimeout(r, ms));

const dir = mkdtempSync(join(tmpdir(), "zoh-sim-"));
const log = join(dir, "sim.log");
writeFileSync(
    join(dir, "x.sim"),
    `peer dev   ext=00124B0001020304 rssi=-60 channel=15
peer lamp  short=1234 ext=00124B0001020305 rssi=-60 channel=15 pan=1a62
peer mute  short=4321 ext=00124B0001020306 rssi=-60 channel=15 pan=1a62 ack=off
at 1500ms dev join
at 1500ms expect peer dev joined within=2s count=1
`,
);
const sim = spawn(simPath, ["--tcp", "0", "--script", join(dir, "x.sim"), "--log", log], {stdio: ["ignore", "pipe", "inherit"]});
const simExit = new Promise((r) => sim.on("close", r));
const port = await new Promise((r) => sim.stdout.once("data", (d) => r(Number(/:(\d+)\n/.exec(d)[1]))));

async function driver(save) {
    const socket = connect({port, host: "127.0.0.1", noDelay: true});
    await new Promise((r) => socket.once("connect", r));
    const joined = [];
    const d = new OTRCPDriver(
        socket,
        {
            onFatalError: (m) => problems.push(m),
            onMACFrame: () => {},
            onFrame: () => {},
            onGPFrame: () => {},
            onDeviceJoined: (...a) => joined.push(a),
            onDeviceRejoined: () => {},
            onDeviceLeft: () => {},
            onDeviceAuthorized: () => {},
        },
        // as zohAdapter.ts
        {txChannel: 15, ccaBackoffAttempts: 1, ccaRetries: 4, enableCSMACA: true, headerUpdated: true, reTx: false, securityProcessed: true, txDelay: 0, txDelayBaseTime: 0, rxChannelAfterTxDone: 15},
        // tcKey: public default key "ZigBeeAlliance09". networkKey: public default key of Zigbee2MQTT
        {eui64: 0x4d325a6e6f486f5an, panId: 0x1a62, extendedPanId: 0xddddddddddddddddn, channel: 15, nwkUpdateId: 0, txPower: 5, tcKey: Buffer.from("5a6967426565416c6c69616e63653039", "hex"), tcKeyFrameCounter: 0, networkKey: Buffer.from("01030507090b0d0f00020406080a0c0d", "hex"), networkKeyFrameCounter: 0, networkKeySequenceNumber: 0},
        join(dir, save),
    );
    return {d, socket, joined};
}

try {
    console.log(`zigbee-on-host ${version}, node ${process.version}`);
    const {d, socket} = await driver("net");
    await d.start();
    check("start()", d.protocolVersionMajor === 4 && d.ncpVersion.startsWith("ESPHAZIGBEEGW-SIM") && d.rcpAPIVersion === 12);
    await d.formNetwork();
    check("formNetwork()", d.isNetworkUp);

    d.context.allowJoins(60, true);
    await wait(3500);
    const dev = d.context.deviceTable.get(0x00124b0001020304n);
    check("simulated device associated", dev?.address16 !== undefined);

    // 14 requests at once, every second one to a device that does not acknowledge
    const crc = (b) => b.reduce((c, x) => { c ^= x; for (let i = 0; i < 8; i++) c = c & 1 ? (c >> 1) ^ 0x8408 : c >> 1; return c; }, 0);
    const results = await Promise.allSettled(
        [...Array(14).keys()].map((i) => {
            const f = Buffer.from([0x61, 0x88, i, 0x62, 0x1a, ...(i % 2 ? [0x34, 0x12] : [0x21, 0x43]), 0, 0, 0xaa, 0, 0]);
            f.writeUInt16LE(crc(f.subarray(0, -2)), f.length - 2);
            return d.sendStreamRaw(f);
        }),
    );
    check("14 overlapping transmits, each with its own result", results.every((r, i) => (i % 2 ? r.status === "fulfilled" : r.reason?.cause === 17)));

    await d.stop();
    check("stop()", !d.isNetworkUp);
    socket.destroy();

    const s = await driver("sniff");
    // no start(): the driver refuses scans and sniffing once its network state is loaded
    await s.d.startEnergyScan([11, 12], 50, 5);
    await wait(400);
    await s.d.stopEnergyScan();
    check("energy scan", (readFileSync(log, "utf8").match(/<-- 800639/g) ?? []).length === 2);
    await s.d.startSniffer(15);
    await wait(200);
    await s.d.stopSniffer();
    check("sniffer start and stop", /-> 8.033802\n[^]*-> 8.033800\n/.test(readFileSync(log, "utf8")));
    s.socket.destroy();
} catch (e) {
    problems.push(e.stack);
    failures++;
}
sim.kill("SIGTERM");
check("simulator: expectations met, no sanitizer report", (await simExit) === 0);
if (verbose || failures) console.log(readFileSync(log, "utf8"));
for (const p of problems) console.log("driver error:", p);
rmSync(dir, {recursive: true});
console.log(failures ? `${failures} FAILED` : "all passed");
process.exit(failures ? 1 : 0);
