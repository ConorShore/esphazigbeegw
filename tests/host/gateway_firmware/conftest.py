# SPDX-License-Identifier: AGPL-3.0-or-later
import os
import pathlib
import sys

import pytest

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path[:0] = [str(HERE), str(ROOT / "host/gateway_firmware")]

import sigfakes  # noqa: E402
from gateway_firmware import signature  # noqa: E402

os.environ[sigfakes.ENVIRONMENT] = sigfakes.KEY.public
SHIPPED = signature.DEFAULT  # what the app comes with


@pytest.fixture(autouse=True)
def test_key(monkeypatch):
    """The app trusts the key of this run instead of those that it comes with, and no release without a signature."""
    monkeypatch.setattr(signature, "DEFAULT", sigfakes.trust())


def shard(text):
    """(part, parts) of "2/4", the second of four parts; part counts from 1. Anything else is an error."""
    part, slash, parts = text.partition("/")
    if not (slash and part.isascii() and part.isdigit() and parts.isascii() and parts.isdigit()):
        raise ValueError(f"SHARD={text!r}: want PART/PARTS, for example 2/4")
    part, parts = int(part), int(parts)
    if not 1 <= part <= parts:
        raise ValueError(f"SHARD={text!r}: the part must be between 1 and {parts}")
    return part, parts


def in_shard(index, part, parts):
    """Test number `index` of the collection goes to exactly one part: they are dealt out like cards, so the long
    tests of one file, which stand together, end up spread over all parts."""
    return index % parts == part - 1


def pytest_collection_modifyitems(config, items):
    """SHARD=2/4 runs the second quarter of the tests and deselects the rest; the pipeline runs each part on a
    runner of its own (.github/workflows/host-tests.yml). Without SHARD everything runs. Every part collects the
    same tests in the same order, so together the parts run each test once."""
    text = os.environ.get("SHARD", "")
    if not text:
        return
    try:
        part, parts = shard(text)
    except ValueError as e:
        raise pytest.UsageError(str(e)) from None
    keep = [item for i, item in enumerate(items) if in_shard(i, part, parts)]
    drop = [item for i, item in enumerate(items) if not in_shard(i, part, parts)]
    config.hook.pytest_deselected(items=drop)
    items[:] = keep


def built(name, project="rcp"):
    path = ROOT / "firmware" / project / "build" / name
    if not path.exists():
        pytest.skip(f"no build of firmware/{project}: {name}")
    return path.read_bytes()


@pytest.fixture
def rcp_bin():
    """The local firmware build, read-only."""
    return built("rcp.bin")


@pytest.fixture
def rcp_esp32_bin():
    """The same for the ESP32 board."""
    return built("rcp_esp32.bin", "rcp_esp32")


@pytest.fixture
def ota_data_initial():
    return built("ota_data_initial.bin")


@pytest.fixture
def partition_table_bin():
    return built("partition_table/partition-table.bin")
