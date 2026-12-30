# SPDX-License-Identifier: AGPL-3.0-or-later
"""Made-up answers of GitHub; nothing here opens a connection."""
import functools
import hashlib
import http.client
import io
import json
import socket

import pytest
import fwfakes
from gateway_firmware import feed, image, job, signature
from gateway_firmware.profile import S3
from gateway_firmware.signature import SIGNATURE, STATEMENT
from sigfakes import KEY, Key, signed
from svcfakes import START, FakeClock

make_image = functools.lru_cache(fwfakes.make_image)
URL = "https://api.github.com/repos/ConorShore/esphazigbeegw/releases"
LIST = URL + "?per_page=30"
DOWNLOAD = "https://github.com/ConorShore/esphazigbeegw/releases/download/"
SERVER = "https://release-assets.githubusercontent.com/github-production-release-asset/"


def asked(version, *names):
    """The requests for these files of a release: at GitHub, and where it sends us."""
    return [place + f"fw-v{version}/{name}" for name in names for place in (DOWNLOAD, SERVER)]


def manifest(version, data, **changes):
    m = {"schema": 1, "project": "esphazigbeegw", "version": version, "prerelease": "-" in version,
         "released": "2027-01-10T12:00:00Z", "chip": "esp32s3", "chip_id": 9, "board": "waveshare-esp32-s3-lcd-1.28",
         "flash_size": 16777216, "min_updater_version": "0.1.0", "requires_cable_flash": False,
         "partition_table_sha256": S3.partition_table_sha256,
         "application": {"file": f"esphazigbeegw-rcp-{version}.bin", "size": len(data),
                         "sha256": hashlib.sha256(data).hexdigest(), "project_name": "rcp"},
         "summary": f"What {version} brings.", "notes_url": ""}
    return {**m, **changes}


class Answer(io.BytesIO):
    def __init__(self, status=200, body=b"", headers=None):
        super().__init__(body)
        self.status, self.headers = status, http.client.HTTPMessage()
        for name, value in (headers or {}).items():
            self.headers[name] = value


class GitHub:
    """Stands in for feed.Http."""

    def __init__(self):
        self.releases, self.pages, self.requests = [], {}, []
        self.error = None

    def add(self, version, data=None, *, tag=None, draft=False, prerelease=None, digest=True, without=(), **changes):
        data = make_image(version) if data is None else data
        tag = tag or "fw-v" + version
        name = f"esphazigbeegw-rcp-{version}.bin"
        files = signed(version, {feed.MANIFEST: json.dumps(manifest(version, data, **changes)).encode(), name: data})
        assets = []
        for file, body in files.items():
            if file in without:
                continue
            assets.append({"name": file, "browser_download_url": DOWNLOAD + tag + "/" + file})
            if digest:
                assets[-1]["digest"] = "sha256:" + hashlib.sha256(body).hexdigest()
            self.pages[DOWNLOAD + tag + "/" + file] = Answer(302, headers={"Location": SERVER + tag + "/" + file})
            self.pages[SERVER + tag + "/" + file] = Answer(200, body)
        self.releases.append({"tag_name": tag, "draft": draft, "assets": assets,
                              "prerelease": "-" in version if prerelease is None else prerelease})

    def get(self, url, headers, timeout):
        assert headers["User-Agent"] and "Authorization" not in headers and timeout <= 30
        self.requests.append(url)
        if self.error:
            raise self.error
        if url in self.pages:
            page = self.pages[url]
            return Answer(page.status, page.getvalue(), dict(page.headers.items()))
        if url == LIST:
            return Answer(200, json.dumps(self.releases).encode())
        return Answer(404)


class Setup:
    def __init__(self, folder):
        self.folder, self.github, self.clock = folder, GitHub(), FakeClock()
        self.store, self.profile = job.Store(folder), S3
        self.feed = self.make()

    def make(self, url=URL, **options):
        self.feed = feed.Feed(url, self.store, self.folder / "cache", self.clock, http=self.github,
                              profile=lambda: self.profile, jitter=lambda low, high: (low + high) / 2, **options)
        return self.feed


@pytest.fixture
def s(tmp_path):
    return Setup(tmp_path)


# ---- which release ------------------------------------------------------------------------------------------

