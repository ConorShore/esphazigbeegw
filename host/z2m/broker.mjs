// SPDX-License-Identifier: AGPL-3.0-or-later
// Minimal local MQTT broker (aedes) for testing without mosquitto. Loopback only, no auth,
// nothing persisted. usage: node broker.mjs [port]
import {createServer} from "node:net";
import {Aedes} from "aedes";

const port = Number(process.argv[2] ?? 1883);
const broker = await Aedes.createBroker();
createServer(broker.handle).listen(port, "127.0.0.1", () => console.log(`MQTT broker on mqtt://127.0.0.1:${port}`));
