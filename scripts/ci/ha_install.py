#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Install the update app in a real Home Assistant, as a user does, and look for its entities there.

    scripts/ci/ha_install.py run    start Home Assistant, install the app, check the entities
    scripts/ci/ha_install.py logs   afterwards, also after a failure: the logs of all containers, without secrets
    scripts/ci/ha_install.py --self-test   the choice of the serial port, on any machine; part of the lint

"run" and "logs" are only for a runner of GitHub, which is thrown away afterwards; they refuse to run anywhere else. The
Supervisor manages the machine it runs on: it takes over Docker, adds firewall rules and uses port 80.

Real: the Supervisor and Home Assistant Core (scripts/ci/images/home-assistant/Dockerfile), the official Mosquitto app,
and of ours the repository, config.yaml, the image that the Supervisor builds, the start, the options, the login at the
broker, MQTT discovery and the entities, read from Core.
Stood in: the repository is the commit under test, served by git on the runner instead of by GitHub. The board is a
serial port of the runner that opens but has nothing behind it (serial_port()), because the app does not start without
the option "device".
Home Assistant has its first user already, made with Core's own command, instead of going through its welcome pages.
Not there: a Zigbee app and a board. So no version is read, no Zigbee app is stopped and nothing is flashed.
The button for a new board is pressed all the same: the release then comes from GitHub, the app asks the Supervisor
whether the Zigbee app is installed, and it has to end with the message that the board could not be switched to update
mode, which comes after all that.

