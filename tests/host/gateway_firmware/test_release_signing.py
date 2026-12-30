# SPDX-License-Identifier: AGPL-3.0-or-later
"""From the files of a release to a signature that the app accepts, with the pipeline's own programs: the statement of
scripts/ci/release_assets.py, scripts/ci/sign-release.sh with a key that openssl makes here, and check-signature."""
import json
import os
import re
import shutil
import subprocess

import pytest
import sigfakes
from conftest import ROOT, SHIPPED
from gateway_firmware import __main__ as cli
from gateway_firmware import factory, image, signature
from gateway_firmware.profile import S3
from newfakes import files_of, package, release_assets

SCRIPT = ROOT / "scripts/ci/sign-release.sh"
COMMIT = "0123456789" * 4
FILES = {name: data for name, data in files_of("0.2.0").items() if name not in (signature.STATEMENT, signature.SIGNATURE)}


def run(*command, **options):
    return subprocess.run(list(map(str, command)), capture_output=True, text=True, timeout=60, check=False, **options)


def missing_tools():
    for tool in ("openssl", "python3"):
        if not shutil.which(tool):
            return f"{tool} is missing"
    version = run("openssl", "version").stdout
    return "" if re.match(r"OpenSSL ([3-9]|\d\d)\.", version) else f"needs OpenSSL 3 or later, not {version.strip()}"


@pytest.fixture(scope="module", autouse=True)
def tools():
    why = missing_tools()
    if why and os.environ.get("CI"):
        pytest.fail(why)  # the pipeline must not pass over this file
    if why:
        pytest.skip(why)


def make_key(folder, name, algorithm="ed25519"):
    """(private key file, public key file)"""
    private, public = folder / f"{name}.private.pem", folder / f"{name}.public.pem"
    assert run("openssl", "genpkey", "-algorithm", algorithm, "-out", private).returncode == 0
    assert run("openssl", "pkey", "-in", private, "-pubout", "-out", public).returncode == 0
    return private, public


@pytest.fixture(scope="module")
def keys(tmp_path_factory):
    folder = tmp_path_factory.mktemp("keys")
    return {name: make_key(folder, name) for name in ("fw-1", "fw-2")}


@pytest.fixture
def dist(tmp_path):
    folder = tmp_path / "dist"
    folder.mkdir()
    for name, data in {**FILES, signature.STATEMENT: release_assets.statement("0.2.0", COMMIT, FILES)}.items():
        (folder / name).write_bytes(data)
    return folder


def sign(dist, *pairs):
    """The output of a run that worked."""
    done = run(SCRIPT, dist, *pairs)
    assert done.returncode == 0, done.stderr
    return done.stdout


def refused(dist, *pairs):
    done = run(SCRIPT, dist, *pairs)
    assert done.returncode == 1 and not (dist / signature.SIGNATURE).exists(), done.stdout
    assert "PRIVATE" not in done.stdout + done.stderr
    return done.stderr


def check(capsys, dist, *keys, tag="fw-v0.2.0"):
    options = [text for name, (_, public) in keys for text in ("--trust-key", f"{name}={public}")]
    status = cli.main(["check-signature", "--release-dir", str(dist), "--tag", tag, *options])
    return status, capsys.readouterr().out


def test_statement():
    text = release_assets.statement("0.2.0", COMMIT, FILES)
    found = json.loads(text)
    assert found["version"] == "0.2.0" and found["commit"] == COMMIT and set(found["files"]) == set(FILES)
    assert text.isascii() and len(text) < signature.STATEMENT_LIMIT and release_assets.STATEMENT == signature.STATEMENT
    assert signature._parse(text) == found


