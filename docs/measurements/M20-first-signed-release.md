# M20: the first signed release, 0.3.0-rc.1, and its check on a board (2026-12-30)

## Summary

- **The pre-release 0.3.0-rc.1 is the first release that is signed with the project's release key, `fw-1`.** The release workflow signed it after the owner's approval,
  checked it with the update app's own code and published it.
- **A check without the app gave the same answer.** OpenSSL accepted the signature with the public key that the app lists, all 12 files had the SHA-256 that the signed statement
  names, and a statement with one added space was refused.
- **On a spare board the update app's command line refused four altered copies** and installed the genuine files in 23.4 s.
- The firmware is that of 0.2.0 apart from the version. This is a test of the signature and of the way to the board, not of the radio.
- **Not through Home Assistant, not on a board attached to Linux, and with no frame sent or received.** See [Not done](#not-done).

## The release

| | 0.3.0-rc.1 |
|---|---|
| Kind | pre-release |
| Published (UTC) | 16:25 |
| Tag | `fw-v0.3.0-rc.1`, annotated, with `Min-updater-version: 0.1.5` in its message |
| Commit | `01f5cd4` of `main`; all seven workflows on it had passed before the tag was pushed |
| Release workflow | [run 52790110660](https://github.com/ConorShore/esphazigbeegw/actions/runs/52790110660) |
| Files | 14: the statement `esphazigbeegw-release.json`, the signature `esphazigbeegw-release.sig`, and the 12 files that the statement names |
| Application image | 249,312 octets, SHA-256 `39a943b28e688691...` |

- Built with ESP-IDF v6.1.1. Between the tags of 0.2.0 and 0.3.0-rc.1 nothing changed under `firmware/` but the default version of a development build.
- This was the first run of the jobs `sign`, `verify` and `publish` in their present form, and the first use of the environment `release-signing` and its secret. `sign` waited
  for the owner's approval. All jobs of the run succeeded.
- The signature file has one line, by `fw-1`. How the parts work together: [the release key](../DEVELOPMENT.md#the-release-key).

## Setup

- Board: the ESP32-S3-DevKit N16R8 with the hardware address ending in 668c, one of the two of [M18](M18-release-0.2.0.md), on a USB port of a Mac. It ran release 0.2.0 at the start.
- Tool: `python -m gateway_firmware update` with `--file` and `--manifest`, from the app's code on `main` (version 0.1.5).
- Files: a fresh download of all files of the release. The altered copies were made from it.
- OpenSSL 4.1.1. The public key was taken from [`trust.py`](../../host/gateway_firmware/gateway_firmware/trust.py), not from the release.
- One run of each step is recorded. No log is in the repository.

## The signature, checked on a computer

| Check | Result |
|---|---|
| OpenSSL, signature over the statement | `Signature Verified Successfully` |
| SHA-256 of the 12 files that the statement names | all OK |
| OpenSSL, the same signature over the statement with one space added | refused |
| The app's command `check-signature` with `--tag fw-v0.3.0-rc.1` | `ok: 0.3.0-rc.1, commit 01f5cd4..., 12 files, signed with fw-1` |

## On the board

In the order of the test.

| Board runs | Files given to `update` | Result |
|---|---|---|
| 0.2.0 | image with one bit changed | `refused: the SHA-256 differs from the manifest` |
| 0.2.0 | signature file removed | `refused: the release has no esphazigbeegw-release.sig` |
| 0.2.0 | the genuine files | `Updated to 0.3.0-rc.1`, 23.4 s. The board then reported `ESPHAZIGBEEGW/0.3.0-rc.1` |
| 0.3.0-rc.1 | manifest with one line end added | `refused: esphazigbeegw-manifest.json is not the file of the release` |
| 0.3.0-rc.1 | signature line renamed to the key `fw-2` | `refused: signed with a key that this app does not list` |

- The first two were refused before anything was written, and the board still ran 0.2.0 afterwards. For the last two only the refusal is recorded.
- The changed image was stopped by its checksum in the manifest, a check that is older than the signatures. Somebody who exchanges the image can adapt the manifest, too. Then it is no
  longer the file that was signed, which is what the fourth row shows.

## What the app installs now

- **Only release 0.2.0,** which has no signature and which the app knows by the SHA-256 of its files, **and firmware with a valid signature by a key that the app lists.** Today that key is `fw-1`,
  and the only release signed with it is 0.3.0-rc.1. The other checks of the app still apply: it also refuses a signed release that needs a newer app or a cable.
- **What is offered is another matter.** Without the option **Offer test versions** (`include_prereleases`), which is off by default, the app offers no pre-release. So the newest version
  offered stays 0.2.0 until there is a full signed release.

## Not done

- **Home Assistant.** The app there has not taken a signed release: not the button, not the app's own download, not the Supervisor. The gateway on the Home Assistant machine runs 0.2.0
  and was not touched.
- **Linux** with a board. The job `verify` ran the app's signature check on Linux, without one.
- The other spare board, and a Waveshare ESP32-S3-LCD-1.28.
- **Radio traffic with 0.3.0-rc.1:** no frame was sent or received.
- Installing 0.3.0-rc.1 on a new board, and writing its factory package over a cable.
- A full signed release.
- Replacing the key.
- **The protection of the tags and immutable releases.** Neither is switched on: there is no rule for the tags `fw-v*`, and a published release can still be changed.
  The app would refuse a changed file.

## Reproduce

The first part needs no board. `<dir>` is the full path of an empty folder.

```sh
gh release download fw-v0.3.0-rc.1 --dir <dir>
cd host/gateway_firmware
../../.venv/bin/python -m gateway_firmware check-signature --release-dir <dir> --tag fw-v0.3.0-rc.1
{ echo "-----BEGIN PUBLIC KEY-----"
  sed -n 's/^ *"fw-1": "\(.*\)",$/\1/p' gateway_firmware/trust.py
  echo "-----END PUBLIC KEY-----"; } > <dir>/fw-1.public.pem
```

Then, in `<dir>`, the three commands under "By hand" in [the release key](../DEVELOPMENT.md#the-release-key).
In this order, because `check-signature` refuses a folder with files that do not belong to the release.

With a board, back in `host/gateway_firmware`. This writes its flash and transmits nothing:

```sh
../../.venv/bin/python -m gateway_firmware update --port $P --manifest <dir>/esphazigbeegw-manifest.json --file <dir>/esphazigbeegw-rcp-0.3.0-rc.1.bin
../../.venv/bin/python -m gateway_firmware info   --port $P
```
