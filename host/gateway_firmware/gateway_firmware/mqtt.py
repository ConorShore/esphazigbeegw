# SPDX-License-Identifier: AGPL-3.0-or-later
"""What Home Assistant sees, over MQTT discovery: one device with an update entity, a status sensor and five
buttons. While a new board is chosen in the app's options there is one more button, and another one while a board waits
for the confirmation that it may be erased. messages() is pure; Connection sends them and takes the commands."""
import dataclasses
import json

from .profile import Profile

DISCOVERY = "homeassistant"
_UPDATE_CONFIG = f"{DISCOVERY}/update/esphazigbeegw_fw/config"
CORE_STATUS = f"{DISCOVERY}/status"  # Home Assistant announces its start here
ONLINE = "esphazigbeegw/online"
UPDATE_STATE, UPDATE_COMMAND = "esphazigbeegw/update/state", "esphazigbeegw/update/command"
STATUS_STATE = "esphazigbeegw/status"
NOT_READ = "not read yet"
BUTTONS = {  # name -> (label, enabled by default)
    "check": ("Check for new firmware", True),
    "read": ("Read version from board", True),
    "probe": ("Test connection to the board", False),
    "rehearse": ("Rehearse update", False),
    "return": ("Return to previous firmware", False),
}
_BUTTON = "esphazigbeegw/button/{}/command"
BUTTON_TOPICS = {_BUTTON.format(name): name for name in BUTTONS}
# One topic for both buttons of the job on a new board. A payload says exactly what is meant, so that no old or guessed
# message erases anything: "install:<board>", which never erases, and "erase:<token>"
NEW_COMMAND = "esphazigbeegw/new_board/command"
NEW_LABEL = "Install on a new board"
_NEW_CONFIG, _ERASE_CONFIG = (f"{DISCOVERY}/button/esphazigbeegw_{name}/config" for name in ("new_board", "erase_board"))


@dataclasses.dataclass(frozen=True)
class View:
    """Everything that the entities show."""
    identifier: str               # of the device, "esphazigbeegw_<hwaddr>" or "esphazigbeegw_default"
    installed: str | None         # version, None: not read yet
    latest: str | None            # version to show as the newest, None: the installed one
    install: str | None           # version that the Install button installs, None: no button
    summary: str
    url: str                      # never empty: Home Assistant would drop the message
    percentage: int | None        # of a running job, None: idle
    status: str
    profile: Profile              # of the board
    new_board: str | None = None  # the chosen new board, None: no button for it
    erase: tuple | None = None    # (label, token) of the button that confirms the erasing, None: nothing to confirm
    remove: bool = False          # those two may still be known to the broker: remove what is not there now


