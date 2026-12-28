# SPDX-License-Identifier: AGPL-3.0-or-later
import bootmodel
import pytest
from fwfakes import MAC, SIZE, SLOTS, FakeFlash, make_flash, make_image, session, yes
from gateway_firmware import board, image, otadata
from gateway_firmware.port import PortBusy, PortError
from gateway_firmware.profile import S3

OLD, NEW, OTHER = make_image("0.1.0"), make_image("0.2.0"), make_image("0.0.9")
BROKEN = OLD[:5000] + b"\0" + OLD[5001:]
FOREIGN = make_image("1.0", project="bringup", marker=False)


def ncp(data):
    return image.load(data).ncp_version


def sha(data):
    return image.load(data).sha256


def fails(code, call, *args, **kw):
    with pytest.raises(board.BoardError) as e:
        call(*args, **kw)
    assert e.value.code == code, e.value


# ---- allowlist ----

def allowed(address, length, profile=S3):
    try:
        board.check_write(address, length, profile)
        return True
    except board.WriteNotAllowed:
        return False


def test_allowlist_for_every_sector_of_the_flash():
    good = {0xD000, 0xE000, *range(0x10000, 0x610000, 4096)}
    for address in range(0, SIZE + 8192, 4096):
        assert allowed(address, 4096) == (address in good), hex(address)


@pytest.mark.parametrize("address, length", [
    (0, 4096), (0x8000, 0xC00), (0x9000, 4096), (0xC000, 4096), (0xF000, 4096), (0xD000, 8192), (0xD000, 32),
    (0xD001, 4096), (0xDFFF, 4096), (0xE000, 4097), (0xE000, 0x2000 + 0x300000), (0x10000, 0x300001),
    (0x10000, 0x600000), (0x10001, 4096), (0x30F000, 4097), (0x310000, 0x300001), (0x60F000, 8192),
    (0x610000, 1), (0x10000, 0), (0x10000, -4096), (-4096, 8192), (0x10000.__float__(), 4096), ("0x10000", 1),
    (True, 4096), (SIZE, 4096)])
def test_allowlist_refuses(address, length):
    assert not allowed(address, length)


def test_allowlist_accepts_slots_up_to_their_end():
    assert allowed(0x10000, 0x300000) and allowed(0x310000, 0x300000) and allowed(0x10000, 249280)
    assert allowed(0x30F000, 4096) and allowed(0x60F000, 4096)


# ---- install ----

@pytest.mark.parametrize("slot0, slot1, seqs, running, written", [
    (OLD, None, (None, None), 0, [0xD000, SLOTS[1], 0xE000]),   # blank otadata is made explicit first
    (OLD, None, (1, None), 0, [SLOTS[1], 0xE000]),
    (OLD, OTHER, (1, None), 0, [SLOTS[1], 0xE000]),
    (OTHER, OLD, (1, 2), 1, [SLOTS[0], 0xD000]),
    (OLD, OTHER, (3, 2), 0, [SLOTS[1], 0xE000]),
    (BROKEN, OLD, (1, None), 1, [0xE000, SLOTS[0], 0xD000]),    # the selected image is bad
    (OLD, BROKEN, (1, 2), 0, [0xD000, SLOTS[1], 0xE000]),
    (BROKEN, OLD, (None, None), 1, [0xD000, SLOTS[0], 0xE000]),
    (FOREIGN, None, (1, None), 0, [SLOTS[1], 0xE000]),          # boots, although it is not ours
])
def test_install(slot0, slot1, seqs, running, written):
    flash = make_flash(slot0, slot1, seqs)
    assert bootmodel.boot(bytearray(flash)) == running
    fake, stages, asked = FakeFlash(flash), [], []

    def confirm(switch):
        assert bootmodel.boot(bytearray(flash)) == running
        asked.append(switch)
        return True
    with session(fake, report=lambda *a: stages.append(a)) as b:
        done = b.install(NEW, ncp(OLD), confirm)
    assert [w[0] for w in fake.writes] == written
    assert (done.outcome, done.running_slot, done.target_slot) == ("switched", running, 1 - running)
    assert done.switch == asked[0] and done.switch.ncp_version == ncp(NEW)
    assert (done.switch.from_slot, done.switch.to_slot) == (running, 1 - running)
    assert board.Switch.from_dict(done.switch.as_dict()) == done.switch
    assert bootmodel.boot(flash) == 1 - running
    assert flash[SLOTS[1 - running]:][:len(NEW)] == NEW
    assert fake.resets == fake.closes == 1 and b.reset_done
    assert ("write", len(NEW), len(NEW)) in stages
    by_slot = {s["slot"]: s for s in done.as_dict()["slots"]}
    assert by_slot[1 - running]["version"] == "0.2.0" and by_slot[running]["valid"]

    with session(fake) as b:  # and undo it
        assert b.switch_back(done.switch).outcome == "switched_back"
        assert bootmodel.boot(flash) == running
        assert b.switch_back(done.switch).outcome == "not_needed"
    assert bootmodel.boot(flash) == running