Every wait asks again until a limit. Logs: build/ci-report/home-assistant. Standard library only.
"""
import contextlib
import io
import json
import os
import pathlib
import re
import secrets
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
REPORT = ROOT / "build/ci-report/home-assistant"
IMAGES = ROOT / "scripts/ci/images/home-assistant/Dockerfile"
MACHINE = "qemux86-64"  # what Home Assistant calls an ordinary 64-bit PC
SUPERVISOR = "hassio_supervisor"
CORE = "homeassistant"  # its container
MOSQUITTO = "core_mosquitto"
USER = "ci"

# What Core has to show, by the ids it makes of our names.
UPDATE = "update.zigbee_gateway_firmware"
STATUS = "sensor.zigbee_gateway_update_status"
ENTITIES = {UPDATE, STATUS, "button.zigbee_gateway_check_for_new_firmware",
            "button.zigbee_gateway_read_version_from_board"}
# Disabled by default: Core registers them, but they have no state.
DISABLED = {"button.zigbee_gateway_test_connection_to_the_board", "button.zigbee_gateway_rehearse_update",
            "button.zigbee_gateway_return_to_previous_firmware"}
# Only while the option "new_board" names a board.
NEW_BOARD = "button.zigbee_gateway_install_on_a_new_board"
CHOSEN = "waveshare-esp32-s3-lcd-1.28"


class Failure(Exception):
    """What went wrong, for the last line of the log."""


# ---- tools ---------------------------------------------------------------------------------------------

STARTED = time.monotonic()
STEPS = []  # (seconds since the start, what was reached)


def done(text):
    STEPS.append((round(time.monotonic() - STARTED), text))
    print(f"[{STEPS[-1][0]:4d} s] {text}", flush=True)


def command(*args, timeout=60):
    """Standard output of a command that has to succeed."""
    try:
        ran = subprocess.run(args, capture_output=True, text=True, errors="replace", timeout=timeout, check=False)
    except subprocess.TimeoutExpired:
        raise Failure(f"{' '.join(args[:3])}: not finished after {timeout} s") from None
    if ran.returncode:
        raise Failure(f"{' '.join(args[:3])}: {ran.stderr.strip()[-1500:]}")
    return ran.stdout.strip()


def output(*args):
    """What a command prints, errors included, whether it succeeds or not."""
    ran = subprocess.run(args, capture_output=True, text=True, errors="replace", check=False)
    return ran.stdout + ran.stderr


def wait(what, limit, ask, every=2):
    """Ask until the answer is not empty. An error is an answer that may still change."""
    end = time.monotonic() + limit
    while True:
        try:
            answer = ask()
            last = "nothing yet"
        except (Failure, OSError, ValueError, KeyError) as e:
            answer, last = None, str(e)
        if answer:
            return answer
        if time.monotonic() > end:
            raise Failure(f"{what}: not within {limit} s. Last answer: {last}")
        time.sleep(every)


def request(method, url, body=None, token=None, form=False, timeout=30):
    """The JSON of an answer. Failure with its text if the status is not a good one."""
    headers = {"Authorization": f"Bearer {token}"} if token else {}
    data = None
    if body is not None:
        data = (urllib.parse.urlencode(body) if form else json.dumps(body)).encode()
        headers["Content-Type"] = "application/x-www-form-urlencoded" if form else "application/json"
    asked = urllib.request.Request(url, data, headers, method=method)  # noqa: S310  http:// on this machine
    try:
        with urllib.request.urlopen(asked, timeout=timeout) as answer:  # noqa: S310
            return json.load(answer)
    except urllib.error.HTTPError as e:
        with e:
            text = e.read().decode(errors="replace")
        raise Failure(f"{method} {urllib.parse.urlsplit(url).path}: {e.code} {text[-3000:]}") from None


# ---- the Supervisor ------------------------------------------------------------------------------------


def pinned():
    """[(name, tag, digest)] of the Supervisor and of Core."""
    found = re.findall(r"^FROM (\S+):([\w.-]+)@(sha256:[0-9a-f]{64})$", IMAGES.read_text(), re.M)
    if [name.rpartition("/")[2] for name, _, _ in found] != ["amd64-hassio-supervisor", f"{MACHINE}-homeassistant"]:
        raise Failure(f"{IMAGES.name} does not name the Supervisor and Core, in this order")
    return found


def pull(images):
    """The Supervisor looks for Core by its tag, and a pull by digest sets none."""
    def start(image):
        return subprocess.Popen(["docker", "pull", "--quiet", image], stdout=subprocess.DEVNULL)

    names = [f"{name}:{tag}@{digest}" for name, tag, digest in images]
    for image, first in [(image, start(image)) for image in names]:  # side by side
        if first.wait(timeout=300) and all(start(image).wait(timeout=300) for _ in range(2)):
            raise Failure(f"docker pull {image} failed three times")
    for name, tag, digest in images:
        command("docker", "tag", f"{name}@{digest}", f"{name}:{tag}")


def start_supervisor(image, core_image, core_version, password):
    """As Home Assistant's own pipeline does (home-assistant/supervisor, builder.yml), but not as a development system.
    Some settings are there before the first start, or the pins would mean nothing."""
    data = pathlib.Path(os.environ["RUNNER_TEMP"]) / "supervisor"
    (data / "homeassistant/.storage").mkdir(parents=True)
    settings = {
        "homeassistant.json": {"version": core_version},  # this Core, not the newest one
        "updater.json": {"channel": "stable", "auto_update": False},  # a pinned Supervisor must not replace itself,
        "jobs.json": {"ignore_conditions": ["supervisor_updated"]},  # nor refuse to install apps because it is not new
        # As long as it shows its welcome pages, Core makes the Supervisor update itself, whatever the settings above say
        "homeassistant/.storage/onboarding": {"version": 4, "key": "onboarding", "data": {
            "done": ["user", "core_config", "analytics", "integration"]}},
    }
    for name, content in settings.items():
        (data / name).write_text(json.dumps(content))
    command("docker", "run", "--rm", "-v", f"{data}/homeassistant:/config", "--entrypoint", "python3", core_image,
            "-m", "homeassistant", "--script", "auth", "--config", "/config", "add", USER, password, timeout=120)
    command("docker", "run", "--detach", "--name", SUPERVISOR, "--privileged",
            "--security-opt", "seccomp=unconfined", "--security-opt", "apparmor=unconfined",
            "-v", "/run/docker.sock:/run/docker.sock:rw", "-v", "/run/dbus:/run/dbus:ro",
            "-v", "/run/udev:/run/udev:ro", "-v", "/run/supervisor:/run/os:rw",
            "-v", f"{data}:/data:rw,slave", "-v", "/etc/machine-id:/etc/machine-id:ro",
            "-e", f"SUPERVISOR_SHARE={data}", "-e", f"SUPERVISOR_NAME={SUPERVISOR}",
            "-e", f"SUPERVISOR_MACHINE={MACHINE}", image)


class Supervisor:
    """Its API, with the rights of the command line "ha"."""

    def __init__(self):
        address = wait("the Supervisor's address", 120, lambda: command(
            "docker", "inspect", "--format", "{{with .NetworkSettings.Networks.hassio}}{{.IPAddress}}{{end}}", SUPERVISOR))
        self.url, self.token = f"http://{address}", None
        wait("the Supervisor's API", 180, lambda: self.get("/supervisor/ping") is not None)
        self.token = wait("the token of the command line", 120, lambda: command(
            "docker", "exec", "hassio_cli", "printenv", "SUPERVISOR_TOKEN"))
        print(f"::add-mask::{self.token}", flush=True)

    def _ask(self, method, path, body=None, timeout=30):
        answer = request(method, self.url + path, body, self.token, timeout=timeout)
        if answer.get("result") != "ok":
            raise Failure(f"{method} {path}: {answer.get('message')}")
        return answer.get("data") or {}

    def get(self, path):
        return self._ask("GET", path)

    def post(self, path, body=None, timeout=60):
        return self._ask("POST", path, body or {}, timeout)


def store_warnings():
    """What the Supervisor has against an app or a repository. It leaves out what it cannot read and only logs why."""
    return "\n".join(line for line in clean(output("docker", "logs", SUPERVISOR)).splitlines()
                     if re.search(r"(WARNING|ERROR|CRITICAL) .*\[supervisor\.store", line))[-3000:]


# ---- apps ----------------------------------------------------------------------------------------------


def serve_repository():
    """The commit under test as a repository of its own with the branch main, read-only at git://. Returns its URL."""
    base = pathlib.Path(os.environ["RUNNER_TEMP"]) / "git"
    bare = base / "esphazigbeegw"
    command("git", "init", "--quiet", "--bare", "--initial-branch=main", str(bare))
    command("git", "-C", str(bare), "fetch", "--quiet", "--depth=1", f"file://{ROOT}", "HEAD:refs/heads/main")
    gateway = command("docker", "network", "inspect", "hassio", "--format",
                      '{{range .IPAM.Config}}{{.Gateway}}{{"\\n"}}{{end}}').split()[0]
    daemon = subprocess.Popen(["git", "daemon", "--export-all", f"--base-path={base}", f"--listen={gateway}"],
                              stdout=subprocess.DEVNULL)
    url = f"git://{gateway}/esphazigbeegw"
    wait("the git server", 30, lambda: command("git", "ls-remote", url, "refs/heads/main"), every=1)
    return url, daemon


