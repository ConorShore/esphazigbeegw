# SPDX-License-Identifier: AGPL-3.0-or-later
"""Cut every operation off at every step of the flash and ask the model of the boot loader what starts. All of it for
each board: L is the one whose turn it is."""
import types

import bootmodel
import fwfakes
import pytest
from fwfakes import PowerLoss, make_esp32_image, make_image, session, yes
from gateway_firmware import board, image
from gateway_firmware.profile import ESP32, S3


def layout(profile, chip, make):
    """Images and addresses of one board."""
    def ncp(data):
        return image.load(data, profile=profile).ncp_version
    old, new, other = make("0.1.0"), make("0.2.0"), make("0.0.9")
    return types.SimpleNamespace(
        profile=profile, chip=chip, OLD=old, NEW=new, OTHER=other, BROKEN=old[:5000] + b"\0" + old[5001:], ncp=ncp,
        SLOTS=chip.slots, SLOT_SIZE=chip.slot_size, SWITCH=board.Switch(1, 2, 0, 1, ncp(new)))


LAYOUTS = {"s3": layout(S3, bootmodel.S3, make_image), "esp32": layout(ESP32, bootmodel.ESP32, make_esp32_image)}
L = LAYOUTS["s3"]


@pytest.fixture(autouse=True, params=LAYOUTS)
def on_each_board(request, monkeypatch):
    monkeypatch.setitem(globals(), "L", LAYOUTS[request.param])


def make_flash(slot0, slot1, seqs):
    """The slots are given by the names of their images."""
    images = [name and getattr(L, name) for name in (slot0, slot1)]
    return fwfakes.make_flash(*images, seqs, profile=L.profile)


def FakeFlash(flash, **options):
    return fwfakes.FakeFlash(flash, profile=L.profile, **options)


def boot(flash):
    return bootmodel.boot(flash, L.chip)


def install(b):
    b.install(L.NEW, L.ncp(L.OLD), yes)


def rehearse(b):
    b.install(L.NEW, L.ncp(L.OLD), yes, rehearse=True)


def heal(b):
    b.install(L.NEW, None, yes)


def go_back(b):
    b.return_to_previous(image.load(L.OLD, profile=L.profile).sha256, L.ncp(L.NEW), yes)


def switch_back(b):
    b.switch_back(L.SWITCH)


CASES = {
    "install": (install, ("OLD", "OTHER", (1, None))),
    "install, both entries valid": (install, ("OLD", "OTHER", (3, 2))),
    "install into slot 0": (install, ("OTHER", "OLD", (1, 2))),
    "install, otadata blank": (install, ("OLD", None, (None, None))),
    "install, otadata blank, slot 0 bad": (install, ("BROKEN", "OLD", (None, None))),
    "install, selected image bad": (install, ("BROKEN", "OLD", (1, None))),
    "install, selected image bad, 2 entries": (install, ("OLD", "BROKEN", (1, 2))),
    "rehearse": (rehearse, ("OLD", "OTHER", (1, None))),
    "rehearse, otadata blank": (rehearse, ("OLD", "OTHER", (None, None))),
    "heal first": (heal, ("OLD", "OTHER", (1, None))),
    "return": (go_back, ("OLD", "NEW", (1, 2))),
    "switch back": (switch_back, ("OLD", "NEW", (1, 2))),
}


def content(flash, slot):
    return bytes(flash[L.SLOTS[slot]:][:70000])