def test_offer(s):
    s.github.add("0.2.0")
    offer = s.feed.check()
    assert offer == s.feed.offer == feed.Offer(
        "0.2.0", "ok", "What 0.2.0 brings.", "https://github.com/ConorShore/esphazigbeegw/releases/tag/fw-v0.2.0",
        "sha256:" + hashlib.sha256(make_image("0.2.0")).hexdigest())
    assert s.github.requests == [LIST, *asked("0.2.0", STATEMENT, SIGNATURE, feed.MANIFEST)]
    assert Setup(s.folder).feed.offer == offer  # survives a restart


def test_highest_version_and_not_the_latest_release(s):
    for version in ("0.2.0", "0.10.0", "0.9.0"):
        s.github.add(version)
    assert s.feed.check().version == "0.10.0"


def test_what_is_passed_over(s):
    s.github.add("0.2.0")
    s.github.add("0.9.0", draft=True)
    s.github.add("0.8.0-rc.1")
    s.github.add("0.7.0", prerelease=True)
    s.github.add("0.6.0", without=[feed.MANIFEST])
    s.github.add("0.5.0", without=["esphazigbeegw-rcp-0.5.0.bin"])
    s.github.add("1.0.0", tag="v1.0.0")
    s.github.add("1.1.0", tag="fw-v1.1.0+build")
    s.github.add("1.2.0", tag="fw-v1.2")
    s.github.add("1.3.0", tag="fw-v1.3.0/../../../evil")
    s.github.add("0.4.0", project="other")
    s.github.add("0.3.0", **{"flash_size": 1})
    s.github.releases += [None, 7, {}, {"tag_name": 5, "draft": False},
                          {"tag_name": "fw-v3.0.0", "draft": False, "prerelease": False, "assets": None},
                          {"tag_name": "fw-v3.0.1", "draft": False, "prerelease": False, "assets": [None, {}]}]
    assert s.feed.check().version == "0.2.0"


def test_prereleases_only_on_request(s):
    s.github.add("0.3.0-rc.2")
    s.github.add("0.3.0-rc.10")
    assert s.feed.check() is None and s.feed.offer is None
    assert s.make(prereleases=True).offer is None and s.feed.due()
    assert s.feed.check().version == "0.3.0-rc.10"
    s.github.add("0.3.0")
    assert s.feed.check().version == "0.3.0"


@pytest.mark.parametrize("changes, kind", [({"min_updater_version": "9.0.0"}, "newer_app"),
                                           ({"schema": 2}, "newer_app"),
                                           ({"requires_cable_flash": True}, "cable")])
def test_newest_release_cannot_be_installed(s, changes, kind):
    """It is shown with the reason, instead of an older one."""
    s.github.add("0.2.0")
    s.github.add("0.3.0", **changes)
    offer = s.feed.check()
    assert (offer.version, offer.kind) == ("0.3.0", kind)


def test_an_updated_app_looks_again(s):
    s.github.add("0.3.0", min_updater_version="0.2.0")
    assert s.feed.check().kind == "newer_app"
    s.make(updater_version="0.2.0")
    assert s.feed.offer is None and s.feed.due() and s.feed.check().kind == "ok"


@pytest.mark.parametrize("installed, offered, expected", [
    ("0.1.0", "0.2.0", True), ("0.2.0", "0.2.0", False), ("0.3.0-dev", "0.2.0", False), ("0.3.0-dev", "0.3.0", True),
    ("0.3.0-dev", "0.3.0-rc.1", True), ("0.3.0-rc.1", "0.3.0", True), ("0.3.0", "0.3.0-rc.1", False),
    (None, "0.2.0", True), ("v7-custom", "0.2.0", True)])
def test_newer(installed, offered, expected):
    assert feed.newer(feed.Offer(offered, "ok", "", ""), installed) == expected
    assert not feed.newer(None, installed)


@pytest.mark.parametrize("url", ["http://api.github.com/repos/a/b/releases", "https://example.com/repos/a/b/releases",
                                 URL + "/", URL + "?x", "https://api.github.com/repos/../b/releases", ""])
def test_feed_url(s, url):
    with pytest.raises(ValueError):
        s.make(url)


# ---- errors and times -----------------------------------------------------------------------------------------

@pytest.mark.parametrize("error", [OSError("offline"), socket.gaierror(8, "no name"), TimeoutError(),
                                   http.client.IncompleteRead(b"")])