def start_app(supervisor, slug):
    """The answer comes once the app is started; if it has a health check, once that has decided, or after 120 s."""
    supervisor.post(f"/addons/{slug}/start", timeout=200)
    wait(f"{slug} started", 30, lambda: supervisor.get(f"/addons/{slug}/info")["state"] == "started")


def start_ours(supervisor, slug):
    """Returns the instance() that is healthy. To the Supervisor an app whose health check fails is "started" too."""
    start_app(supervisor, slug)

    def healthy():
        health = command("docker", "inspect", "--format", "{{.State.Health.Status}}", f"app_{slug}")
        if health != "healthy":
            raise Failure(f"its health check says {health}")
        return instance(f"app_{slug}")
    return wait(f"{slug} healthy", 30, healthy)


def check_app(slug, started):
    """The app is still the one that was started, and nothing went wrong in it. A missing Zigbee app is a WARNING."""
    name = f"app_{slug}"
    text = read_log(name)
    wrong = [line for line in text.splitlines()
             if re.search(r"^Traceback|^Exception in thread| (ERROR|CRITICAL) ", line)]
    if wrong:
        raise Failure("the app logs errors:\n" + "\n".join(wrong)[-3000:])
    # The Supervisor's Watchdog makes a new container; s6 starts the process again in the same one
    starts = len(re.findall(r" INFO Zigbee Gateway Firmware \d", text))
    same = instance(name) == started
    if starts != 1 or not same:
        raise Failure(f"the app did not keep running: its log shows {starts} start(s), and the container "
                      + ("is the same" if same else "was restarted or replaced"))


