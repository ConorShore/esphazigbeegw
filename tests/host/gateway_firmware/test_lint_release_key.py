# SPDX-License-Identifier: AGPL-3.0-or-later
"""The guard of scripts/ci/lint.sh that keeps the release key in one place, on a copy of the workflows."""
import shutil
import subprocess

import pytest
from conftest import ROOT
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.serialization import Encoding, NoEncryption, PrivateFormat

GIT = shutil.which("git")
RELEASE = ".github/workflows/release.yml"
READS = "${{ secrets.FIRMWARE_SIGNING_KEY }}"


@pytest.fixture
def tree(tmp_path):
    shutil.copytree(ROOT / ".github", tmp_path / ".github")
    (tmp_path / "scripts/ci").mkdir(parents=True)
    for name in ("lint.sh", "check_local_details.py", "local-details.allow"):
        shutil.copy(ROOT / "scripts/ci" / name, tmp_path / "scripts/ci" / name)
    subprocess.run([GIT, "init", "-q", str(tmp_path)], check=True, timeout=60)
    return tmp_path


def lint(tree, what="details"):
    """(exit status, what the guard complains about)"""
    subprocess.run([GIT, "-C", str(tree), "add", "-A"], check=True, timeout=60)
    done = subprocess.run([str(tree / "scripts/ci/lint.sh"), what], capture_output=True, text=True, timeout=120, check=False)
    assert "release key: checked" in done.stdout, done.stderr
    return done.returncode, [line for line in done.stderr.splitlines() if line.startswith("release key: ")]


def test_the_workflows_as_they_are(tree):
    assert lint(tree) == (0, [])


def test_a_private_key_in_the_tree(tree):
    for kind in (PrivateFormat.PKCS8, PrivateFormat.OpenSSH):
        key = Ed25519PrivateKey.generate().private_bytes(Encoding.PEM, kind, NoEncryption())
        (tree / "notes.txt").write_bytes(b"a key:\n" + key)
        status, said = lint(tree)
        assert status == 1 and len(said) == 1 and "a private key is in the tree" in said[0]


def test_all_includes_the_guard(tree):
    """The other checks of "all" fail here, because the copy does not have their files."""
    assert lint(tree, "all") == (1, [])
    (tree / ".github/workflows/zz.yml").write_text("secrets: inherit\n")
    status, said = lint(tree, "all")
    assert status == 1 and len(said) == 1 and "one by one" in said[0]


@pytest.mark.parametrize("text, words", [
    ("K: ${{ secrets.FIRMWARE_SIGNING_KEY }}", "only release.yml may name"),
    ("K: ${{ secrets.firmware_signing_key }}", "only release.yml may name"),
    ("environment: release-signing", "only release.yml may name"),
    ("environment: Release-Signing", "only release.yml may name"),
    ("K: ${{ toJSON(Secrets) }}", "one by one"),
    ("K: ${{ SECRETS['x'] }}", "one by one"),
    ("K: ${{ secrets ['x'] }}", "one by one"),
    ("K: ${{ secrets.X }} ${{ secrets['y'] }}", "one by one"),
    ("K: ${{ toJSON(true && secrets) }}", "one by one"),
    ("K: ${{ toJSON(secrets || 1) }}", "one by one"),
    ("K: ${{ join(secrets.*) }}", "one by one"),
    ("K: ${{ join(secrets . *) }}", "one by one"),
    ("run: |\n  # ${{ toJSON(secrets) }}", "one by one"),
    ("K: ${{ toJSON(secrets\n  ) }}", "one by one"),
    ("secrets: inherit", "one by one"),
    ("secrets : inherit", "one by one"),
    ("secrets:\n  inherit", "one by one"),
    ('secrets: "inherit"', "one by one"),
    ('"secrets": inherit', "one by one"),
    ("'secrets' : 'inherit'", "one by one"),
    ("on: pull_request_target", "fork")])
def test_another_workflow(tree, text, words):
    (tree / ".github/workflows/zz.yml").write_text(text + "\n")
    status, said = lint(tree)
    assert status == 1 and len(said) == 1 and words in said[0]


def test_another_secret_by_its_name(tree):
    (tree / ".github/workflows/zz.yml").write_text("K: ${{ secrets.OTHER }} ${{ secrets . other_2 }}\n")
    assert lint(tree) == (0, [])


def test_all_secrets_at_once_in_the_job_that_signs(tree):
    """It would read the key a second time without its name."""
    path = tree / RELEASE
    path.write_text(path.read_text().replace(READS, READS + "\n          K: ${{ toJSON(true && secrets) }}"))
    status, said = lint(tree)
    assert status == 1 and len(said) == 1 and "one by one" in said[0]


@pytest.mark.parametrize("more", [READS, READS.lower(), "${{ secrets . Firmware_Signing_Key }}"])
@pytest.mark.parametrize("between", [" ", "\n          K: "])
def test_a_second_place_in_the_release_workflow(tree, more, between):
    path = tree / RELEASE
    text = path.read_text()
    assert text.count(READS) == 1
    path.write_text(text.replace(READS, READS + between + more))
    assert lint(tree) == (1, [f"release key: {RELEASE} reads the secret in 2 places, want 1"])


def test_no_place_in_the_release_workflow(tree):
    path = tree / RELEASE
    path.write_text(path.read_text().replace(READS, "x"))
    assert lint(tree) == (1, [f"release key: {RELEASE} reads the secret in 0 places, want 1"])
