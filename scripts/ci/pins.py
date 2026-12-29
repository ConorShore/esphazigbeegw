#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""The pins that Dependabot does not raise: what is behind, and do they agree with each other?

    scripts/ci/pins.py                    compare with upstream (needs the network) and print a Markdown table. Exit
                                          status 1 if a pin is behind that is raised by hand and not held, 2 if an
                                          upstream did not answer
    scripts/ci/pins.py --report           the same, but only 2 is an error
    scripts/ci/pins.py --raise-downloads  write newer releases into the downloads.txt files, with the SHA-256
                                          that GitHub states for each file
    scripts/ci/pins.py --consistent       offline, part of the lint: pins that belong together say the same, no workflow
                                          names an image itself, .github/dependabot.yml has an entry for every file
                                          that Dependabot can read, and Home Assistant is a release, no nightly or beta
    scripts/ci/pins.py --self-test        offline: the comparison of versions

A pin that stays behind on purpose is in scripts/ci/pins-held.txt with the version that was looked at and the reason.
It is reported again as soon as upstream has something newer than that.
A release counts seven days after it was published, as in .github/dependabot.yml.
On a Mac with Python from python.org, set SSL_CERT_FILE=/etc/ssl/cert.pem (scripts/env.sh does).
GITHUB_TOKEN, if set, is sent to api.github.com only; without it GitHub answers 60 questions an hour, which is enough.
The list of all pins, Dependabot's included: docs/DEVELOPMENT.md, "Updates of what the project pins".
Standard library only.
"""
import datetime
import json
import os
import pathlib
import re
import subprocess
import sys
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
HELD = "scripts/ci/pins-held.txt"
DOWNLOADS = ("scripts/ci/analysis/downloads.txt", "scripts/ci/sbom/downloads.txt")
IDF = "scripts/ci/images/esp-idf/Dockerfile"
ANALYSIS = "scripts/ci/images/analysis/Dockerfile"
APP = "host/gateway_firmware/Dockerfile"
HOME_ASSISTANT = "scripts/ci/images/home-assistant/Dockerfile"
HOST_TESTS = ".github/workflows/host-tests.yml"
DEPENDABOT_YML = ".github/dependabot.yml"
COOLDOWN = datetime.timedelta(days=7)
INDEX = "application/vnd.oci.image.index.v1+json, application/vnd.docker.distribution.manifest.list.v2+json"
# The parts of the radio driver that the firmware is built from, and the files kept in third_party.
# Upstream moved the first two to components/common on 2026-12-23. A further move shows up as a change: add the new place.
DRIVER_PATHS = ("components/esp_sdr", "components/sdr_os", "components/common/esp_sdr", "components/common/sdr_os",
                "third_party/esp-sdr")
PHY_PATHS = ("src/phy.h", "src/live.h", "src/uplink.h", "src/radio.h")


def read(path):
    return (ROOT / path).read_text()


def find(pattern, path):
    """The first group of a pattern that has to be in a file."""
    m = re.search(pattern, read(path), re.M)
    if not m:
        raise SystemExit(f"pins.py: {path} has no line like {pattern!r}: correct scripts/ci/pins.py")
    return m.group(1)


def version(text):
    """"v6.1.1", "3.14", "24.04" as numbers to compare. None for a pre-release or anything else."""
    m = re.fullmatch(r"v?(\d+(?:\.\d+)*)", text)
    return tuple(int(n) for n in m.group(1).split(".")) if m else None


def newest(texts):
    return max((t for t in texts if version(t)), key=version)


# ---- the files ----------------------------------------------------------------------------------------


def image(path):
    """(registry, repository, tag, digest) of the FROM line."""
    m = re.fullmatch(r"(?:(ghcr\.io)/)?([\w./-]+):([\w.-]+)@(sha256:[0-9a-f]{64})", find(r"^FROM (\S+)$", path))
    if not m:
        raise SystemExit(f"pins.py: the FROM line of {path} is not name:tag@sha256:digest")
    registry, name, tag, digest = m.groups()
    return registry, name if "/" in name else f"library/{name}", tag, digest


def app_base():
    """("3.14", "3.24"): Python and Alpine of the update app's base image."""
    return re.fullmatch(r"(\d+\.\d+)-alpine(\d+\.\d+)", image(APP)[2]).groups()


def app_python():
    return find(r"python-version: '([\d.]+)' # the Python of host/gateway_firmware/Dockerfile", HOST_TESTS)