def install_broker(supervisor):
    def install():  # from the official repository and registry, neither of which is ours to test
        if supervisor.get(f"/store/addons/{MOSQUITTO}")["installed"]:
            return True
        supervisor.post(f"/store/addons/{MOSQUITTO}/install", timeout=240)
        return True
    wait("the installation of the broker", 240, install, every=10)
    start_app(supervisor, MOSQUITTO)
    wait("the broker as Home Assistant's MQTT service", 90, lambda: any(
        s["slug"] == "mqtt" and s["available"] for s in supervisor.get("/services")["services"]))
    return supervisor.get(f"/addons/{MOSQUITTO}/info")["version"]


# Opens each port and reads and sets its line parameters, the first things that the app does with it as well. Written out
# here instead of taken from the app: a fault in the app must fail the job, not make it choose another port.
TRY_PORTS = """
import json, os, sys, termios
answers = {}
for path in sys.argv[1:]:
    fd, step = None, "open"
    try:
        fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        step = "tcgetattr"
        attributes = termios.tcgetattr(fd)
        step = "tcsetattr"
        termios.tcsetattr(fd, termios.TCSANOW, attributes)
        answers[path] = None
    except (OSError, termios.error) as e:
        answers[path] = f"{step}: {os.strerror(e.args[0])}"
    finally:
        if fd is not None:
            os.close(fd)
print(json.dumps(answers))
"""
CONSOLE = "/dev/ttyS0"


def try_ports(paths, python):
    """{path: None if the port can be used, or what failed}. python: the command that starts Python."""
    return json.loads(command(*python, "-c", TRY_PORTS, *paths))


def choose_port(offered, attempt):
    """The first ttyS that works, by number, and ttyS0 last: it may be the console of the machine. attempt(paths) is
    try_ports(). A Linux kernel offers ttyS1 to ttyS3 and more whether or not there is hardware behind them; without it they
    can be opened, but every use is an I/O error. Some runners of GitHub have no other real one than ttyS0."""
    candidates = sorted((p for p in offered if re.fullmatch(r"/dev/ttyS\d+", p)),
                        key=lambda p: (p == CONSOLE, int(p.removeprefix("/dev/ttyS"))))
    print(f"serial ports: {', '.join(sorted(offered)) or 'none'}", flush=True)
    try:
        answers = attempt(candidates) if candidates else {}
    except Failure as e:
        raise Failure(f"the serial ports listed above could not be tried: {e}") from None
    for path in candidates:
        print(f"    {path}: {answers[path] or 'works'}")
    for path in candidates:
        if answers[path] is None:
            why = ("the only one that works; it is the console of the runner" if path == CONSOLE
                   else "the first one that works, the console aside")
            print(f"serial port chosen: {path}, {why}", flush=True)
            return path
    # Not a reason to leave out the new board: then nobody would notice that it is not tested any more
    raise Failure(f"none of the {len(offered)} serial port(s) that the Supervisor offers can stand in for the board. That is "
                  "the runner's fault, not the app's: see the list above")


def serial_port(supervisor):
    """A port for the option "device". It has to be one that the Supervisor offers, which hides virtual terminals, so one of
    the runner's own has to do. They are tried in a container that has the devices and no other rights, like the app's; the
    image is Core's, because it has Python."""
    offered = [d["dev_path"] for d in supervisor.get("/hardware/info")["devices"] if d["subsystem"] == "tty"]
    image = command("docker", "inspect", "--format", "{{.Image}}", CORE)

    def attempt(paths):
        return try_ports(paths, ["docker", "run", "--rm", "--network", "none", *(f"--device={p}" for p in paths),
                                 "--entrypoint", "python3", image])
    path = choose_port(offered, attempt)
    if path == CONSOLE:  # a login program waits there, which would read and write between the app's own data
        command("sudo", "systemctl", "stop", f"serial-getty@{path.removeprefix('/dev/')}.service")
        print(f"the login program on {path} was stopped", flush=True)
    return path


