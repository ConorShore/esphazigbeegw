# SPDX-License-Identifier: AGPL-3.0-or-later
import pytest
from fakesupervisor import APP, FakeSupervisor
from gateway_firmware import supervisor
from gateway_firmware.supervisor import Supervisor, SupervisorError


@pytest.fixture
def fake():
    with FakeSupervisor("/dev/x", "broker.test:1883", token="secret") as s:
        yield s


def test_requests(fake):
    s = Supervisor(APP, "secret", fake.url)
    assert s.info()["state"] == "started" and s.info()["options"]["device"] == "/dev/x"
    s.stop()
    assert s.info()["state"] == "stopped"
    s.start()
    assert fake.state == "started" and s.self_info()["watchdog"] is True
    assert s.mqtt()["host"] == "broker.test" and s.mqtt()["port"] == 1883
    assert {path for _, path in fake.requests} == {
        f"/addons/{APP}/info", f"/addons/{APP}/stop", f"/addons/{APP}/start", "/addons/self/info", "/services/mqtt"}


def test_errors(fake, monkeypatch):
    with pytest.raises(SupervisorError) as e:
        Supervisor(APP, "wrong-token", fake.url).info()
    assert e.value.status == 401 and "wrong-token" not in str(e.value)
    s = Supervisor(APP, "secret", fake.url)
    fake.fail = ["stop"]
    with pytest.raises(SupervisorError, match="400: stop failed"):
        s.stop()
    for raw in (b"", b"[]", b"no JSON", b'{"result": "error"}'):
        fake.raw = raw
        with pytest.raises(SupervisorError):
            s.info()
    fake.delay = 1
    monkeypatch.setattr(supervisor, "START_TIMEOUT", 0.1)
    with pytest.raises(SupervisorError, match="no answer") as e:
        s.start()
    assert e.value.status is None
    with pytest.raises(SupervisorError):
        Supervisor(APP, "", "http://127.0.0.1:1").info()


def test_a_missing_app_is_told_from_a_missing_answer(fake):
    s = Supervisor(APP, "secret", fake.url)
    assert s.is_installed() is True
    fake.installed = False
    assert s.is_installed() is False
    with pytest.raises(SupervisorError):
        s.info()
    for raw in (b"", b'{"result": "ok"}', b'{"result": "ok", "data": {"addons": {}}}', b'{"result": "error"}'):
        fake.raw = raw
        with pytest.raises(SupervisorError):
            s.is_installed()
    fake.raw = b'{"result": "ok", "data": {"addons": [null, 7, {"slug": ["x"]}]}}'
    assert s.is_installed() is False


@pytest.mark.parametrize("slug", ["", "../self", "a/b", "A", "x?y", "x\n"])
def test_only_a_slug_is_accepted(slug):
    with pytest.raises(ValueError):
        Supervisor(slug)