@pytest.mark.parametrize("seqs, sector", [((None, None), 0), ((1, None), 1), ((1, 2), 0)])
def test_install_when_no_slot_is_valid(seqs, sector):
    flash = make_flash(BROKEN, BROKEN, seqs)
    fake = FakeFlash(flash)
    with session(fake) as b:
        done = b.install(NEW, None, yes)
        assert done.running_slot is None and done.target_slot == 0 and done.switch.from_slot is None
        assert done.switch.sector == sector
        count = len(fake.writes)
        fails("no_previous", b.switch_back, done.switch)
        assert len(fake.writes) == count
    assert bootmodel.boot(flash) == 0


def test_the_answer_of_the_firmware_overrules_otadata():
    """If the boot loader refused the selected image for a reason we cannot see, the other slot runs."""
    flash = make_flash(OTHER, OLD, (1, None))
    fake = FakeFlash(flash)
    with session(fake) as b:
        done = b.install(NEW, ncp(OLD), yes)
    assert done.running_slot == 1 and done.target_slot == 0
    assert flash[SLOTS[1]:][:len(OLD)] == OLD


ODD = make_image("0.1.0", project="rc\x01p")  # the boot loader starts it, image.load() does not accept it


@pytest.mark.parametrize("slot0, slot1, seqs", [(ODD, None, (1, None)), (ODD, OTHER, (1, None)), (OTHER, ODD, (1, 2)),
                                                (ODD, None, (None, None))])
@pytest.mark.parametrize("rehearse", [False, True])
def test_nothing_is_written_if_the_slot_that_answers_is_not_recognised(slot0, slot1, seqs, rehearse):
    flash = make_flash(slot0, slot1, seqs)
    with pytest.raises(image.ImageError):
        image.load(ODD)
    assert (slot0, slot1)[bootmodel.boot(bytearray(flash))] == ODD
    before, fake = bytes(flash), FakeFlash(flash)
    with session(fake) as b:
        fails("unrecognised", b.install, NEW, ncp(OLD), yes, rehearse=rehearse)
    assert not fake.writes and flash == before


def test_cancelled_before_the_switch():
    flash = make_flash(OLD, OTHER, (1, None))
    fake = FakeFlash(flash)
    with session(fake) as b:
        fails("cancelled", b.install, NEW, ncp(OLD), lambda s: False)
    assert bootmodel.boot(flash) == 0 and [w[0] for w in fake.writes] == [SLOTS[1]] and fake.resets == 1


def test_rehearse():
    flash = make_flash(OLD, OTHER, (1, None))
    before = bytes(flash[:0x310000])
    with session(FakeFlash(flash)) as b:
        done = b.install(NEW, ncp(OLD), None, rehearse=True)
    assert done.outcome == "rehearsed" and done.switch is None and flash[:0x310000] == before
    with session(FakeFlash(flash)) as b:  # the other slot holds a good image, ours is mute: hands off
        fails("not_answering", b.install, NEW, None, None, rehearse=True)


