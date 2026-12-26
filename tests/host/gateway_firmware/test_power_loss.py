# SPDX-License-Identifier: AGPL-3.0-or-later
"""Cut every operation off at every step of the flash and ask the model of the boot loader what starts."""
import bootmodel
import pytest
from fwfakes import SLOTS, FakeFlash, PowerLoss, make_flash, make_image, session, yes
from gateway_firmware import board, image

OLD, NEW, OTHER = make_image("0.1.0"), make_image("0.2.0"), make_image("0.0.9")
BROKEN = OLD[:5000] + b"\0" + OLD[5001:]
NCP = {name: image.load(d).ncp_version for name, d in (("old", OLD), ("new", NEW), ("other", OTHER))}
SWITCH = board.Switch(1, 2, 0, 1, NCP["new"])


def install(b):
    b.install(NEW, NCP["old"], yes)


def rehearse(b):
    b.install(NEW, NCP["old"], yes, rehearse=True)


def heal(b):
    b.install(NEW, None, yes)


def go_back(b):
    b.return_to_previous(image.load(OLD).sha256, NCP["new"], yes)


def switch_back(b):
    b.switch_back(SWITCH)


CASES = {
    "install": (install, (OLD, OTHER, (1, None))),
    "install, both entries valid": (install, (OLD, OTHER, (3, 2))),
    "install into slot 0": (install, (OTHER, OLD, (1, 2))),
    "install, otadata blank": (install, (OLD, None, (None, None))),
    "install, otadata blank, slot 0 bad": (install, (BROKEN, OLD, (None, None))),
    "install, selected image bad": (install, (BROKEN, OLD, (1, None))),
    "install, selected image bad, 2 entries": (install, (OLD, BROKEN, (1, 2))),
    "rehearse": (rehearse, (OLD, OTHER, (1, None))),
    "rehearse, otadata blank": (rehearse, (OLD, OTHER, (None, None))),
    "heal first": (heal, (OLD, OTHER, (1, None))),
    "return": (go_back, (OLD, NEW, (1, 2))),
    "switch back": (switch_back, (OLD, NEW, (1, 2))),
}


def content(flash, slot):
    return bytes(flash[SLOTS[slot]:][:70000])


@pytest.mark.parametrize("name", CASES)
@pytest.mark.parametrize("mode", ["raise", "silent", "link"])
def test_every_step(name, mode):
    operation, arguments = CASES[name]
    start = make_flash(*arguments)
    before = bootmodel.boot(bytearray(start))
    counted = FakeFlash(bytearray(start))
    with session(counted) as b:
        operation(b)
    after = bootmodel.boot(bytearray(counted.flash))
    good = {content(start, before), NEW.ljust(70000, b"\xff"), content(counted.flash, after)}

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
        slot = bootmodel.boot(bytearray(flash))
        assert slot in (before, after), where     # something starts, and it is
        assert content(flash, slot) in good, where  # a whole image, not a mixture
        assert not finished or slot == after, where  # writes that were lost silently are noticed
        if name.startswith("rehearse"):
            assert slot == before, where
        assert flash[:0xD000] == start[:0xD000] and flash[0xF000:0x10000] == start[0xF000:0x10000], where
        assert flash[0x610000:0x620000] == start[0x610000:0x620000], where

        if mode == "raise" and operation is install:  # plugged in again: install once more
            bootmodel.boot(flash)
            slot = bootmodel.boot(flash)
            running = bytes(flash[SLOTS[slot]:SLOTS[slot] + 0x300000])
            with session(FakeFlash(flash)) as b:
                b.install(NEW, image.load(running).ncp_version, yes)
            assert content(flash, bootmodel.boot(flash))[:len(NEW)] == NEW, where


class Watched(FakeFlash):
    """Asks the model before each write: the slot that starts now, if any, must not be the target."""

    def write(self, address, data, progress=None):
        slot = bootmodel.boot(bytearray(self.flash))
        assert slot is None or address not in range(SLOTS[slot], SLOTS[slot] + 0x300000)
        super().write(address, data, progress)


@pytest.mark.parametrize("slot0", [OLD, BROKEN, None])
@pytest.mark.parametrize("slot1", [OTHER, BROKEN, None])
@pytest.mark.parametrize("seqs", [(None, None), (1, None), (None, 1), (2, None), (None, 2), (1, 2), (2, 1),
                                  (3, 2), (2, 3), (2, 2), (7, 7)])
@pytest.mark.parametrize("answers", [True, False])
def test_only_bootable_slot_is_never_the_target(slot0, slot1, seqs, answers):
    flash = make_flash(slot0, slot1, seqs)
    slot = bootmodel.boot(bytearray(flash))
    answered = image.load((slot0, slot1)[slot]).ncp_version if answers and slot is not None else None
    with session(Watched(flash)) as b:
        done = b.install(NEW, answered, yes)
    assert bootmodel.boot(flash) == done.switch.to_slot
    if done.switch.from_slot is not None:
        with session(Watched(flash)) as b:
            b.switch_back(done.switch)
        assert bootmodel.boot(flash) == done.switch.from_slot == slot


def test_two_failures_in_a_row():
    """The link fails in the slot write, then the power during the repeat."""
    def devices(stop):
        flash = make_flash(OLD, OTHER, (1, None))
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
        assert bootmodel.boot(flash) in (0, 1) and content(flash, bootmodel.boot(flash))[:len(OLD)] in (OLD, NEW)
