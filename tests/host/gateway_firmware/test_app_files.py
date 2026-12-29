# SPDX-License-Identifier: AGPL-3.0-or-later
"""Files of the app that must agree with each other."""
import re

from conftest import ROOT
from gateway_firmware import __version__, job, profile, service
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
