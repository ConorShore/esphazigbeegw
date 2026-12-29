# SPDX-License-Identifier: AGPL-3.0-or-later
"""Firmware releases on GitHub: which one to offer, when to look again, and the download.

Everything comes over HTTPS from the one configured repository. Redirects are followed by hand, to GitHub's
file servers only, and no answer is read beyond its size limit. What was downloaded is used only after the check of its
signature (signature.py), the manifest before anything in it is read.
"""
import contextlib
import dataclasses
import hashlib
import http.client
import json
import logging
import os
import pathlib
import random
import re
import tempfile
import urllib.error
import urllib.parse
import urllib.request

from . import __version__, factory as factories, image as images, signature as signatures
from .profile import PROFILES, S3

log = logging.getLogger("gateway_firmware")

MANIFEST = S3.manifest_file  # only the ESP32-S3 board's; the feed asks for that of the profile
TAG = "fw-v"
LIST_LIMIT, MANIFEST_LIMIT = 8 * 1024 * 1024, 64 * 1024
SOCKET_TIMEOUT, DOWNLOAD_TIMEOUT, CHECK_TIMEOUT = 15, 120, 120
REDIRECTS = 5
HOUR = 3600
BACKOFF_MIN, BACKOFF_MAX = 300, 6 * HOUR
LONGEST_WAIT = 24 * HOUR  # whatever x-ratelimit-reset says
STALE = 3 * 24 * HOUR
_FEED = re.compile(r"https://api\.github\.com/repos/([A-Za-z0-9_.-]+)/([A-Za-z0-9_.-]+)/releases")


class FeedError(Exception):
    """GitHub, or the file on it, could not be reached. retry_at: when a rate limit ends (time.time())."""

    def __init__(self, message, retry_at=None):
        self.retry_at = retry_at
        super().__init__(message)


# ---- HTTP ----------------------------------------------------------------------------------------------

class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *_):
        return None  # urllib then raises HTTPError with the 3xx answer


class Http:
    """get(url) -> an answer with .status, .headers and .read(n); also a context manager. Raises OSError or
    HTTPException. Tests and the development mode put something else in its place."""

    def __init__(self):
        self._opener = urllib.request.build_opener(_NoRedirect)

    def get(self, url, headers, timeout):
        try:
            # Only https URLs get here: _get() starts at the configured repository and checks every redirect.
            return self._opener.open(urllib.request.Request(url, headers=headers), timeout=timeout)  # noqa: S310
        except urllib.error.HTTPError as e:
            return e


def _https(url):
    """Parts of an https URL without a login or an unusual port, or None."""
    try:
        parts = urllib.parse.urlsplit(url)
        good = parts.scheme == "https" and parts.port in (None, 443) and "@" not in parts.netloc
    except ValueError:
        return None
    return parts if good and parts.hostname else None


def _file_server(url):
    parts = _https(url)
    return parts is not None and parts.hostname.endswith(".githubusercontent.com")


# ---- offers -----------------------------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class Offer:
    """The newest release. kind "ok": can be installed. "newer_app", "cable", "signature": cannot, and why."""
    version: str
    kind: str
    summary: str
    url: str            # page of the release
    digest: str = ""    # GitHub's "sha256:<hex>" of the image, "" if unknown

    @classmethod
    def load(cls, stored):
        try:
            offer = cls(**stored)
            images.Version.parse(offer.version)
            return offer
        except (TypeError, ValueError):
            return None


def newer(offer, installed):
    """Whether the offer is above the installed version (a str, or None if it is unknown)."""
    if offer is None:
        return False
    try:
        return images.Version.parse(offer.version) > images.Version.parse(installed)
    except ValueError:
        return True


