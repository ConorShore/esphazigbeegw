#!/usr/bin/env node
// SPDX-License-Identifier: AGPL-3.0-or-later
// Fake Spinel RCP on a TCP port: just enough to take zoh through start-up and sniffing. No radio,
// no MAC behaviour. While promiscuous it emits a synthetic Beacon Request every 200 ms.
// usage: node fake-rcp.mjs [port]     (default 9999, loopback only)
import {createServer} from "node:net";
import {pathToFileURL} from "node:url";

const FLAG = 0x7e;
const ESC = 0x7d;

function crc16(data, init) {
    let crc = init;
    for (const byte of data) {
        crc ^= byte;
        for (let i = 0; i < 8; i++) crc = crc & 1 ? (crc >>> 1) ^ 0x8408 : crc >>> 1;
    }
    return crc;
}
const le16 = (v) => [v & 0xff, v >> 8];
const packed = (v) => (v < 0x80 ? [v] : [(v & 0x7f) | 0x80, v >> 7]);

function hdlcEncode(body) {
    const out = [FLAG];
    for (const b of [...body, ...le16(crc16(body, 0xffff) ^ 0xffff)]) {
        if ([FLAG, ESC, 0x11, 0x13, 0xf8].includes(b)) out.push(ESC, b ^ 0x20);
        else out.push(b);
    }
    out.push(FLAG);
    return Buffer.from(out);
}

const PROP = {LAST_STATUS: 0, PROTOCOL_VERSION: 1, NCP_VERSION: 2, INTERFACE_TYPE: 3, PHY_CCA_THRESHOLD: 0x24, PHY_TX_POWER: 0x25, PHY_RSSI: 0x26, PHY_RX_SENSITIVITY: 0x27, MAC_PROMISCUOUS_MODE: 0x38, MAC_RAW_STREAM_ENABLED: 0x37, STREAM_RAW: 0x71, RCP_API_VERSION: 0xb0, RCP_MIN_HOST_API_VERSION: 0xb1};
const NAME = {...Object.fromEntries(Object.entries(PROP).map(([k, v]) => [v, k])), 0x20: "PHY_ENABLED", 0x21: "PHY_CHAN", 0x34: "MAC_15_4_LADDR", 0x35: "MAC_15_4_SADDR", 0x36: "MAC_15_4_PANID", 0x3b: "MAC_RX_ON_WHEN_IDLE_MODE"};

export function startFakeRcp({port = 0, log = () => {}} = {}) {
    const server = createServer((socket) => {
        const values = new Map([
            [PROP.PROTOCOL_VERSION, [4, 3]],
            [PROP.NCP_VERSION, [...Buffer.from("esphazigbeegw-fake-rcp/0.0; NODE\0")]],
            [PROP.INTERFACE_TYPE, [3]],
            [PROP.RCP_API_VERSION, [11]],
            [PROP.RCP_MIN_HOST_API_VERSION, [4]],
            [PROP.PHY_CCA_THRESHOLD, [-75 & 0xff]],
            [PROP.PHY_TX_POWER, [0]],
            [PROP.PHY_RSSI, [-100 & 0xff]],
            [PROP.PHY_RX_SENSITIVITY, [-95 & 0xff]],
        ]);
        let timer;
        let seq = 0;
        const send = (tid, prop, value) => socket.write(hdlcEncode([0x80 | tid, 6 /* PROP_VALUE_IS */, ...packed(prop), ...value]));

        const emitFrame = () => {
            const mac = [0x03, 0x08, seq++ & 0xff, 0xff, 0xff, 0xff, 0xff, 0x07]; // Beacon Request
            const psdu = [...mac, ...le16(crc16(mac, 0))];
            const phy = [25, 255, 0, 0, 0, 0, 0, 0, 0, 0]; // channel, lqi, timestamp
            send(0, PROP.STREAM_RAW, [...le16(psdu.length), ...psdu, -50 & 0xff, -100 & 0xff, 0, 0, ...le16(phy.length), ...phy, ...le16(1), 0, ...le16(5), 0, 0, 0, 0, 0]);
        };

        const handle = (frame) => {
            if (frame.length < 4 || crc16(frame, 0xffff) !== 0xf0b8) return log(`bad HDLC frame ${Buffer.from(frame).toString("hex")}`);
            const body = frame.slice(0, -2);
            const tid = body[0] & 0x0f;
            const cmd = body[1];
            if (cmd === 1 /* RESET */) {
                log("RESET");
                clearInterval(timer);
                timer = undefined;
                return setTimeout(() => send(0, PROP.LAST_STATUS, packed(114 /* RESET_SOFTWARE */)), 50);
            }
            let prop = body[2];
            let o = 3;
            if (prop & 0x80) prop = (prop & 0x7f) | (body[o++] << 7);
            const value = body.slice(o);
            const name = NAME[prop] ?? `0x${prop.toString(16)}`;
            if (cmd === 2 /* GET */) {
                log(`GET ${name}`);
                if (values.has(prop)) send(tid, prop, values.get(prop));
                else send(tid, PROP.LAST_STATUS, [13 /* PROP_NOT_FOUND */]);
            } else if (cmd === 3 /* SET */) {
                log(`SET ${name} ${Buffer.from(value).toString("hex")}`);
                if (prop === PROP.STREAM_RAW) {
                    // Nobody is on the air: a frame that requests an ACK gets NO_ACK.
                    send(tid, PROP.LAST_STATUS, [value[2] & 0x20 ? 17 : 0]);
                    return;
                }
                values.set(prop, value);
                send(tid, prop, value);
                const sniffing = values.get(PROP.MAC_PROMISCUOUS_MODE)?.[0] === 2 && values.get(PROP.MAC_RAW_STREAM_ENABLED)?.[0] === 1;
                if (sniffing && !timer) timer = setInterval(emitFrame, 200);
                if (!sniffing) {
                    clearInterval(timer);
                    timer = undefined;
                }
            } else {
                log(`unsupported command ${cmd}`);
                send(tid, PROP.LAST_STATUS, [5 /* INVALID_COMMAND */]);
            }
        };

        let frame = [];
        let escaped = false;
        socket.on("data", (data) => {
            for (const b of data) {
                if (b === 0x11 || b === 0x13) continue;
                if (b === FLAG) {
                    if (frame.length) handle(frame);
                    frame = [];
                    escaped = false;
                } else if (b === ESC) escaped = true;
                else {
                    frame.push(escaped ? b ^ 0x20 : b);
                    escaped = false;
                }
            }
        });
        socket.on("error", () => {});
        socket.on("close", () => clearInterval(timer));
        log("host connected");
    });
    return new Promise((resolve, reject) => {
        server.once("error", reject);
        server.listen(port, "127.0.0.1", () => resolve(server));
    });
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
    const server = await startFakeRcp({port: Number(process.argv[2] ?? 9999), log: (m) => console.log(m)});
    console.log(`fake RCP on tcp://127.0.0.1:${server.address().port}`);
}