def test_from_the_pipeline_to_the_app(dist, keys, capsys, monkeypatch):
    private, public = keys["fw-1"]
    out = sign(dist, f"fw-1={private}")
    entry = signature.public_key(public.read_text())
    assert f"signed with fw-1, public key {entry}\n" in out and f"version 0.2.0, commit {COMMIT}" in out
    secret = private.read_text().splitlines()[1]
    assert secret not in out
    assert re.fullmatch(rb"fw-1 [A-Za-z0-9+/]{86}==\n", (dist / signature.SIGNATURE).read_bytes())
    assert check(capsys, dist, ("fw-1", keys["fw-1"])) == \
        (0, f"ok: 0.2.0, commit {COMMIT}, {len(FILES)} files, signed with fw-1\n")
    assert check(capsys, dist, ("fw-1", keys["fw-2"]))[0] == check(capsys, dist, ("fw-1", keys["fw-1"]), tag="fw-v0.2.1")[0] == 1
    # And with the key in the app's list, as the owner puts it there
    monkeypatch.setattr(signature, "DEFAULT", signature.Trust({"fw-1": entry}, {}))
    assert factory.load(dist, S3).package == package() and check(capsys, dist)[0] == 0


def test_two_keys(dist, keys, capsys):
    sign(dist, *(f"{name}={private}" for name, (private, _) in keys.items()))
    assert (dist / signature.SIGNATURE).read_text().count("\n") == 2
    assert check(capsys, dist, *keys.items())[1].endswith("signed with fw-1, fw-2\n")


def test_two_keys_and_one_of_them_wrong(dist, keys, tmp_path, capsys, monkeypatch):
    """The pipeline stops, although the app itself needs only one good signature."""
    sign(dist, *(f"{name}={private}" for name, (private, _) in keys.items()))
    stranger = make_key(tmp_path, "stranger")
    for good, bad in (("fw-1", "fw-2"), ("fw-2", "fw-1")):
        assert check(capsys, dist, (good, keys[good]), (bad, stranger)) == \
            (1, f"refused: the signature by {bad} is wrong\n")
        assert check(capsys, dist, (good, keys[good])) == \
            (1, f"refused: signed with {bad}, a key that this app does not list\n")
        listed = {good: signature.public_key(keys[good][1].read_text())}
        for more in ({}, {bad: signature.public_key(stranger[1].read_text())}):
            monkeypatch.setattr(signature, "DEFAULT", signature.Trust({**listed, **more}, {}))
            assert factory.load(dist, S3).package == package()


