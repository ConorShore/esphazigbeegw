#!/usr/bin/env node
// SPDX-License-Identifier: AGPL-3.0-or-later
// Sniff 802.15.4 frames through a Spinel RCP with zigbee-on-host's OTRCPDriver, using the same
// transport class (serial settings, XON/XOFF, tcp://) as Zigbee2MQTT. Run with Node 24.
//
// usage: node zoh-sniff.mjs <serial path | tcp://host:port> <channel 11-26> [options]
//   -w FILE|-      write pcap (LINKTYPE 283, 802.15.4 TAP: channel + RSSI); "-" = stdout
//   -b BAUD        serial baud rate (default 921600)
//   -n COUNT       exit after COUNT frames
//   -t SECONDS     exit after SECONDS
//   --settle MS    wait after opening a serial port, in case that reset the board (default 1000)
//   -v             also show zoh/herdsman debug logs
// Live in Wireshark:  node zoh-sniff.mjs PORT 25 -w - | wireshark -k -i -
import {closeSync, mkdtempSync, openSync, rmSync, writeSync} from "node:fs";
import {tmpdir} from "node:os";
import {join} from "node:path";
import {parseArgs} from "node:util";
import {setLogger as setHerdsmanLogger} from "zigbee-herdsman";
import {AdapterTransport} from "zigbee-herdsman/dist/adapter/transport.js";
import {OTRCPDriver} from "zigbee-on-host";
import {setLogger as setZohLogger} from "zigbee-on-host/dist/utils/logger.js";

const usage = "usage: node zoh-sniff.mjs <serial path|tcp://host:port> <channel 11-26> [-w file.pcap|-] [-b baud] [-n count] [-t seconds] [--settle ms] [-v]";
const {values: opt, positionals} = parseArgs({
    allowPositionals: true,
    options: {
        write: {type: "string", short: "w"},
        baud: {type: "string", short: "b", default: "921600"},
        count: {type: "string", short: "n"},
        time: {type: "string", short: "t"},
        settle: {type: "string", default: "1000"},
        verbose: {type: "boolean", short: "v", default: false},
    },
});
const [path, channelArg] = positionals;
const channel = Number(channelArg);
if (!path || !Number.isInteger(channel) || channel < 11 || channel > 26) {
    console.error(usage);
    process.exit(2);
}

// stdout may carry the pcap stream, so every log goes to stderr.
const log = (ns, m) => process.stderr.write(`${ns}: ${typeof m === "function" ? m() : m}\n`);
const logger = {
    debug: (m, ns) => opt.verbose && log(ns, m),
    info: (m, ns) => log(ns, m),
    warning: (m, ns) => log(ns, m),
    error: (m, ns) => log(ns, m),
};
setZohLogger(logger);
setHerdsmanLogger(logger);

let pcap;
if (opt.write) {
    pcap = opt.write === "-" ? 1 : openSync(opt.write, "w");
    const h = Buffer.alloc(24);
    h.writeUInt32LE(0xa1b2c3d4, 0);
    h.writeUInt16LE(2, 4);
    h.writeUInt16LE(4, 6);
    h.writeUInt32LE(65535, 16);
    h.writeUInt32LE(283, 20); // LINKTYPE_IEEE802_15_4_TAP
    writeSync(pcap, h);
}

function writePcap(psdu, rssi) {
    const tap = Buffer.alloc(28);
    tap.writeUInt16LE(tap.length, 2); // version 0, reserved, total header length
    tap.writeUInt16LE(0, 4); // TLV: FCS type
    tap.writeUInt16LE(1, 6);
    tap.writeUInt8(1, 8); // 16-bit CRC
    tap.writeUInt16LE(1, 12); // TLV: RSS in dBm, float32
    tap.writeUInt16LE(4, 14);
    tap.writeFloatLE(rssi ?? 0, 16);
    tap.writeUInt16LE(3, 20); // TLV: channel assignment (u16 channel, u8 page 0)
    tap.writeUInt16LE(3, 22);
    tap.writeUInt16LE(channel, 24);
    const rec = Buffer.alloc(16);
    const now = Date.now();
    rec.writeUInt32LE(Math.floor(now / 1000), 0);
    rec.writeUInt32LE((now % 1000) * 1000, 4);
    rec.writeUInt32LE(tap.length + psdu.length, 8);
    rec.writeUInt32LE(tap.length + psdu.length, 12);
    writeSync(pcap, Buffer.concat([rec, tap, psdu]));
}

// IEEE 802.15.4 FCS: CRC-16/KERMIT, sent low byte first.
function fcsOk(psdu) {
    let crc = 0;
    for (const byte of psdu.subarray(0, -2)) {
        crc ^= byte;
        for (let i = 0; i < 8; i++) crc = crc & 1 ? (crc >>> 1) ^ 0x8408 : crc >>> 1;
    }
    return psdu.length >= 2 && psdu.readUInt16LE(psdu.length - 2) === crc;
}