def test_heal_first():
    flash = make_flash(OLD, OTHER, (1, None))
    fake = FakeFlash(flash)
    with session(fake) as b:
        done = b.install(NEW, None, yes)
    assert done.outcome == "healed" and [w[0] for w in fake.writes] == [0xE000]
    assert done.switch.ncp_version == ncp(OTHER) and bootmodel.boot(flash) == 1
    with session(fake) as b:  # it answers: it is R now, and the mute one is overwritten
        done = b.install(NEW, ncp(OTHER), yes)
    assert done.running_slot == 1 and flash[SLOTS[1]:][:len(OTHER)] == OTHER and bootmodel.boot(flash) == 0


@pytest.mark.parametrize("answered, options", [(ncp(OLD), {"failed": True}), (ncp(OLD) + "x", {})])
def test_heal_first_if_the_running_firmware_answers_but_is_faulty(answered, options):
    flash = make_flash(OLD, OTHER, (1, None))
    fake = FakeFlash(flash)
    with session(fake) as b:
        done = b.install(NEW, answered, yes, **options)
    assert done.outcome == "healed" and done.running_slot == 0 and [w[0] for w in fake.writes] == [0xE000]
    assert bootmodel.boot(flash) == 1
    for other, more in ((None, {}), (BROKEN, {}), (FOREIGN, {}), (OTHER, {"heal": False}), (None, {"rehearse": True})):
        flash = make_flash(OLD, other, (1, None))
        with session(FakeFlash(flash)) as b:
            done = b.install(NEW, answered, yes, **options, **more)
        assert done.outcome in ("switched", "rehearsed") and done.target_slot == 1
    flash = make_flash(OLD, OTHER, (1, None))
    fake = FakeFlash(flash)
    with session(fake) as b:  # a rehearsal must not overwrite what may be the only good firmware
        fails("not_healthy", b.install, NEW, answered, None, rehearse=True, **options)
    assert not fake.writes and flash[SLOTS[1]:][:len(OTHER)] == OTHER


def test_heal_not_possible_or_not_wanted():
    for other, options in ((None, {}), (BROKEN, {}), (FOREIGN, {}), (OTHER, {"heal": False})):
        flash = make_flash(OLD, other, (1, None))
        with session(FakeFlash(flash)) as b:
            done = b.install(NEW, None, yes, **options)
        assert done.outcome == "switched" and done.running_slot == 0 and bootmodel.boot(flash) == 1


def test_install_refuses_unusable_images():
    fake = FakeFlash(make_flash(OLD, None, (1, None)))
    with session(fake) as b:
        for bad in (BROKEN, FOREIGN, NEW + b"\0", b""):
            fails("refused", b.install, bad, ncp(OLD), yes)
    assert not fake.steps


# ---- return ----

def test_return():
    flash = make_flash(OLD, NEW, (1, 2))
    fake = FakeFlash(flash)
    with session(fake) as b:
        fails("no_previous", b.return_to_previous, sha(OTHER), ncp(NEW), yes)
        assert not fake.writes
        done = b.return_to_previous(sha(OLD), ncp(NEW), yes)
    assert done.outcome == "switched" and [w[0] for w in fake.writes] == [0xD000] and bootmodel.boot(flash) == 0
    for other in (BROKEN, None):
        fake = FakeFlash(make_flash(other, NEW, (1, 2)))
        with session(fake) as b:
            fails("no_previous", b.return_to_previous, sha(OLD), ncp(NEW), yes)
        assert not fake.writes


# ---- switch back ----

def test_switch_back_before_the_switch_was_written():
    flash = make_flash(OLD, NEW, (1, None))
    fake = FakeFlash(flash)
    with session(fake) as b:
        done = b.switch_back(board.Switch(1, 2, 0, 1, ncp(NEW)))
    assert done.outcome == "not_needed" and not fake.writes


def test_switch_back_refuses():
    fake = FakeFlash(make_flash(BROKEN, NEW, (1, 2)))
    with session(fake) as b:  # nothing good to go back to
        fails("no_previous", b.switch_back, board.Switch(1, 2, 0, 1, ncp(NEW)))
    fake = FakeFlash(make_flash(OLD, NEW, (5, 6)))
    with session(fake) as b:  # another switch than the one recorded
        fails("refused", b.switch_back, board.Switch(1, 2, 0, 1, ncp(NEW)))
    fake = FakeFlash(make_flash(NEW, OLD, (3, None)))
    with session(fake) as b:  # without the entry slot 0 would start again
        fails("no_previous", b.switch_back, board.Switch(0, 3, 1, 0, ncp(NEW)))
    assert not fake.writes