class Feed:
    """store: job.Store; the keys "offer" and "feed" are ours. clock: job.Clock. profile() -> Profile of the board.
    unsigned: check no signature. Development only: with a LocalRelease, never with what comes from the network."""

    def __init__(self, url, store, cache, clock, *, profile, prereleases=False, check_hours=6, http=None,
                 updater_version=__version__, jitter=random.uniform, unsigned=False):
        if unsigned and not isinstance(http, LocalRelease):
            raise ValueError("only the files of a local folder can be used without a signature")
        self._unsigned = unsigned
        found = _FEED.fullmatch(url)
        if not found or {".", ".."} & set(found.groups()):
            raise ValueError("feed_url is not the release list of a GitHub repository")
        self._url, self._repository = url, "https://github.com/{}/{}".format(*found.groups())
        self._store, self._cache, self._clock = store, pathlib.Path(cache), clock
        self._prereleases, self._hours = prereleases, check_hours
        self._http, self._updater, self._jitter = http or Http(), updater_version, jitter
        self._profile = profile

    # -- state --

    @property
    def profile(self):
        return self._profile()

    def _source(self, profile):
        """An offer found under other rules, or for another board, is void."""
        return [self._url, self._prereleases, self._updater, *([] if profile is S3 else [profile.board])]

    @property
    def _state(self):
        state, profile = self._store.get("feed") or {}, self.profile
        return state if state.get("source") == self._source(profile) else {}

    @property
    def page(self):
        """The list of releases, for people."""
        return self._repository + "/releases"

    @property
    def offer(self):
        return Offer.load(self._store.get("offer")) if self._state and self._store.get("offer") else None

    def due(self):
        """Whether to look now. At the start of the app this is so if the last check is over an hour old. Once the
        board turns out to be of another kind it is so at once."""
        left = self._state.get("next", 0) - self._clock.time()
        return left <= 0 or left > 200 * HOUR  # more than any interval: the clock was wrong before

    def started(self):
        """The app has just started."""
        state = self._state
        if state and not state.get("failures") and self._clock.time() - state.get("checked", 0) > HOUR:
            self._store.update(strict=False, feed={**state, "next": 0})

    @property
    def wait_until(self):
        """The end of a rate limit, or None."""
        limit = self._state.get("limited_until", 0)
        return limit if limit > self._clock.time() else None

    @property
    def unreachable_since(self):
        """Time of the first failed check, once checks have failed for three days."""
        since = self._state.get("failing_since")
        return since if since and self._clock.time() - since > STALE else None

    def check(self):
        """Look for the newest release, store it as the offer and plan the next check. FeedError if that
        failed; the last offer then stays."""
        now, profile = self._clock.time(), self.profile
        source = self._source(profile)  # the board may become another one meanwhile
        try:
            offer = self._newest(profile)
        except FeedError as e:
            state = self._store.get("feed") or {}
            state = state if state.get("source") == source else {}
            failures = state.get("failures", 0) + 1
            wait = min(BACKOFF_MAX, BACKOFF_MIN * 2 ** min(failures - 1, 20))
            limited = 0
            if e.retry_at is not None:
                limited = wait = min(LONGEST_WAIT, max(60, e.retry_at - now))
            self._store.update(strict=False, feed={
                **state, "source": source, "failures": failures, "next": now + wait,
                "limited_until": now + limited if limited else 0,
                "failing_since": state.get("failing_since") or now},
                offer=self._store.get("offer") if state else None)
            raise
        wait = self._hours * HOUR * self._jitter(0.9, 1.1)
        self._store.update(strict=False, offer=dataclasses.asdict(offer) if offer else None,
                           feed={"source": source, "checked": now, "next": now + wait})
        return offer

    # -- requests --

    def _get(self, url, limit, *, redirects=0, too_large=FeedError, progress=None, deadline=None, missing=None):
        """Octets of the answer. Follows redirects to GitHub's file servers only. missing: the exception to raise if there
        is no such file. Every other failure is a FeedError, so that a bad connection does not look like a bad release."""
        headers = {"User-Agent": "gateway-firmware-updater", "Accept": "application/vnd.github+json"
                   if url.startswith("https://api.github.com/") else "application/octet-stream"}
        while True:
            try:
                with self._http.get(url, headers, SOCKET_TIMEOUT) as answer:
                    if answer.status in (301, 302, 303, 307, 308):
                        url = urllib.parse.urljoin(url, answer.headers.get("Location") or "")
                        if redirects <= 0 or not _file_server(url):
                            raise FeedError("redirected to a place that is not allowed")
                        redirects -= 1
                        continue
                    if answer.status == 404 and missing:
                        raise missing
                    if answer.status in (403, 429):
                        raise FeedError(f"GitHub answered {answer.status}", self._limit_end(answer.headers))
                    if answer.status != 200:
                        raise FeedError(f"GitHub answered {answer.status}")
                    data = bytearray()
                    # read1() returns what has arrived; read() would wait for all of it, past the deadline
                    read = getattr(answer, "read1", answer.read)
                    while part := read(min(65536, limit + 1 - len(data))):
                        data += part
                        if len(data) > limit:
                            raise too_large("the answer is larger than allowed")
                        if deadline is not None and self._clock.monotonic() > deadline:
                            raise FeedError("the download took too long")
                        if progress:
                            progress(len(data))
                    return bytes(data)
            except (OSError, http.client.HTTPException, ValueError) as e:
                if isinstance(e, (images.ImageError, images.ManifestError)):
                    raise
                raise FeedError(f"no connection to GitHub ({type(e).__name__})") from None

    def _limit_end(self, headers):
        """End of the rate limit, None if the answer names none. Bounded, because a number of more than 308 digits
        cannot be added to a time."""
        now = self._clock.time()
        try:
            if headers.get("Retry-After"):
                return now + max(0, min(int(headers.get("Retry-After")), LONGEST_WAIT))
            return max(0, min(int(headers.get("x-ratelimit-reset") or ""), now + LONGEST_WAIT))
        except ValueError:
            return None

    def _file(self, version, name):
        return f"{self._repository}/releases/download/{TAG}{version}/{name}"

    def _proof(self, version, deadline):
        """signature.Proof of a release, not checked yet. image.ManifestError "signature" if it has none."""
        if self._unsigned:
            return signatures.UNSIGNED
        if signatures.is_pinned(version):
            return signatures.Proof(None, None)

        def get(name, limit):
            def too_large(_message):
                return images.ManifestError("signature", f"{name} is too large")
            return self._get(self._file(version, name), limit, redirects=REDIRECTS, deadline=deadline, too_large=too_large,
                             missing=images.ManifestError("signature", f"the release has no {name}"))
        return signatures.Proof(get(signatures.STATEMENT, signatures.STATEMENT_LIMIT),
                                get(signatures.SIGNATURE, signatures.SIGNATURE_LIMIT))

    # -- which release --

    def _candidates(self, profile, deadline):
        """(version, assets by name), the highest version first."""
        try:
            releases = json.loads(self._get(self._url + "?per_page=30", LIST_LIMIT, deadline=deadline))
        except (ValueError, RecursionError):
            raise FeedError("GitHub's answer is not JSON") from None
        if not isinstance(releases, list):
            raise FeedError("GitHub's answer is not a list")
        found = []
        for release in releases:
            if not isinstance(release, dict) or release.get("draft") is not False:
                continue
            tag = release.get("tag_name")
            if not isinstance(tag, str) or not tag.startswith(TAG):
                continue
            try:
                version = images.Version.parse(tag[len(TAG):])
            except ValueError:
                continue
            if (release.get("prerelease") is not False or version.is_prerelease) and not self._prereleases:
                continue
            listed = release.get("assets")
            assets = {a["name"]: a for a in listed if isinstance(a, dict) and isinstance(a.get("name"), str)} \
                if isinstance(listed, list) else {}
            if profile.manifest_file in assets:
                found.append((version, assets))
        return sorted(found, key=lambda f: f[0], reverse=True)

    def _newest(self, profile):
        """Offer or None. A release whose manifest is broken or meant for something else is passed over. One without a
        valid signature is not: it is shown and cannot be installed, instead of quietly offering an older one."""
        deadline = self._clock.monotonic() + CHECK_TIMEOUT
        for parsed, assets in self._candidates(profile, deadline):
            version = str(parsed)
            page = f"{self._repository}/releases/tag/{TAG}{version}"
            try:
                proof = self._proof(version, deadline)
                text = self._get(self._file(version, profile.manifest_file), MANIFEST_LIMIT, redirects=REDIRECTS,
                                 deadline=deadline)
                proof.check(version, {profile.manifest_file: text})
            except images.ManifestError as e:
                log.warning("release %s: %s", version, e)
                return Offer(version, e.kind, "", page)
            try:
                manifest = images.parse_manifest(text, TAG + version, self._updater, profile=profile)
            except images.ManifestError as e:
                if e.kind in ("newer_app", "cable"):
                    return Offer(version, e.kind, "", page)
                continue
            if manifest.file in assets:
                digest = assets[manifest.file].get("digest")
                return Offer(version, "ok", manifest.summary, manifest.notes_url or page,
                             digest if isinstance(digest, str) else "")
        return None

    # -- the file --

    def fetch(self, offer, progress=None):
        """(path, image.Image, signature.Proof) of the offered firmware after every check: from the cache if it is there,
        which is checked all the same. FeedError, image.ManifestError, image.ImageError.
        progress(share) gets 0 to 1."""
        with self._nothing_refused_stays():
            return self._fetch(offer, progress)

    def _fetch(self, offer, progress):
        deadline, profile = self._clock.monotonic() + DOWNLOAD_TIMEOUT, self.profile
        proof = self._proof(offer.version, deadline)
        text = self._get(self._file(offer.version, profile.manifest_file), MANIFEST_LIMIT, redirects=REDIRECTS,
                         deadline=deadline)
        proof.check(offer.version, {profile.manifest_file: text})
        manifest = images.parse_manifest(text, TAG + offer.version, self._updater, profile=profile)
        path = self._cache / manifest.file

        def checked(data):
            image = images.check_firmware(data, manifest, offer.digest or None)
            how = proof.check(image.version, {profile.manifest_file: text, manifest.file: data})
            log.info("signature of %s: %s", image.version, how)
            return image
        try:
            return path, checked(path.read_bytes()), proof
        except (OSError, images.ImageError):
            pass

        def too_large(message):
            return images.ImageError("damaged", message)
        data = self._get(self._file(offer.version, manifest.file), manifest.size, redirects=REDIRECTS,
                         too_large=too_large, deadline=deadline,
                         progress=progress and (lambda done: progress(done / manifest.size)))
        image = checked(data)
        self._keep(path, data)
        return path, image, proof

    # -- a new board --

    def factory(self, profile, progress=None):
        """factory.Release of the newest release for this board, after every check. It looks at the release list anew and
        leaves the offer alone. If the newest one cannot be installed it does not fall back to an older one:
        image.ManifestError says why. FeedError, image.ImageError as for fetch()."""
        with self._nothing_refused_stays():
            return self._factory(profile, progress)

    def _factory(self, profile, progress):
        deadline = self._clock.monotonic() + CHECK_TIMEOUT + DOWNLOAD_TIMEOUT
        found = self._candidates(profile, deadline)
        if not found:
            raise images.ManifestError("no_release", "there is no release for this board")
        version, assets = str(found[0][0]), found[0][1]

        def get(name, limit, progress=None):
            if name not in assets:
                raise images.ManifestError("invalid", "a file of the release is missing")
            data = self._get(self._file(version, name), limit, redirects=REDIRECTS, deadline=deadline, progress=progress,
                             too_large=lambda message: images.ImageError("damaged", message))
            digest = assets[name].get("digest")
            if isinstance(digest, str) and digest and digest.lower() != "sha256:" + hashlib.sha256(data).hexdigest():
                raise images.ImageError("damaged", "the SHA-256 differs from GitHub's digest")
            return data

        proof = self._proof(version, deadline)
        text = get(profile.manifest_file, MANIFEST_LIMIT)
        proof.check(version, {profile.manifest_file: text})
        images.parse_manifest(text, TAG + version, self._updater, profile=profile)  # before anything large is fetched
        sums, name = get(factories.SUMS, factories.SUMS_LIMIT), profile.factory_file.format(version)
        size = assets.get(name, {}).get("size")
        expected = size if type(size) is int and size > 0 else factories.ARCHIVE_LIMIT
        path = self._cache / name

        def checked(data):
            release = factories.check(text, sums, data, profile, TAG + version, self._updater, path=path)
            return factories.proven(release, proof, sums, data)
        try:
            return checked(path.read_bytes())
        except (OSError, images.ImageError):
            pass
        data = get(name, factories.ARCHIVE_LIMIT, progress and (lambda done: progress(min(1, done / expected))))
        release = checked(data)
        self._keep(path, data)
        return release

    @contextlib.contextmanager
    def _nothing_refused_stays(self):
        """A file from the cache is checked like a new one. Still, none stays there once its release was refused."""
        try:
            yield
        except images.ManifestError as e:
            if e.kind == "signature":
                with contextlib.suppress(OSError):
                    self._clear()
            raise

    def _clear(self):
        for old in self._cache.iterdir():
            if old.is_file():
                old.unlink()

    def _keep(self, path, data):
        """Store the file and remove every other one."""
        self._cache.mkdir(parents=True, exist_ok=True)
        self._clear()
        handle, temporary = tempfile.mkstemp(dir=self._cache)
        with os.fdopen(handle, "wb") as f:
            f.write(data)
        os.replace(temporary, path)


class LocalRelease:
    """Development only: stands in for Http and serves one release from a directory with the manifests and
    the images."""

    def __init__(self, directory):
        self._directory = pathlib.Path(directory)

    def get(self, url, _headers, _timeout):
        import io
        path = urllib.parse.urlsplit(url).path
        names = [p.manifest_file for p in PROFILES.values()]
        name = next((n for n in names if (self._directory / n).exists()), MANIFEST)
        manifest, status = json.loads((self._directory / name).read_bytes()), 200
        if path.endswith("/releases"):
            assets = [{"name": p.name} for p in self._directory.iterdir()]
            body = json.dumps([{"tag_name": TAG + manifest["version"], "draft": False, "assets": assets,
                                "prerelease": manifest["prerelease"]}]).encode()
        else:
            try:
                body = (self._directory / pathlib.PurePosixPath(path).name).read_bytes()
            except FileNotFoundError:
                body, status = b"", 404

        class Answer(io.BytesIO):
            headers = {}
        answer = Answer(body)
        answer.status = status
        return answer