def install_our_app(supervisor, url):
    """Repository, installation, options: the steps of "Installing the app" in the app's DOCS.md."""
    expected = re.search(r'^version: "([^"]+)"', (ROOT / "host/gateway_firmware/config.yaml").read_text(), re.M)[1]
    supervisor.post("/store/repositories", {"repository": url}, timeout=120)
    apps = [a for a in supervisor.get("/store")["addons"] if a["slug"].endswith("_gateway_firmware")]
    if len(apps) != 1:
        raise Failure(f"the repository offers {len(apps)} app(s) called gateway_firmware, not 1. The Supervisor says:\n"
                      + store_warnings())
    slug = apps[0]["slug"]
    done(f"the Supervisor has accepted the repository and offers {slug} {apps[0]['version_latest']}")

    supervisor.post(f"/store/addons/{slug}/install", timeout=420)  # builds the image
    info = supervisor.get(f"/addons/{slug}/info")
    if info["version"] != expected:
        raise Failure(f"version {info['version']} is installed, not {expected}")
    done(f"the Supervisor has built and installed the app {expected}")

    options = {**info["options"], "device": serial_port(supervisor)}
    supervisor.post(f"/addons/{slug}/options", {"options": options, "watchdog": True})
    return slug


# ---- Home Assistant Core -------------------------------------------------------------------------------


class Core:
    """Used like a browser: everything goes through the login of a user."""

    def __init__(self, port, password):
        self.url = f"http://127.0.0.1:{port}"
        client = self.url + "/"

        def log_in():
            flow = request("POST", self.url + "/auth/login_flow", {
                "client_id": client, "handler": ["homeassistant", None], "redirect_uri": client})
            end = request("POST", f"{self.url}/auth/login_flow/{flow['flow_id']}", {
                "client_id": client, "username": USER, "password": password})
            if end["type"] != "create_entry":
                raise Failure(f"login refused: {end.get('errors')}")
            return end["result"]
        code = wait("the login at Core", 120, log_in)
        self._token = request("POST", self.url + "/auth/token", {
            "grant_type": "authorization_code", "code": code, "client_id": client}, form=True)["access_token"]
        print(f"::add-mask::{self._token}", flush=True)

    def get(self, path):
        return request("GET", self.url + path, token=self._token)

    def post(self, path, body):
        return request("POST", self.url + path, body, self._token, timeout=60)

    def add_mqtt(self):
        """Settings, Add integration, MQTT, "use the broker app". Core gets the login from the Supervisor and tries it."""
        def attempt():
            flow = self.post("/api/config/config_entries/flow", {"handler": "mqtt"})
            end = self.post(f"/api/config/config_entries/flow/{flow['flow_id']}", {"next_step_id": "addon"})
            if end["type"] != "create_entry":
                raise Failure(f"the MQTT integration was not set up: {end['type']} {end.get('reason', '')}")
            return True
        wait("the MQTT integration", 120, attempt, every=5)
        wait("the MQTT integration loaded", 60, lambda: [
            e["state"] for e in self.get("/api/config/config_entries/entry?domain=mqtt")] == ["loaded"])

    def ours(self):
        """{entity id: state} of everything that belongs to the gateway."""
        return {s["entity_id"]: s for s in self.get("/api/states") if ".zigbee_gateway_" in s["entity_id"]}

    def registered(self):
        """The ids of everything that belongs to the gateway, disabled or not. A template, because Core offers its entity
        registry over a WebSocket only."""
        entry = f"config_entry_attr(config_entry_id('{UPDATE}'), 'title')"
        found = self.post("/api/template", {"template": f"{{{{ integration_entities({entry}) | list | to_json }}}}"})
        return {e for e in found if ".zigbee_gateway_" in e}


def available(core, more=frozenset()):
    """The entities, once all are there and Core has a state for them. Failure says what is wrong meanwhile. more: than
    those that are always there."""
    found = core.ours()
    if set(found) != ENTITIES | more:
        raise Failure(f"Core has the entities {sorted(found)}, not {sorted(ENTITIES | more)}")
    update, status = found[UPDATE], found[STATUS]
    # "on" if GitHub offers a release, "off" if not or if GitHub did not answer: both are right
    if update["state"] not in ("on", "off") or status["state"] in ("unknown", "unavailable"):
        raise Failure(f"{UPDATE} is {update['state']}, {STATUS} is {status['state']}")
    gone = [e for e, s in found.items() if s["state"] == "unavailable"]
    if gone:
        raise Failure(f"unavailable: {gone}")
    want = {"installed_version": "not read yet", "title": "ESP32-S3 Zigbee gateway", "device_class": "firmware",
            "in_progress": False}
    have = {name: update["attributes"].get(name) for name in want}
    if have != want:
        raise Failure(f"{UPDATE} has {have}, not {want}")
    if not str(update["attributes"].get("release_url")).startswith("https://github.com/"):
        raise Failure(f"{UPDATE} has no link to its release: {update['attributes'].get('release_url')}")
    return found


