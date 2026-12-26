# SPDX-License-Identifier: AGPL-3.0-or-later
import pathlib
import sys

import pytest

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path[:0] = [str(HERE), str(ROOT / "host/gateway_firmware")]
BUILD = ROOT / "firmware/rcp/build"


def built(name):
    path = BUILD / name
    if not path.exists():
        pytest.skip(f"no firmware build: {name}")
    return path.read_bytes()


@pytest.fixture
def rcp_bin():
    """The local firmware build, read-only."""
    return built("rcp.bin")


@pytest.fixture
def ota_data_initial():
    return built("ota_data_initial.bin")


@pytest.fixture
def partition_table_bin():
    return built("partition_table/partition-table.bin")