@pytest.mark.parametrize("name", [*sorted(FILES), signature.STATEMENT])
def test_altered_after_the_signature(dist, keys, capsys, name):
    sign(dist, f"fw-1={keys['fw-1'][0]}")
    data = bytearray((dist / name).read_bytes())
    data[len(data) // 2] ^= 1
    (dist / name).write_bytes(data)
    status, out = check(capsys, dist, ("fw-1", keys["fw-1"]))
    assert status == 1 and out.startswith("refused: ")


def test_what_is_not_signed(dist, keys, tmp_path):
    pair = f"fw-1={keys['fw-1'][0]}"
    name = S3.image_file.format("0.2.0")
    (dist / name).write_bytes(b"other")
    assert name in refused(dist, pair)
    (dist / name).unlink()
    assert "are not those that" in refused(dist, pair)
    (dist / name).write_bytes(FILES[name])
    for more in ("more.txt", ".hidden", "with space"):
        (dist / more).write_bytes(b"")
        assert more in refused(dist, pair)
        (dist / more).unlink()
    (dist / signature.STATEMENT).rename(tmp_path / "away")
    assert "has no esphazigbeegw-release.json" in refused(dist, pair)
    (tmp_path / "away").rename(dist / signature.STATEMENT)
    sign(dist, pair)
    done = run(SCRIPT, dist, pair)
    assert done.returncode == 1 and "already" in done.stderr


@pytest.mark.parametrize("text", [
    "", "x", "[]", "{}", '{"type": "x", "schema": 1, "files": {"a": "%s"}}' % ("0" * 64),
    '{"type": "esphazigbeegw-release", "schema": 2, "files": {"a": "%s"}}' % ("0" * 64),
    '{"type": "esphazigbeegw-release", "schema": 1, "files": {}}',
    '{"type": "esphazigbeegw-release", "schema": 1, "files": {"../a": "%s"}}' % ("0" * 64),
    '{"type": "esphazigbeegw-release", "schema": 1, "files": {"a\\n": "%s"}}' % ("0" * 64),
    '{"type": "esphazigbeegw-release", "schema": 1, "files": {"a": "x"}}'])
def test_a_statement_that_is_none(dist, keys, text):
    (dist / signature.STATEMENT).write_text(text)
    assert "is not the statement of a release" in refused(dist, f"fw-1={keys['fw-1'][0]}")


def test_bad_keys(dist, keys, tmp_path):
    good, public = keys["fw-1"]
    (tmp_path / "empty").write_bytes(b"")
    for bad in (good, f"={good}", f"FW={good}", f"fw 1={good}", "fw-1=", "fw-1=/nowhere", f"fw-1={public}", f"{'x' * 33}={good}",
                f"fw-1={tmp_path / 'empty'}", f"fw-1={dist / signature.STATEMENT}"):
        refused(dist, bad)
    assert "two keys" in refused(dist, f"fw-1={good}", f"fw-1={keys['fw-2'][0]}")
    for other in ("ed448", "x25519"):
        assert "not an Ed25519 key" in refused(dist, f"fw-1={make_key(tmp_path, other, other)[0]}")
    assert run(SCRIPT, dist).returncode == run(SCRIPT).returncode == 2


@pytest.mark.parametrize("version, words", [("LibreSSL 3.3.6", "LibreSSL 3.3.6"), ("OpenSSL 1.1.1w  11 Sep 2023", "too old")])
def test_another_openssl(dist, keys, tmp_path, version, words):
    (tmp_path / "openssl").write_text(f"#!/bin/sh\necho '{version}'\n")
    (tmp_path / "openssl").chmod(0o755)
    done = run(SCRIPT, dist, f"fw-1={keys['fw-1'][0]}", env={**os.environ, "PATH": f"{tmp_path}:{os.environ['PATH']}"})
    assert done.returncode == 1 and words in done.stderr and "OpenSSL 3 or later is needed" in done.stderr


def test_the_script_checks_its_own_signature(dist, keys, tmp_path):
    """An openssl that writes 64 wrong octets as the signature, and is the real one for everything else."""
    (tmp_path / "bin").mkdir()
    fake = tmp_path / "bin/openssl"
    fake.write_text(f"""#!/bin/sh
"{shutil.which("openssl")}" "$@" || exit
case " $* " in *' -sign '*) ;; *) exit 0 ;; esac
while [ "$1" != -out ]; do shift; done
printf '%064d' 0 > "$2"
""")
    fake.chmod(0o755)
    done = run(SCRIPT, dist, f"fw-1={keys['fw-1'][0]}", env={**os.environ, "PATH": f"{tmp_path / 'bin'}:{os.environ['PATH']}"})
    assert done.returncode == 1 and "the signature by fw-1 is wrong" in done.stderr
    assert not (dist / signature.SIGNATURE).exists()


def test_the_commands_of_the_guide(dist, keys):
    """docs/DEVELOPMENT.md, "The release key", "By hand"."""
    for tool in ("jq", "shasum"):
        if not shutil.which(tool):
            pytest.skip(f"{tool} is missing")
    guide = (ROOT / "docs/DEVELOPMENT.md").read_text()
    commands = re.search(r"\n\*\*By hand\*\*.*?\n```sh\n(.*?)```", guide, re.S)[1].splitlines()
    assert len(commands) == 3
    sign(dist, f"fw-1={keys['fw-1'][0]}")
    shutil.copy(keys["fw-1"][1], dist / "fw-1.public.pem")

    def results():
        return [run("sh", "-c", command, cwd=dist) for command in commands]
    good = results()
    assert [r.returncode for r in good] == [0, 0, 0] and good[2].stdout.count(": OK\n") == len(FILES), good
    (dist / "LICENSE").write_bytes(b"")  # one that the statement does not name does not matter
    (dist / S3.image_file.format("0.2.0")).write_bytes(b"other")
    assert [r.returncode for r in results()] == [0, 0, 1]
    with open(dist / signature.STATEMENT, "ab") as file:
        file.write(b" ")
    assert [r.returncode != 0 for r in results()][:2] == [False, True]


def test_no_release_without_a_listed_key(monkeypatch):
    """The tag is refused before the build. A dry run needs no key."""
    assert release_assets.release_keys() == SHIPPED.keys
    monkeypatch.setattr(release_assets, "release_keys", dict)
    release_assets.check_version("0.3.0")
    with pytest.raises(release_assets.Refused, match="lists no release key, see docs/DEVELOPMENT.md"):
        release_assets.check_version("0.3.0", "fw-v0.3.0")
    monkeypatch.setattr(release_assets, "release_keys", lambda: {name: "x" for name in release_assets.signing_names()})
    release_assets.check_version("0.3.0", "fw-v0.3.0")


def test_the_workflow_signs_with_a_listed_name(monkeypatch, tmp_path):
    """A new key in the app, and the old name still in the workflow: refused before the build, not after the approval."""
    names = release_assets.signing_names()
    assert names and all(signature.KEY_NAME.fullmatch(name) for name in names)
    monkeypatch.setattr(release_assets, "release_keys", lambda: {"fw-new": "x"})
    with pytest.raises(release_assets.Refused, match=f"signs with {names[0]}, which the update app does not list"):
        release_assets.check_version("0.3.0", "fw-v0.3.0")
    monkeypatch.setattr(release_assets, "WORKFLOW", tmp_path / "release.yml")
    line = "          scripts/ci/sign-release.sh release/dist"
    release_assets.WORKFLOW.write_text(f'{line} "fw-new=$KEY" "fw-2=$KEY2"\n')
    with pytest.raises(release_assets.Refused, match="signs with fw-2"):
        release_assets.check_version("0.3.0", "fw-v0.3.0")
    release_assets.WORKFLOW.write_text(f'{line} "fw-new=$KEY"\n')
    release_assets.check_version("0.3.0", "fw-v0.3.0")
    release_assets.WORKFLOW.write_text("")
    with pytest.raises(release_assets.Refused, match="no name of a key"):
        release_assets.check_version("0.3.0", "fw-v0.3.0")


COMMAND_LINES = [["--check-version", "0.3.0"], ["--version", "0.3.0", "--app-sboms", "/nowhere", "--out", "/nowhere"]]


@pytest.mark.parametrize("arguments", COMMAND_LINES, ids=lambda a: a[0])
def test_the_command_checks_the_tag(monkeypatch, arguments):
    """As the pipeline calls it, before the build and again with the finished build."""
    def answer(tag):
        monkeypatch.setattr("sys.argv", ["release_assets.py", *arguments, "--tag", tag])
        with pytest.raises(SystemExit) as e:
            release_assets.main()
        return e.value.code
    monkeypatch.setattr(release_assets, "release_keys", dict)
    assert answer("fw-v0.3.0").startswith("release refused: the update app lists no release key")
    monkeypatch.setattr(release_assets, "release_keys", lambda: {name: "x" for name in release_assets.signing_names()})
    assert answer("fw-v0.3.1") == "release refused: tag 'fw-v0.3.1' is not fw-v0.3.0"


@pytest.mark.parametrize("more, boards", [([], 1), (["--all-targets"], len(release_assets.TARGETS))])
def test_the_statement_names_every_file_of_the_release(monkeypatch, tmp_path, more, boards):
    """release_assets.py as a whole. Only what needs a real build, or the network, is made up."""
    flasher = {"write_flash_args": [], **{role: {"offset": "0x0"} for role in ("bootloader", "partition-table", "otadata", "app")}}
    made_up = {"read_build": release_assets.Built(dict.fromkeys(flasher, b"x"), b"elf", b"sdkconfig", flasher),
               "pinned_driver": "0" * 40, "source_tarball": b"source", "notices": b"notices", "check_image": None,
               "app_check": "nothing", "bills_of_materials": {"list.cdx.json": b"{}"}}
    for name, value in made_up.items():
        monkeypatch.setattr(release_assets, name, lambda *_, value=value: value)
    real = release_assets.git
    monkeypatch.setattr(release_assets, "git", lambda *a: f"{COMMIT}\n".encode() if a == ("rev-parse", "HEAD") else real(*a))
    monkeypatch.setattr("sys.argv", ["release_assets.py", "--version", "0.3.0", "--app-sboms", "x", "--out", str(tmp_path), *more])
    release_assets.main()
    folder = tmp_path / "dist"
    names = {path.name for path in folder.iterdir()}
    (folder / signature.SIGNATURE).write_bytes(sigfakes.KEY.line((folder / signature.STATEMENT).read_bytes()))
    found, _ = signature.check_folder(folder, sigfakes.trust(), "fw-v0.3.0")
    assert set(found["files"]) == names - {signature.STATEMENT} and found["commit"] == COMMIT
    assert len(names) == 6 + 5 * boards and "SHA256SUMS" in names  # for each board all but its bill of materials


# ---- the workflow: a dry run does not reach these jobs ----------------------------------------------------------------------

def jobs():
    """{name: text} of the jobs of release.yml, without comments that have a line of their own."""
    text = re.sub(r"(?m)^ *#.*\n", "", release_assets.WORKFLOW.read_text())
    parts = re.split(r"(?m)^  ([\w-]+):\n", text.split("\njobs:\n")[1])
    return dict(zip(parts[1::2], parts[2::2]))


def field(job, name):
    """The value of a key of the job itself, not of a step. None if it has none."""
    found = re.findall(rf"(?m)^    {name}: *(.*?)(?: +#.*)?$", job)
    assert len(found) <= 1
    return found[0] if found else None


def test_the_order_of_the_jobs():
    """Nothing is signed without the approval, and nothing is published without the check of the signature."""
    found = jobs()
    assert list(found) == ["image", "app-lists", "build", "sign", "verify", "publish"]
    assert {name: field(job, "environment") for name, job in found.items() if "environment:" in job} == {"sign": "release-signing"}
    assert (field(found["sign"], "needs"), field(found["verify"], "needs"), field(found["publish"], "needs")) == \
        ("build", "[image, build, sign]", "[build, verify]")
    for name in ("sign", "verify", "publish"):
        assert field(found[name], "if") == "github.event_name == 'push' && github.ref_type == 'tag' && needs.build.outputs.tag != ''"
    assert [name for name, job in found.items() if "contents: write" in job] == ["publish"]
    assert not [name for name, job in found.items() if "continue-on-error" in job]
    # The files that are published are those that were checked
    for name in ("verify", "publish"):
        assert re.findall(r"name: (release-\w+)", found[name]) == ["release-signed"]
    assert "gateway_firmware check-signature --release-dir release/dist --tag \"$TAG\"\n" in found["verify"]


@pytest.mark.parametrize("status, good", [("identical", True), ("behind", True), ("ahead", False), ("diverged", False), ("", False)])
def test_only_a_commit_of_main_is_signed(status, good):
    """The lines of the workflow, with a "gh" that gives GitHub's possible answers."""
    job = jobs()["sign"]
    lines = re.search(r"(?m)^ *case \$\(gh api .*\n(?:.*\n)*? *esac$", job)
    assert '"repos/$GH_REPO/compare/main...$COMMIT" --jq .status' in lines[0]
    assert lines.end() < job.index("secrets.FIRMWARE_SIGNING_KEY")  # before the key is there
    done = run("bash", "-e", "-c", f"gh() {{ echo '{status}'; }}\n{lines[0]}", env={**os.environ, "TAG": "t", "COMMIT": "c", "GH_REPO": "r"})
    assert (done.returncode == 0) == good and ("which is on main" in done.stdout) == good, done


def test_the_real_release_is_not_among_those_that_need_a_signature(dist):
    """What check-signature does for the pipeline does not know the pinned release."""
    with pytest.raises(image.ManifestError):
        signature.check_folder(dist, SHIPPED)