def not_above(name):
    """The version above which Dependabot leaves an image alone."""
    return find(rf"dependency-name: {name}\n +versions: \['> ([\d.]+)'\]", DEPENDABOT_YML)


def home_assistant_ignored(dependabot):
    """The active lines of the list of versions that Dependabot ignores for home-assistant/*, in the entry for the folder
    of that Dockerfile. Empty if the list is anywhere else, is a comment, or is written in another way."""
    folder = HOME_ASSISTANT.rpartition("/")[0]
    for entry in re.split(r"^(?=  - )", dependabot, flags=re.M):
        if entry.startswith(f"  - package-ecosystem: docker\n    directory: /{folder}\n"):
            m = re.search(r"^    ignore:\n(?: +#.*\n)*      - dependency-name: home-assistant/\*\n        versions:\n"
                          r"((?: {10}[-#].*\n)*)", entry, re.M)
            return m.group(1).splitlines() if m else []
    return []


def home_assistant_faults(dockerfile, dependabot):
    """What is wrong with the pinned Home Assistant, from the text of both files. Dependabot has proposed a nightly build
    of Core, and all checks were green with it."""
    tags = re.findall(r"^FROM \S+/([\w-]+):([\w.-]+)@", dockerfile, re.M)
    wrong = [f"{HOME_ASSISTANT}: {name} {tag} is not a release (YEAR.MONTH.PATCH). Do not merge a nightly build or a beta"
             for name, tag in tags if not re.fullmatch(r"\d{4}\.\d{1,2}\.\d+", tag)]
    core = [tag for name, tag in tags if name.endswith("-homeassistant")]
    if len(tags) != 2 or len(core) != 1:
        return [*wrong, f"{HOME_ASSISTANT} does not name one Supervisor and one Core"]
    pinned = re.match(r"(\d{4})\.(\d{1,2})\.", core[0])
    ignored = home_assistant_ignored(dependabot)
    for ahead in (1, 2, 3) if pinned else ():  # nightly builds are up to two releases ahead
        years, month = divmod(int(pinned[2]) - 1 + ahead, 12)
        release = f"{int(pinned[1]) + years}.{month + 1}.0"
        if f"          - '>= {release}.a, < {release}'" not in ignored:
            wrong.append(f"{DEPENDABOT_YML}: the entry for Home Assistant does not ignore what comes before {release}. "
                         f"Continue its list: '>= {release}.a, < {release}'")
    return wrong


def downloads():
    """{(file, name): (repository, version, [(line, URL)])}"""
    out = {}
    for path, line in ((p, line) for p in DOWNLOADS for line in read(p).splitlines()):
        if line and not line.startswith("#"):
            name, _, _, url = line.split(" ")
            repo, tag = re.fullmatch(r"https://github\.com/([\w-]+/[\w-]+)/releases/download/v([\d.]+)/\S+", url).groups()
            known = out.setdefault((path, name), (repo, tag, []))
            if known[:2] != (repo, tag):
                raise SystemExit(f"pins.py: {path} has more than one version of {name}")
            known[2].append((line, url))
    return out


def held():
    """{pin: (version that was looked at, reason)}"""
    out = {}
    for line in read(HELD).splitlines():
        if line and not line.startswith("#"):
            name, seen, reason = line.split(None, 2)
            out[name] = (seen, reason)
    return out


# ---- upstream -----------------------------------------------------------------------------------------


def get(url, headers=None):
    if not url.startswith("https://"):
        raise ValueError(url)
    request = urllib.request.Request(url, headers={"User-Agent": "pins.py", **(headers or {})})  # noqa: S310  # https, see above
    return urllib.request.urlopen(request, timeout=30)  # noqa: S310


def get_json(url, headers=None):
    with get(url, headers) as answer:
        return json.load(answer)


def github(path):
    token = os.environ.get("GITHUB_TOKEN")
    return get_json(f"https://api.github.com/repos/{path}", {"Authorization": f"Bearer {token}"} if token else None)


def release(repo):
    """The tag of the highest version that has been out for a week."""
    limit = (datetime.datetime.now(datetime.timezone.utc) - COOLDOWN).strftime("%Y-%m-%dT%H:%M:%SZ")
    return newest(r["tag_name"] for r in github(f"{repo}/releases?per_page=50")
                  if not r["prerelease"] and not r["draft"] and r["published_at"] < limit)