def _json(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


def discovery(view):
    """{topic: payload} of the retained discovery messages."""
    device = {"identifiers": [view.identifier], "name": "Zigbee Gateway", "manufacturer": view.profile.maker,
              "model": view.profile.model}
    if view.installed:
        device["sw_version"] = view.installed
    update = {"unique_id": "esphazigbeegw_fw", "name": "Firmware", "device_class": "firmware",
              "entity_category": "config", "title": f"{view.profile.chip_name} Zigbee gateway", "state_topic": UPDATE_STATE}
    if view.install:  # without a command topic there is no Install button
        update.update(command_topic=UPDATE_COMMAND, payload_install="install:" + view.install)
    found = {_UPDATE_CONFIG: update,
             f"{DISCOVERY}/sensor/esphazigbeegw_status/config": {
                 "unique_id": "esphazigbeegw_status", "name": "Update status", "entity_category": "diagnostic",
                 "state_topic": STATUS_STATE}}
    for name, (label, enabled) in BUTTONS.items():
        found[f"{DISCOVERY}/button/esphazigbeegw_{name}/config"] = {
            "unique_id": f"esphazigbeegw_{name}", "name": label, "entity_category": "config",
            "command_topic": _BUTTON.format(name), "payload_press": "PRESS", "enabled_by_default": enabled}
    for topic, unique, wanted in ((_NEW_CONFIG, "new_board", view.new_board and (NEW_LABEL, "install:" + view.new_board)),
                                  (_ERASE_CONFIG, "erase_board", view.erase and (view.erase[0], "erase:" + view.erase[1]))):
        if wanted:
            found[topic] = {"unique_id": "esphazigbeegw_" + unique, "name": wanted[0], "entity_category": "config",
                            "command_topic": NEW_COMMAND, "payload_press": wanted[1]}
    return {topic: _json({**entity, "availability_topic": ONLINE, "device": device})
            for topic, entity in found.items()}


def removals(view):
    """{topic: ""} for the buttons that are not there now, but were at some time. The empty message removes what the
    broker has kept."""
    return {topic: "" for topic, there in ((_NEW_CONFIG, view.new_board), (_ERASE_CONFIG, view.erase))
            if view.remove and not there}


def update_state(view):
    """Payload of the update entity. Summary and link are always there, because Home Assistant keeps the old
    value of a field that is missing. A null text or an empty link would make it drop the whole message."""
    installed = view.installed or NOT_READ
    return _json({"installed_version": installed, "latest_version": view.latest or installed,
                  "release_summary": view.summary, "release_url": view.url,
                  "in_progress": view.percentage is not None, "update_percentage": view.percentage})


class Connection:
    """The broker. client: paho.mqtt.client.Client, callback API version 2. on_command(topic, payload) and
    on_connect() are called in the client's thread; retained commands never arrive there. new_board: listen to the
    buttons for a new board, too."""

    def __init__(self, client, on_command, on_connect, new_board=False):
        self._topics = (UPDATE_COMMAND, CORE_STATUS, *BUTTON_TOPICS, *((NEW_COMMAND,) if new_board else ()))
        self._client, self._on_command, self._on_connect = client, on_command, on_connect
        self._sent = {}
        client.on_connect = self._connected
        client.on_message = self._message
        client.will_set(ONLINE, "offline", qos=1, retain=True)

    def open(self, host, port):
        """Connect in the background, and again whenever the connection is lost."""
        self._client.reconnect_delay_set(1, 60)
        self._client.connect_async(host, port, keepalive=30)
        self._client.loop_start()

    def close(self, offline=True):
        if offline:
            message = self._client.publish(ONLINE, "offline", qos=1, retain=True)
            try:
                message.wait_for_publish(3)
            except (RuntimeError, ValueError):
                pass  # not connected
        self._client.disconnect()
        self._client.loop_stop()

    @property
    def connected(self):
        return self._client.is_connected()

    def _connected(self, client, _userdata, _flags, reason, _properties=None):
        if reason.is_failure:
            return
        client.subscribe([(topic, 1) for topic in self._topics])
        self._on_connect()

    def _message(self, _client, _userdata, message):
        if message.retain:
            return
        payload = bytes(message.payload).decode("utf-8", "replace")
        if message.topic == CORE_STATUS:
            if payload == "online":
                self._on_connect()
            return
        self._on_command(message.topic, payload)

    def publish_all(self, view):
        """After a connection was made: discovery, availability, state."""
        self._sent = {}
        self._send({**discovery(view), **removals(view)})
        self._send({ONLINE: "online"})
        self.publish(view)

    def publish(self, view, repeat=False, update=True):
        """What has changed; the state of the update entity also if `repeat`, and not at all unless
        `update`. Returns True if the update entity was announced anew: Home Assistant then forgets its
        summary and link, so its state is sent again, and should be repeated once it has taken that in."""
        announced = self._send({**discovery(view), **removals(view)})
        if _UPDATE_CONFIG in announced:
            self._sent.pop(UPDATE_STATE, None)
        self._send({STATUS_STATE: view.status})
        if update:
            if repeat:
                self._sent.pop(UPDATE_STATE, None)
            self._send({UPDATE_STATE: update_state(view)})
        return _UPDATE_CONFIG in announced

    def _send(self, messages):
        """Returns the topics whose payload was new."""
        changed = [topic for topic, payload in messages.items() if self._sent.get(topic) != payload]
        for topic in changed:
            self._client.publish(topic, messages[topic], qos=1, retain=True)
            self._sent[topic] = messages[topic]
        return changed


def is_usable(login):
    """Whether the client can be given what Supervisor.mqtt() returned. Port 0 and a user name that is not valid
    Unicode raise a ValueError in it; such a host name ends its thread."""
    port = str(login.get("port", ""))
    try:
        for name in ("host", "username", "password"):
            str(login.get(name)).encode()
        return bool(login.get("host")) and port.isascii() and port.isdigit() and 0 < int(port) < 65536
    except ValueError:
        return False


def make_client(login):
    """paho client for what Supervisor.mqtt() returned."""
    import paho.mqtt.client as paho
    client = paho.Client(paho.CallbackAPIVersion.VERSION2)
    if login.get("username"):
        client.username_pw_set(str(login["username"]), str(login.get("password") or ""))
    if login.get("ssl"):
        client.tls_set()
    return client
