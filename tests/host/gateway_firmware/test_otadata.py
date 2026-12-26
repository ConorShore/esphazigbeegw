# SPDX-License-Identifier: AGPL-3.0-or-later
import itertools
import struct
import zlib

import bootmodel
import pytest
from fwfakes import make_flash, make_image
from gateway_firmware import otadata

ERASED = otadata.ERASED


def entry(seq, state=0xFFFFFFFF, crc=None):
    raw = struct.pack("<I20sII", seq, b"\xff" * 20, state, otadata.crc(seq) if crc is None else crc)
    return raw.ljust(4096, b"\xff")


def test_crc_values_of_the_specification():
    assert otadata.crc(1) == 0x4743989A
    assert otadata.crc(2) == 0x55F63774


def test_crc_like_otatool():
    """components/app_update/otatool.py: binascii.crc32(struct.pack('I', seq), 0xFFFFFFFF) % (1 << 32)"""
    for seq in (1, 2, 3, 77, 0xFFFFFFFE):
        assert otadata.crc(seq) == zlib.crc32(struct.pack("I", seq), 0xFFFFFFFF) % (1 << 32)


def test_build():
    data = otadata.build(2)
    assert len(data) == 4096
    assert data[:4] == b"\x02\0\0\0" and data[4:28] == b"\xff" * 24
    assert data[28:32] == struct.pack("<I", 0x55F63774) and data[32:] == b"\xff" * 4064
    assert otadata.parse(data).valid and otadata.parse(data).slot == 1
    for bad in (0, -1, 0xFFFFFFFF, 1 << 32):
        with pytest.raises(otadata.OtadataError):
            otadata.build(bad)


@pytest.mark.parametrize("sectors, active, slot", [
    ((ERASED, ERASED), None, 0),
    ((entry(1), ERASED), 0, 0),
    ((ERASED, entry(2)), 1, 1),
    ((entry(1), entry(2)), 1, 1),
    ((entry(3), entry(2)), 0, 0),
    ((entry(2), entry(2)), 0, 1),
    ((entry(3, crc=5), entry(2)), 1, 1),           # bad CRC
    ((entry(3, state=3), entry(2)), 1, 1),         # INVALID
    ((entry(3, state=4), entry(2)), 1, 1),         # ABORTED
    ((entry(3, state=2), entry(2)), 0, 0),         # VALID
    ((entry(2, state=3), ERASED), None, 0),
    ((entry(2, crc=0), entry(4, crc=0)), None, 0),
    ((entry(1), entry(0x101)[:2] + ERASED[2:]), 0, 0),  # torn
    ((entry(0), ERASED), 0, 1),                    # (0 - 1) mod 2^32 is odd
])
def test_selection(sectors, active, slot):
    assert otadata.active(sectors) == active
    assert otadata.selected_slot(sectors) == slot
    assert otadata.selects(sectors, slot) == (active is not None)
    assert not otadata.selects(sectors, 1 - slot)


def test_selection_agrees_with_the_boot_loader_model():
    image = make_image()
    flash = make_flash(image, image)
    some = [ERASED, bytes(4096), entry(0)]
    some += [entry(s, state, crc) for s in (1, 2, 3, 0xFFFFFFFE) for state in (0, 2, 3, 4, 0xFFFFFFFF)
             for crc in (None, 1)]
    for pair in itertools.product(some, some):
        flash[0xD000:0xF000] = b"".join(pair)
        assert bootmodel.boot(flash) == otadata.selected_slot(pair)


def test_plan_never_touches_the_active_sector_and_always_selects():
    some = [ERASED, bytes(4096), *(entry(s, state) for s in range(6) for state in (3, 0xFFFFFFFF))]
    for pair in itertools.product(some, some):
        for slot in (0, 1):
            sector, seq, data = otadata.plan(pair, slot)
            assert sector != otadata.active(pair) and otadata.parse(data).seq == seq
            after = list(pair)
            after[sector] = data
            assert otadata.selects(after, slot)
            if otadata.active(pair) is not None and otadata.selected_slot(pair) != slot:
                assert seq == otadata.parse(pair[otadata.active(pair)]).seq + 1  # as specified


def test_plan_refuses_overflow_and_unknown_slots():
    with pytest.raises(otadata.OtadataError):
        otadata.plan((entry(0xFFFFFFFE), ERASED), 0)
    with pytest.raises(otadata.OtadataError):
        otadata.plan((ERASED, ERASED), 2)


def test_initial_file_of_the_build(ota_data_initial):
    sectors = ota_data_initial[:4096], ota_data_initial[4096:]
    assert sectors == (ERASED, ERASED)
    assert otadata.selected_slot(sectors) == 0 and otadata.active(sectors) is None
    assert otadata.plan(sectors, 1) == (0, 2, otadata.build(2))