@pytest.mark.parametrize("change", [{"sector": 2}, {"seq": 0}, {"seq": 3}, {"to_slot": 0}, {"from_slot": 1},
                                    {"sector": "1"}, {"x": 1}, {"ncp_version": None}])
def test_switch_record_is_checked(change):
    good = board.Switch(1, 2, 0, 1, "x").as_dict()
    fails("refused", board.Switch.from_dict, {**good, **change})


# ---- probe ----

def test_probe_writes_nothing():
    for flash in (make_flash(OLD, NEW), make_flash(BROKEN, OTHER, (1, None)), make_flash()):
        before = bytes(flash)
        fake = FakeFlash(flash)
        with session(fake) as b:
            done = b.probe()
        assert not fake.writes and flash == before and fake.resets == 1
        assert done.outcome == "probed" and [s.slot for s in done.slots] == [0, 1]
        assert done.running_slot == bootmodel.boot(flash)


# ---- identity, layout, boot area ----

@pytest.mark.parametrize("code, identity", [
    ("wrong_chip", board.Identity("ESP32-C3", 2, 103, SIZE, MAC, False)),
    ("wrong_chip", board.Identity("ESP32-S3", 2, 103, SIZE // 2, MAC, False)),
    ("wrong_chip", board.Identity("ESP32-S3", 2, 103, SIZE, MAC, True)),
    ("different_board", board.Identity("ESP32-S3", 2, 103, SIZE, "020000000002", False))])
def test_wrong_boards(code, identity):
    fake = FakeFlash(make_flash(OLD), identity=identity)
    with session(fake, bound_mac="02:00:00:00:00:01") as b:
        fails(code, b.install, NEW, None, yes)
    assert not fake.writes and fake.resets == 1
    assert MAC not in repr(identity) and "0002" not in repr(identity)


def test_other_layout():
    flash = make_flash(OLD)
    flash[0x8010] ^= 1
    fake, saved = FakeFlash(flash), []
    with session(fake, save_boot_area=lambda *a: saved.append(a)) as b:
        fails("layout", b.install, NEW, None, yes)
    assert not fake.writes and saved == [(MAC, bytes(flash[:0x9000]))]


@pytest.mark.parametrize("at", [0, 0x5000, 0x8000, 0x8FFF])
def test_changed_boot_area_is_put_back(at):
    flash = make_flash(OLD, None, (1, None))
    before = bytes(flash[:0x9000])
    fake = FakeFlash(flash)

    def damage(address, _length):
        flash[at] ^= 0x55
        fake.after_write = None
    fake.after_write = damage
    with session(fake) as b:
        fails("boot_area_restored", b.install, NEW, ncp(OLD), yes)
    assert flash[:0x9000] == before and fake.restored == [at & ~0xFFF]
    assert bootmodel.boot(flash) == 0


def test_boot_area_that_cannot_be_put_back():
    flash = make_flash(OLD, None, (1, None))
    fake = FakeFlash(flash)
    fake.after_write = lambda *_: flash.__setitem__(0, 1)
    fake.restore_boot_sector = lambda *_: None
    with session(fake) as b:
        fails("boot_area_damaged", b.install, NEW, ncp(OLD), yes)
    assert bootmodel.first_choice(flash) == (0, False)


def test_boot_area_is_compared_after_the_switch_too():
    """The otadata sectors share a 64 KB block with the boot loader."""
    def harm(flash, fake, sector):
        def damage(address, _length):
            if address == sector:
                flash[0x100] ^= 0x55
                fake.after_write = None
        fake.after_write = damage
    flash = make_flash(OLD, None, (1, None))
    before, fake = bytes(flash[:0x9000]), FakeFlash(flash)
    harm(flash, fake, 0xE000)
    with session(fake) as b:
        fails("boot_area_restored", b.install, NEW, ncp(OLD), yes)
    assert flash[:0x9000] == before and bootmodel.boot(flash) == 1
    harm(flash, fake, 0xE000)
    with session(fake) as b:
        fails("boot_area_restored", b.switch_back, board.Switch(1, 2, 0, 1, ncp(NEW)))
    assert flash[:0x9000] == before and bootmodel.boot(flash) == 0


def test_link_lost_while_the_boot_area_is_put_back():
    """Not "write_failed": its text would tell the owner to unplug the board."""
    flash = make_flash(OLD, None, (1, None))

    def open_device(_speed):
        fake = FakeFlash(flash)
        fake.after_write = lambda *_: flash.__setitem__(0x100, 0x55)

        def lost(*_):
            raise board.LinkError("lost")
        fake.restore_boot_sector = lost
        return fake
    with session(open_device) as b:
        fails("boot_area_damaged", b.install, NEW, ncp(OLD), yes)


# ---- link errors and speeds ----

def test_speed_ladder():
    flash, tried = make_flash(OLD, None, (1, None)), []

    def open_device(speed):
        tried.append(speed)
        if speed > 115200:
            raise board.LinkError("too fast")
        return FakeFlash(flash)
    notes = []
    with session(open_device, note=notes.append) as b:
        assert b.install(NEW, ncp(OLD), yes).outcome == "switched"
        assert b.speed == 115200
    assert tried == [921600, 460800, 115200]
    assert notes == ["921600 baud: too fast", "460800 baud: too fast"]


def test_loader_never_reached():
    tried = []

    def open_device(speed):
        tried.append(speed)
        raise board.LinkError("mute")
    with session(open_device) as b:
        fails("no_loader", b.install, NEW, None, yes)
    assert tried == [921600, 460800, 115200, 115200] and not b.reset_done


@pytest.mark.parametrize("error, code", [(PortBusy(16, "busy"), "port_busy"), (PortError(2, "gone"), "port")])
def test_port_errors(error, code):
    def open_device(_speed):
        raise error
    with session(open_device) as b:
        fails(code, b.probe)
    assert b.reset_done  # it was never touched


def test_forbidden_speed():
    for speeds in ((1152000,), (2304000, 115200), ()):
        fails("refused", session, None, speeds=speeds)


def test_write_that_never_arrives():
    flash = make_flash(OLD, None, (1, None))
    fakes = []

    def open_device(_speed):
        fakes.append(FakeFlash(flash))
        fakes[-1].after_write = lambda address, n: address >= 0x10000 and flash.__setitem__(address + 5000, 0)
        return fakes[-1]
    with session(open_device) as b:
        fails("write_failed", b.install, NEW, ncp(OLD), yes)
    assert len(fakes) == 4 and bootmodel.boot(flash) == 0 and b.speed == 115200


def test_another_board_after_a_lost_link():
    """Replugging must not make us write to whatever is there."""
    flash, second = make_flash(OLD, None, (1, None)), make_flash(OLD, OTHER, (1, None))
    before = bytes(second)
    devices = [FakeFlash(flash, stop_at=40, mode="link"), FakeFlash(second, mac="020000000002")]
    with session(lambda _: devices.pop(0)) as b:
        fails("different_board", b.install, NEW, ncp(OLD), yes)
    assert second == before


def test_neighbouring_otadata_sector_is_watched():
    flash = make_flash(OLD, None, (1, None))
    fake = FakeFlash(flash)
    fake.after_write = lambda address, _: address == 0xE000 and flash.__setitem__(0xD010, 0)
    with session(fake) as b:
        fails("switch_failed", b.install, NEW, ncp(OLD), yes)


def test_identity_is_never_the_target():
    """The last line of defence, called with wrong arguments."""
    fake = FakeFlash(make_flash(OLD, OTHER, (1, None)))
    with session(fake) as b:
        b.probe()
        for running, target in ((0, 0), (1, 0), (None, 0), (None, 1)):
            fails("refused", b._require_safe_target, fake, running, target)
        b._require_safe_target(fake, 0, 1)
    assert otadata.selected_slot([bytes(fake.flash[a:a + 4096]) for a in (0xD000, 0xE000)]) == 0