def test_offline_keeps_the_offer_and_backs_off(s, error):
    s.github.add("0.2.0")
    s.feed.check()
    s.github.error = error
    waits = []
    for _ in range(10):
        with pytest.raises(feed.FeedError) as e:
            s.feed.check()
        assert e.value.retry_at is None
        waits.append(s.store.get("feed")["next"] - s.clock.now)
        assert not s.feed.due()
        s.clock.sleep(waits[-1])
        assert s.feed.due()
    assert waits == [300, 600, 1200, 2400, 4800, 9600, 19200, 21600, 21600, 21600]
    assert s.feed.offer.version == "0.2.0" and s.feed.unreachable_since is None
    s.clock.sleep(3 * 24 * 3600)
    assert s.feed.unreachable_since == START
    s.github.error = None
    s.feed.check()
    assert s.feed.unreachable_since is None and s.store.get("feed")["next"] == s.clock.now + 6 * 3600


@pytest.mark.parametrize("status", [403, 429])
def test_rate_limit(s, status):
    s.github.pages[LIST] = Answer(status, headers={"x-ratelimit-reset": str(int(START) + 1800)})
    with pytest.raises(feed.FeedError):
        s.feed.check()
    assert not s.feed.due() and s.feed.wait_until == START + 1800
    s.clock.sleep(1800)
    assert s.feed.due() and s.feed.wait_until is None


@pytest.mark.parametrize("headers, wait", [({}, 300), ({"x-ratelimit-reset": "soon"}, 300), ({"Retry-After": "90"}, 90),
                                           ({"x-ratelimit-reset": "0"}, 60), ({"x-ratelimit-reset": "9" * 12}, 86400),
                                           # found by test_fuzz.py: too large for a float
                                           ({"Retry-After": "9" * 400}, 86400), ({"x-ratelimit-reset": "9" * 400}, 86400),
                                           ({"Retry-After": "-" + "9" * 400}, 60)])
def test_odd_rate_limits(s, headers, wait):
    s.github.pages[LIST] = Answer(403, headers=headers)
    with pytest.raises(feed.FeedError):
        s.feed.check()
    assert s.store.get("feed")["next"] == START + wait


@pytest.mark.parametrize("answer", [Answer(500), Answer(404), Answer(200, b"<html>"), Answer(200, b"{}"),
                                    Answer(301, headers={"Location": "https://api.github.com/other"}), Answer(302),
                                    Answer(302, headers={"Location": SERVER})])
def test_strange_answers(s, answer):
    s.github.pages[LIST] = answer
    with pytest.raises(feed.FeedError):
        s.feed.check()


def test_when_to_check(s):
    assert s.feed.due()
    s.feed.check()
    s.feed.started()
    assert not s.feed.due()
    s.clock.sleep(3601)
    assert not s.feed.due()
    s.feed.started()
    assert s.feed.due()
    s.clock.now -= 30 * 24 * 3600  # a host without a clock battery
    s.feed.check()
    s.clock.now -= 30 * 24 * 3600
    assert s.feed.due()


def test_jitter(s):
    s.make().check()
    seen = []
    feed.Feed(URL, s.store, s.folder, s.clock, http=s.github, check_hours=10, profile=lambda: S3,
              jitter=lambda *a: seen.append(a) or 0.9).check()
    assert seen == [(0.9, 1.1)] and s.store.get("feed")["next"] == s.clock.now + 9 * 3600


# ---- download ----------------------------------------------------------------------------------------------------

BIN = "fw-v0.2.0/esphazigbeegw-rcp-0.2.0.bin"


def test_fetch_and_cache(s):
    s.github.add("0.2.0")
    offer = s.feed.check()
    (s.folder / "cache").mkdir()
    (s.folder / "cache/old.bin").write_bytes(b"old")
    shares = []
    path, found, proof = s.feed.fetch(offer, shares.append)
    assert proof == signature.Proof(*(s.github.pages[SERVER + "fw-v0.2.0/" + n].getvalue() for n in (STATEMENT, SIGNATURE)))
    assert path.read_bytes() == make_image("0.2.0") and found.version == "0.2.0"
    assert shares == sorted(shares) and shares[-1] == 1
    assert [p.name for p in path.parent.iterdir()] == ["esphazigbeegw-rcp-0.2.0.bin"]

    s.github.requests.clear()
    assert s.feed.fetch(offer)[0] == path
    assert s.github.requests == asked("0.2.0", STATEMENT, SIGNATURE, feed.MANIFEST)
    path.write_bytes(path.read_bytes()[:-1] + b"x")  # damaged on disk: loaded again
    assert s.feed.fetch(offer)[0].read_bytes() == make_image("0.2.0")
    assert SERVER + BIN in s.github.requests


@pytest.mark.parametrize("damage", [lambda d: d[:-1], lambda d: d + b"x", lambda d: b"",
                                    lambda d: d[:1000] + b"?" + d[1001:]])