def all_registered(core):
    found = core.registered()
    if found != ENTITIES | DISABLED:
        raise Failure(f"Core has registered {sorted(found)}, not {sorted(ENTITIES | DISABLED)}")
    return found


def restart_with(supervisor, core, slug, new_board):
    """Save the option and restart the app, as its DOCS.md says. Returns the instance()."""
    options = supervisor.get(f"/addons/{slug}/info")["options"]
    supervisor.post(f"/addons/{slug}/options", {"options": {**options, "new_board": new_board}})
    supervisor.post(f"/addons/{slug}/stop", timeout=200)
    started = start_ours(supervisor, slug)
    more = {NEW_BOARD} if new_board != "none" else set()
    with_complaints(f"the entities with new_board {new_board}", 90, lambda: available(core, more))
    return started


def press_new_board(core):
    """The serial port of the runner opens and nothing answers, so the job has to end there, after the Supervisor was asked and the
    release was downloaded and checked. Only the message about the update mode shows that: the others about the port can come
    before the download, so they do not count. "The connection to the board broke" is a failure too: the
    port opened and took its settings in serial_port(), so look at the app first. The app does more with the port, in a container
    of its own, so the port is not ruled out. GitHub may not have answered: that is no fault of the app. Returns the status."""
    core.post("/api/services/button/press", {"entity_id": NEW_BOARD})

    def ended():
        status = core.ours()[STATUS]["state"]
        if not status.startswith("Not installed: "):
            raise Failure(f"{STATUS} says: {status}")
        return status
    status = wait("the end of the job on a new board", 420, ended, every=5)
    if not any(words in status for words in ("could not be switched to update mode", "GitHub could not be reached")):
        raise Failure(f"the job on a new board ended with: {status}")
    return status


def complaints():
    """What Core says about our MQTT messages: the lines with a topic or an id of ours. It drops a message that it does
    not like, also that of a disabled entity."""
    return [line for line in read_log(CORE).splitlines()
            if "esphazigbeegw" in line and re.search(r"\b(WARNING|ERROR|CRITICAL)\b", line)]


def with_complaints(what, limit, ask):
    """wait(), and if that fails, also why Core may have dropped a message."""
    try:
        return wait(what, limit, ask)
    except Failure as e:
        try:
            reasons = complaints()
        except Failure as unread:
            reasons = [str(unread)]
        raise Failure("\n".join([str(e), *reasons])[:4000]) from None


# ---- logs ----------------------------------------------------------------------------------------------


def containers():
    return command("docker", "ps", "--all", "--format", "{{.Names}}").split()


def clean(text):
    """Without colours, tokens and passwords. These are worth nothing after the run, and are taken out all the same."""
    for name in containers():
        for secret in re.findall(r"^(?:SUPERVISOR|HASSIO)_TOKEN=(\S+)$", output(
                "docker", "inspect", "--format", "{{range .Config.Env}}{{println .}}{{end}}", name), re.M):
            text = text.replace(secret, "(removed)")
    text = re.sub(r"\x1b\[[0-9;]*m", "", text)
    return re.sub(r"""(?i)((?:password|token)["']?\s*[:=]\s*["']?)[^\s"',}]+""", r"\1(removed)", text)


def instance(name):
    """Another one after every restart, also if the container is a new one of the same name."""
    return command("docker", "inspect", "--format", "{{.Id}} {{.State.StartedAt}}", name)


def read_log(name):
    """For a check. A log that cannot be read, or has nothing in it, must not count as one without errors."""
    ran = subprocess.run(["docker", "logs", name], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         errors="replace", timeout=60, check=False)
    if ran.returncode or not ran.stdout.strip():
        raise Failure(f"the log of {name} is empty or cannot be read: {ran.stdout.strip()[-500:]}")
    return clean(ran.stdout)