@pytest.mark.parametrize("name", CASES)
@pytest.mark.parametrize("mode", ["raise", "silent", "link"])
def test_every_step(name, mode):
    operation, arguments = CASES[name]
    start = make_flash(*arguments)
    before = boot(bytearray(start))
    counted = FakeFlash(bytearray(start))
    with session(counted) as b:
        operation(b)
    after = boot(bytearray(counted.flash))
    good = {content(start, before), L.NEW.ljust(70000, b"\xff"), content(counted.flash, after)}

    for stop in range(1, counted.steps + 1):
        flash = bytearray(start)
        devices = [FakeFlash(flash, stop_at=stop, mode=mode)]

        def open_device(_speed):
            return devices.pop() if devices else FakeFlash(flash)

        where = f"{name}, {mode}, step {stop}"
        try:
            with session(open_device) as b:
                operation(b)
            finished = True
        except (PowerLoss, board.BoardError):
            finished = False
        assert mode != "raise" or not finished, where
        assert mode != "link" or finished, where  # a lower speed repeats the step
        slot = boot(bytearray(flash))
        assert slot in (before, after), where     # something starts, and it is
        assert content(flash, slot) in good, where  # a whole image, not a mixture
        assert not finished or slot == after, where  # writes that were lost silently are noticed
        if name.startswith("rehearse"):
            assert slot == before, where
        assert flash[:0xD000] == start[:0xD000] and flash[0xF000:0x10000] == start[0xF000:0x10000], where
        end = L.SLOTS[1] + L.SLOT_SIZE
        assert flash[end:end + 0x10000] == start[end:end + 0x10000], where
        assert flash[L.SLOTS[0] + L.SLOT_SIZE:L.SLOTS[1]] == start[L.SLOTS[0] + L.SLOT_SIZE:L.SLOTS[1]], where

        if mode == "raise" and operation is install:  # plugged in again: install once more
            boot(flash)
            slot = boot(flash)
            running = bytes(flash[L.SLOTS[slot]:L.SLOTS[slot] + L.SLOT_SIZE])
            with session(FakeFlash(flash)) as b:
                b.install(L.NEW, L.ncp(running), yes)
            assert content(flash, boot(flash))[:len(L.NEW)] == L.NEW, where


class Watched(fwfakes.FakeFlash):
    """Asks the model before each write: the slot that starts now, if any, must not be the target."""

    def write(self, address, data, progress=None):
        slot = boot(bytearray(self.flash))
        assert slot is None or address not in range(L.SLOTS[slot], L.SLOTS[slot] + L.SLOT_SIZE)
        super().write(address, data, progress)


@pytest.mark.parametrize("slot0", ["OLD", "BROKEN", None])
@pytest.mark.parametrize("slot1", ["OTHER", "BROKEN", None])
@pytest.mark.parametrize("seqs", [(None, None), (1, None), (None, 1), (2, None), (None, 2), (1, 2), (2, 1),
                                  (3, 2), (2, 3), (2, 2), (7, 7)])
@pytest.mark.parametrize("answers", [True, False])
def test_only_bootable_slot_is_never_the_target(slot0, slot1, seqs, answers):
    flash = make_flash(slot0, slot1, seqs)
    slot = boot(bytearray(flash))
    answered = L.ncp(getattr(L, (slot0, slot1)[slot])) if answers and slot is not None else None
    with session(Watched(flash, profile=L.profile)) as b:
        done = b.install(L.NEW, answered, yes)
    assert boot(flash) == done.switch.to_slot
    if done.switch.from_slot is not None:
        with session(Watched(flash, profile=L.profile)) as b:
            b.switch_back(done.switch)
        assert boot(flash) == done.switch.from_slot == slot


def test_two_failures_in_a_row():
    """The link fails in the slot write, then the power during the repeat."""
    def devices(stop):
        flash = make_flash("OLD", "OTHER", (1, None))
        return flash, [FakeFlash(flash, stop_at=60, mode="link"), FakeFlash(flash, stop_at=stop)]
    _, (first, second) = devices(None)
    left = [first, second]
    with session(lambda _: left.pop(0)) as b:
        install(b)
    assert second.steps > 80
    for stop in range(1, second.steps + 1):
        flash, left = devices(stop)
        with pytest.raises(PowerLoss), session(lambda _: left.pop(0)) as b:
            install(b)
        assert boot(flash) in (0, 1) and content(flash, boot(flash))[:len(L.OLD)] in (L.OLD, L.NEW)