def test_damaged_download(s, damage):
    s.github.add("0.2.0")
    offer = s.feed.check()
    s.github.pages[SERVER + BIN] = Answer(200, damage(make_image("0.2.0")))
    with pytest.raises(image.ImageError) as e:
        s.feed.fetch(offer)
    assert e.value.kind == "damaged" and not (s.folder / "cache").exists()


def test_oversized_download_is_not_read(s):
    s.github.add("0.2.0")
    offer = s.feed.check()

    class Endless(Answer):
        total = 0

        def read1(self, n=-1):
            Endless.total += n
            return b"\xe9" * n
    real = s.github.get
    s.github.get = lambda url, *a: Endless() if url == SERVER + BIN else real(url, *a)
    with pytest.raises(image.ImageError):
        s.feed.fetch(offer)
    assert Endless.total <= len(make_image("0.2.0")) + 1
    s.github.get = lambda url, *a: Endless() if url.endswith(feed.MANIFEST) else real(url, *a)
    with pytest.raises(feed.FeedError):
        s.feed.fetch(offer)
    for name, limit in ((STATEMENT, signature.STATEMENT_LIMIT), (SIGNATURE, signature.SIGNATURE_LIMIT)):
        s.github.get = lambda url, *a: Endless() if url.endswith(name) else real(url, *a)
        Endless.total = 0
        with pytest.raises(image.ManifestError, match="too large") as e:
            s.feed.fetch(offer)
        assert e.value.kind == "signature" and Endless.total == limit + 1


def test_a_trickle_does_not_outlast_the_limit(s):
    """What has arrived is looked at at once: read() would wait for a whole piece."""
    s.github.add("0.2.0")
    offer = s.feed.check()

    class Trickle(Answer):
        def read1(self, n=-1):
            s.clock.sleep(10)
            return b"\xe9"
    s.github.get = lambda url, *a: Trickle()
    for call in (s.feed.check, lambda: s.feed.fetch(offer)):
        begin = s.clock.now
        with pytest.raises(feed.FeedError, match="too long"):
            call()
        assert s.clock.now - begin <= 130


def test_digest_of_github_is_compared(s):
    """A file and a manifest that were exchanged together after the check."""
    s.github.add("0.2.0")
    offer = s.feed.check()
    s.github.releases.clear()
    s.github.add("0.2.0", make_image("0.2.0", fill=b"other"))
    with pytest.raises(image.ImageError):
        s.feed.fetch(offer)


@pytest.mark.parametrize("place", [
    "https://example.com/x", "http://release-assets.githubusercontent.com/x", "https://githubusercontent.com/x",
    "https://release-assets.githubusercontent.com.example.com/x", "https://user@release-assets.githubusercontent.com/x",
    "https://release-assets.githubusercontent.com:8443/x", "https://evilgithubusercontent.com/x", "file:///etc/passwd",
    "ftp://release-assets.githubusercontent.com/x", "//example.com/x", "/relative", "", "https://[bad"])
def test_redirect_elsewhere(s, place):
    s.github.add("0.2.0")
    offer = s.feed.check()
    s.github.requests.clear()
    s.github.pages[DOWNLOAD + BIN] = Answer(302, headers={"Location": place})
    with pytest.raises(feed.FeedError):
        s.feed.fetch(offer)
    assert s.github.requests[-1] == DOWNLOAD + BIN  # nothing was asked there


def test_endless_redirects(s):
    s.github.add("0.2.0")
    offer = s.feed.check()
    s.github.pages[SERVER + BIN] = Answer(302, headers={"Location": SERVER + BIN})
    with pytest.raises(feed.FeedError):
        s.feed.fetch(offer)
    assert s.github.requests.count(SERVER + BIN) == 5


def test_slow_download(s):
    s.github.add("0.2.0")
    offer = s.feed.check()
    real = s.github.get

    def get(*args):
        s.clock.now += 70
        return real(*args)
    s.github.get = get
    with pytest.raises(feed.FeedError, match="too long"):
        s.feed.fetch(offer)


def test_manifest_changed_since_the_check(s):
    s.github.add("0.2.0")
    offer = s.feed.check()
    s.github.add("0.2.0", requires_cable_flash=True)
    with pytest.raises(image.ManifestError) as e:
        s.feed.fetch(offer)
    assert e.value.kind == "cable"