def save_log(container, file):
    """Returns the text."""
    text = clean(output("docker", "logs", "--timestamps", container))
    (REPORT / file).write_text(text)
    return text


# ---- the two commands ----------------------------------------------------------------------------------


def run():
    REPORT.mkdir(parents=True, exist_ok=True)
    images = pinned()
    (supervisor_name, supervisor_version, _), (core_name, core_version, _) = images
    pull(images)
    done("images are there")
    # Never printed. Hexadecimal, because it is an argument of a command, and token_urlsafe() may begin with a "-"
    password = secrets.token_hex(16)
    start_supervisor(f"{supervisor_name}:{supervisor_version}", f"{core_name}:{core_version}", core_version, password)
    supervisor = Supervisor()
    done("the Supervisor answers")
    wait("the Supervisor's start, which includes Core's", 300, lambda: supervisor.get("/info")["state"] == "running")
    unhealthy = supervisor.get("/resolution/info")["unhealthy"]
    if unhealthy:  # it would refuse to install anything, with a less clear message
        raise Failure(f"the Supervisor calls this system unhealthy: {', '.join(unhealthy)}")
    info = supervisor.get("/core/info")
    versions = (supervisor.get("/supervisor/info")["version"], info["version"])
    if versions != (supervisor_version, core_version):
        raise Failure(f"Supervisor and Core are {versions}, not the pinned {(supervisor_version, core_version)}")
    core = Core(info["port"], password)
    core_started = instance(CORE)
    done(f"Home Assistant Core {core_version} runs under Supervisor {supervisor_version}")

    broker = install_broker(supervisor)
    core.add_mqtt()
    done(f"the Mosquitto app {broker} runs and Core is connected to it")
    if core.ours():
        raise Failure("Core has entities of the gateway before the app was installed")

    url, daemon = serve_repository()
    try:
        slug = install_our_app(supervisor, url)
    finally:
        daemon.terminate()
    started = start_ours(supervisor, slug)
    done("the app is started and its health check says healthy")
    found = with_complaints("the entities in Core", 90, lambda: available(core))
    done(f"Core shows {UPDATE} as \"{found[UPDATE]['state']}\", and the other {len(ENTITIES) - 1} entities")
    (REPORT / "entities.json").write_text(json.dumps(found, indent=2, ensure_ascii=False) + "\n")

    # The Supervisor removes the container, and its log, when the app stops
    save_log(f"app_{slug}", f"app_{slug}-first-start.log")
    check_app(slug, started)
    # The messages are retained at the broker. That the states follow the app shows that they are not left over.
    supervisor.post(f"/addons/{slug}/stop", timeout=200)
    wait("all entities unavailable without the app", 60, lambda: {
        s["state"] for s in core.ours().values()} == {"unavailable"})
    started = start_ours(supervisor, slug)
    wait("the entities back again", 90, lambda: available(core))
    done("the entities became unavailable when the app was stopped, and came back with it")

    check_app(slug, started)
    save_log(f"app_{slug}", f"app_{slug}-second-start.log")
    started = restart_with(supervisor, core, slug, CHOSEN)
    done(f"with a new board chosen in the options there is also {NEW_BOARD}")
    done(f"it was pressed, and the status says: {press_new_board(core)}")
    check_app(slug, started)
    save_log(f"app_{slug}", f"app_{slug}-new-board.log")
    started = restart_with(supervisor, core, slug, "none")
    done("the button went with the option")

    if complaints():
        raise Failure("Core complains about messages of the app:\n" + "\n".join(complaints())[-3000:])
    if instance(CORE) != core_started:
        raise Failure("Core was restarted meanwhile, so its log may not show everything")
    with_complaints("the disabled buttons in Core's registry", 30, lambda: all_registered(core))
    check_app(slug, started)
    done(f"Core has registered the {len(DISABLED)} disabled buttons too, and neither Core nor the app logged an error")
    return found


def summary(result):
    lines = ["### Update app in Home Assistant", "", result, "", "| Seconds | Reached |", "|---|---|",
             *(f"| {seconds} | {text} |" for seconds, text in STEPS)]
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
            f.write("\n".join(lines) + "\n")