// Short human summary of the MAC header (frame versions 0/1, as used by Zigbee).
function describe(psdu) {
    if (psdu.length < 5) return "short frame";
    const fcf = psdu.readUInt16LE(0);
    const type = ["Beacon", "Data", "Ack", "Command"][fcf & 7] ?? `type${fcf & 7}`;
    let out = `${type} seq=${psdu[2]}`;
    if (((fcf >> 12) & 3) > 1) return out;
    let o = 3;
    const hex = (n) => {
        const b = Buffer.from(psdu.subarray(o, o + n)).reverse();
        o += n;
        return b.toString("hex");
    };
    const dstMode = (fcf >> 10) & 3;
    const srcMode = (fcf >> 14) & 3;
    const size = {2: 2, 3: 8};
    if (size[dstMode]) out += ` pan=${hex(2)} dst=${hex(size[dstMode])}`;
    if (size[srcMode]) {
        if (!(fcf & 0x40) || !size[dstMode]) out += ` srcpan=${hex(2)}`;
        out += ` src=${hex(size[srcMode])}`;
    }
    return out;
}

const transport = new AdapterTransport({path, baudRate: Number(opt.baud), rtscts: false});
const saveDir = mkdtempSync(join(tmpdir(), "zoh-sniff-")); // the driver wants one; sniffing saves nothing
let driver;
let frames = 0;
let bad = 0;
let stopping = false;

async function finish(code) {
    if (stopping) return;
    stopping = true;
    try {
        if (code === 0) await driver.stopSniffer();
    } catch (error) {
        log("sniff", `stop: ${error.message}`);
    }
    await transport.close().catch(() => {});
    rmSync(saveDir, {recursive: true, force: true});
    if (pcap !== undefined && pcap !== 1) closeSync(pcap);
    log("sniff", `${frames} frame(s), ${bad} with bad FCS`);
    process.exit(code);
}

try {
    await transport.open();
    const none = () => {};
    driver = new OTRCPDriver(
        transport,
        {onFatalError: (m) => log("zoh", m), onMACFrame: none, onFrame: none, onGPFrame: none, onDeviceJoined: none, onDeviceRejoined: none, onDeviceLeft: none, onDeviceAuthorized: none},
        {txChannel: channel, ccaBackoffAttempts: 1, ccaRetries: 4, enableCSMACA: true, headerUpdated: true, reTx: false, securityProcessed: true, txDelay: 0, txDelayBaseTime: 0, rxChannelAfterTxDone: channel},
        // unused while sniffing
        {eui64: 0n, panId: 0xffff, extendedPanId: 0n, channel, nwkUpdateId: 0, txPower: 0, tcKey: Buffer.alloc(16), tcKeyFrameCounter: 0, networkKey: Buffer.alloc(16), networkKeyFrameCounter: 0, networkKeySequenceNumber: 0},
        saveDir,
    );
    if (transport.isSerial) await new Promise((r) => setTimeout(r, Number(opt.settle)));
    transport.write(Buffer.from([0x7e]));

    // Not driver.start(): that loads network state, after which startSniffer() silently does nothing.
    let version;
    for (let attempt = 1; !version; attempt++) {
        try {
            const reply = await driver.getProperty(2 /* NCP_VERSION */, 2000);
            version = reply.payload.subarray(1).toString("utf8").replaceAll("\0", "");
        } catch (error) {
            if (attempt >= 5) throw error;
            log("sniff", `no reply (attempt ${attempt}/5), retrying`);
        }
    }
    log("sniff", `RCP: ${version}`);
    const reset = driver.waitForReset();
    await driver.sendCommand(1 /* RESET */, Buffer.from([2 /* STACK */]), false);
    await reset;

    await driver.startSniffer(channel);
    driver.onStreamRawFrame = async (psdu, meta) => {
        if (stopping) return;
        frames++;
        const ok = fcsOk(psdu);
        if (!ok) bad++;
        if (pcap !== undefined) writePcap(psdu, meta?.rssi);
        log("frame", `#${frames} ch=${channel} rssi=${meta?.rssi ?? "?"} len=${psdu.length} ${describe(psdu)}${ok ? "" : " BAD-FCS"}  ${psdu.toString("hex")}`);
        if (opt.count && frames >= Number(opt.count)) setImmediate(finish, 0);
    };
    log("sniff", `listening on channel ${channel}; Ctrl-C to stop`);
    process.on("SIGINT", () => finish(0));
    process.on("SIGTERM", () => finish(0));
    transport.once("close", () => {
        log("sniff", "connection closed by the RCP side");
        finish(1);
    });
    if (opt.time) setTimeout(finish, Number(opt.time) * 1000, 0);
} catch (error) {
    log("sniff", `failed: ${error.message}`);
    await finish(1);
}