def test_damaged_stored_offer(s):
    s.github.add("0.2.0")
    s.feed.check()
    for bad in ({"version": 1}, {"version": "x", "kind": "ok", "summary": "", "url": ""}, []):
        s.store.update(offer=bad)
        assert s.feed.offer is None


# ---- the signature ---------------------------------------------------------------------------------------------------

PLACE = "fw-v0.3.0/"


def damage(s, name, octets):
    s.github.pages[SERVER + PLACE + name] = Answer(200, octets)


def page(s, name):
    return s.github.pages[SERVER + PLACE + name].getvalue()


def exchange_manifest(s):
    """Another image and a manifest that fits it, as somebody could upload who does not have the key."""
    evil = make_image("0.3.0", fill=b"evil")
    damage(s, "esphazigbeegw-rcp-0.3.0.bin", evil)
    damage(s, feed.MANIFEST, json.dumps(manifest("0.3.0", evil)).encode())


def sign_with_another_key(s):
    damage(s, SIGNATURE, Key().line(page(s, STATEMENT)))


def take_from_the_older_release(s):
    for name in (STATEMENT, SIGNATURE):
        damage(s, name, s.github.pages[SERVER + "fw-v0.2.0/" + name].getvalue())


def gone(name):
    return lambda s: [s.github.pages.pop(place + PLACE + name) for place in (DOWNLOAD, SERVER)]


UNTRUSTED = {
    "no statement": gone(STATEMENT), "no signature": gone(SIGNATURE), "exchanged files": exchange_manifest,
    "gone at the file server": lambda s: s.github.pages.pop(SERVER + PLACE + SIGNATURE),
    "another key": sign_with_another_key, "files of an older release": take_from_the_older_release,
    "statement altered": lambda s: damage(s, STATEMENT, page(s, STATEMENT) + b" "),
    "signature damaged": lambda s: damage(s, SIGNATURE, page(s, SIGNATURE)[:-1])}


@pytest.mark.parametrize("what", UNTRUSTED)
def test_a_release_without_a_valid_signature(s, what):
    """It is shown and cannot be installed, and no older release takes its place."""
    s.github.add("0.2.0")
    s.github.add("0.3.0")
    good = s.feed.check()
    assert good.kind == "ok"
    s.feed.fetch(good)
    UNTRUSTED[what](s)
    s.github.requests.clear()
    offer = s.feed.check()
    assert offer == s.feed.offer == feed.Offer("0.3.0", "signature", "", good.url)
    for wanted in (offer, good):  # good: changed after the check
        with pytest.raises(image.ManifestError) as e:
            s.feed.fetch(wanted)
        assert e.value.kind == "signature" and not list((s.folder / "cache").iterdir())
    assert not [r for r in s.github.requests if r.endswith(".bin") or "0.2.0" in r]


@pytest.mark.parametrize("text", [b"", b"x", b"{}", json.dumps(manifest("0.3.0", b"", board="other")).encode(),
                                  json.dumps(manifest("0.3.0", b"", schema=2)).encode(),
                                  json.dumps(manifest("0.3.0", b"", requires_cable_flash=True)).encode()])
def test_an_unsigned_manifest_is_not_read(s, text):
    """What is wrong with its contents does not even become known."""
    s.github.add("0.3.0", digest=False)  # GitHub's digest is that of what somebody has uploaded there
    offer = s.feed.check()
    damage(s, feed.MANIFEST, text)
    for call in (lambda: s.feed.fetch(offer), lambda: s.feed.factory(S3)):
        with pytest.raises(image.ManifestError, match="is not the file of the release") as e:
            call()
        assert e.value.kind == "signature"
    assert s.feed.check().kind == "signature"


def test_an_image_that_the_statement_does_not_name(s):
    """Manifest and image fit together, and the signature is genuine, but for another image."""
    data = make_image("0.3.0")
    s.github.add("0.3.0")
    offer = s.feed.check()
    files = {feed.MANIFEST: page(s, feed.MANIFEST), "esphazigbeegw-rcp-0.3.0.bin": data[:-1]}
    done = signed("0.3.0", files)
    for name in (STATEMENT, SIGNATURE):
        damage(s, name, done[name])
    assert s.feed.check().kind == "ok"  # the image is not loaded for the card
    with pytest.raises(image.ManifestError) as e:
        s.feed.fetch(offer)
    assert e.value.kind == "signature" and not (s.folder / "cache").exists()


@pytest.mark.parametrize("name", [STATEMENT, SIGNATURE])
@pytest.mark.parametrize("answer", [Answer(500), Answer(403), Answer(200), OSError("offline"),
                                    Answer(302, headers={"Location": "https://example.com/x"})])