def registry_get(registry, name, path, accept="application/json"):
    where = "https://ghcr.io/token?" if registry else "https://auth.docker.io/token?service=registry.docker.io&"
    token = get_json(f"{where}scope=repository:{name}:pull")["token"]
    host = registry or "registry-1.docker.io"
    return get(f"https://{host}/v2/{name}/{path}", {"Authorization": f"Bearer {token}", "Accept": accept})


def rebuilt(path):
    """A remark if the tag of an image has moved away from the pinned digest."""
    registry, name, tag, digest = image(path)
    with registry_get(registry, name, f"manifests/{tag}", INDEX) as answer:
        now = answer.headers["Docker-Content-Digest"]
    return "" if now == digest else "the tag has a newer build"


def app_base_tags():
    registry, name, _, _ = image(APP)
    with registry_get(registry, name, "tags/list?n=1000") as answer:
        tags = json.load(answer)["tags"]
        if answer.headers.get("Link"):
            raise ValueError(f"{name} has more tags than one page")
    return [m.groups() for m in (re.fullmatch(r"(\d+\.\d+)-alpine(\d+\.\d+)", t) for t in tags) if m]


def last_change(repo, paths, ref):
    """(date, commit) of the last commit up to ref that touched one of the paths. Moving a file away is a change too."""
    found = [github(f"{repo}/commits?sha={ref}&path={p}&per_page=1") for p in paths]
    return max(((c[0]["commit"]["committer"]["date"][:10], c[0]["sha"][:9]) for c in found if c), default=("", ""))


def source_state(repo, paths, have):
    """What to compare for a source without releases: the pinned commit, or the newest one that changes our parts."""
    now = last_change(repo, paths, "HEAD")
    if now == last_change(repo, paths, have):
        return have[:9], ""
    return now[1], f"last change to the parts used here: {now[0]}"


# ---- the comparison -----------------------------------------------------------------------------------

DEPENDABOT, HAND = "Dependabot", "by hand"


def rows():
    """(pin, where, raised by, pinned, function that gives (newest, remark))"""
    idf, ubuntu = image(IDF)[2], image(ANALYSIS)[2]
    python, alpine = app_base()
    driver = find(r"^REV=([0-9a-f]{40})$", "scripts/fetch-deps.sh")
    phy = find(r"Commit: `([0-9a-f]{40})`", "third_party/esp32s3-zigbee-sdr/README.md")
    out = [
        ("esp-idf", IDF, DEPENDABOT, idf, lambda: (release("espressif/esp-idf"), rebuilt(IDF))),
        ("app-python", APP, HAND, python,
         lambda: (newest(p for p, a in app_base_tags() if a == alpine), rebuilt(APP))),
        ("app-alpine", APP, HAND, alpine, lambda: (newest(a for p, a in app_base_tags() if p == python), "")),
        ("ubuntu", f"runners in .github/workflows, {ANALYSIS}", HAND, ubuntu, lambda: (newest(
            f"{m.group(1)}.04" for m in (re.match(r"ubuntu(\d\d)/", r["tag_name"])
                                         for r in github("actions/runner-images/releases?per_page=100")) if m),
            rebuilt(ANALYSIS))),
        ("host-python", HOST_TESTS, HAND, find(r"python-version: '([\d.]+)'$", HOST_TESTS), lambda: (newest(
            ".".join(r["version"].split(".")[:2]) for r in get_json(
                "https://raw.githubusercontent.com/actions/python-versions/main/versions-manifest.json") if r["stable"]), "")),
        ("node", f"{HOST_TESTS}, lint.yml, host/z2m/package.json", HAND, find(r"node-version: (\d+)", HOST_TESTS),
         lambda: (newest(r["version"].split(".")[0] for r in get_json("https://nodejs.org/dist/index.json") if r["lts"]).lstrip("v"),
                  "")),
        ("radio-driver", "scripts/fetch-deps.sh", HAND, driver[:9],
         lambda: source_state("jonathanmuller/NoModem", DRIVER_PATHS, driver)),
        ("phy-reference", "third_party/esp32s3-zigbee-sdr", HAND, phy[:9],
         lambda: source_state("daniloc/esp32s3-zigbee-sdr", PHY_PATHS, phy)),
    ]
    for (path, name), (repo, have, _) in downloads().items():
        out.append((name, path, HAND, have, lambda repo=repo: (release(repo).lstrip("v"), "")))
    return out


