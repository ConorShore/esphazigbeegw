# SPDX-License-Identifier: AGPL-3.0-or-later
"""The messages of section 4.2 of the specification, as JSON, and the use of the paho client."""
import json
import types

import paho.mqtt.client as paho
import pytest
from gateway_firmware import mqtt
from gateway_firmware.profile import S3

DEVICE = {"identifiers": ["esphazigbeegw_020000fffe000001"], "name": "Zigbee Gateway", "manufacturer": "Waveshare",
          "model": "ESP32-S3-LCD-1.28", "sw_version": "0.1.0"}


def view(**changes):
    return mqtt.View(**{**dict(
        identifier="esphazigbeegw_020000fffe000001", installed="0.1.0", latest="0.2.0", install="0.2.0",
        summary="Better.", url="https://github.com/x", percentage=None, status="Fine.", profile=S3), **changes})


class FakeClient:
    """Records what is published. The test calls on_connect and on_message like paho does."""

    def __init__(self):
        self.sent, self.subscribed, self.will, self.log = [], [], None, []
        self.connected = False
        self.on_connect = self.on_message = None

    def will_set(self, topic, payload, qos, retain):
        assert not self.log, "the will must be set before connecting"
        self.will = (topic, payload, qos, retain)

    def reconnect_delay_set(self, low, high):
        pass

    def connect_async(self, host, port, keepalive):
        self.log.append(("connect", host, port))

    def loop_start(self):
        self.log.append("start")

    def loop_stop(self):
        self.log.append("stop")

    def disconnect(self):
        self.log.append("disconnect")
        self.connected = False

    def is_connected(self):
        return self.connected

    def subscribe(self, topics):
        self.subscribed += topics

    def publish(self, topic, payload, qos, retain):
        assert retain and qos == 1
        self.sent.append((topic, payload))
        return types.SimpleNamespace(wait_for_publish=lambda timeout: None)

    # -- for tests --

    def connect(self, failed=False):
        self.connected = not failed
        self.on_connect(self, None, None, types.SimpleNamespace(is_failure=failed), None)

    def receive(self, topic, payload, retain=False):
        self.on_message(self, None, types.SimpleNamespace(topic=topic, payload=payload.encode(), retain=retain))

    def last(self, topic):
        """The retained message, decoded."""
        text = [p for t, p in self.sent if t == topic][-1]
        return json.loads(text) if text.startswith("{") else text


def test_update_discovery():
    assert json.loads(mqtt.discovery(view())["homeassistant/update/esphazigbeegw_fw/config"]) == {
        "unique_id": "esphazigbeegw_fw", "name": "Firmware", "device_class": "firmware", "entity_category": "config",
        "title": "ESP32-S3 Zigbee gateway", "state_topic": "esphazigbeegw/update/state",
        "command_topic": "esphazigbeegw/update/command", "payload_install": "install:0.2.0",
        "availability_topic": "esphazigbeegw/online", "device": DEVICE}


def test_no_install_button():
    found = json.loads(mqtt.discovery(view(install=None))["homeassistant/update/esphazigbeegw_fw/config"])
    assert "command_topic" not in found and "payload_install" not in found


def test_other_entities():
    found = {topic: json.loads(text) for topic, text in mqtt.discovery(view(installed=None)).items()}
    assert len(found) == 7
    assert all(e["availability_topic"] == "esphazigbeegw/online" and "sw_version" not in e["device"]
               for e in found.values())
    assert found["homeassistant/sensor/esphazigbeegw_status/config"]["name"] == "Update status"
    buttons = {e["name"]: e["enabled_by_default"] for t, e in found.items() if "/button/" in t}
    assert buttons == {"Check for new firmware": True, "Read version from board": True,
                       "Test connection to the board": False, "Rehearse update": False,
                       "Return to previous firmware": False}
    assert len({e["unique_id"] for e in found.values()}) == 7
    assert found["homeassistant/button/esphazigbeegw_read/config"]["command_topic"] == \
        "esphazigbeegw/button/read/command"


def test_state():
    assert json.loads(mqtt.update_state(view())) == {
        "installed_version": "0.1.0", "latest_version": "0.2.0", "release_summary": "Better.",
        "release_url": "https://github.com/x", "in_progress": False, "update_percentage": None}
    # Home Assistant keeps the old text if the field is missing, so an empty summary is sent
    assert json.loads(mqtt.update_state(view(percentage=0, latest=None, summary=""))) == {
        "installed_version": "0.1.0", "latest_version": "0.1.0", "release_summary": "",
        "release_url": "https://github.com/x", "in_progress": True, "update_percentage": 0}
    assert json.loads(mqtt.update_state(view(installed=None)))["installed_version"] == "not read yet"


@pytest.fixture
def connection():
    client, commands, connects = FakeClient(), [], []
    c = mqtt.Connection(client, lambda *a: commands.append(a), lambda: connects.append(1))
    return c, client, commands, connects