def test_a_bad_connection_is_no_bad_signature(s, name, answer):
    s.github.add("0.3.0")
    offer, real = s.feed.check(), s.github.get

    def get(url, *a):
        if url == SERVER + PLACE + name:
            if isinstance(answer, OSError):
                raise answer
            return Answer(answer.status, b"", dict(answer.headers.items()))
        return real(url, *a)
    s.github.get = get
    if not isinstance(answer, OSError) and answer.status == 200:  # an empty file is one
        assert s.feed.check().kind == "signature"
        return
    for call in (s.feed.check, lambda: s.feed.fetch(offer)):
        with pytest.raises(feed.FeedError):
            call()
    assert s.feed.offer == offer


def test_a_newer_format_of_the_statement(s):
    s.github.add("0.3.0")
    text = page(s, STATEMENT).replace(b'"schema": 1', b'"schema": 2')
    damage(s, STATEMENT, text)
    assert s.feed.check().kind == "signature"
    damage(s, SIGNATURE, KEY.line(text))
    assert s.feed.check().kind == "newer_app"


def test_a_pinned_release_needs_no_signature(s, monkeypatch):
    s.github.add("0.2.0")
    files = {n: s.github.pages[SERVER + "fw-v0.2.0/" + n].getvalue() for n in (feed.MANIFEST, "esphazigbeegw-rcp-0.2.0.bin")}
    monkeypatch.setattr(signature, "DEFAULT", signature.Trust({}, {"0.2.0": {
        n: hashlib.sha256(d).hexdigest() for n, d in files.items()}}))
    offer = s.feed.check()
    assert offer.kind == "ok" and s.github.requests == [LIST, *asked("0.2.0", feed.MANIFEST)]
    assert s.feed.fetch(offer)[2] == signature.Proof(None, None)
    s.github.releases.clear()
    s.github.add("0.2.0", make_image("0.2.0", fill=b"evil"))  # signed, and still not that release
    assert s.feed.check().kind == "signature"
    s.github.add("0.1.9")
    s.github.add("0.3.0-rc.1")
    assert s.make(prereleases=True).check() == feed.Offer(
        "0.3.0-rc.1", "signature", "", "https://github.com/ConorShore/esphazigbeegw/releases/tag/fw-v0.3.0-rc.1")


def test_unsigned_is_for_a_local_folder_only(s, tmp_path):
    for source in (s.github, None, feed.Http()):
        with pytest.raises(ValueError, match="local folder"):
            feed.Feed(URL, s.store, tmp_path, s.clock, profile=lambda: S3, http=source, unsigned=True)


def test_local_release(s, tmp_path):
    data = make_image("0.2.0")
    files = signed("0.2.0", {feed.MANIFEST: json.dumps(manifest("0.2.0", data)).encode(), "esphazigbeegw-rcp-0.2.0.bin": data})
    for name, octets in files.items():
        (tmp_path / name).write_bytes(octets)
    s.github = feed.LocalRelease(tmp_path)
    s.make()
    assert s.feed.fetch(s.feed.check())[1].version == "0.2.0"
    (tmp_path / SIGNATURE).unlink()
    assert s.feed.check().kind == "signature"
    s.make(unsigned=True)
    path, found, proof = s.feed.fetch(s.feed.check())
    assert found.version == "0.2.0" and proof is signature.UNSIGNED
    (tmp_path / feed.MANIFEST).unlink()
    with pytest.raises(feed.FeedError):
        s.feed.check()


def test_http_does_not_follow_redirects():
    """The real client against a server in this process."""
    import http.server
    import socketserver
    import threading

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(302 if self.path == "/a" else 200)
            self.send_header("Location", "/b")
            self.send_header("Content-Length", "2")
            self.end_headers()
            self.wfile.write(b"ok")

        def log_message(self, *_):
            pass
    with socketserver.TCPServer(("127.0.0.1", 0), Handler) as server:
        threading.Thread(target=server.serve_forever, args=(0.02,), daemon=True).start()
        with feed.Http().get(f"http://127.0.0.1:{server.server_address[1]}/a", {}, 5) as answer:
            assert answer.status == 302 and answer.headers.get("Location") == "/b"
        with feed.Http().get(f"http://127.0.0.1:{server.server_address[1]}/b", {}, 5) as answer:
            assert answer.status == 200 and answer.read(10) == b"ok"
        server.shutdown()
