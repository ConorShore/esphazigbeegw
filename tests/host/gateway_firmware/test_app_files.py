# SPDX-License-Identifier: AGPL-3.0-or-later
"""Files of the app that must agree with each other."""
import base64
import re

from conftest import ROOT, SHIPPED
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey
from cryptography.hazmat.primitives.serialization import load_der_public_key
from gateway_firmware import __version__, factory, job, profile, service, signature, trust
from gateway_firmware import __main__ as cli

APP = ROOT / "host/gateway_firmware"


def test_both_versions_are_equal():
    """Otherwise Home Assistant offers no update of the app, or a release asks for one that is installed."""
    found = re.search(r'^version: "([^"]+)"', (APP / "config.yaml").read_text(), re.M)
    assert found and found[1] == __version__
    assert f"## {__version__}\n" in (APP / "CHANGELOG.md").read_text()


def test_the_time_limits_fit_into_each_other():
    kill = int((APP / "rootfs/etc/s6-overlay/s6-rc.d/updater/timeout-kill").read_text())
    timeout = int(re.search(r"^timeout: (\d+)", (APP / "config.yaml").read_text(), re.M)[1])
    assert job.STOP_BOARD < job.STOP_END < kill / 1000 - 10 and kill / 1000 < timeout


def test_every_message_is_documented():
    documented = (APP / "DOCS.md").read_text()
    for kind in job._FAILURES:
        texts = [job.render({"op": op, "kind": kind, "version": version, "running": running, "at": 0})
                 for op in ("install", "rehearse") for version, running in (("0.3.0", "0.1.0"), ("0.2.0", "0.3.0"))]
        assert any(text in documented for text in texts), kind
    assert job.ZIGBEE_DOWN in documented and service.MISSING_TEXT in documented
    assert job._HEALED.format("0.1.0") in documented
    for start in job._NOT.values():
        assert f"`{start.strip()}`" in documented or start in documented


def test_the_option_lists_the_boards_that_releases_contain():
    """And the default installs nothing, on an update of the app, too."""
    config = (APP / "config.yaml").read_text()
    listed = re.search(r"^  new_board: list\((.+)\)", config, re.M)[1].split("|")
    assert listed == ["none", *(p.board for p in profile.PROFILES.values() if p.released)]
    assert re.search(r"^  new_board: none$", config, re.M) and cli.DEFAULTS["new_board"] == "none"
    assert profile.new_board("none") is None


def test_the_keys_that_the_app_comes_with():
    """None at all is allowed: then only the pinned release can be installed."""
    for name, key in trust.KEYS.items():
        assert signature.KEY_NAME.fullmatch(name) and len(key) == 60
        assert isinstance(load_der_public_key(base64.b64decode(key, validate=True)), Ed25519PublicKey)
    assert SHIPPED == signature.Trust(trust.KEYS, trust.RELEASES)


def test_the_release_that_needs_no_signature():
    """Exactly this one, with these contents. A new entry would be a second way around the signature."""
    s3 = profile.S3
    assert trust.RELEASES == {"0.2.0": {
        s3.manifest_file: "a5c5c9aa55a37a92ebb7f3f0a50a18562155779b4dedad27be079883fcba45ac",
        s3.image_file.format("0.2.0"): "6e62d75eed4e870a28b1ff5d243dba9cc1e47d06e1ad1392133241a39168a0d8",
        s3.factory_file.format("0.2.0"): "1b82d81eb31940a10246e9ab72e0d06b52ce361258860247f963f5ecf8ef6105",
        factory.SUMS: "e91e2441a7aad327a2d986d8a19b1071bfd0a11bd6648f800b0efcba55f64ef4"}}


def test_the_ways_around_the_signature():
    """Only the two child processes write, after their check, and only these files know the word for "not checked"."""
    texts = {path.name: path.read_text() for path in (APP / "gateway_firmware").glob("*.py")}
    assert {name for name, text in texts.items() if "board.install(" in text} == {"flashproc.py", "newproc.py"}
    assert {name for name, text in texts.items() if "UNSIGNED" in text} == \
        {"signature.py", "__main__.py", "factory.py", "feed.py"}
    # The same as a dictionary, as it goes to a child process
    assert {name for name, text in texts.items() if re.search("[\"']unsigned[\"']", text)} == {"signature.py"}
    run = (APP / "rootfs/etc/s6-overlay/s6-rc.d/updater/run").read_text()
    assert "gateway_firmware service" in run and "unsigned" not in run
    assert "unsigned" not in (APP / "config.yaml").read_text().lower()
    # What the app takes from its environment. flashproc.py passes all of it on to the child process
    assert not [name for name, text in texts.items() if "getenv" in text]
    assert sorted((name, found) for name, text in texts.items() for found in re.findall(r"\benviron\b(?:\.get\([^,)]*)?", text)) == [
        ("__main__.py", 'environ.get("SUPERVISOR_TOKEN"'), ("__main__.py", 'environ.get("XDG_STATE_HOME"'), ("flashproc.py", "environ")]


def test_what_the_app_imports_is_in_its_requirements():
    assert re.search(r"^cryptography==", (APP / "requirements.in").read_text(), re.M)