def logs():
    """One file for each container, and what the command line says about the whole."""
    REPORT.mkdir(parents=True, exist_ok=True)
    table = output("docker", "ps", "--all", "--no-trunc", "--format", "table {{.Names}}\t{{.Image}}\t{{.Status}}")
    overview = [table]
    for question in ("supervisor", "core", "resolution", "jobs"):
        overview.append(f"---- ha {question} info\n"
                        + output("docker", "exec", "hassio_cli", "ha", question, "info", "--no-progress"))
    (REPORT / "overview.txt").write_text(clean("\n".join(overview)))
    print(table)
    for name in containers():
        text = save_log(name, f"{name}.log")
        if name == SUPERVISOR or name.endswith("_gateway_firmware"):
            print(f"::group::{name}, the last lines", *text.splitlines()[-80:], "::endgroup::", sep="\n")


def self_test():
    """The choice of the port, what is said if the ports cannot be tried, and TRY_PORTS on a pseudo-terminal and on two
    paths that are no serial port."""
    dead = "tcgetattr: Input/output error"
    few, many = [f"/dev/ttyS{n}" for n in range(4)], sorted(f"/dev/ttyS{n}" for n in range(32))
    cases = [  # what it is, the ports offered, those that work, the choice
        ("only the console works", few, {"/dev/ttyS0"}, "/dev/ttyS0"),
        ("the console and one more work", many, {"/dev/ttyS0", "/dev/ttyS1"}, "/dev/ttyS1"),
        ("ttyS1 does not work", many, {"/dev/ttyS0", "/dev/ttyS10", "/dev/ttyS2"}, "/dev/ttyS2"),
        ("nothing works", few, set(), None),
        ("another kind of port", ["/dev/ttyACM0"], {"/dev/ttyACM0"}, None),
        ("no port", [], set(), None),
    ]
    wrong = 0
    for what, offered, working, expected in cases:
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                chosen = choose_port(offered, lambda paths, ok=working: {p: None if p in ok else dead for p in paths})
        except Failure:
            chosen = None
        if chosen != expected:
            print(f"ha_install.py self-test: {what}: {chosen}, not {expected}", file=sys.stderr)
            wrong += 1

    def broken(_paths):
        raise Failure("docker run --rm: no such device")
    log, message = io.StringIO(), ""
    try:
        with contextlib.redirect_stdout(log):
            choose_port(few, broken)
    except Failure as e:
        message = str(e)
    if f"serial ports: {', '.join(few)}" not in log.getvalue() or "could not be tried: docker run --rm" not in message:
        print(f"ha_install.py self-test: the ports cannot be tried: {log.getvalue()!r}, {message!r}", file=sys.stderr)
        wrong += 1
    ends = os.openpty()
    try:
        terminal = os.ttyname(ends[1])
        answers = try_ports([terminal, os.devnull, "/dev/not-there"], [sys.executable])
    finally:
        for end in ends:
            os.close(end)
    steps = [answer and answer.partition(":")[0] for answer in answers.values()]
    if steps != [None, "tcgetattr", "open"]:
        print(f"ha_install.py self-test: the ports that were tried say {answers}", file=sys.stderr)
        wrong += 1
    print(f"ha_install.py self-test: {len(cases) + 2} cases, {wrong} wrong")
    return 1 if wrong else 0


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    if argv not in (["run"], ["logs"]):
        print(__doc__, file=sys.stderr)
        return 2
    if os.environ.get("GITHUB_ACTIONS") != "true" or os.environ.get("RUNNER_ENVIRONMENT") != "github-hosted":
        print("ha_install: this takes over the machine it runs on. It runs on GitHub's own runners only.", file=sys.stderr)
        return 1
    if argv == ["logs"]:
        logs()
        return 0
    try:
        found = run()
    except (Failure, OSError, subprocess.TimeoutExpired) as e:
        summary("**Failed.** The reason is the last line of the step, the logs are in the artifacts of the run.")
        print(f"ha_install: FAILED after {round(time.monotonic() - STARTED)} s: {e}", file=sys.stderr)
        return 1
    summary("Installed, started, and its entities are in Home Assistant Core.")
    print(json.dumps(found[UPDATE], indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