def judge(have, now, by, hold):
    """(what the table says, does it need somebody)"""
    a, b = version(have), version(now)
    if have == now or (a and b and a >= b):
        return "current", False
    if by == DEPENDABOT:
        return "Dependabot proposes it", False
    if hold:
        if now == hold[0] or (version(now) and version(hold[0]) and version(now) <= version(hold[0])):
            return f"held: {hold[1]}", False
        return f"**behind**, and newer than {hold[0]}, up to which it was held", True
    return "**behind**", True


def compare(strict):
    holds, behind, silent = held(), [], []
    print("| Pin | Where | Raised | Pinned | Newest | State |\n|---|---|---|---|---|---|")
    for name, where, by, have, ask in rows():
        try:
            now, remark = ask()
        except (OSError, ValueError, KeyError) as e:  # URLError and JSONDecodeError are among them
            silent.append(name)
            now, remark, state = "?", "", f"**no answer**: {type(e).__name__}: {e}"
        else:
            state, needed = judge(have, now, by, holds.get(name))
            if needed:
                behind.append(name)
        print(f"| {name} | {where} | {by} | {have} | {now} | {state}{'; ' + remark if remark else ''} |")
    print()
    print(f"Behind and raised by hand: {', '.join(behind) or 'none'}. Actions, pip and npm packages are Dependabot's and not listed.")
    if silent:
        print(f"No answer for: {', '.join(silent)}.")
        return 2
    return 1 if behind and strict else 0


def raise_downloads():
    for (path, name), (repo, have, lines) in downloads().items():
        text = read(path)
        now = release(repo).lstrip("v")
        if version(now) <= version(have):
            print(f"{name} {have}: current")
            continue
        digests = {a["name"]: a.get("digest") or "" for a in github(f"{repo}/releases/tags/v{now}")["assets"]}
        for line, url in lines:
            new_url = url.replace(have, now)
            digest = digests.get(new_url.rsplit("/", 1)[1], "")
            if not re.fullmatch(r"sha256:[0-9a-f]{64}", digest):
                raise SystemExit(f"pins.py: GitHub states no SHA-256 for {new_url}: nothing written")
            tool, system, _, _ = line.split(" ")
            text = text.replace(line, f"{tool} {system} {digest.removeprefix('sha256:')} {new_url}")
        (ROOT / path).write_text(text)
        print(f"{name} {have} -> {now}")
    return 0


# ---- offline ------------------------------------------------------------------------------------------


def consistent():
    wrong = []

    def same(what, *values):
        if len({v for _, v in values}) != 1:
            wrong.append(f"{what}: " + ", ".join(f"{v} in {where}" for where, v in values))

    files = subprocess.run(["git", "ls-files"], cwd=ROOT, check=True, capture_output=True, text=True).stdout.splitlines()
    workflows = {f: read(f) for f in files if re.fullmatch(r"\.github/workflows/[^/]+\.ya?ml", f)}

    same("ESP-IDF (after a new one has run on a board: docs/DEVELOPMENT.md, \"Updates of what the project pins\")",
         (IDF, image(IDF)[2]), ("scripts/env.sh", find(r"esp-idf-(v[\d.]+)\}", "scripts/env.sh")))
    same("Python of the update app (requirements.txt has to be made again with the new one)",
         (APP, app_base()[0]), (HOST_TESTS, app_python()), (DEPENDABOT_YML, not_above("home-assistant/base-python")),
         *((f, v) for f, text in workflows.items()
           for v in re.findall(r"python-version: '([\d.]+)' # the Python of host/gateway_firmware/Dockerfile", text)))
    same("Ubuntu", (ANALYSIS, image(ANALYSIS)[2]), (DEPENDABOT_YML, not_above("ubuntu")),
         *((f, v) for f, text in workflows.items() for v in re.findall(r"\bubuntu-(\d\d\.\d\d)\b", text)))
    same("Node", ("host/z2m/package.json", find(r'"node": "\^(\d+)"', "host/z2m/package.json")),
         *((f, v) for f, text in workflows.items() for v in re.findall(r"node-version: '?(\d+)", text)))
    wrong.extend(home_assistant_faults(read(HOME_ASSISTANT), read(DEPENDABOT_YML)))
    downloads()
    for name in held().keys() - {r[0] for r in rows()}:
        wrong.append(f"{HELD}: there is no pin {name}")

    for f, text in workflows.items():
        for ref in re.findall(r"^\s*(?:image|container):[ \t]+([^\s$#]\S*)", text, re.M):
            wrong.append(f"{f} names the image {ref}: Dependabot does not see it there. Use a Dockerfile in scripts/ci/images")
    covered = set(re.findall(r"^\s+(?:directory:|-) (/\S*)$", read(DEPENDABOT_YML), re.M))
    for f in files:
        folder, _, name = f.rpartition("/")
        if re.fullmatch(r"(Dockerfile|Containerfile).*|requirements.*\.txt|package\.json", name) and f"/{folder}" not in covered:
            wrong.append(f"{f}: .github/dependabot.yml has no entry for /{folder}")

    for line in wrong:
        print(f"pins: {line}", file=sys.stderr)
    print(f"pins: {'consistent' if not wrong else f'{len(wrong)} disagreement(s)'}")
    return 1 if wrong else 0


