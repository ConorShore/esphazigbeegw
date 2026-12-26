# SPDX-License-Identifier: AGPL-3.0-or-later
"""find_port.py with a faked list of serial ports."""
import os
import sys
from types import SimpleNamespace

import pytest
from serial.tools import list_ports

sys.path.insert(0, os.path.dirname(__file__))
import find_port  # noqa: E402

BOARD = SimpleNamespace(device="/dev/board", vid=0x1A86, pid=0x55D3)
OTHER = SimpleNamespace(device="/dev/other", vid=0x303A, pid=0x1001)
NOT_USB = SimpleNamespace(device="/dev/bluetooth", vid=None, pid=None)


def ports(monkeypatch, *found):
    monkeypatch.delenv("ESPPORT", raising=False)
    monkeypatch.setattr(list_ports, "comports", lambda: list(found))


def test_environment_wins(monkeypatch):
    ports(monkeypatch, BOARD)
    monkeypatch.setenv("ESPPORT", "/dev/mine")
    assert find_port.find_port() == "/dev/mine"


def test_one_board(monkeypatch):
    ports(monkeypatch, NOT_USB, OTHER, BOARD)
    assert find_port.find_port() == "/dev/board"


@pytest.mark.parametrize("found, text", [((OTHER, NOT_USB), "no board"), ((BOARD, BOARD), "2 boards")])
def test_none_or_several(monkeypatch, found, text):
    ports(monkeypatch, *found)
    with pytest.raises(SystemExit, match=text):
        find_port.find_port()