def test_connection(connection):
    c, client, commands, connects = connection
    assert client.will == ("esphazigbeegw/online", "offline", 1, True)
    c.open("broker", 1883)
    assert client.log == [("connect", "broker", 1883), "start"]
    client.connect(failed=True)
    assert not connects and not client.subscribed
    client.connect()
    assert connects == [1] and len(client.subscribed) == 7
    c.publish_all(view())
    topics = [t for t, _ in client.sent]
    assert topics[-3:] == ["esphazigbeegw/online", "esphazigbeegw/status", "esphazigbeegw/update/state"]
    assert client.last("esphazigbeegw/online") == "online" and len(topics) == 10
    c.close()
    assert client.sent[-1] == ("esphazigbeegw/online", "offline") and client.log[-2:] == ["disconnect", "stop"]


def test_the_buttons_for_a_new_board(connection):
    """They are there only when wanted. Afterwards an empty message removes what may be left at the broker."""
    new, erase = ("homeassistant/button/esphazigbeegw_" + name + "/config" for name in ("new_board", "erase_board"))
    c, client, _, _ = connection
    c.publish_all(view())
    assert not {new, erase} & {t for t, _ in client.sent}
    c.publish_all(view(remove=True))
    assert client.last(new) == client.last(erase) == ""
    client.sent.clear()
    c.publish(view(new_board="waveshare-esp32-s3-lcd-1.28", remove=True))
    assert [t for t, _ in client.sent] == [new]
    assert client.last(new) == {
        "unique_id": "esphazigbeegw_new_board", "name": "Install on a new board", "entity_category": "config",
        "command_topic": "esphazigbeegw/new_board/command", "payload_press": "install:waveshare-esp32-s3-lcd-1.28",
        "availability_topic": "esphazigbeegw/online", "device": DEVICE}
    c.publish(view(new_board="waveshare-esp32-s3-lcd-1.28", erase=("Erase board ...0001", "token"),
                   remove=True))
    assert client.sent[-1][0] == erase and len(client.sent) == 2
    assert client.last(erase)["name"] == "Erase board ...0001" and client.last(erase)["payload_press"] == "erase:token"
    c.publish(view(remove=True))
    assert client.sent[-2:] == [(new, ""), (erase, "")]


def test_the_topic_for_a_new_board_is_used_only_if_wanted():
    for wanted in (False, True):
        client = FakeClient()
        mqtt.Connection(client, None, lambda: None, new_board=wanted)
        client.connect()
        assert ((mqtt.NEW_COMMAND, 1) in client.subscribed) is wanted


def test_only_changes_are_sent(connection):
    c, client, _, _ = connection
    c.publish_all(view())
    client.sent.clear()
    c.publish(view())
    assert client.sent == []
    c.publish(view(), repeat=True)
    assert [t for t, _ in client.sent] == ["esphazigbeegw/update/state"]
    client.sent.clear()
    c.publish(view(install="0.3.0", latest="0.3.0"))
    assert [t for t, _ in client.sent] == ["homeassistant/update/esphazigbeegw_fw/config", "esphazigbeegw/update/state"]
    c.publish(view(percentage=5, install="0.3.0", status="Busy."), update=False)
    assert client.sent[-1] == ("esphazigbeegw/status", "Busy.")


def test_the_state_follows_every_new_announcement(connection):
    """Home Assistant clears summary and link when the update entity is announced anew."""
    c, client, _, _ = connection
    c.publish_all(view())
    client.sent.clear()
    assert c.publish(view(install=None)) is True
    assert [t for t, _ in client.sent] == ["homeassistant/update/esphazigbeegw_fw/config", "esphazigbeegw/update/state"]
    client.sent.clear()
    assert c.publish(view(install="0.3.0"), update=False) is True
    assert c.publish(view(install="0.3.0")) is False
    assert [t for t, _ in client.sent] == ["homeassistant/update/esphazigbeegw_fw/config", "esphazigbeegw/update/state"]


def test_commands(connection):
    _, client, commands, connects = connection
    client.receive("esphazigbeegw/update/command", "install:0.2.0", retain=True)
    client.receive("homeassistant/status", "online", retain=True)
    client.receive("homeassistant/status", "offline")
    assert commands == [] and connects == []
    client.receive("esphazigbeegw/update/command", "install:0.2.0")
    client.receive("homeassistant/status", "online")
    assert commands == [("esphazigbeegw/update/command", "install:0.2.0")] and connects == [1]


def test_real_client():
    client = mqtt.make_client({"username": "u", "password": "p", "ssl": True})
    assert isinstance(client, paho.Client)
    c = mqtt.Connection(client, None, None)
    assert not c.connected
    c.close()  # never connected: nothing to wait for
    mqtt.make_client({})