def self_test():
    hold = ("26", "a reason")

    def faults(core, supervisor="2026.12.4", months=("2026.12", "2027.1", "2027.2", "2027.3"), change=("", "")):
        entry = (f"  - package-ecosystem: docker\n    directory: /{HOME_ASSISTANT.rpartition('/')[0]}\n    ignore:\n      # why\n"
                 "      - dependency-name: home-assistant/*\n        versions:\n"
                 + "".join(f"          - '>= {m}.0.a, < {m}.0'\n" for m in months))
        return len(home_assistant_faults(
            f"FROM ghcr.io/x/amd64-hassio-supervisor:{supervisor}@sha256:0\nFROM ghcr.io/x/qemux86-64-homeassistant:{core}@sha256:0\n",
            entry.replace(*change)))
    cases = [
        (version("v6.1.1") > version("v6.1"), True),
        (version("v6.2-beta1"), None),
        (newest(["v5.5.7", "v6.1.1", "v6.2-beta1", "v6.0.3"]), "v6.1.1"),
        (newest(["3.9", "3.14"]), "3.14"),
        (judge("24", "24", HAND, None), ("current", False)),
        (judge("v6.1.1", "v6.0.3", HAND, None), ("current", False)),
        (judge("1.0", "1.1", DEPENDABOT, None)[1], False),
        (judge("24", "26", HAND, None)[1], True),
        (judge("24", "26", HAND, hold), ("held: a reason", False)),
        (judge("24", "28", HAND, hold)[1], True),
        (judge("894ad5ba5", "aaaaaaaaa", HAND, ("aaaaaaaaa", "r"))[1], False),
        (judge("894ad5ba5", "bbbbbbbbb", HAND, ("aaaaaaaaa", "r"))[1], True),
        (faults("2026.12.4"), 0),
        (faults("2026.12.10", "2027.01.0"), 0),
        (faults("2026.12.0.dev202611280216"), 1),
        (faults("2026.12.0b3"), 1),
        (faults("2026.12.4", "2026.12.5.dev2808"), 1),
        (faults("latest"), 1),
        (faults("2027.1.0"), 1),  # the list ends one month too early
        (faults("2026.12.4", months=()), 3),
        # The list is there, but Dependabot would not go by it
        (faults("2026.12.4", change=("- '>= 2027.2", "# - '>= 2027.2")), 1),
        (faults("2026.12.4", change=("          - '>=", "#          - '>=")), 3),
        (faults("2026.12.4", change=("home-assistant/*", "nothing/*")), 3),
        (faults("2026.12.4", change=("    ignore:", "    allow:")), 3),
        (faults("2026.12.4", change=("    ignore:", "  - package-ecosystem: npm\n    ignore:")), 3),
        (faults("2026.12.4", change=("images/home-assistant", "images/analysis")), 3),
    ]
    wrong = [f"case {i}: {got!r}, expected {want!r}" for i, (got, want) in enumerate(cases) if got != want]
    for line in wrong:
        print(f"pins.py self-test: {line}", file=sys.stderr)
    print(f"pins.py self-test: {len(cases)} cases, {len(wrong)} wrong")
    return 1 if wrong else 0


def main(argv):
    modes = {(): lambda: compare(True), ("--report",): lambda: compare(False), ("--raise-downloads",): raise_downloads,
             ("--consistent",): consistent, ("--self-test",): self_test}
    if tuple(argv) not in modes:
        print(__doc__, file=sys.stderr)
        return 2
    return modes[tuple(argv)]()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
